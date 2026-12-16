// Copyright (C) 2026 Veritaware
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "doc/color.h"
#include <istream>
#include <memory>
#include <unordered_map>
#include <string>
#include <vector>

namespace doc
{
class Layer;
class Sprite;
}
namespace render
{
class Render;
}
namespace app
{
class Context;
class CmdTransaction;
struct PaintPixel
{
  int x, y;
  doc::color_t color;
  bool paletteIndex = false;
};
doc::color_t resolvePaintColor(const doc::Sprite*, const doc::Layer*, int frame, const PaintPixel&,
                               bool native = false);
struct PaintBatchSpec
{
  int layerIndex = -1;
  std::string layerPath;
  std::vector<PaintPixel> pixels;
};
struct PaintRequest
{
  int frame = -1;
  std::vector<PaintBatchSpec> batches;
  bool nativePixels = false;
};
struct PaintResult
{
  int frame;
  doc::Layer* lastLayer;
  std::vector<PaintBatchSpec> before;
};
class DocumentEngine
{
public:
  explicit DocumentEngine(Context& ctx)
    : m_ctx(ctx)
  {
  }
  std::string structure(std::istream& input, bool journaled = true, int* localFrame = nullptr);
  PaintResult paint(const PaintRequest& request, bool recordBefore = false, render::Render* viewport = nullptr);
  static std::pair<std::string, std::vector<uint8_t>> inspect(const doc::Sprite*, const doc::Layer*, int, std::istream&,
                                                              const std::string& scope = {});
  static std::string layers(const doc::Sprite* sprite, const doc::Layer* activeLayer, int activeFrame);

private:
  Context& m_ctx;
  std::unordered_map<int, std::pair<int, int>> m_frameMoves;
  std::unordered_map<int, std::shared_ptr<CmdTransaction>> m_structures;
};
PaintRequest readPaintRequest(std::istream& input);
std::string escapeWorkshopJsonString(const std::string&);
std::string serializeWorkshopLayerJson(const doc::Sprite*, const doc::Layer*, int);
doc::Layer* resolveWorkshopTargetLayer(doc::Sprite*, doc::Layer*, int, const std::string&);
} // namespace app
