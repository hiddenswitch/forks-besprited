"""Run behind an authenticated TLS ingress. One serialized native worker per file."""

import argparse
import asyncio
import base64
import fcntl
import hashlib
import json
import os
import secrets
import sqlite3
import struct
import tempfile
import zlib
from collections import defaultdict
from http import HTTPStatus
from pathlib import Path

from websockets.exceptions import ConnectionClosed
from websockets.legacy.server import serve


def digest(data):
    return hashlib.sha256(data).hexdigest()


def png(width, height, rgba):
    def chunk(name, data):
        return (
            struct.pack(">I", len(data))
            + name
            + data
            + struct.pack(">I", zlib.crc32(name + data))
        )

    stride = width * 4
    if len(rgba) != height * stride:
        raise ValueError("Bad render size")
    rows = b"".join(b"\0" + rgba[i : i + stride] for i in range(0, len(rgba), stride))
    return base64.b64encode(
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0))
        + chunk(b"IDAT", zlib.compress(rows, 1))
        + chunk(b"IEND", b"")
    ).decode()


def encode(edit):
    groups = defaultdict(list)
    for layer, x, y, color in edit["pixels"]:
        groups[layer].append(f"{x} {y} {color}")
    batches = []
    for layer, points in groups.items():
        for i in range(0, len(points), 16384):
            part = points[i : i + 16384]
            batches.append("\n".join([f"{layer} {len(part)}", "", *part]))
    if not 1 <= len(batches) <= 64:
        raise ValueError("Too many batches")
    version = "V3" if edit["native"] else "V2"
    return "\n".join([f"{version} {edit['frame']} {len(batches)}", *batches])


def require_int(n, limit):
    if type(n) is not int or not 0 <= n <= limit:
        raise ValueError("Invalid integer")
    return n


class Document:
    def __init__(self, worker, path, state):
        self.path = Path(path).absolute()
        if (
            self.path.is_symlink()
            or not self.path.is_file()
            or self.path.suffix not in (".ase", ".aseprite")
        ):
            raise ValueError("Expected regular project file")
        self.worker = worker
        self.state = state
        state.mkdir(parents=True, exist_ok=True, mode=0o700)
        self.guard = (state / "lock").open("a")
        fcntl.flock(self.guard, fcntl.LOCK_EX | fcntl.LOCK_NB)
        self.lock = asyncio.Lock()
        self.clients = set()
        self.db = sqlite3.connect(state / "journal.db")
        self.db.execute("PRAGMA journal_mode=WAL")
        self.db.execute("PRAGMA synchronous=FULL")
        self.db.executescript("""
            CREATE TABLE IF NOT EXISTS original (id INTEGER PRIMARY KEY, source TEXT, bytes BLOB, generation TEXT);
            CREATE TABLE IF NOT EXISTS exports (id INTEGER PRIMARY KEY, revision INTEGER, hash TEXT, pending INTEGER);
            CREATE TABLE IF NOT EXISTS edits (rev INTEGER PRIMARY KEY, author TEXT, op TEXT, hash TEXT, data TEXT, UNIQUE(author,op));
        """)
        data = self.path.read_bytes()
        with self.db:
            created = self.db.execute(
                "INSERT OR IGNORE INTO original VALUES(1,?,?,?)",
                (str(self.path), data, secrets.token_hex(16)),
            )
            if created.rowcount:
                self.db.execute("INSERT INTO exports VALUES(1,0,?,0)", (digest(data),))
        source, self.initial, self.generation = self.db.execute(
            "SELECT source,bytes,generation FROM original"
        ).fetchone()
        if source != str(self.path):
            raise ValueError("Journal belongs to another document")
        self.recover_export()
        self.proc = None

    def recover_export(self):
        current = digest(self.path.read_bytes())
        row = self.db.execute(
            "SELECT revision FROM exports WHERE hash=? ORDER BY revision DESC LIMIT 1",
            (current,),
        ).fetchone()
        if not row:
            raise ValueError("File edited outside service. Reconcile before exporting")
        self.saved = row[0]
        self.disk_hash = current
        with self.db:
            self.db.execute("UPDATE exports SET pending=0 WHERE hash=?", (current,))
            self.db.execute(
                "DELETE FROM exports WHERE pending=1 OR revision<?", (self.saved,)
            )

    async def close(self):
        if self.proc and self.proc.returncode is None:
            self.proc.terminate()
            await self.proc.wait()
        self.proc = None

    async def rpc(self, line):
        self.proc.stdin.write((line + "\n").encode())
        await self.proc.stdin.drain()
        async with asyncio.timeout(15):
            while raw := await self.proc.stdout.readline():
                if raw.startswith((b'{"result":', b'{"error":')):
                    msg = json.loads(raw)
                    if "error" in msg:
                        raise ValueError(msg["error"])
                    return msg["result"]
        raise RuntimeError("Document worker exited")

    async def apply(self, edit):
        return await self.rpc("paint " + encode(edit).replace("\n", "|"))

    def record(self, event):
        self.history.append(event)
        for layer, x, y, _ in event["pixels"]:
            self.touched[event["frame"], layer, x, y] = event["revision"]
        author = event["author"]
        if event["action"] == "undo":
            self.undo[author].pop()
            self.redo[author].append(event)
        else:
            if event["action"] == "redo":
                self.redo[author].pop()
            else:
                self.redo[author].clear()
            self.undo[author].append(event)

    async def start(self):
        await self.close()
        try:
            await self.restore()
        except BaseException:
            await self.close()
            raise

    async def restore(self):
        source = self.state / "initial.aseprite"
        source.write_bytes(self.initial)
        self.output = self.state / "export.aseprite"
        self.proc = await asyncio.create_subprocess_exec(
            self.worker,
            str(source),
            str(self.output),
            stdin=asyncio.subprocess.PIPE,
            stdout=asyncio.subprocess.PIPE,
            env={
                **os.environ,
                "SDL_VIDEO_DRIVER": "dummy",
                "HOME": str(self.state),
                "XDG_CONFIG_HOME": str(self.state),
            },
            limit=64 * 1024 * 1024,
        )
        self.meta = await self.rpc("layers")
        self.history = []
        self.touched = {}
        self.undo, self.redo = defaultdict(list), defaultdict(list)
        for (raw,) in self.db.execute("SELECT data FROM edits ORDER BY rev"):
            event = json.loads(raw)
            if await self.apply(event) != event["before"]:
                raise RuntimeError("Journal replay mismatch")
            self.record(event)

    def publish(self, revision):
        data = self.output.read_bytes()
        if (
            len(data) < 128
            or data[4:6] != b"\xe0\xa5"
            or int.from_bytes(data[:4], "little") != len(data)
        ):
            raise ValueError("Invalid checkpoint")
        new_hash = digest(data)
        with tempfile.NamedTemporaryFile(dir=self.path.parent, delete=False) as tmp:
            tmp.write(data)
            tmp.flush()
            os.fchmod(tmp.fileno(), self.path.stat().st_mode & 0o777)
            os.fsync(tmp.fileno())
        try:
            if (
                self.path.is_symlink()
                or digest(self.path.read_bytes()) != self.disk_hash
            ):
                raise ValueError("External edit detected")
            with self.db:
                self.db.execute(
                    "INSERT INTO exports(revision,hash,pending) VALUES (?,?,1)",
                    (revision, new_hash),
                )
            os.replace(tmp.name, self.path)
            fd = os.open(self.path.parent, os.O_DIRECTORY)
            try:
                os.fsync(fd)
            finally:
                os.close(fd)
            self.recover_export()
        finally:
            Path(tmp.name).unlink(missing_ok=True)

    def prepare(self, user, r):
        action = r["action"]
        revision = len(self.history)
        base = require_int(r["base"], revision)
        if "expectedRevision" in r and r["expectedRevision"] != revision:
            raise ValueError("Stale revision")
        if action in ("undo", "redo"):
            stack = (self.undo if action == "undo" else self.redo)[user]
            if not stack:
                raise ValueError("No eligible operation")
            target = stack[-1]
            if base != revision:
                raise ValueError("Refresh before undo or redo")
            frame, pixels, native = target["frame"], target["before"], True
            base = target["revision"]
        elif action == "paint":
            frame = require_int(r["frame"], self.meta["totalFrames"] - 1)
            pixels, native = r["pixels"], r.get("native") is True
        else:
            raise ValueError("Unsupported action")
        if not isinstance(pixels, list) or not 1 <= len(pixels) <= 32768:
            raise ValueError("Invalid patch size")
        seen = set()
        for point in pixels:
            if not isinstance(point, list) or len(point) != 4:
                raise ValueError("Bad pixel")
            layer, x, y, color = point
            require_int(layer, self.meta["layerCount"] - 1)
            require_int(x, self.meta["width"] - 1)
            require_int(y, self.meta["height"] - 1)
            require_int(color, 0xFFFFFFFF)
            key = (frame, layer, x, y)
            if key in seen:
                raise ValueError("Duplicate pixel")
            seen.add(key)
            last = self.touched.get(key, 0)
            # A later stroke by the same author may already have been undone.
            # Never step through another author's changes, even on ABA.
            if (
                action in ("undo", "redo")
                and last > base
                and all(
                    e["author"] == user
                    or e["frame"] != frame
                    or not any(p[:3] == point[:3] for p in e["pixels"])
                    for e in self.history[base:last]
                )
            ):
                continue
            if last > base:
                raise ValueError(f"Conflict at layer {layer}, pixel {x},{y}")
        return {
            "action": action,
            "author": user,
            "frame": frame,
            "pixels": pixels,
            "native": native,
            "revision": revision + 1,
            "op": r["id"],
        }

    def change(self, e):
        return {
            "type": "commit",
            "revision": e["revision"],
            "op": e["op"],
            "body": encode(e),
        }

    async def request(self, user, rights, r):
        rev = len(self.history)
        action = r["action"]
        if action == "join":
            resume = r.get("resume")
            cursor = 0
            if resume:
                if resume["generation"] != self.generation:
                    raise ValueError("Document replaced")
                cursor = require_int(resume["revision"], rev)
            return {
                "generation": self.generation,
                "revision": rev,
                "saved": self.saved,
                "meta": self.meta,
                "bytes": "" if resume else base64.b64encode(self.initial).decode(),
                "changes": [self.change(e) for e in self.history[cursor:]],
            }
        if r.get("generation") != self.generation:
            raise ValueError("Wrong generation")
        if action == "status":
            return {"revision": rev, "saved": self.saved}
        if action == "layers":
            return {"revision": rev, "data": await self.rpc("layers")}
        if action == "inspect":
            query = r["query"]
            if not isinstance(query, dict):
                raise ValueError("Invalid query")
            scope = digest(user.encode())
            result = await self.rpc(
                "inspect " + scope + " " + json.dumps(query, allow_nan=False)
            )
            return {
                "revision": rev,
                "data": result["data"],
                "rawBase64": base64.b64encode(bytes.fromhex(result["bytes"])).decode(),
            }
        if action == "render":
            frame = require_int(r.get("frame", 0), self.meta["totalFrames"] - 1)
            rgba = bytes.fromhex(await self.rpc(f"render {frame}"))
            return {
                "revision": rev,
                "png": await asyncio.to_thread(
                    png, self.meta["width"], self.meta["height"], rgba
                ),
            }
        if action == "save":
            if "export" not in rights:
                raise ValueError("Export denied")
            if (
                self.path.is_symlink()
                or digest(self.path.read_bytes()) != self.disk_hash
            ):
                raise ValueError("External edit detected")
            if rev != self.saved:
                await self.rpc("save")
                self.publish(rev)
            return {"revision": rev, "saved": self.saved}
        if "edit" not in rights:
            raise ValueError("Edit denied")
        key = digest(json.dumps(r, sort_keys=True).encode())
        row = self.db.execute(
            "SELECT rev,hash FROM edits WHERE author=? AND op=?", (user, r["id"])
        ).fetchone()
        if row:
            if row[1] != key:
                raise ValueError("Operation ID reused")
            return {"revision": row[0], "duplicate": True}
        event = self.prepare(user, r)
        try:
            event["before"] = await self.apply(event)
            with self.db:
                self.db.execute(
                    "INSERT INTO edits VALUES(?,?,?,?,?)",
                    (rev + 1, user, r["id"], key, json.dumps(event)),
                )
            self.record(event)
        except BaseException:
            # No other request can observe the staged transaction.
            await self.close()
            raise
        self.broadcast(self.change(event))
        return {"revision": rev + 1}

    def broadcast(self, event):
        for queue in self.clients:
            if queue.full():
                while not queue.empty():
                    queue.get_nowait()
                queue.put_nowait(None)
            else:
                queue.put_nowait(event)


def static_routes(config):
    files = {}
    if "bundle" in config:
        bundle = Path(config["bundle"])
        files["/"] = ("text/html", Path(__file__).with_name("workshop.html"))
        files["/bridge.js"] = ("text/javascript", Path(config["bridge"]))
        for ext, kind in (
            ("js", "text/javascript"),
            ("html", "text/html"),
            ("data", "application/octet-stream"),
            ("wasm", "application/wasm"),
        ):
            files["/besprited." + ext] = (kind, bundle / ("besprited." + ext))

    async def process(path, headers):
        if headers.get("Upgrade", "").lower() == "websocket":
            return None
        if path not in files:
            return HTTPStatus.NOT_FOUND, [], b""
        kind, file = files[path]
        return (
            HTTPStatus.OK,
            [
                ("Content-Type", kind),
                ("Cross-Origin-Opener-Policy", "same-origin"),
                ("Cross-Origin-Embedder-Policy", "require-corp"),
                ("Cross-Origin-Resource-Policy", "same-origin"),
                ("Cache-Control", "private, no-store"),
                ("Referrer-Policy", "no-referrer"),
                ("X-Content-Type-Options", "nosniff"),
                (
                    "Content-Security-Policy",
                    "default-src 'self'; connect-src 'self' ws://127.0.0.1:* wss:; script-src 'self' 'unsafe-inline' 'wasm-unsafe-eval' blob:; style-src 'unsafe-inline'; worker-src 'self' blob:; img-src 'self' data: blob:; frame-ancestors 'self'; base-uri 'none'; form-action 'none'",
                ),
            ],
            await asyncio.to_thread(file.read_bytes),
        )

    return process


async def run(config, worker, state, port):
    files = [Path(path).resolve() for path in config["documents"].values()]
    if len(files) != len(set(files)):
        raise ValueError("Duplicate document file")
    for key in config["documents"]:
        if not key:
            raise ValueError("Empty document ID")
    docs = {
        key: Document(worker, path, state / digest(key.encode()))
        for key, path in config["documents"].items()
    }

    async def client(ws):
        queue = asyncio.Queue(64)

        async def sender():
            while (item := await queue.get()) is not None:
                await ws.send(json.dumps(item, separators=(",", ":")))
            await ws.close(1013, "Resync required")

        doc = None
        task = asyncio.create_task(sender())
        try:
            first = json.loads(await asyncio.wait_for(ws.recv(), 10))
            if not isinstance(first, dict) or not isinstance(first.get("token"), str):
                await ws.close(1008, "Access denied")
                return
            token = first["token"]
            principal = (
                config["principals"].get(digest(token.encode()))
                if len(token) >= 32
                else None
            )
            name = first["document"]
            if (
                not principal
                or name not in principal["access"]
                or first.get("version") != 1
            ):
                await ws.close(1008, "Access denied")
                return
            doc = docs[name]
            rights = principal["access"][name]
            if not isinstance(rights, list) or "read" not in rights:
                return
            async with doc.lock:
                if not doc.proc or doc.proc.returncode is not None:
                    await doc.start()
                queue.put_nowait(
                    dict(
                        type="joined",
                        **await doc.request(
                            None,
                            rights,
                            {"action": "join", "resume": first.get("resume")},
                        ),
                    )
                )
                doc.clients.add(queue)
            async for raw in ws:
                r = json.loads(raw)
                if (
                    not isinstance(r, dict)
                    or not isinstance(r.get("id"), str)
                    or not 1 <= len(r["id"]) <= 128
                    or r.get("action") == "join"
                ):
                    return
                async with doc.lock:
                    try:
                        if not doc.proc or doc.proc.returncode is not None:
                            await doc.start()
                        result = await doc.request(principal["name"], rights, r)
                    except (ValueError, KeyError, TypeError) as error:
                        result = {"error": str(error)}
                    except Exception:
                        await doc.close()
                        raise
                    queue.put_nowait(dict(type="reply", id=r["id"], **result))
        except (
            TimeoutError,
            ConnectionClosed,
            ValueError,
            KeyError,
            TypeError,
            asyncio.QueueFull,
        ):
            pass
        finally:
            if doc:
                doc.clients.discard(queue)
            task.cancel()
            await asyncio.gather(task, return_exceptions=True)

    try:
        async with serve(
            client,
            "127.0.0.1",
            port,
            origins=[None, *config["origins"]],
            max_size=2**21,
            max_queue=8,
            process_request=static_routes(config),
        ):
            await asyncio.Future()
    finally:
        for doc in docs.values():
            await doc.close()


if __name__ == "__main__":
    os.umask(0o077)
    parser = argparse.ArgumentParser()
    parser.add_argument("worker")
    parser.add_argument("config", type=Path)
    parser.add_argument("state", type=Path)
    parser.add_argument("--port", type=int, default=18792)
    args = parser.parse_args()
    asyncio.run(
        run(json.loads(args.config.read_text()), args.worker, args.state, args.port)
    )
