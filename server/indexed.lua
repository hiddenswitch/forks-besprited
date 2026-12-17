-- Nonzero mask, an opaque duplicate, and a translucent entry.
local s = Sprite(8, 8, ColorMode.INDEXED)
s.transparentColor = 42
local p = Palette(100)
p:setColor(3, Color{r=10,g=20,b=30,a=255})
p:setColor(9, p:getColor(3))
p:setColor(7, Color{r=15,g=25,b=35,a=85})
s:setPalette(p)
local im = s.cels[1].image
im:clear(42)
im:drawPixel(0, 0, 9)
im:drawPixel(3, 0, 3)
-- The second frame moves the same two opaque pixels. The third is empty.
local moved = s:newEmptyFrame()
s:newCel(s.layers[1], moved, im:clone(), Point(2, 3))
s:newEmptyFrame()
s:saveAs(app.params.dest)
