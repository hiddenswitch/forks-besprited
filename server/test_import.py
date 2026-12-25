"""Validate native import, cel isolation, journal replay and palette semantics."""

import asyncio
import base64
import os
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

from documents import Document
from managed import blank


def plane(*values):
    return base64.b64encode(zlib.compress(bytes(values))).decode()


async def test():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        path = root / "test.aseprite"
        path.write_bytes(blank(32, 32))
        d = Document(sys.argv[1], path, root / "state")
        await d.start()
        n = 0

        async def call(action="import-layer", **fields):
            nonlocal n
            n += 1
            base = len(d.history)
            rights = ["read", "edit", "export"]
            if action == "lua":
                rights.append("script")
            return await d.request(
                "writer",
                rights,
                dict(
                    id=str(n),
                    generation=d.generation,
                    base=base,
                    action=action,
                    **{"expectedRevision": base, **fields},
                ),
            )

        try:
            await call("lua", source="app.activeSprite:newEmptyFrame()")
            data = {
                "width": 2,
                "height": 1,
                "zrgba": plane(9, 99, 88, 255, 1, 2, 3, 128),
                "frame": 1,
            }
            v = await call(
                **data,
                createLayer=True,
                layerName="Reference",
                x=-1,
                y=2,
                visible=False,
                opacity=120,
            )
            assert v["revision"] == 2 and v["layer"] == 1 and v["before"] == v["after"]
            assert d.meta["layerCount"] == 2
            await call("undo")
            assert d.meta["layerCount"] == 1
            await call("redo")
            await d.start()
            assert d.meta["layerCount"] == 2
            await call(
                "lua",
                source="""local l=app.activeSprite.layers[2]
assert(l.name=="Reference" and not l.isVisible and l.opacity==120 and not l:cel(1))
local c=l:cel(2)
assert(c.position.x==-1 and c.position.y==2 and c.image:getPixel(1,0)==app.pixelColor.rgba(1,2,3,128))""",
            )
            v = await call(
                **data,
                layerPath="Reference",
                mode="overlay",
                x=0,
                y=2,
                visible=True,
                opacity=255,
            )
            assert v["after"] != v["before"]
            await call(
                "lua",
                source="""local c=app.activeSprite.layers[2]:cel(2)
assert(c.image.width==3 and c.position.x==-1)
assert(c.image:getPixel(1,0)==app.pixelColor.rgba(9,99,88,255))""",
            )
            await call("save")
            await d.close()
            d = Document(sys.argv[1], path, root / "reopen")
            await d.start()
            await call(
                "lua", source="assert(app.activeSprite.layers[2]:cel(2).image.width==3)"
            )
            await d.close()
            await asyncio.to_thread(
                subprocess.run,
                [
                    os.environ.get("ASEPRITE", "aseprite"),
                    "-b",
                    "--script-param",
                    f"dest={path}",
                    "--script",
                    Path(__file__).with_name("indexed.lua"),
                ],
                timeout=10,
                check=True,
            )
            d = Document(sys.argv[1], path, root / "indexed")
            await d.start()
            try:
                await call(
                    width=1,
                    height=1,
                    zrgba=plane(245, 42, 64, 123),
                    createLayer=True,
                    layerName="Invalid",
                )
            except ValueError as error:
                assert "palette" in str(error), str(error)
            else:
                raise AssertionError("Inexact indexed import succeeded")
            await d.start()
            assert not d.history and d.meta["layerCount"] == 1
            await call(
                width=2, height=1, zrgba=plane(5, 6, 7, 0, 15, 25, 35, 85), layer=0
            )
            await call(
                "lua",
                source="""assert(app.activeImage:getPixel(0,0)==42 and app.activeImage:getPixel(1,0)==7)""",
            )
            await call("save")
        finally:
            await d.close()


if __name__ == "__main__":
    asyncio.run(test())
