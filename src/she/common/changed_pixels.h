// SHE library
// Copyright (C) 2026 Veritaware
//
// This file is released under the terms of the MIT license.
// Read LICENSE.txt for more information.

#pragma once

#include "gfx/rect.h"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace she
{
// Coordinate indicators can repaint an entire field for a single digit.
// Limit comparisons to medium-sized patches of two matching 32-bit surfaces.
inline gfx::Rect changedPixelBounds(const void* src, int srcPitch, const void* mirror, int mirrorPitch,
                                    const gfx::Rect& area)
{
  const auto pixels = int64_t(area.w) * area.h;
  if (pixels < 2048 || pixels > 524288)
    return area;
  int left = area.w, right = 0, top = area.y2(), bottom = area.y;
  for (int y = area.y; y < area.y2(); ++y)
  {
    auto row = [y, &area](const void* data, int pitch)
    { return reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(data) + ptrdiff_t(y) * pitch) + area.x; };
    const auto* a = row(src, srcPitch);
    const auto* b = row(mirror, mirrorPitch);
    if (std::memcmp(a, b, size_t(area.w) * sizeof(uint32_t)) == 0)
      continue;
    top = std::min(top, y);
    bottom = y + 1;
    int x = 0;
    while (x < left && a[x] == b[x])
      ++x;
    left = x;
    x = area.w;
    while (x > right && a[x - 1] == b[x - 1])
      --x;
    right = x;
  }
  if (bottom <= top)
    return gfx::Rect();
  return gfx::Rect(area.x + left, top, right - left, bottom - top);
}
} // namespace she
