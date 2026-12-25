"""Coverage-driven native inspection suite exercising DocumentEngine::inspect.

Covers composite filtering (onlyLayers/includeLayers/excludeLayers/skipBackground/bgRgba),
recolorLayers (image + folder), patchBatches (RGB + indexed paletteIndex), layer-raw,
probe-points (array + object + hidden contributions), snapshot-save / snapshot-compare,
per-scope snapshot eviction, and structured error handling for malformed queries.
"""

import asyncio
import base64
import os
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

from documents import Document  # noqa: E402
from managed import blank  # noqa: E402


async def allow():
    return True


async def test(worker):
    with tempfile.TemporaryDirectory(prefix="besprited-inspect-") as tmp:
        root = Path(tmp)
        path = root / "scene.aseprite"
        path.write_bytes(blank(16, 16))
        doc = Document(worker, path, root / "state")
        await doc.start()
        seq = 0

        async def req(user, action, **fields):
            nonlocal seq
            seq += 1
            return await doc.request(
                user,
                ("read", "edit", "script", "export"),
                {"id": f"r-{seq}", "generation": doc.generation, "base": len(doc.history), "action": action, **fields},
                allow,
            )

        async def inspect(user, query, **extra):
            nonlocal seq
            seq += 1
            return await doc.query(
                user,
                ("read",),
                {"id": f"q-{seq}", "generation": doc.generation, "action": "inspect", "query": query, **extra},
                allow,
            )

        try:
            # Build a multi-layer + nested group RGB sprite via Lua
            await req(
                "alice",
                "lua",
                expectedRevision=0,
                source="""
local s = app.activeSprite
local base = s.layers[1]
base.name = "Base"
base:cel(1).image:drawPixel(2, 2, Color(10, 20, 30, 255))
base:cel(1).image:drawPixel(4, 4, Color(40, 50, 60, 255))

local grp = s:newGroup()
grp.name = "Outlines"
local ext = s:newLayer(grp)
ext.name = "Ext"
local extImg = Image(16, 16)
extImg:drawPixel(2, 2, Color(200, 10, 10, 255))
extImg:drawPixel(3, 2, Color(200, 10, 10, 255))
s:newCel(ext, 1, extImg, Point(0, 0))

local notes = s:newLayer()
notes.name = "Notes"
notes.isVisible = false
local notesImg = Image(16, 16)
notesImg:drawPixel(5, 5, Color(255, 0, 0, 255))
s:newCel(notes, 1, notesImg, Point(0, 0))
""",
            )

            # 1. Composite with bgRgba, onlyLayers, includeLayers, excludeLayers, recolorLayers (folder + leaf)
            c1 = await inspect(
                "alice",
                {
                    "mode": "composite",
                    "x": 0,
                    "y": 0,
                    "width": 8,
                    "height": 8,
                    "bgRgba": [1, 2, 3, 255],
                    "includeLayers": ["Notes"],
                    "recolorLayers": [
                        {"layer": "Notes", "rgba": [255, 0, 255, 255]},
                        {"layer": "Outlines", "rgba": [0, 255, 0, 255]},
                    ],
                },
            )
            raw1 = base64.b64decode(c1["rawBase64"])
            assert len(raw1) == 8 * 8 * 4
            # (0,0) gets bgRgba
            assert list(raw1[0:4]) == [1, 2, 3, 255]
            # (2,2) recolored from Outlines group to green
            off22 = (2 * 8 + 2) * 4
            assert list(raw1[off22 : off22 + 4]) == [0, 255, 0, 255]
            # (5,5) hidden Notes force-included and recolored magenta
            off55 = (5 * 8 + 5) * 4
            assert list(raw1[off55 : off55 + 4]) == [255, 0, 255, 255]

            # 2. Composite with onlyLayers + skipBackground + patchBatches preview (without mutating doc!)
            c2 = await inspect(
                "alice",
                {
                    "mode": "composite",
                    "x": 0,
                    "y": 0,
                    "width": 8,
                    "height": 8,
                    "onlyLayers": ["Base"],
                    "skipBackground": True,
                    "rgba": [77, 88, 99, 255],
                    "patchBatches": [
                        {"layer": "Base", "pixels": [{"x": 1, "y": 1}, {"x": 2, "y": 2, "rgba": [0, 0, 0, 0]}]}
                    ],
                },
            )
            raw2 = base64.b64decode(c2["rawBase64"])
            off11 = (1 * 8 + 1) * 4
            assert list(raw2[off11 : off11 + 4]) == [77, 88, 99, 255]
            assert list(raw2[off22 : off22 + 4]) == [0, 0, 0, 0]

            # 3. layer-raw on single layer & folder + opaqueBounds
            lr_notes = await inspect("alice", {"mode": "layer-raw", "target": "Notes"})
            assert lr_notes["data"]["opaqueBounds"] == {"x": 5, "y": 5, "width": 1, "height": 1}
            assert lr_notes["data"]["visible"] is False

            lr_group = await inspect("alice", {"mode": "layer-raw", "target": "Outlines"})
            assert lr_group["data"]["opaqueBounds"] == {"x": 2, "y": 2, "width": 2, "height": 1}

            # 4. probe-points (both [x, y] arrays and {x, y} objects, including hidden Notes contribution)
            pr = await inspect(
                "alice",
                {"mode": "probe-points", "points": [[2, 2], {"x": 5, "y": 5}, [0, 0]]},
            )
            pts = pr["data"]["points"]
            assert len(pts) == 3
            assert pts[0]["compositeRgba"] == [200, 10, 10, 255]
            assert len(pts[0]["contributions"]) == 2  # Base + Outlines/Ext
            assert pts[1]["compositeRgba"] == [0, 0, 0, 0]  # Notes is hidden
            assert len(pts[1]["contributions"]) == 1 and pts[1]["contributions"][0]["path"] == "Notes"

            # 5. snapshot-save & snapshot-compare + per-scope snapshot isolation (User B's 9 snapshots don't evict User A!)
            snap_a = await inspect("alice", {"mode": "snapshot-save", "name": "baseline"})
            assert snap_a["data"]["saved"] is True and snap_a["data"]["layerCount"] == 3

            for i in range(9):
                await inspect("bob", {"mode": "snapshot-save", "name": f"bob-{i}"})

            # Compare before any mutation -> 0 changed pixels
            cmp0 = await inspect("alice", {"mode": "snapshot-compare", "name": "baseline"})
            assert cmp0["data"]["changedCompositePixels"] == 0
            assert cmp0["data"]["perLayerChanges"] == []

            # Paint 2 pixels on Base, then compare against Alice's surviving snapshot!
            await req(
                "alice",
                "paint",
                frame=0,
                native=False,
                pixels=[[0, 6, 6, 0xFF112233], [0, 7, 6, 0xFF445566]],
            )
            cmp1 = await inspect("alice", {"mode": "snapshot-compare", "name": "baseline"})
            assert cmp1["data"]["changedCompositePixels"] == 2
            assert len(cmp1["data"]["perLayerChanges"]) == 1
            assert cmp1["data"]["perLayerChanges"][0]["layerPath"] == "Base"
            assert cmp1["data"]["perLayerChanges"][0]["changedPixels"] == 2

            # 5b. validate-groups (outline overlap, forbidden index 0, uncovered outline, off-palette, custom backgroundLayers)
            await req(
                "alice",
                "lua",
                expectedRevision=len(doc.history),
                source="""
local s = app.activeSprite
local pal = Palette(4)
pal:setColor(0, Color(0, 0, 0, 255))
pal:setColor(1, Color(10, 20, 30, 255))
pal:setColor(2, Color(200, 10, 10, 255))
pal:setColor(3, Color(40, 50, 60, 255))
s:setPalette(pal)

local interior = s:newGroup()
interior.name = "Interior outlines"
local in1 = s:newLayer(interior)
in1.name = "LinesA"
local inImg = Image(16, 16)
inImg:drawPixel(2, 2, Color(0, 0, 0, 255))    -- forbidden index 0 + overlaps Exterior at (2,2)
inImg:drawPixel(10, 10, Color(200, 10, 10, 255)) -- uncovered by backing flats!
s:newCel(in1, 1, inImg, Point(0, 0))

local exterior = s:newGroup()
exterior.name = "Exterior outlines"
local ex1 = s:newLayer(exterior)
ex1.name = "LinesB"
local exImg = Image(16, 16)
exImg:drawPixel(2, 2, Color(200, 10, 10, 255)) -- overlaps Interior at (2,2)
s:newCel(ex1, 1, exImg, Point(0, 0))
""",
            )
            vg_bad = await inspect("alice", {"mode": "validate-groups"})
            vd = vg_bad["data"]
            assert vd["valid"] is False
            assert vd["outlineOverlapCount"] >= 1 and len(vd["overlapSamples"]) >= 1
            assert vd["interiorForbiddenColor0Count"] >= 1 and len(vd["forbiddenSamples"]) >= 1
            assert vd["uncoveredOutlinePixelCount"] >= 1 and len(vd["uncoveredSamples"]) >= 1
            assert vd["offPalettePixelCount"] >= 1 and len(vd["offPaletteSamples"]) >= 1

            vg_custom = await inspect(
                "alice",
                {
                    "mode": "validate-groups",
                    "outlineGroups": ["Outlines"],
                    "backgroundLayers": ["Base"],
                    "checkInteriorForbiddenIndex0": False,
                },
            )
            assert len(vg_custom["data"]["groups"]) == 1
            assert vg_custom["data"]["groups"][0]["found"] is True

            # 6. Error handling paths (missing snapshot, out-of-bounds crop/point/frame, bad mode, bad JSON)
            for bad in (
                {"mode": "snapshot-compare", "name": "does-not-exist"},
                {"mode": "composite", "x": 100, "y": 100, "width": 4, "height": 4},
                {"mode": "composite", "frame": 99},
                {"mode": "probe-points", "points": [[99, 99]]},
                {"mode": "probe-points", "points": "not-array"},
                {"mode": "unknown-mode"},
                {"mode": "layer-raw", "target": "NoSuchLayer"},
                {"mode": "composite", "patchBatches": [{"layer": "Outlines", "pixels": [{"x": 0, "y": 0, "rgba": [1, 2, 3, 255]}]}]},
                {"mode": "composite", "patchBatches": [{"layer": "Base", "paletteIndex": 1, "rgba": [1, 2, 3, 255], "pixels": [{"x": 0, "y": 0}]}]},
                {"mode": "composite", "recolorLayers": [{"layer": "Base", "rgba": ["x", 0, 0, 255]}]},
            ):
                try:
                    await inspect("alice", bad)
                except ValueError:
                    pass
                else:
                    raise AssertionError(f"Expected ValueError for bad inspect query: {bad}")
        finally:
            await doc.shutdown()

        # 7. Indexed sprite inspection (patchBatches with paletteIndex + transparentIndex + probe-points paletteIndex)
        idx_path = root / "indexed.aseprite"
        await asyncio.to_thread(
            subprocess.run,
            [
                os.environ.get("ASEPRITE", "aseprite"),
                "-b",
                "--script-param",
                f"dest={idx_path}",
                "--script",
                HERE / "indexed.lua",
            ],
            timeout=10,
            check=True,
        )
        idx_doc = Document(worker, idx_path, root / "idx-state")
        await idx_doc.start()
        try:
            r_idx = await idx_doc.query(
                "alice",
                ("read",),
                {
                    "id": "idx-1",
                    "generation": idx_doc.generation,
                    "action": "inspect",
                    "query": {
                        "mode": "composite",
                        "x": 0,
                        "y": 0,
                        "width": 4,
                        "height": 4,
                        "patchBatches": [
                            {"layer": 0, "paletteIndex": 9, "pixels": [{"x": 1, "y": 0}, {"x": 0, "y": 0, "paletteIndex": 42}]}
                        ],
                    },
                },
                allow,
            )
            raw_idx = base64.b64decode(r_idx["rawBase64"])
            # (0,0) cleared via transparentIndex 42 -> alpha 0
            assert raw_idx[3] == 0
            # (1,0) set to paletteIndex 9 -> opaque
            assert raw_idx[7] == 255

            pr_idx = await idx_doc.query(
                "alice",
                ("read",),
                {
                    "id": "idx-2",
                    "generation": idx_doc.generation,
                    "action": "inspect",
                    "query": {"mode": "probe-points", "points": [[0, 0]]},
                },
                allow,
            )
            assert pr_idx["data"]["points"][0]["contributions"][0]["paletteIndex"] == 9
        finally:
            await idx_doc.shutdown()

    print("Native DocumentEngine::inspect suite passed (RGB, indexed, groups, snapshots, errors)")


if __name__ == "__main__":
    asyncio.run(test(sys.argv[1]))
