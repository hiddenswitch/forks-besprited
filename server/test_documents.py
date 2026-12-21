"""Integration test. Supply a native worker and a private indexed Board copy."""

import asyncio
import os
import shutil
import sys
import tempfile
import threading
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
            # A verified join must never have to read a mutable project file.
            join = {"action": "join", "verified": True, "binary": True}
            with patch.object(
                Path, "read_bytes", side_effect=AssertionError("disk read")
            ):
                compact = await doc.request(None, ["read"], join)
            assert compact["snapshotRevision"] == 4 and compact["revision"] == 5
            assert compact["bytes"] == target.read_bytes()
            assert compact["chain"] == doc.history[3]["chain"]
            assert compact["changes"] == [doc.change(doc.history[4])]
            assert compact["snapshotHash"] == doc.disk_hash

            # A replacement render worker needs only the unsaved fifth edit.
            with patch.object(doc.reader, "rpc", wraps=rpc) as observed:
                await doc.query("a", ["read"], render, authorized)
                paints = [
                    c.args[0]
                    for c in observed.call_args_list
                    if c.args[0].startswith("paint ")
                ]
                assert len(paints) == 1
            assert doc.reader.cursor == 5
            assert await doc.reader.rpc("render 0") == await doc.rpc("render 0")

            # Revocation during file sync must prevent publication.
            original = target.read_bytes()
            stage = doc.stage_export
            revoked = threading.Event()

            def revoke_after_write(output, tmp):
                result = stage(output, tmp)
                revoked.set()
                return result

            async def still_allowed():
                return not revoked.is_set()

            with patch.object(doc, "stage_export", revoke_after_write):
                await denied(
                    doc.query("a", ["export"], request, still_allowed), "Access revoked"
                )
            assert doc.saved == 4 and target.read_bytes() == original
            assert subscriber.empty()

            # Preserve a competing write between the hash and rename.
            check_source = doc.check_source
            checks = 0

            def change_after_hash():
                nonlocal checks
                stamp = check_source()
                checks += 1
                if checks == 2:
                    target.write_bytes(b"competing edit")
                return stamp

            with patch.object(doc, "check_source", change_after_hash):
                await denied(
                    doc.query("a", ["export"], request, authorized),
                    "External edit detected",
                )
            assert target.read_bytes() == b"competing edit"
            assert doc.saved == 4 and subscriber.empty()
            target.write_bytes(original)

            # Both file and directory sync must leave the event loop free.
            # Cancellation after rename cannot release the reader early.
            loop = asyncio.get_running_loop()
            sync = os.fsync
            gates = [(asyncio.Event(), threading.Event()) for _ in range(2)]
            phases = iter(gates)

            def pause_sync(fd):
                started, proceed = next(phases)
                loop.call_soon_threadsafe(started.set)
                assert proceed.wait(5), "Save stalled the event loop"
                sync(fd)

            with patch("os.fsync", pause_sync):
                save = asyncio.create_task(
                    doc.query("a", ["export"], request, authorized)
                )
                try:
                    for i, (started, proceed) in enumerate(gates):
                        await asyncio.wait_for(started.wait(), 3)
                        assert doc.saved == 4 and subscriber.empty()
                        assert await doc.request(None, ["read"], join) == compact
                        if i == 1:
                            save.cancel()
                            await asyncio.sleep(0)
                            assert doc.read_lock.locked() and not save.done()
                        assert await doc.rpc("ping") is not None
                        proceed.set()
                finally:
                    for _, proceed in gates:
                        proceed.set()
                try:
                    await save
                except asyncio.CancelledError:
                    pass
                else:
                    raise AssertionError("Cancelled save returned success")
            assert doc.saved == 5 and not doc.read_lock.locked()
            final = await doc.request(None, ["read"], join)
            assert final["snapshotRevision"] == 5 and not final["changes"]
            assert final["bytes"] == target.read_bytes()
            assert subscriber.get_nowait() == {"type": "exported", "saved": 5}
            # Cancel through the journal without exporting or rolling back
            # another peer. Retrying cannot discard a second time.
            original = target.read_bytes()
            await edit("viewer", "v1", 5, 4)
            await edit("viewer", "v2", 6, 4)
            await edit("peer", "p1", 7, 5)
            discard = {
                "action": "discard",
                "generation": doc.generation,
                "id": "cancel",
                "expectedRevision": 8,
                "expectedSaved": 5,
            }
            await denied(doc.request("viewer", ["read"], discard), "Edit denied")
            await denied(
                doc.request("viewer", ["edit"], dict(discard, expectedSaved=4)),
                "changed",
            )
            await denied(
                doc.request("viewer", ["edit"], dict(discard, expectedRevision=7)),
                "changed",
            )
            assert (await doc.request("viewer", ["edit"], discard))["revision"] == 9
            assert doc.history[-1]["pixels"] == doc.history[5]["before"]
            assert (await doc.request("viewer", ["edit"], discard))["duplicate"]
            assert target.read_bytes() == original
            assert not doc.undo["viewer"] and len(doc.undo["peer"]) == 1
            await doc.start()
            assert doc.saved == 5 and len(doc.history) == 9
            await edit("viewer", "v3", 9, 6)
            await edit("peer", "p2", 10, 6)
            await denied(
                doc.request(
                    "viewer", ["edit"], dict(discard, id="again", expectedRevision=11)
                ),
                "Another author",
            )
            assert len(doc.history) == 11 and target.read_bytes() == original
            while not subscriber.empty():
                subscriber.get_nowait()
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
