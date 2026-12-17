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
// Coordinate indicators repaint an entire field for a single digit. Undo
// can also invalidate an unchanged timeline or most of a 5K viewport.
inline gfx::Rect changedPixelBounds(const void* src, int srcPitch, const void* mirror, int mirrorPitch,
                                    const gfx::Rect& area)
{
  const auto pixels = int64_t(area.w) * area.h;
  if (pixels < 2048 || pixels > 16 * 1024 * 1024)
    return area;
  auto row = [&area](const void* data, int pitch, int y)
  { return reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(data) + ptrdiff_t(y) * pitch) + area.x; };
  auto equal = [&](int y)
  { return std::memcmp(row(src, srcPitch, y), row(mirror, mirrorPitch, y), size_t(area.w) * sizeof(uint32_t)) == 0; };

  int top = area.y, bottom = area.y2();
  while (top < bottom && equal(top))
    ++top;
  if (top == bottom)
    return gfx::Rect();
  while (bottom > top + 1 && equal(bottom - 1))
    --bottom;

  // Dense repaints frequently span the full width on the first changed row.
  int left = area.w, right = 0;
  for (int y = top; y < bottom && (left > 0 || right < area.w); ++y)
  {
    const auto* a = row(src, srcPitch, y);
    const auto* b = row(mirror, mirrorPitch, y);
    int x = 0;
    while (x < left && a[x] == b[x])
      ++x;
    left = x;
    x = area.w;
    while (x > right && a[x - 1] == b[x - 1])
      --x;
    right = x;
  }
  return gfx::Rect(area.x + left, top, right - left, bottom - top);
}
} // namespace she
