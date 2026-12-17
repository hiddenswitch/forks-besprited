"""Integration test. Supply a native worker and a private indexed Board copy."""

import asyncio
import shutil
import sys
import tempfile
from pathlib import Path
from unittest.mock import patch

from documents import Document


async def check(worker, source):
    with tempfile.TemporaryDirectory() as root:
        target = Path(root) / "copy.aseprite"
        shutil.copyfile(source, target)
        doc = Document(worker, target, Path(root) / "journal")
        await doc.start()

        async def edit(user, key, base, x, action="paint"):
            return await doc.request(
                user,
                ["edit", "export"],
                {
                    "action": action,
                    "generation": doc.generation,
                    "id": key,
                    "base": base,
                    "frame": 0,
                    "native": True,
                    "pixels": [[0, x, 2, 1]],
                },
            )

        async def denied(request, message):
            try:
                await request
            except ValueError as error:
                assert message in str(error), error
            else:
                raise AssertionError(f"Expected {message}")

        try:
            a = await edit("a", "a1", 0, 1)
            assert a["revision"] == 1
            assert (await edit("a", "a1", 0, 1))["duplicate"]
            await denied(edit("a", "a1", 0, 3), "Operation ID reused")
            args = {
                "generation": doc.generation,
                "action": "paint",
                "id": "agent",
                "base": 0,
                "expectedRevision": 0,
            }
            await denied(doc.request("agent", ["edit"], args), "Stale revision")
            await denied(doc.request("reader", ["read"], args), "Edit denied")
            await denied(
                doc.request("reader", ["read"], dict(args, action="save")),
                "Export denied",
            )
            await edit("b", "b1", 0, 2)
            try:
                await edit("b", "b2", 0, 1)
            except ValueError as e:
                assert "Conflict" in str(e)
            else:
                raise AssertionError("stale edit accepted")
            await edit("a", "a2", 2, 1, "undo")
            assert doc.history[-1]["pixels"] == doc.history[0]["before"]
            await edit("a", "a3", 3, 1, "redo")
            before = await doc.rpc("render 0")
            await doc.start()
            assert await doc.rpc("render 0") == before
            assert (await edit("a", "a1", 0, 1))["duplicate"]
            # Keep the export pinned to revision 4 while the writer advances.
            exporting, release = asyncio.Event(), asyncio.Event()
            rpc = doc.reader.rpc

            async def hold(line):
                if line == "save":
                    exporting.set()
                    await release.wait()
                return await rpc(line)

            async def authorized():
                return True

            async def revoked():
                return False

            render = {"action": "render", "generation": doc.generation}
            # A short or wrongly framed response cannot be used as an image
            # or leave the pipe misaligned for the next client.
            for payload, message in [
                (b'{"result":1}\n', "Invalid render length"),
                (
                    b'{"result":%d}\nabc'
                    % (doc.meta["width"] * doc.meta["height"] * 4),
                    "Incomplete render",
                ),
            ]:
                await doc.reader.follow(doc.history, 4)
                pipe = asyncio.StreamReader()
                pipe.feed_data(payload)
                pipe.feed_eof()
                with patch.object(doc.reader.proc, "stdout", pipe):
                    try:
                        await doc.query("a", ["read"], render, authorized)
                    except RuntimeError as error:
                        assert message in str(error), error
                    else:
                        raise AssertionError("Accepted a corrupt render")
                assert doc.reader.proc is None
            image = await doc.query("a", ["read"], render, authorized)
            assert image["revision"] == 4
            await denied(doc.query("b", ["read"], render, revoked), "Access revoked")
            with patch.object(
                doc.reader, "rpc", side_effect=AssertionError("cache miss")
            ):
                assert await doc.query("b", ["read"], render, authorized) == image

            doc.reader.rpc = hold
            subscriber = asyncio.Queue()
            doc.clients.add(subscriber)
            doc.export_watchers.add(subscriber)
            request = {"action": "save", "generation": doc.generation}
            save = asyncio.create_task(doc.query("a", ["export"], request, authorized))
            await asyncio.wait_for(exporting.wait(), 5)
            async with asyncio.timeout(2), doc.lock:
                assert (await edit("a", "parallel", 4, 3))["revision"] == 5
            release.set()
            assert (await save)["saved"] == 4
            assert doc.saved == 4
            assert subscriber.get_nowait()["revision"] == 5
            assert subscriber.get_nowait() == {"type": "exported", "saved": 4}
            assert subscriber.empty()
            reopened = Document(worker, target, Path(root) / "second")
            try:
                await reopened.start()
                assert await reopened.rpc("render 0") == before
            finally:
                await reopened.close()
            doc.reader.proc.kill()
            await doc.reader.proc.wait()
            assert (await doc.query("a", ["export"], request, authorized))["saved"] == 5
            assert subscriber.get_nowait() == {"type": "exported", "saved": 5}
            await doc.close()
            target.write_bytes(b"external change")
            await denied(edit("a", "a5", 4, 1, "save"), "External edit detected")
            assert subscriber.empty()
            doc.db.close()
            doc.guard.close()
            try:
                Document(worker, target, Path(root) / "journal")
            except ValueError as error:
                assert "outside service" in str(error)
            else:
                raise AssertionError("Restart accepted an external change")
            assert target.read_bytes() == b"external change"
            print(
                "Native paint, overlap rejection, disjoint merge, undo/redo, dedup, restart and export passed"
            )
        finally:
            await doc.reader.close()
            await doc.close()


if __name__ == "__main__":
    asyncio.run(check(*sys.argv[1:]))
