// SHE library
// Copyright (C) 2026 Veritaware
//
// This file is released under the terms of the MIT license.
// Read LICENSE.txt for more information.

#pragma once

#include "gfx/region.h"
#include <algorithm>
#include <cstdint>
#include <cstring>

namespace she
{

// Keep enough travel for a long drag before recentering the entire
// screen. Both margins together cost at most 40 MiB on large GPU displays.
constexpr int screenMarginRows(int width, int height, bool gpu)
{
  if (width <= 0 || height < 2160)
    return 192;
  if (gpu && width >= 3840)
  {
    constexpr int pixelsPerSide = 40 * 1024 * 1024 / (2 * sizeof(uint32_t));
    return std::min(height / 2, pixelsPerSide / width);
  }
  return 192 + std::min(192, 1048576 / width);
}

// The new screen origin is offset by the inverse of the pan. Every pixel
// in the translated region is already in place. Preserve the rest in
// memmove order, including disjoint spans on the same scanline.
inline void copyStationaryPixels(uint32_t* src, uint32_t* dst, int pitch, const gfx::Region& stationary)
{
  const bool reverse = dst > src;
  const int count = int(stationary.size());
  const auto rect = [&](int i) { return stationary[reverse ? count - 1 - i : i]; };
  for (int i = 0; i < count;)
  {
    const auto band = rect(i);
    int end = i + 1;
    while (end < count && rect(end).y == band.y)
      ++end;
    if (band.w == pitch)
    {
      const auto offset = ptrdiff_t(band.y) * pitch;
      std::memmove(dst + offset, src + offset, size_t(band.h) * pitch * sizeof(*src));
    }
    else if (end == i + 2 && rect(reverse ? i + 1 : i).x == 0 && rect(reverse ? i : i + 1).x2() == pitch)
    {
      // Along a wide viewport the right margin and the next row's
      // left margin are contiguous. Copy them together in address order.
      const int left = rect(reverse ? i + 1 : i).w;
      const int right = rect(reverse ? i : i + 1).w;
      for (int y = 0; y <= band.h; ++y)
      {
        const int boundary = reverse ? band.y2() - y : band.y + y;
        const int before = boundary == band.y ? 0 : right;
        const int after = boundary == band.y2() ? 0 : left;
        const auto offset = ptrdiff_t(boundary) * pitch - before;
        std::memmove(dst + offset, src + offset, size_t(before + after) * sizeof(*src));
      }
    }
    else
    {
      for (int y = 0; y < band.h; ++y)
      {
        const auto row = ptrdiff_t(reverse ? band.y2() - y - 1 : band.y + y) * pitch;
        for (int j = i; j < end; ++j)
        {
          const auto span = rect(j);
          std::memmove(dst + row + span.x, src + row + span.x, size_t(span.w) * sizeof(*src));
        }
      }
    }
    i = end;
  }
}

// Use unoccupied rows at the ends of the allocation for stationary
// toolbar and timeline pixels. A strip stays there across pans until
// a reader or writer needs it, or the moving screen needs its space.
class StationaryRows
{
  int top = 0, bottom = 0;

public:
  void restore(uint32_t* base, uint32_t* src, int pitch, int height, int spare, int y, int rows)
  {
    if (top && y < top && y + rows > 0)
    {
      const int keep = std::max(0, y);
      std::memcpy(src + keep * pitch, base + keep * pitch, size_t(top - keep) * pitch * sizeof(*src));
      top = keep;
    }
    if (bottom && y < height && y + rows > height - bottom)
    {
      const int start = height - bottom;
      const int keep = std::max(0, height - (y + rows));
      std::memcpy(src + start * pitch, base + (spare + start) * pitch, size_t(bottom - keep) * pitch * sizeof(*src));
      bottom = keep;
    }
  }

  void park(uint32_t* base, uint32_t* src, int pitch, int height, int spare, ptrdiff_t next, const gfx::Rect& active,
            gfx::Region& stationary)
  {
    // Grow a few rows per frame. A second scrolling viewport or a
    // status bar can touch the same rows again on every drag event.
    constexpr int growth = 8;
    const int first = std::min({top + growth, active.y, int(std::min(src - base, next) / pitch)});
    const int last = std::min(
        {bottom + growth, height - active.y2(), spare - int((std::max(src - base, next) + pitch - 1) / pitch)});
    if (top > first || bottom > last)
      restore(base, src, pitch, height, spare, first, height - first - last);
    if (first > top)
      std::memcpy(base + top * pitch, src + top * pitch, size_t(first - top) * pitch * sizeof(*src));
    if (last > bottom)
    {
      const int start = height - last;
      std::memcpy(base + (spare + start) * pitch, src + start * pitch, size_t(last - bottom) * pitch * sizeof(*src));
    }
    top = first;
    bottom = last;
    stationary &= gfx::Region(gfx::Rect(0, top, pitch, height - top - bottom));
  }
};

// Keep the screen origin inside its reserved rows. On a long drag, pay
// for one full copy at the boundary instead of moving the viewport on
// every subsequent input. Recenter before copying stationary spans.
inline uint32_t* shiftScreenPixels(uint32_t* base, uint32_t* src, int pitch, int height, int spareRows, ptrdiff_t delta,
                                   gfx::Region& stationary, StationaryRows* rows = nullptr, gfx::Rect active = {})
{
  const ptrdiff_t limit = ptrdiff_t(spareRows) * pitch;
  const ptrdiff_t middle = limit / 2;
  if (delta < middle - limit || delta > middle)
    return nullptr;
  const ptrdiff_t offset = src - base - delta;
  if (offset < 0 || offset > limit)
  {
    if (rows)
      rows->restore(base, src, pitch, height, spareRows, 0, height);
    std::memmove(base + middle, src, size_t(pitch) * height * sizeof(*src));
    src = base + middle;
  }
  auto* dst = src - delta;
  if (rows)
    rows->park(base, src, pitch, height, spareRows, dst - base, active, stationary);
  copyStationaryPixels(src, dst, pitch, stationary);
  return dst;
}

} // namespace she
