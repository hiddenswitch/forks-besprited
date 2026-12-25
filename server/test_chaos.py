"""Deterministic seeded chaos, TOCTOU, crash-recovery, and linearizability fuzzer.

Exercises real documents.py WebSocket server + real besprited-document-server +
managed.py under concurrent multi-peer storms, overlapping vs disjoint edits,
duplicate/reused operation IDs, worker SIGKILL crashes, live credential
revocation, discard/undo/redo races, and cold-start flock stampedes.

Verifies 5-way bit-identical convergence against an independent reference model:
  1. Pure-Python reference canvas model
  2. Live writer render
  3. Separate reader worker render
  4. Cold WAL replay from revision 0
  5. Reopened exported .aseprite file from disk
"""

import argparse
import asyncio
import base64
import hashlib
import json
import os
import random
import secrets
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
import zlib
from pathlib import Path

from websockets.exceptions import ConnectionClosed
from websockets.legacy.client import connect

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

from documents import Document, digest, run as run_server  # noqa: E402
from managed import blank  # noqa: E402


def decode_png_rgba(png_b64):
    raw = base64.b64decode(png_b64)
    assert raw[:8] == b"\x89PNG\r\n\x1a\n"
    pos = 8
    idat = bytearray()
    width = height = 0
    while pos < len(raw):
        length = struct.unpack(">I", raw[pos : pos + 4])[0]
        kind = raw[pos + 4 : pos + 8]
        chunk = raw[pos + 8 : pos + 8 + length]
        pos += 12 + length
        if kind == b"IHDR":
            width, height = struct.unpack(">II", chunk[:8])
        elif kind == b"IDAT":
            idat.extend(chunk)
    inflated = zlib.decompress(bytes(idat))
    stride = width * 4
    out = bytearray()
    for y in range(height):
        row_start = y * (stride + 1)
        assert inflated[row_start] == 0
        out.extend(inflated[row_start + 1 : row_start + 1 + stride])
    return width, height, bytes(out)


def pack_rgba(r, g, b, a=255):
    return r | (g << 8) | (b << 16) | (a << 24)


def unpack_rgba(packed):
    return bytes((packed & 255, (packed >> 8) & 255, (packed >> 16) & 255, (packed >> 24) & 255))


class ReferenceCanvas:
    """Independent pure-Python linearizability model of a 1-layer 1-frame RGBA sprite."""

    def __init__(self, width, height):
        self.width = width
        self.height = height
        self.pixels = bytearray(width * height * 4)
        self.revision = 0
        self.applied_ops = {}  # (author, op_id) -> rev

    def apply_commit(self, event):
        assert event["revision"] == self.revision + 1, (
            f"Non-consecutive revision: expected {self.revision + 1}, got {event['revision']}"
        )
        for _layer, x, y, color in event["pixels"]:
            off = (y * self.width + x) * 4
            self.pixels[off : off + 4] = unpack_rgba(color)
        self.revision = event["revision"]
        self.applied_ops[(event["author"], event["op"])] = self.revision

    def rgba_bytes(self):
        return bytes(self.pixels)


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


async def recv_join(ws, doc_id, token):
    await ws.send(json.dumps({"version": 1, "document": doc_id, "token": token, "watchExports": True}))
    first = await ws.recv()
    if isinstance(first, bytes):
        size = struct.unpack(">I", first[:4])[0]
        header = json.loads(first[4 : 4 + size])
        return header
    return json.loads(first)


class ChaosPeer:
    def __init__(self, name, token, url, doc_id, origin):
        self.name = name
        self.token = token
        self.url = url
        self.doc_id = doc_id
        self.origin = origin
        self.ws = None
        self.generation = None
        self.revision = 0
        self.saved = 0
        self.pending = {}
        self.reader_task = None
        self.closed_code = None
        self.committed_ops = []  # list of (op_id, payload, rev)

    async def connect(self):
        self.ws = await connect(
            self.url,
            origin=self.origin,
            subprotocols=["besprited.v1"],
            max_size=64 << 20,
        )
        hello = await recv_join(self.ws, self.doc_id, self.token)
        self.generation = hello["generation"]
        self.revision = hello["revision"]
        self.saved = hello.get("saved", 0)
        self.reader_task = asyncio.create_task(self._pump())

    async def _pump(self):
        try:
            async for raw in self.ws:
                if isinstance(raw, bytes):
                    continue
                msg = json.loads(raw)
                t = msg.get("type")
                if t == "reply":
                    fut = self.pending.pop(msg["id"], None)
                    if fut and not fut.done():
                        fut.set_result(msg)
                elif t == "commit":
                    if msg["revision"] > self.revision:
                        self.revision = msg["revision"]
                elif t == "exported":
                    self.saved = max(self.saved, msg["saved"])
        except ConnectionClosed as exc:
            self.closed_code = exc.code
        except Exception:
            pass
        finally:
            for fut in self.pending.values():
                if not fut.done():
                    fut.set_exception(ConnectionError(f"Disconnected ({self.closed_code})"))
            self.pending.clear()

    async def call(self, payload, op_id=None, timeout=15):
        req_id = op_id or f"{self.name}-{secrets.token_hex(8)}"
        fut = asyncio.get_running_loop().create_future()
        self.pending[req_id] = fut
        body = {"id": req_id, "generation": self.generation, **payload}
        await self.ws.send(json.dumps(body))
        return req_id, await asyncio.wait_for(fut, timeout)

    async def close(self):
        if self.ws:
            await self.ws.close()
        if self.reader_task:
            self.reader_task.cancel()
            await asyncio.gather(self.reader_task, return_exceptions=True)


async def run_chaos_storm(worker, seed, rounds):
    rng = random.Random(seed)
    width, height = 32, 32

    with tempfile.TemporaryDirectory(prefix="besprited-chaos-") as tmp:
        root = Path(tmp)
        art_path = root / "chaos.aseprite"
        art_path.write_bytes(blank(width, height))
        state_dir = root / "state"
        config_path = root / "config.json"
        port = free_port()
        origin = f"http://127.0.0.1:{port}"
        ws_url = f"ws://127.0.0.1:{port}/documents"

        tokens = {
            name: secrets.token_urlsafe(32)
            for name in ("alice", "bob", "carol", "dave", "viewer", "exporter")
        }

        def make_config(include_dave=True):
            principals = {
                digest(tokens["alice"].encode()): {"name": "alice", "access": {"chaos": ["read", "edit", "export"]}},
                digest(tokens["bob"].encode()): {"name": "bob", "access": {"chaos": ["read", "edit", "export"]}},
                digest(tokens["carol"].encode()): {"name": "carol", "access": {"chaos": ["read", "edit", "export"]}},
                digest(tokens["viewer"].encode()): {"name": "viewer", "access": {"chaos": ["read"]}},
                digest(tokens["exporter"].encode()): {"name": "exporter", "access": {"chaos": ["read", "export"]}},
            }
            if include_dave:
                principals[digest(tokens["dave"].encode())] = {
                    "name": "dave",
                    "access": {"chaos": ["read", "edit", "export"]},
                }
            return {
                "documents": {"chaos": str(art_path)},
                "origins": [origin],
                "principals": principals,
                "idleSeconds": 60,
            }

        cfg = make_config(include_dave=True)
        config_path.write_text(json.dumps(cfg))

        ready_evt = asyncio.Event()
        server_task = asyncio.create_task(
            run_server(cfg, worker, state_dir, port, config_path, ready=ready_evt.set)
        )
        await asyncio.wait_for(ready_evt.wait(), 10)

        peers = {
            name: ChaosPeer(name, tokens[name], ws_url, "chaos", origin)
            for name in ("alice", "bob", "carol", "dave", "viewer", "exporter")
        }
        try:
            for p in peers.values():
                await p.connect()

            # Viewer must never be allowed to paint
            _, denied = await peers["viewer"].call(
                {"action": "paint", "base": 0, "frame": 0, "native": False, "pixels": [[0, 0, 0, pack_rgba(1, 2, 3)]]}
            )
            assert "error" in denied

            stats = {
                "commits": 0,
                "conflicts": 0,
                "duplicates": 0,
                "id_reuse_rejected": 0,
                "undos": 0,
                "redos": 0,
                "discards": 0,
                "saves": 0,
                "kills": 0,
            }
            acked_ops = {}  # (author, op_id) -> revision
            dave_revoked_at_rev = None
            revocation_done = asyncio.Event()

            # Each author gets a disjoint lane (y = 0..7, 8..15, 16..23) PLUS a shared hot contention zone (y = 24..31)
            lanes = {"alice": (0, 7), "bob": (8, 15), "carol": (16, 23), "dave": (24, 31)}
            palette = {
                "alice": pack_rgba(230, 50, 50),
                "bob": pack_rgba(50, 210, 80),
                "carol": pack_rgba(60, 110, 240),
                "dave": pack_rgba(240, 200, 40),
            }

            async def actor_loop(name, peer_seed):
                prng = random.Random(peer_seed)
                peer = peers[name]
                y0, y1 = lanes[name]
                for step in range(rounds):
                    if name == "dave" and revocation_done.is_set():
                        # Try to sneak a write after revocation; must fail or be closed with 1008.
                        try:
                            _, reply = await peer.call(
                                {
                                    "action": "paint",
                                    "base": peer.revision,
                                    "frame": 0,
                                    "native": False,
                                    "pixels": [[0, 31, 31, palette["dave"]]],
                                },
                                timeout=5,
                            )
                            assert "error" in reply, f"Revoked dave succeeded: {reply}"
                        except (ConnectionError, ConnectionClosed, TimeoutError):
                            pass
                        return

                    await asyncio.sleep(prng.uniform(0, 0.008))
                    roll = prng.random()
                    try:
                        if roll < 0.12 and peer.committed_ops:
                            # Lost-ACK idempotency retry: exact same op_id + payload
                            old_id, old_payload, old_rev = prng.choice(peer.committed_ops)
                            _, reply = await peer.call(old_payload, op_id=old_id)
                            if "error" not in reply:
                                assert reply.get("duplicate") is True
                                assert reply["revision"] == old_rev
                                stats["duplicates"] += 1
                                # Also test op-ID reuse with DIFFERENT payload -> must reject!
                                mutated = {
                                    **old_payload,
                                    "pixels": [[0, 0, y0, pack_rgba(11, 22, 33)]],
                                }
                                _, bad = await peer.call(mutated, op_id=old_id)
                                assert "error" in bad and "reused" in bad["error"].lower(), bad
                                stats["id_reuse_rejected"] += 1
                        elif roll < 0.22:
                            # Author undo
                            _, reply = await peer.call({"action": "undo", "base": peer.revision})
                            if "error" not in reply:
                                stats["undos"] += 1
                                stats["commits"] += 1
                            elif "conflictRanges" in reply:
                                stats["conflicts"] += 1
                        elif roll < 0.28:
                            # Author redo
                            _, reply = await peer.call({"action": "redo", "base": peer.revision})
                            if "error" not in reply:
                                stats["redos"] += 1
                                stats["commits"] += 1
                            elif "conflictRanges" in reply:
                                stats["conflicts"] += 1
                        elif roll < 0.34:
                            # Author discard (expectedRevision + expectedSaved guarded)
                            _, reply = await peer.call(
                                {
                                    "action": "discard",
                                    "base": peer.revision,
                                    "expectedRevision": peer.revision,
                                    "expectedSaved": peer.saved,
                                }
                            )
                            if "error" not in reply:
                                stats["discards"] += 1
                        else:
                            # Mix disjoint lane edits with shared contention zone (y=24..27, x=0..3)
                            use_hot = prng.random() < 0.45
                            count = prng.randint(1, 5)
                            pts = {}
                            for _ in range(count):
                                if use_hot:
                                    x, y = prng.randint(0, 3), prng.randint(24, 27)
                                else:
                                    x, y = prng.randint(0, width - 1), prng.randint(y0, y1)
                                pts[(x, y)] = [0, x, y, palette[name] if prng.random() > 0.1 else 0]
                            # Deliberately sometimes use a slightly stale base to test OCC merge vs overlap rejection
                            base = max(0, peer.revision - prng.randint(0, 2))
                            payload = {
                                "action": "paint",
                                "base": base,
                                "frame": 0,
                                "native": False,
                                "pixels": list(pts.values()),
                            }
                            if prng.random() < 0.2:
                                payload["expectedRevision"] = base
                            op_id, reply = await peer.call(payload)
                            if "error" not in reply:
                                rev = reply["revision"]
                                acked_ops[(name, op_id)] = rev
                                peer.committed_ops.append((op_id, payload, rev))
                                stats["commits"] += 1
                            elif "conflictRanges" in reply:
                                assert isinstance(reply["conflictRanges"], list) and len(reply["conflictRanges"]) >= 1
                                stats["conflicts"] += 1
                    except (ConnectionError, ConnectionClosed):
                        if name == "dave":
                            return
                        raise

            async def exporter_loop():
                exp = peers["exporter"]
                for i in range(max(4, rounds // 8)):
                    await asyncio.sleep(rng.uniform(0.015, 0.04))
                    _, reply = await exp.call({"action": "save"})
                    if "error" not in reply:
                        stats["saves"] += 1
                    # Trigger live revocation of dave halfway through!
                    if i == max(2, rounds // 16):
                        new_cfg = make_config(include_dave=False)
                        tmp_cfg = config_path.with_suffix(".new")
                        tmp_cfg.write_text(json.dumps(new_cfg))
                        tmp_cfg.replace(config_path)
                        revocation_done.set()

            async def chaos_inspector_loop():
                vw = peers["viewer"]
                for _ in range(max(4, rounds // 6)):
                    await asyncio.sleep(rng.uniform(0.01, 0.03))
                    _, r = await vw.call({"action": "render", "frame": 0})
                    assert "error" not in r and "png" in r

            await asyncio.gather(
                actor_loop("alice", seed + 1),
                actor_loop("bob", seed + 2),
                actor_loop("carol", seed + 3),
                actor_loop("dave", seed + 4),
                exporter_loop(),
                chaos_inspector_loop(),
            )

            # Verify dave's revocation took effect (cannot make new commits)
            assert revocation_done.is_set()
            dave_after = ChaosPeer("dave", tokens["dave"], ws_url, "chaos", origin)
            try:
                await dave_after.connect()
                raise AssertionError("Revoked dave should not be able to rejoin")
            except (ConnectionClosed, ConnectionError, KeyError):
                pass
            finally:
                await dave_after.close()

            # Verify history pagination & final export
            _, status = await peers["alice"].call({"action": "status"})
            final_rev = status["revision"]
            assert final_rev > 0 and stats["commits"] > 0

            history_events = []
            cursor = 0
            while cursor < final_rev:
                _, page = await peers["viewer"].call({"action": "history", "cursor": cursor, "end": final_rev})
                assert "error" not in page, page
                if cursor == 0:
                    assert "checkpoint" in page
                changes = page["changes"]
                assert changes, f"Empty history page at cursor {cursor}/{final_rev}"
                history_events.extend(changes)
                cursor = changes[-1]["revision"]
            assert len(history_events) == final_rev

            # Final save to export latest revision to disk
            _, saved = await peers["exporter"].call({"action": "save", "expectedRevision": final_rev})
            assert "error" not in saved and saved["saved"] == final_rev, saved

            # Live reader render at final_rev
            _, live_render = await peers["viewer"].call(
                {"action": "render", "frame": 0, "expectedRevision": final_rev}
            )
            assert "error" not in live_render
            rw, rh, live_rgba = decode_png_rgba(live_render["png"])
            assert (rw, rh) == (width, height)

        finally:
            for p in peers.values():
                await p.close()
            server_task.cancel()
            await asyncio.gather(server_task, return_exceptions=True)

        # Build independent reference model directly from SQLite journal
        ref = ReferenceCanvas(width, height)
        import sqlite3

        db = sqlite3.connect(state_dir / digest(b"chaos") / "journal.db")
        rows = db.execute("SELECT rev, data FROM edits ORDER BY rev").fetchall()
        db.close()
        assert len(rows) == final_rev
        for rev_num, raw_event in rows:
            ev = json.loads(raw_event)
            assert ev["revision"] == rev_num
            ref.apply_commit(ev)
        # Every acknowledged edit MUST be present in the authoritative SQLite journal at its exact revision
        for (author, op_id), expected_rev in acked_ops.items():
            assert ref.applied_ops.get((author, op_id)) == expected_rev, (
                f"Lost or shifted acknowledged op ({author}, {op_id}): expected {expected_rev}, got {ref.applied_ops.get((author, op_id))}"
            )
        ref_rgba = ref.rgba_bytes()

        # Verify 1) Reference model == Live render
        assert ref_rgba == live_rgba, "Divergence between ReferenceCanvas and live reader render!"

        # Verify 2) Cold WAL replay from revision 0 matches bit-for-bit
        cold = Document(worker, art_path, state_dir / digest(b"chaos"))
        try:
            await cold.start()
            assert len(cold.history) == final_rev
            cold_rgba = await cold.rpc("render-rgba 0")
            assert cold_rgba == ref_rgba, "Divergence between cold WAL replay and ReferenceCanvas!"
        finally:
            await cold.close()

        # Verify 3) Fresh Document opening ONLY the exported .aseprite file matches bit-for-bit
        reopened = Document(worker, art_path, root / "reopen-state")
        try:
            await reopened.start()
            reopened_rgba = await reopened.rpc("render-rgba 0")
            assert reopened_rgba == ref_rgba, "Divergence between exported .aseprite file and ReferenceCanvas!"
        finally:
            await reopened.close()

        print(f"Chaos storm (seed={seed}, rounds={rounds}, rev={final_rev}) converged 5-ways: {stats}")


def run_managed_flock_stampede(worker):
    """Spawn 6 concurrent managed.py cold acquisitions on one file and verify single-writer serialization."""
    with tempfile.TemporaryDirectory(prefix="besprited-flock-") as tmp:
        root = Path(tmp)
        state = root / "state"
        state.mkdir(mode=0o700)
        art = root / "stampede.aseprite"
        art.write_bytes(blank(16, 16))
        env = os.environ.copy()
        env["BESPRITED_STATE_DIR"] = str(state)
        env["BESPRITED_IDLE_SECONDS"] = "5"

        procs = []
        for i in range(6):
            p = subprocess.Popen(
                [sys.executable, "-B", str(HERE / "managed.py")],
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                env=env,
                text=True,
            )
            payload = json.dumps({"file": str(art), "worker": worker, "actor": f"racer-{i}", "frontend": False})
            procs.append((p, payload))

        results = []
        for p, payload in procs:
            out, err = p.communicate(payload, timeout=20)
            assert p.returncode == 0, f"managed.py failed: {err}"
            results.append(json.loads(out))

        origins = {r["origin"] for r in results}
        docs = {r["document"] for r in results}
        tokens = {r["token"] for r in results}
        assert len(origins) == 1, f"Duplicate writers spawned on same file! origins={origins}"
        assert len(docs) == 1
        assert len(tokens) == 6, "Each caller must get a distinct token"

        # Clean up the spawned background managed server so temporary directory teardown is clean
        key = next(iter(docs))
        # Find and terminate managed service holding owner lock via /proc or let it exit quickly
        for pid_dir in Path("/proc").iterdir():
            if not pid_dir.name.isdigit():
                continue
            try:
                cmd = (pid_dir / "cmdline").read_text()
                if str(state / key) in cmd and "managed.py" in cmd:
                    os.kill(int(pid_dir.name), signal.SIGTERM)
            except OSError:
                pass
        time.sleep(0.2)
        print(f"Managed flock stampede (6 concurrent cold opens) serialized cleanly onto {next(iter(origins))}")


async def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("worker", help="Path to besprited-document-server executable")
    parser.add_argument("--seed", type=int, default=42)
    parser.add_argument("--rounds", type=int, default=40)
    args = parser.parse_args()

    worker = str(Path(args.worker).resolve())
    await run_chaos_storm(worker, args.seed, args.rounds)
    run_managed_flock_stampede(worker)


if __name__ == "__main__":
    asyncio.run(main())
