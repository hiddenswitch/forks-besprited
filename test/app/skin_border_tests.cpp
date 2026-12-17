// Copyright (C) 2026 Veritaware
// SPDX-License-Identifier: GPL-2.0-or-later

#include "tests.h"
#include "app/ui/skin/skin_theme.h"
#include "she/sdl3/sdl3_surface.h"
#include "ui/graphics.h"

#include <algorithm>

TEST(SkinBorder, ClippedLongEdgesMatchRepeatedTiles)
{
  using Surface = she::SDL3Surface;
  const gfx::Rect area(0, 0, 189, 155);
  const gfx::Rect border(8, 9, 171, 137);
  Surface corner(4, 4, Surface::DestroyHandle);
  Surface horizontal(7, 4, Surface::DestroyHandle);
  Surface vertical(4, 5, Surface::DestroyHandle);
  corner.fillRect(gfx::rgba(2, 8, 14), gfx::Rect(0, 0, 4, 4));
  for (int mode : {0, 1, 2})
  {
    // Uniform stripes, a repeating pattern and translucent stripes.
    const auto color = [mode](int along, int across)
    { return gfx::rgba(38 * across, mode == 1 ? 31 * along : 97, 82, mode == 2 ? 113 : 255); };
    for (int i = 0; i < 4; ++i)
    {
      for (int x = 0; x < horizontal.width(); ++x)
        horizontal.putPixel(x, i, color(x, i));
      for (int y = 0; y < vertical.height(); ++y)
        vertical.putPixel(i, y, color(y, i));
    }
    for (const auto& clip : {area, gfx::Rect(15, 8, 169, 135), gfx::Rect(7, 26, 142, 121), gfx::Rect(44, 9, 8, 4)})
    {
      Surface reference(area.w, area.h, Surface::DestroyHandle);
      Surface actual(area.w, area.h, Surface::DestroyHandle);
      for (auto* surface : {&reference, &actual})
      {
        surface->fillRect(gfx::rgba(53, 71, 99), area);
        surface->setClipBounds(clip);
      }
      const int right = border.x2() - 4;
      const int bottom = border.y2() - 4;
      for (int y : {border.y, bottom})
      {
        for (int x : {border.x, right})
          corner.blitTo(&reference, 0, 0, x, y, 4, 4);
        for (int x = border.x + 4; x < right; x += 7)
          horizontal.blitTo(&reference, 0, 0, x, y, std::min(7, right - x), 4);
      }
      for (int x : {border.x, right})
        for (int y = border.y + 4; y < bottom; y += 5)
          vertical.blitTo(&reference, 0, 0, x, y, 4, std::min(5, bottom - y));

      ui::Graphics graphics(&actual, 3, 5);
      auto local = border;
      local.offset(-3, -5);
      app::skin::SkinTheme::drawRect(&graphics, local, &corner, &horizontal, &corner, &vertical, &corner, &horizontal,
                                     &corner, &vertical);
      for (int y = 0; y < area.h; ++y)
        for (int x = 0; x < area.w; ++x)
          ASSERT_EQ(reference.getPixel(x, y), actual.getPixel(x, y)) << mode << " at " << x << "," << y;
    }
  }
}
