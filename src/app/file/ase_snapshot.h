// Copyright (C) 2026 Veritaware
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace app
{
// Synchronous capture owns every pixel it needs before the document lock is
// released. The compressor must never dereference an editor or document object.
struct AseSnapshot
{
  struct Payload
  {
    uint32_t frameOffset;
    uint32_t chunkOffset;
    uint32_t offset;
    std::function<std::shared_ptr<const std::vector<uint8_t>>()> data;
  };
  std::vector<uint8_t> bytes;
  std::vector<Payload> payloads;
  // Byte count (-1 on error), byte address, outstanding host transfer.
  std::atomic<int32_t> result[3]{};
  void finish();
};
} // namespace app
