"""Kill a disposable supervisor at commit and publication boundaries."""

import asyncio
import errno
import os
import shutil
import sys
import tempfile
from pathlib import Path
from unittest.mock import patch

from documents import Document

RIGHTS = ["read", "edit", "export"]


async def checkpoint(doc):
    return await doc.request(
        "artist", RIGHTS, {"action": "save", "generation": doc.generation}
    )


async def paint(doc):
    return await doc.request(
        "artist",
        RIGHTS,
        {
            "action": "paint",
            "generation": doc.generation,
            "frame": 0,
            "base": 0,
            "id": "retry",
            "native": True,
            "pixels": [[0, 2, 1, 1]],
        },
    )


async def child(worker, target, stage):
    doc = Document(worker, target, target.parent / "state")
    await doc.start()
    if stage == "commit":
        doc.broadcast = lambda _: os._exit(77)
        await paint(doc)
    else:
        replace = os.replace

        def crash(src, dst):
            if stage == "after":
                replace(src, dst)
            os._exit(77)

        with patch("os.replace", crash):
            await checkpoint(doc)
    raise AssertionError("Missed crash point")


async def check(worker, source):
    with tempfile.TemporaryDirectory() as root:
        target = Path(root) / "private.aseprite"
        shutil.copyfile(source, target)
        original = target.read_bytes()

        async def crash(stage):
            proc = await asyncio.create_subprocess_exec(
                sys.executable, "-B", __file__, worker, target, stage
            )
            assert await asyncio.wait_for(proc.wait(), 15) == 77

        async def reopen():
            doc = Document(worker, target, target.parent / "state")
            await doc.start()
            assert len(doc.history) == 1
            assert (await paint(doc))["duplicate"]
            return doc

        async def shutdown(doc):
            await doc.close()
            doc.db.close()
            doc.guard.close()

        await crash("commit")
        doc = await reopen()
        first = await doc.rpc("render 0")
        doc.proc.kill()
        await doc.proc.wait()
        await doc.start()
        assert first == await doc.rpc("render 0")
        with patch("os.replace", side_effect=OSError(errno.ENOSPC, "No space")):
            try:
                await checkpoint(doc)
            except OSError as exc:
                assert exc.errno == errno.ENOSPC
            else:
                raise AssertionError("Failed save was acknowledged")
        assert doc.saved == 0 and target.read_bytes() == original
        await shutdown(doc)
        await crash("before")
        doc = await reopen()
        assert doc.saved == 0 and target.read_bytes() == original
        await shutdown(doc)
        await crash("after")
        doc = await reopen()
        assert doc.saved == 1 and await doc.rpc("render 0") == first
        join = await doc.request(None, RIGHTS, {"action": "join", "verified": True})
        assert join["snapshotRevision"] == 1 and not join["changes"]
        try:
            await doc.request(
                None,
                RIGHTS,
                {
                    "action": "join",
                    "verified": True,
                    "resume": {
                        "revision": 1,
                        "chain": "wrong",
                        "generation": doc.generation,
                    },
                },
            )
        except ValueError as exc:
            assert "digest" in str(exc)
        else:
            raise AssertionError("Invalid digest accepted")
        await shutdown(doc)
        print(
            "Recovered lost acknowledgment, killed worker, ENOSPC, both sides of replace, and compact join"
        )


if __name__ == "__main__":
    worker, source, *stage = sys.argv[1:]
    asyncio.run(
        child(worker, Path(source), *stage) if stage else check(worker, Path(source))
    )
