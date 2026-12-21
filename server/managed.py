"""Local per-file launcher. Only the owning OS user can issue join credentials."""

import asyncio
import fcntl
import json
import os
import secrets
import socket
import struct
import subprocess
import sys
import time
from pathlib import Path

from documents import digest, run
from telemetry import request_trace


def blank(width, height):
    """One transparent RGBA frame and an editable image layer."""
    if not all(type(n) is int and 1 <= n <= 4096 for n in (width, height)):
        raise ValueError("Use integer dimensions between 1 and 4096")
    name = b"Layer 1"
    layer = struct.pack("<6H B 3x H", 3, 0, 0, 0, 0, 0, 255, len(name)) + name
    chunk = struct.pack("<IH", len(layer) + 6, 0x2004) + layer
    frame = struct.pack("<IHHH2xI", 16 + len(chunk), 0xF1FA, 1, 100, 1) + chunk
    header = bytearray(128)
    struct.pack_into(
        "<I5HIH", header, 0, 128 + len(frame), 0xA5E0, 1, width, height, 32, 1, 100
    )
    header[34:36] = bytes([1, 1])
    return header + frame


def write(path, data):
    tmp = path.with_suffix(".new")
    tmp.write_text(json.dumps(data))
    tmp.replace(path)


def serve(state, guard, fd):
    # guard remains open throughout this process, including worker teardown.
    manifest = state / "local.json"
    cfg = json.loads(manifest.read_text())
    with socket.socket(fileno=fd) as listener:
        asyncio.run(
            run(
                cfg,
                cfg["worker"],
                state,
                None,
                manifest,
                listener=listener,
                ready=lambda: os.write(guard, b"1"),
            )
        )


def acquire(options):
    source = Path(options["file"]).absolute()
    if source.is_symlink() or source.suffix not in (".ase", ".aseprite"):
        raise ValueError("Use a regular .ase or .aseprite file")
    source = source.resolve()
    key = digest(os.fsencode(source))
    root = Path(
        os.environ.get(
            "BESPRITED_STATE_DIR",
            Path(os.environ.get("XDG_STATE_HOME", Path.home() / ".local/state"))
            / "besprited/mcp",
        )
    ).resolve()
    root.mkdir(mode=0o700, parents=True, exist_ok=True)
    if root.stat().st_uid != os.getuid() or root.stat().st_mode & 0o077:
        raise ValueError("Use a private BESPRITED_STATE_DIR (mode 0700)")
    state = root / key
    state.mkdir(mode=0o700, exist_ok=True)
    manifest = state / "local.json"
    with (
        (state / "startup").open("a") as startup,
        (state / "owner").open("a+") as guard,
    ):
        fcntl.flock(startup, fcntl.LOCK_EX)
        try:
            fcntl.flock(guard, fcntl.LOCK_EX | fcntl.LOCK_NB)
            launch = True
        except BlockingIOError:
            launch = False
        if "width" in options:
            if not launch or (state / digest(key.encode()) / "journal.db").exists():
                raise ValueError("Document already managed at this path")
            data = blank(options["width"], options["height"])
            with source.open("xb") as out:
                out.write(data)
                out.flush()
                os.fsync(out.fileno())
        if not source.is_file() or source.stat().st_nlink != 1:
            raise ValueError("Expected existing project file without hard links")
        if launch:
            listener = socket.socket()
            listener.bind(("127.0.0.1", 0))
            origin = "http://127.0.0.1:" + str(listener.getsockname()[1])
            cfg = {
                "documents": {key: str(source)},
                "origins": [origin],
                "principals": {},
                "worker": options["worker"],
                "managedLocal": True,
                "idleSeconds": max(
                    5, int(os.environ.get("BESPRITED_IDLE_SECONDS", "900"))
                ),
            }
            if options.get("bundle"):
                cfg.update(bundle=options["bundle"], bridge=options["bridge"])
        else:
            cfg = json.loads(manifest.read_text())
            origin = cfg["origins"][0]
        if options.get("frontend") and "bundle" not in cfg:
            raise ValueError(
                "Start with BESPRITED_DIR pointing to the web bundle to join a browser"
            )
        read_only = bool(options.get("frontend") and options.get("readOnly"))
        token = secrets.token_urlsafe(32)
        cfg["principals"] = {
            k: v for k, v in cfg["principals"].items() if v["expires"] > time.time()
        }
        cfg["principals"][digest(token.encode())] = {
            "name": options["actor"],
            "expires": time.time() + 86400,
            "access": {
                key: ["read"]
                if read_only
                else ["read", "edit", "export"]
                + ([] if options.get("frontend") else ["script"])
            },
        }
        write(manifest, cfg)
        if launch:
            guard.truncate(0)
            with (state / "service.log").open("ab") as log:
                proc = subprocess.Popen(
                    [
                        sys.executable,
                        "-B",
                        __file__,
                        str(state),
                        str(guard.fileno()),
                        str(listener.fileno()),
                    ],
                    pass_fds=(guard.fileno(), listener.fileno()),
                    stdin=subprocess.DEVNULL,
                    stdout=log,
                    stderr=log,
                    start_new_session=True,
                    cwd=state,
                )
            listener.close()
            for _ in range(200):
                if os.fstat(guard.fileno()).st_size:
                    break
                if proc.poll() is not None:
                    raise RuntimeError(
                        f"Cannot start document service. Check {state}/service.log"
                    )
                time.sleep(0.025)
            else:
                proc.terminate()
                raise TimeoutError("Document service startup timed out")
        return {
            "origin": origin,
            "document": key,
            "token": token,
            "readOnly": read_only,
        }


if __name__ == "__main__":
    os.umask(0o077)
    if len(sys.argv) == 4:
        serve(Path(sys.argv[1]), int(sys.argv[2]), int(sys.argv[3]))
    else:
        options = json.load(sys.stdin)
        with request_trace(
            options, digest(os.fsencode(Path(options["file"]).resolve())), "acquire"
        ) as finish:
            print(json.dumps(finish(acquire(options))))
