"""Check indexed preview, mixed paint, replay, undo and export."""

import asyncio
import os
import subprocess
import sys
import tempfile
from pathlib import Path
from unittest.mock import patch

from documents import Document, UndoConflict, png


async def check(worker):
    with tempfile.TemporaryDirectory() as root:
        root = Path(root)
        file = root / "indexed.aseprite"

        async def aseprite(param):
            await asyncio.to_thread(
                subprocess.run,
                [
                    os.environ.get("ASEPRITE", "aseprite"),
                    "-b",
                    "--script-param",
                    f"{param}={file}",
                    "--script",
                    Path(__file__).with_name("indexed.lua"),
                ],
                check=True,
                timeout=10,
            )

        await aseprite("dest")
        doc = Document(worker, file, root / "state")
        await doc.start()
        counter = 0

        async def call(action="paint", user="a", **kwargs):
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

        async def slots():
            result = await call(
                "inspect",
                query={"mode": "probe-points", "points": [[x, 0] for x in range(5)]},
            )
            return [
                next((c["paletteIndex"] for c in p["contributions"]), 42)
                for p in result["data"]["points"]
            ]

        try:
            assert doc.meta["transparentIndex"] == 42
            original = [9, 42, 42, 3, 42]
            assert await slots() == original
            query = {"mode": "composite", "x": 0, "y": 0, "width": 5, "height": 1}
            pts = [
                {"x": 0, "y": 0, "paletteIndex": 42},
                {"x": 1, "y": 0, "paletteIndex": 9},
                {"x": 2, "y": 0, "rgba": [15, 25, 35, 85]},
                {"x": 3, "y": 0, "rgba": [0, 0, 0, 0]},
                {"x": 4, "y": 0, "rgba": [10, 20, 30, 255]},
            ]
            preview = await call(
                "inspect", query=dict(query, patchBatches=[{"layer": 0, "pixels": pts}])
            )
            inherited = await call(
                "inspect",
                query=dict(
                    query,
                    paletteIndex=42,
                    patchBatches=[
                        {"layer": 0, "pixels": [{"x": 0, "y": 0}]},
                        {
                            "layer": 0,
                            "paletteIndex": 9,
                            "pixels": [{"x": 1, "y": 0}, *pts[2:]],
                        },
                    ],
                ),
            )
            assert inherited["rawBase64"] == preview["rawBase64"]
            assert await slots() == original
            await reject(
                "palette",
                "inspect",
                query=dict(
                    query,
                    patchBatches=[
                        {"layer": 0, "pixels": [{"x": 0, "y": 0, "paletteIndex": 100}]}
                    ],
                ),
            )
            mixed = [
                [
                    0,
                    p["x"],
                    0,
                    {"paletteIndex": p["paletteIndex"]}
                    if "paletteIndex" in p
                    else int.from_bytes(bytes(p["rgba"]), "little"),
                ]
                for p in pts
            ]
            for bad in ({"paletteIndex": 100}, 0xFF23190F):
                await reject("palette", frame=0, pixels=[mixed[0], [0, 1, 0, bad]])
                await doc.start()
                assert await slots() == original and not doc.history
            await call("inspect", query={"mode": "snapshot-save"})
            compare = {"mode": "snapshot-compare"}
            assert not (await call("inspect", query=compare))["data"]["perLayerChanges"]
            for frame, count, width, height in [(1, 4, 6, 4), (2, 2, 4, 1)]:
                diff = (await call("inspect", query=dict(compare, frame=frame)))["data"]
                (layer,) = diff["perLayerChanges"]
                assert layer["changedPixels"] == diff["changedCompositePixels"] == count
                assert layer["bounds"] == {
                    "x": 0,
                    "y": 0,
                    "width": width,
                    "height": height,
                }
            # Include newline bytes from palette entry 9 and follow each
            # binary response with a normal JSON operation on the same pipe.
            images = []
            for frame in range(3):
                expected = bytes.fromhex(await doc.rpc(f"render {frame}"))
                assert await doc.rpc(f"render-rgba {frame}") == expected
                assert await doc.rpc("ping") is True
                image = await call("render", frame=frame)
                assert image == {"revision": 0, "png": png(8, 8, expected)}
                images.append(image["png"])
            assert len(set(images)) == 3
            original_image = await call("render", frame=0)
            with patch.object(doc, "rpc", side_effect=AssertionError("cache miss")):
                assert await call("render", user="b", frame=0) == original_image
                await reject("Invalid integer", "render", frame=-1)
            await call(frame=0, pixels=mixed, expectedRevision=0)
            updated = await call("render", frame=0)
            assert updated["revision"] == 1 and updated["png"] != original_image["png"]
            for action in ("render", "layers", "inspect", "save"):
                await reject("Stale revision", action, expectedRevision=0)
                await reject("Stale revision", action, expectedRevision=2)
                await reject("Minimum revision unavailable", action, minimumRevision=2)
                await reject("Invalid integer", action, minimumRevision=True)
            assert doc.saved == 0
            assert (
                await call("render", expectedRevision=1, minimumRevision=1) == updated
            )
            diff = (await call("inspect", query=compare))["data"]
            (layer,) = diff["perLayerChanges"]
            assert layer["changedPixels"] == diff["changedCompositePixels"] == 5
            assert layer["bounds"] == {"x": 0, "y": 0, "width": 5, "height": 1}
            await reject("Stale revision", frame=0, pixels=mixed, expectedRevision=0)
            painted = [42, 9, 7, 42, 3]
            assert await slots() == painted
            assert (await call("inspect", query=query))["rawBase64"] == preview[
                "rawBase64"
            ]
            await doc.start()
            assert await slots() == painted
            await call("undo")
            assert await slots() == original
            assert (await call("render"))["png"] == original_image["png"]
            await call("redo")
            assert await slots() == painted
            assert (await call("render"))["png"] == updated["png"]
            await call("save")
            await doc.close()
            await aseprite("verify")
            doc = Document(worker, file, root / "reopened")
            await doc.start()
            assert await slots() == painted
            await call("inspect", query={"mode": "snapshot-save"})
            # Different indices with identical RGBA are visually unchanged.
            await call(frame=0, pixels=[[0, 1, 0, {"paletteIndex": 3}]])
            assert (await slots())[1] == 3
            diff = (await call("inspect", query=compare))["data"]
            assert not diff["perLayerChanges"] and not diff["changedCompositePixels"]

            await reject(
                "No conflicting", "recover", direction="undo", expectedRevision=1
            )
            await call(user="b", frame=0, pixels=[[0, 1, 0, {"paletteIndex": 7}]])
            try:
                await call("undo")
            except UndoConflict as conflict:
                assert conflict.revision == 2 and conflict.frame == 0
                assert conflict.ranges == [[0, 0, 1, 1]]
            else:
                raise AssertionError("Overlapping undo accepted")
            await call(user="b", frame=0, pixels=[[0, 3, 0, {"paletteIndex": 7}]])
            await reject(
                "Stale revision", "recover", direction="undo", expectedRevision=2
            )
            await reject("Invalid structural", "structure", kind="recover")
            before = await slots()
            recovery = {
                "direction": "undo",
                "expectedRevision": 3,
                "id": "recover",
                "base": 3,
            }
            result = await call("recover", **recovery)
            assert result["revision"] == 4
            assert (await call("recover", **recovery))["duplicate"]
            assert await slots() == before
            assert not doc.meta["layers"][1]["visible"]
            await call("save")
            await aseprite("recover")
            await doc.start()
            await call("undo")
            assert doc.meta["layerCount"] == 1 and await slots() == before
            await call("redo")
            assert doc.meta["layerCount"] == 2 and await slots() == before
            await call("save")
            await aseprite("recover")
            revision = len(doc.history)
            draft = {
                "id": "draft",
                "base": revision,
                "expectedRevision": revision,
                "draftBase": revision,
                "frame": 0,
                "native": True,
                "pixels": [[0, 1, 0, 9]],
            }
            await reject("Structure changed", "layers", draftBase=0)
            await reject(
                "Structure changed", "recover-stroke", **dict(draft, draftBase=0)
            )
            await reject("native pixels", "recover-stroke", **dict(draft, native=False))
            await reject(
                "Stale revision", "recover-stroke", **dict(draft, expectedRevision=0)
            )
            result = await call("recover-stroke", **draft)
            assert result["revision"] == revision + 1
            assert doc.meta["layerCount"] == 3 and not doc.meta["layers"][2]["visible"]
            assert await slots() == before
            await call("save")
            await doc.start()
            assert (await call("recover-stroke", **draft))["duplicate"]
            await reject("Operation ID reused", "paint", **draft)
            await call("undo")
            assert doc.meta["layerCount"] == 2 and await slots() == before
            print(
                "Hidden recovery preserved duplicate indices and other edits after replay"
            )

            base = len(doc.history)

            def stroke(x, slot):
                return {"frame": 0, "native": True, "pixels": [[0, x, 0, slot]]}

            first = await call(id="first", **stroke(4, 3))
            receipt = [first["revision"], "first"]
            await call(user="b", id="other", **stroke(2, 7))
            queued = dict(base=base, **stroke(4, 9))
            await reject("Conflict", **queued)
            for invalid in (
                None,
                [[base + 1]],
                [receipt] * 65,
                [receipt, receipt],
                [[base + 1, "wrong"]],
                [[base + 2, "other"]],
            ):
                await reject("dependenc", dependencies=invalid, **queued)
            await reject("Unverified", user="b", dependencies=[receipt], **queued)
            await reject(
                "Stale revision",
                expectedRevision=base,
                dependencies=[receipt],
                **queued,
            )
            await doc.close()
            await doc.start()
            second = dict(id="second", dependencies=[receipt], **queued)
            assert (await call(**second))["revision"] == base + 3
            assert (await call(**second))["duplicate"]
            assert (await slots())[4] == 9
            # Even if the value returns to 9, the intervening writes matter.
            await call(user="b", **stroke(4, 7))
            await call(user="b", **stroke(4, 9))
            await reject(
                "Conflict",
                base=base,
                dependencies=[[base + 3, "second"]],
                **stroke(4, 3),
            )
            await call(id="fresh", **stroke(4, 3))
            await reject("Unverified", dependencies=[[base + 6, "fresh"]], **queued)
            print(
                "Verified queued native strokes across restart, disjoint edits and ABA"
            )
        finally:
            await doc.close()


if __name__ == "__main__":
    asyncio.run(check(sys.argv[1]))
