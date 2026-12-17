"""Exercise indexed targets, native destructive undo and linked-frame conflict resolution."""

import asyncio
import os
import subprocess
import sys
import tempfile
from pathlib import Path

from documents import Document


async def check(worker):
    with tempfile.TemporaryDirectory() as root:
        root = Path(root)
        file = root / "linked.aseprite"
        await asyncio.to_thread(
            subprocess.run,
            [
                os.environ.get("ASEPRITE", "aseprite"),
                "-b",
                "--script-param",
                f"dest={file}",
                "--script",
                Path(__file__).with_name("linked.lua"),
            ],
            check=True,
            timeout=10,
        )
        doc = Document(worker, file, root / "state")
        await doc.start()
        counter = 0

        async def call(action="structure", user="a", **kwargs):
            nonlocal counter
            counter += 1
            r = {
                "id": str(counter),
                "generation": doc.generation,
                "base": len(doc.history),
                "action": action,
                **kwargs,
            }
            return await doc.request(user, ["read", "edit", "export"], r)

        async def reject(msg, *args, **kwargs):
            try:
                await call(*args, **kwargs)
            except ValueError as err:
                assert msg in str(err), err
                return
            raise AssertionError("Accepted conflicting edit")

        async def verify():
            a = await doc.rpc("render 0")
            assert a == await doc.rpc("render 1")
            await call("save")
            fresh = Document(worker, file, root / f"copy{counter}")
            try:
                await fresh.start()
                assert fresh.meta["links"] == doc.meta["links"]
                assert await fresh.rpc("render 0") == a
            finally:
                await fresh.close()
            await doc.start()
            assert await doc.rpc("render 1") == a
            # The last raster-only export is revision two. Replaying from it
            # must preserve native structural undo, links, and layer/frame IDs.
            join = await call("join", verified=True, binary=True)
            assert join["snapshotRevision"] == min(len(doc.history), 2)
            assert len(join["changes"]) == len(doc.history) - join["snapshotRevision"]

            async def authorized():
                return True

            await doc.reader.close()
            await doc.query(
                "a",
                ["read"],
                {"action": "render", "generation": doc.generation},
                authorized,
            )
            assert await doc.reader.rpc("render 1") == a
            assert doc.reader.meta == doc.meta

        try:
            assert doc.meta["links"] == [[0, 1, 0]]
            await reject(
                "paletteIndex",
                "paint",
                frame=0,
                pixels=[[0, 3, 3, {"paletteIndex": 1}]],
            )
            await call("paint", frame=1, pixels=[[0, 3, 3, 0]])
            await reject(
                "Conflict", "paint", user="b", frame=0, pixels=[[0, 3, 3, 0]], base=0
            )
            await verify()
            await call("undo")
            await verify()
            await call("paint", frame=0, pixels=[[0, 6, 5, 4294967295]])
            await call("paint", user="b", frame=1, pixels=[[0, 6, 5, 4278255360]])
            await reject("Conflict", "undo")
            # A linked edit from another frame blocks undo on this one.
            await call("recover", direction="undo", expectedRevision=len(doc.history))
            assert not doc.meta["layers"][-1]["visible"]
            assert doc.meta["links"] == [[0, 1, 0]]
            await verify()
            await call("undo")
            await verify()
            await call(kind="add-group", name="Kitchen", after=0)
            await call(kind="move-layer", index=0, parent=1)
            assert doc.meta["layers"][0]["path"] == "Kitchen/Layer 1"
            await call(kind="rename-layer", index=0, name="Tiles")
            await call(kind="add-layer", name="Detail", parent=1)
            assert doc.layer_ids[1] == "original-layer-0"
            await reject(
                "Structure changed", "paint", frame=0, base=4, pixels=[[0, 3, 3, 0]]
            )
            await call(kind="flags", index=0, visible=False, editable=False)
            await verify()
            await call(kind="delete-layer", index=1)
            await call("undo")
            assert doc.meta["links"] == [[1, 1, 0]]
            await call("redo")
            await call("undo")
            await verify()
            await call(kind="insert-frame", index=1)
            assert doc.frame_ids[2] == "original-frame-1"
            await call(kind="move-frame", index=1, after=2)
            await call(kind="delete-frame", index=2)
            await verify()
            await call("undo")
            await call("undo")
            await call("undo")
            await verify()
            # Recover a blocked redo with two sources in one transaction.
            await call(kind="add-layer", name="Second", after=1, parent=2)
            await call(
                "paint", frame=0, pixels=[[1, 1, 1, 4294967295], [2, 7, 5, 4278255360]]
            )
            await call("undo")
            await call("paint", user="b", frame=0, pixels=[[2, 7, 5, 4294967295]])
            await reject("Conflict", "redo")
            depth = doc.meta["layerCount"]
            before = await doc.rpc("render 0")
            await call("recover", direction="redo", expectedRevision=len(doc.history))
            assert doc.meta["layerCount"] == depth + 2
            assert not any(l["visible"] for l in doc.meta["layers"][-2:])
            assert await doc.rpc("render 0") == before
            await call("save")
            await doc.start()
            await call("undo")
            assert doc.meta["layerCount"] == depth
            assert await doc.rpc("render 0") == before
            await call("redo")
            assert doc.meta["layerCount"] == depth + 2
            await call(kind="flags", index=depth, visible=True)
            await call(kind="flags", index=depth + 1, visible=True)
            recovered = bytes.fromhex(await doc.rpc("render 0"))
            assert recovered[36:40] == bytes([255] * 4)
            assert recovered[188:192] == bytes([0, 255, 0, 255])
            # Cold restart after a structural export must replay from origin.
            await call("save")
            await doc.reader.close()
            await doc.close()
            doc.guard.close()
            doc.db.close()
            doc = Document(worker, file, root / "state")
            await doc.start()
            cold = await call("join", verified=True, binary=True)
            assert cold["snapshotRevision"] == 0
            assert cold["bytes"] == doc.initial
            assert len(cold["changes"]) == len(doc.history)
            assert bytes.fromhex(await doc.rpc("render 0")) == recovered
            await call("undo")
            print("Multi-layer recovery, replay, atomic undo and redo passed")
            print(
                "Linked erase, ABA safety, groups, flags, reparent, deletion, frame migration, replay and native undo passed"
            )
        finally:
            await doc.reader.close()
            await doc.close()


if __name__ == "__main__":
    asyncio.run(check(sys.argv[1]))
