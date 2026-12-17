# Copyright (C) 2026 Veritaware
# SPDX-License-Identifier: GPL-2.0-or-later
"""Recover independent private Board and Components journals, including WAL edits."""

import asyncio
import json
import shutil
import sqlite3
import sys
import tempfile
from contextlib import closing
from pathlib import Path

from documents import Document
from recover import checksum, journal


async def check(worker, board, components):
    async def command(action, *args, failure=None):
        proc = await asyncio.create_subprocess_exec(
            sys.executable,
            "-B",
            Path(__file__).with_name("recover.py"),
            action,
            worker,
            *args,
            stdout=asyncio.subprocess.PIPE,
            stderr=asyncio.subprocess.PIPE,
        )
        try:
            out, err = await asyncio.wait_for(proc.communicate(), 30)
        except TimeoutError:
            proc.kill()
            await proc.wait()
            raise
        if failure:
            assert proc.returncode and failure in err.decode(), err
        else:
            assert proc.returncode == 0, err
            return json.loads(out)

    async def close(doc):
        await doc.close()
        doc.guard.close()
        doc.db.close()

    async def request(doc, action, **values):
        base = len(doc.history)
        return await doc.request(
            "artist",
            ["read", "edit", "export"],
            dict(
                generation=doc.generation,
                id=values.pop("id", str(base + 1)),
                base=values.pop("base", base),
                action=action,
                **values,
            ),
        )

    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        state = root / "state"
        for key, source in [("kitchen", board), ("components", components)]:
            target = root / (
                "Riviera Board.aseprite"
                if key == "kitchen"
                else "Italian-components.aseprite"
            )
            shutil.copyfile(source, target)
            doc = Document(worker, target, journal(state, key).parent)
            backup = root / key
            try:
                await doc.start()
                doc.db.execute("PRAGMA wal_autocheckpoint=0")
                if key == "kitchen":
                    first = root / "empty-history"
                    assert (await command("backup", state, key, first))["revision"] == 0
                    assert (
                        first / "latest.aseprite"
                    ).read_bytes() == target.read_bytes()
                await request(doc, "structure", kind="add-layer", name="Recovery test")
                await request(doc, "save")
                index = next(
                    l["index"]
                    for l in doc.meta["layers"]
                    if l["name"] == "Recovery test"
                )
                slot = 1 if doc.meta["indexed"] else 0xFFFFFFFF
                stroke = {"frame": 0, "native": True, "pixels": [[index, 3, 4, slot]]}
                await request(doc, "paint", **stroke)
                await request(
                    doc,
                    "structure",
                    kind="rename-layer",
                    index=index,
                    name="Unexported",
                )
                assert doc.saved == 1 and len(doc.history) == 3
                assert (doc.state / "journal.db-wal").stat().st_size
                rendered = await doc.rpc("render 0")
                generation = doc.generation
                meta = doc.meta
                # Independent recovery must not inspect or overwrite either project file.
                if key == "kitchen":
                    target.write_bytes(b"external edit")
                else:
                    target.unlink()
                result = await command("backup", state, key, backup)
                assert result["generation"] == generation and result["revision"] == 3
                assert result["head"] == doc.history[-1]["chain"]
                assert doc.saved == 1
                await request(doc, "undo")
                assert len(doc.history) == 4
                await command("backup", state, key, backup, failure="FileExistsError")
                online = root / (key + "-online")
                copying = asyncio.create_task(command("backup", state, key, online))
                while not copying.done():
                    x = 4 + len(doc.history) % 32
                    await request(
                        doc,
                        "paint",
                        native=True,
                        frame=0,
                        pixels=[
                            [
                                index,
                                x,
                                4,
                                slot if (len(doc.history) // 32) % 2 == 0 else 0,
                            ]
                        ],
                    )
                    await asyncio.sleep(0.005)
                captured = await copying
                revision = captured["revision"]
                assert 4 <= revision <= len(doc.history)
                assert captured["head"] == doc.history[revision - 1]["chain"]
                assert doc.saved == 1
                replica = await command(
                    "restore", online, root / (key + "-online-copy")
                )
                assert (
                    replica["revision"] == revision
                    and replica["head"] == captured["head"]
                )
                print(key, "online snapshot", revision, "of", len(doc.history))
            finally:
                await close(doc)
            assert not (backup / "journal.db-wal").exists()
            copy = Document(worker, backup / "latest.aseprite", root / (key + "-check"))
            try:
                await copy.start()
                assert await copy.rpc("render 0") == rendered
                assert copy.meta["layers"][index]["name"] == "Unexported"
            finally:
                await close(copy)
            restored = root / (key + "-restored")
            details = await command("restore", backup, restored)
            assert details["revision"] == 3
            await command("restore", backup, restored, failure="FileExistsError")
            other = Document(
                worker,
                Path(details["path"]),
                journal(Path(details["state"]), key).parent,
            )
            try:
                await other.start()
                assert other.meta == meta
                assert other.generation == generation
                assert len(other.history) == other.saved == 3
                assert await other.rpc("render 0") == rendered
                retry = await request(other, "paint", **stroke, id="2", base=1)
                assert retry == {"revision": 2, "duplicate": True}
                await request(other, "undo")
                assert other.meta["layers"][index]["name"] == "Recovery test"
                await request(other, "undo")
                await request(other, "redo")
                await request(other, "redo")
                assert await other.rpc("render 0") == rendered
                assert other.meta == meta
            finally:
                await close(other)
            if key == "kitchen":
                assert target.read_bytes() == b"external edit"
            else:
                assert not target.exists()
            print(
                key,
                "WAL backup, native reopen, independent restore, dedup and undo/redo passed",
            )

        broken = root / "broken"
        shutil.copytree(backup, broken)
        (broken / "latest.aseprite").write_bytes(b"corrupt")
        await command("restore", broken, root / "bad-image", failure="Image checksum")
        shutil.copyfile(backup / "latest.aseprite", broken / "latest.aseprite")
        with closing(sqlite3.connect(broken / "journal.db")) as db, db:
            db.execute("DELETE FROM edits WHERE rev=2")
        await command("restore", broken, root / "bad-hash", failure="Journal checksum")
        manifest = broken / "manifest.json"
        manifest.write_text(
            json.dumps(dict(result, journalHash=checksum(broken / "journal.db")))
        )
        await command(
            "restore",
            broken,
            root / "bad-sequence",
            failure="Inconsistent journal receipt",
        )
        assert not list((root / "bad-sequence").iterdir())
        assert not list((root / "bad-hash").iterdir())
        shutil.copyfile(backup / "journal.db", broken / "journal.db")
        manifest.write_text(json.dumps(dict(result, head="0" * 64)))
        await command("restore", broken, root / "bad-head", failure="history mismatch")
        assert not list((root / "bad-head").iterdir())
        with closing(sqlite3.connect(broken / "journal.db")) as db, db:
            raw = db.execute("SELECT data FROM edits WHERE rev=2").fetchone()[0]
            event = dict(json.loads(raw), before=[])
            db.execute("UPDATE edits SET data=? WHERE rev=2", (json.dumps(event),))
        manifest.write_text(
            json.dumps(dict(result, journalHash=checksum(broken / "journal.db")))
        )
        await command(
            "restore", broken, root / "bad-preimage", failure="Journal replay mismatch"
        )
        assert not list((root / "bad-preimage").iterdir())
        print(
            "Corrupt image, journal, missing revision, false head and bad preimage rejected"
        )


if __name__ == "__main__":
    asyncio.run(check(*sys.argv[1:]))
