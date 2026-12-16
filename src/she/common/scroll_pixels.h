// SHE library
// Copyright (C) 2026 Veritaware
//
// This file is released under the terms of the MIT license.
// Read LICENSE.txt for more information.

#pragma once

#include "gfx/region.h"
#include <cstdint>
#include <cstring>

namespace she
{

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

} // namespace she
