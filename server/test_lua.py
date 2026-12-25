"""Exercise the Lua boundary, transaction replay and actual ASE exports."""

import asyncio
import base64
import os
import subprocess
import sys
import tempfile
from pathlib import Path

from documents import Document
from managed import blank


async def test():
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "test.aseprite"
        path.write_bytes(blank(32, 32))
        d = Document(sys.argv[1], path, Path(tmp) / "state")
        await d.start()
        counter = 0

        async def call(action="lua", rights=("read", "edit", "script", "export"), **kw):
            nonlocal counter
            counter += 1
            base = len(d.history)
            return await d.request(
                "u",
                rights,
                dict(
                    id=str(counter),
                    generation=d.generation,
                    base=base,
                    action=action,
                    **{"expectedRevision": base, **kw},
                ),
            )

        try:
            for opts, msg in [
                ({"rights": ["edit"]}, "permission"),
                ({"expectedRevision": 1}, "revision"),
                ({"source": "app.activeImage:clear(255);error('stop')"}, "stop"),
            ]:
                try:
                    await call(**{"source": "print(1)", **opts})
                except ValueError as e:
                    assert msg in str(e).lower(), str(e)
                else:
                    raise AssertionError(msg)
            assert not d.history
            v = await call(
                source="""local s=app.activeSprite
assert(os==nil and io==nil and require==nil and debug==nil and ("").dump==nil)
print(_VERSION, s.width, s.height, app.params.hello)
app.activeImage:drawPixel(3,4, Color{r=200,g=1,b=2})
local g=s:newGroup();g.name="My Group"
local l=s:newLayer(g);l.name="Yum"
local f=s:newFrame();f.duration=0.18
local im=Image(3,4);im:clear(app.pixelColor.rgba(19,51,78,255));s:newCel(l,f,im,Point(3,4))
local tag=s:newTag(1,2);tag.name="Walk";tag.repeats=3
local preview=Image(s.spec);preview:drawSprite(s,1)
assert(preview:getPixel(3,4)==app.activeImage:getPixel(3,4))
preview:saveAs("preview.png")
""",
                params={"hello": "there"},
            )
            assert v["stdout"] == "Lua 5.4\t32\t32\tthere" and v["revision"] == 1
            assert v["before"] != v["after"] and base64.b64decode(
                v["exports"][0]
            ).startswith(b"\x89PNG")
            assert d.meta["layerCount"] == 3 and d.meta["totalFrames"] == 2
            await call("undo")
            assert d.meta["layerCount"] == d.meta["totalFrames"] == 1
            await call("redo")
            await d.start()
            await call("save")
            await d.close()
            d = Document(sys.argv[1], path, Path(tmp) / "fresh")
            await d.start()
            v = await call(
                source="""local s=app.activeSprite
assert(s.layers[2].layers[1].name=="Yum" and s.tags[1].name=="Walk" and s.tags[1].repeats==3)
assert(s.frames[2].duration==0.18)
assert(app.activeImage:getPixel(0,0)==app.pixelColor.rgba(200,1,2) or app.activeImage:getPixel(3,4)==app.pixelColor.rgba(200,1,2))"""
            )
            assert v["revision"] == 0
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
            d = Document(sys.argv[1], path, Path(tmp) / "indexed")
            await d.start()
            await call(
                source="""local s=app.activeSprite
assert(s.transparentColor==42 and app.activeImage:getPixel(0,0)==9)
s.palettes[1]:setColor(7,Color(10,25,30,85))
app.activeImage:drawPixel(0,0,7)"""
            )
            await call("save")
            await d.close()
            d = Document(sys.argv[1], path, Path(tmp) / "indexed-check")
            await d.start()
            await call(
                source="""local s=app.activeSprite
assert(s.palettes[1]:getColor(7).red==10 and s.palettes[1]:getColor(7).alpha==85)
assert(s.transparentColor==42 and app.activeImage:getPixel(0,0)==7)"""
            )
            await d.close()
            # Linked cels must be rejected by Lua script cel writes instead of silently mutating sibling frames.
            await asyncio.to_thread(
                subprocess.run,
                [
                    os.environ.get("ASEPRITE", "aseprite"),
                    "-b",
                    "--script-param",
                    f"dest={path}",
                    "--script",
                    Path(__file__).with_name("linked.lua"),
                ],
                timeout=10,
                check=True,
            )
            d = Document(sys.argv[1], path, Path(tmp) / "linked-check")
            await d.start()
            try:
                await call(source="app.activeImage:drawPixel(0,0,app.pixelColor.rgba(1,2,3,255))")
            except ValueError as e:
                assert "unlink" in str(e).lower(), str(e)
            else:
                raise AssertionError("Expected linked cel Lua write to be rejected")
            # Malformed inspect payloads must return structured errors without crashing the worker.
            async def allow():
                return True

            for bad_query in (
                {"mode": "composite", "patchBatches": [{"layer": 0, "rgba": "not-an-array", "pixels": [{"x": 0, "y": 0}]}]},
                {"mode": "composite", "bgRgba": ["bad", 0, 0, 255]},
                {"mode": "probe-points", "points": [{"x": "nope"}]},
            ):
                try:
                    await d.query("u", ("read",), {"id": "bad-inspect", "generation": d.generation, "action": "inspect", "query": bad_query}, allow)
                except ValueError:
                    pass
                else:
                    raise AssertionError(f"Expected malformed inspect query to fail: {bad_query}")
        finally:
            await d.close()


if __name__ == "__main__":
    asyncio.run(test())
