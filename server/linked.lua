local s=Sprite(8,8,ColorMode.RGB)
local cel=s.cels[1]
cel.image:drawPixel(3,3,app.pixelColor.rgba(255,0,0,255))
s:newFrame()
app.range.layers={s.layers[1]}
app.range.frames={1,2}
app.command.LinkCels()
s:saveAs(app.params.dest)
