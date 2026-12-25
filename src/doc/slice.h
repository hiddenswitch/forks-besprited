// Copyright (C) 2026 Veritaware
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License version 2 as
// published by the Free Software Foundation.

// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace doc
{
struct SliceKey
{
  uint32_t frame;
  int32_t x, y;
  uint32_t width, height;
  std::array<uint32_t, 4> center{};
  std::array<int32_t, 2> pivot{};
};

struct Slice
{
  std::string name;
  uint32_t flags, reserved;
  std::vector<SliceKey> keys;
  std::vector<uint8_t> userData;
};
} // namespace doc
