-- Copyright (C) 2026 Veritaware
-- SPDX-License-Identifier: GPL-2.0-or-later
-- aseprite -b copy.aseprite --script-param out=ink.aseprite --script ink_calibration.lua
local sprite = app.sprite
assert(sprite.colorMode == ColorMode.RGB and sprite.width == 1280 and sprite.height == 720)
local dest = app.params.out
assert(dest and not app.fs.isFile(dest), "Choose a new private output file")
local layer = sprite:newLayer()
layer.name = "Ink calibration"
layer.stackIndex = #sprite.layers
local image = Image(sprite.spec)
image:clear(Color{r=250, g=221, b=175, a=255})
sprite:newCel(layer, 1, image)
sprite:saveAs(dest)
