"""Round-trip an Aseprite-authored slice through Besprited and inspect it in Aseprite."""
import os
import subprocess
import tempfile
from pathlib import Path


def run(*args):
    subprocess.run(args, cwd=directory, check=True)


aseprite = os.environ.get("ASEPRITE", "aseprite")
besprited = os.environ.get("BESPRITED", "besprited")
with tempfile.TemporaryDirectory() as directory:
    fixture = Path(directory)
    (fixture / "create.lua").write_text("""
local sprite = Sprite(16,16, ColorMode.RGB)
sprite.cels[1].image:drawPixel(2,3, Color{r=50,g=20,b=100,a=255})
local slice = sprite:newSlice(Rectangle(2,3,8,10))
slice.name = 'anchor'
slice.pivot = Point(3,4)
slice.center = Rectangle(1,2,5,6)
slice.data = 'Spellsource fixture'
sprite:saveAs('original.aseprite')
""")
    run(aseprite, "-b", "--script", "create.lua")
    run(besprited, "-b", "original.aseprite", "--save-as", "saved.aseprite")
    (fixture / "verify.lua").write_text("""
local s = app.activeSprite
assert(#s.slices == 1)
local sl = s.slices[1]
assert(sl.name == 'anchor' and sl.data == 'Spellsource fixture')
assert(sl.pivot == Point(3,4))
assert(sl.bounds == Rectangle(2,3,8,10))
assert(sl.center == Rectangle(1,2,5,6))
assert(s.cels[1].image:getPixel(2-s.cels[1].position.x,3-s.cels[1].position.y) == Color{r=50,g=20,b=100,a=255}.rgbaPixel)
local f = assert(io.open('passed','w')); f:write('ok'); f:close()
""")
    run(aseprite, "-b", "saved.aseprite", "--script", "verify.lua")
    assert (fixture / "passed").read_text() == "ok"
    run(besprited, "-b", "original.aseprite", "--scale", "2", "--save-as", "scaled.aseprite")
    (fixture / "verify-scale.lua").write_text("""
local slice = app.activeSprite.slices[1]
assert(slice.bounds == Rectangle(4,6,16,20))
assert(slice.center == Rectangle(2,4,10,12))
assert(slice.pivot == Point(6,8))
assert(slice.data == 'Spellsource fixture')
""")
    run(aseprite, "-b", "scaled.aseprite", "--script", "verify-scale.lua")
