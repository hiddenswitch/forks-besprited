// Copyright (C) 2026 Veritaware
//
// This file is released under the terms of the GNU General Public License
// version 2 as published by the Free Software Foundation.

#include "tests.h"

#include "she/common/scroll_pixels.h"

#include <numeric>
#include <vector>

TEST(ScrollPixels, MatchesSnapshotForClippedPans)
{
  constexpr int w = 83, h = 61, margin = 10 * w;
  const gfx::Region screen(gfx::Rect(0, 0, w, h));
  gfx::Region viewport(gfx::Rect(4, 6, w - 9, h - 11));
  viewport -= gfx::Region(gfx::Rect(8, 21, 5, 19));
  viewport -= gfx::Region(gfx::Rect(40, 24, 3, 2));
  viewport -= gfx::Region(gfx::Rect(65, 20, 8, 10));

  for (int dy = -9; dy <= 9; ++dy)
  {
    for (int dx = -13; dx <= 13; ++dx)
    {
      const int delta = dy * w + dx;
      std::vector<uint32_t> storage(w * h + 2 * margin);
      std::iota(storage.begin(), storage.end(), 1u);
      auto* src = storage.data() + margin;
      auto* dst = src - delta;
      std::vector<uint32_t> expected(src, src + w * h);
      gfx::Region moved(viewport);
      moved.offset(dx, dy);
      moved &= viewport;
      for (const auto& rect : moved)
        for (int y = rect.y; y < rect.y2(); ++y)
          for (int x = rect.x; x < rect.x2(); ++x)
            expected[y * w + x] = src[y * w + x - delta];

      gfx::Region stationary(screen);
      stationary -= moved;
      she::copyStationaryPixels(src, dst, w, stationary);
      ASSERT_EQ(expected, std::vector<uint32_t>(dst, dst + w * h)) << dx << ", " << dy;
    }
  }
}
