// Copyright (C) 2026 Veritaware
// SPDX-License-Identifier: GPL-2.0-or-later
#include "app/document_engine.h"
#include "app/document_peer.h"
#include "app/context_access.h"
#include "app/document.h"
#include "app/transaction.h"
#include "app/util/expand_cel_canvas.h"
#include "doc/blend_mode.h"
#include "doc/cel.h"
#include "doc/layer.h"
#include "doc/palette.h"
#include "doc/primitives.h"
#include "doc/sprite.h"
#include <sstream>
#include <stdexcept>
namespace app
{
std::string escapeWorkshopJsonString(const std::string& s)
{
  std::string out;
  out.reserve(s.size() + 4);
  for (unsigned char ch : s)
  {
    switch (ch)
    {
    case '"':
      out += "\\\"";
      break;
    case '\\':
      out += "\\\\";
      break;
    case '\b':
      out += "\\b";
      break;
    case '\f':
      out += "\\f";
      break;
    case '\n':
      out += "\\n";
      break;
    case '\r':
      out += "\\r";
      break;
    case '\t':
      out += "\\t";
      break;
    default:
      if (ch < 0x20)
      {
        char buf[8];
        std::snprintf(buf, sizeof(buf), "\\u%04x", int(ch));
        out += buf;
      }
      else
      {
        out.push_back(char(ch));
      }
      break;
    }
  }
  return out;
}

std::string serializeWorkshopLayerJson(const doc::Sprite* sprite, const doc::Layer* layer, doc::frame_t frame)
{
  const int idx = int(sprite->layerToIndex(layer));
  const auto* parent = layer->parent();
  const bool hasGroupParent = (parent && parent != sprite->folder());
  const int parentIdx = hasGroupParent ? int(sprite->layerToIndex(parent)) : -1;
  const std::string parentPath = hasGroupParent ? parent->fullPath() : std::string();
  const bool isGroup = layer->isFolder();
  const int opacity = isGroup ? static_cast<const doc::LayerFolder*>(layer)->opacity()
                              : (layer->isImage() ? static_cast<const doc::LayerImage*>(layer)->opacity() : 255);
  const doc::BlendMode bm =
      isGroup ? static_cast<const doc::LayerFolder*>(layer)->blendMode()
              : (layer->isImage() ? static_cast<const doc::LayerImage*>(layer)->blendMode() : doc::BlendMode::NORMAL);
  const int childCount = isGroup ? int(static_cast<const doc::LayerFolder*>(layer)->getLayersCount()) : 0;
  const bool hasCel = layer->isImage() ? (layer->cel(frame) != nullptr) : false;

  std::ostringstream os;
  os << "{"
     << "\"index\":" << idx << ","
     << "\"name\":\"" << escapeWorkshopJsonString(layer->name()) << "\","
     << "\"path\":\"" << escapeWorkshopJsonString(layer->fullPath()) << "\","
     << "\"kind\":\"" << (isGroup ? "group" : "image") << "\","
     << "\"depth\":" << layer->ancestorDepth() << ","
     << "\"parentIndex\":" << parentIdx << ","
     << "\"parentPath\":\"" << escapeWorkshopJsonString(parentPath) << "\","
     << "\"visible\":" << (layer->isVisible() ? "true" : "false") << ","
     << "\"effectiveVisible\":" << (layer->isVisibleHierarchy() ? "true" : "false") << ","
     << "\"editable\":" << (layer->isEditable() ? "true" : "false") << ","
     << "\"effectiveEditable\":" << (layer->isEditableHierarchy() ? "true" : "false") << ","
     << "\"collapsed\":" << ((isGroup && layer->isCollapsed()) ? "true" : "false") << ","
     << "\"background\":" << (layer->isBackground() ? "true" : "false") << ","
     << "\"childCount\":" << childCount << ","
     << "\"opacity\":" << opacity << ","
     << "\"blendMode\":\"" << escapeWorkshopJsonString(doc::blend_mode_to_string(bm)) << "\","
     << "\"hasCel\":" << (hasCel ? "true" : "false") << "}";
  return os.str();
}

doc::Layer* resolveWorkshopTargetLayer(doc::Sprite* sprite, doc::Layer* activeLayer, int layerIndex,
                                       const std::string& layerPath)
{
  if (!layerPath.empty())
  {
    doc::Layer* byPath = sprite->findLayerByPath(layerPath);
    if (!byPath)
      throw std::runtime_error("Layer or group not found: " + layerPath);
    return byPath;
  }
  if (layerIndex >= 0)
  {
    doc::Layer* byIndex = sprite->indexToLayer(doc::LayerIndex(layerIndex));
    if (!byIndex)
      throw std::runtime_error("Layer index out of range.");
    return byIndex;
  }
  return activeLayer;
}

PaintRequest readPaintRequest(std::istream& input)
{
  PaintRequest req;
  auto& [frame, batches, nativePixels] = req;
  std::string firstToken;
  if (!(input >> firstToken))
    throw std::runtime_error("Empty paint request");
  auto consumeLineBreak = [&input]()
  {
    if (input.peek() == '\r')
      input.get();
    if (input.peek() == '\n')
      input.get();
  };

  nativePixels = firstToken == "V3";
  if (nativePixels || firstToken == "V2")
  {
    int batchCount = 0;
    if (!(input >> frame >> batchCount) || batchCount < 1 || batchCount > 64)
      throw std::runtime_error("Invalid V2 paint transaction header.");
    int totalPixels = 0;
    batches.reserve(batchCount);
    for (int b = 0; b < batchCount; ++b)
    {
      PaintBatchSpec spec;
      int count = 0;
      if (!(input >> spec.layerIndex >> count) || count < 1 || count > 16384)
        throw std::runtime_error("Invalid pixel batch count.");
      totalPixels += count;
      if (totalPixels > 32768)
        throw std::runtime_error("Total pixels in transaction exceeds 32768.");
      consumeLineBreak();
      std::getline(input, spec.layerPath);
      if (!spec.layerPath.empty() && spec.layerPath.back() == '\r')
        spec.layerPath.pop_back();
      spec.pixels.resize(count);
      for (int i = 0; i < count; ++i)
      {
        if (!(input >> spec.pixels[i].x >> spec.pixels[i].y >> spec.pixels[i].color))
          throw std::runtime_error("Malformed pixel entry.");
      }
      batches.push_back(std::move(spec));
    }
  }
  else
  {
    frame = std::stoi(firstToken);
    PaintBatchSpec spec;
    int count = 0;
    if (!(input >> spec.layerIndex >> count) || count < 1 || count > 4096)
      throw std::runtime_error("Invalid pixel batch.");
    consumeLineBreak();
    std::getline(input, spec.layerPath);
    if (!spec.layerPath.empty() && spec.layerPath.back() == '\r')
      spec.layerPath.pop_back();
    spec.pixels.resize(count);
    for (int i = 0; i < count; ++i)
    {
      if (!(input >> spec.pixels[i].x >> spec.pixels[i].y >> spec.pixels[i].color))
        throw std::runtime_error("Malformed pixel entry.");
    }
    batches.push_back(std::move(spec));
  }

  return req;
}
PaintResult DocumentEngine::paint(const PaintRequest& request, bool recordBefore)
{
  auto* ctx = &m_ctx;
  auto* document = ctx->activeDocument();
  auto frame = request.frame;
  const auto& batches = request.batches;
  if (!document || batches.empty())
    throw std::runtime_error("No document or empty edit");
  ContextWriter writer(ctx, 0);
  auto* sprite = writer.sprite();
  if (frame < 0)
    frame = writer.frame();
  if (frame >= sprite->totalFrames())
    throw std::runtime_error("Choose an existing frame.");
  const bool indexed = sprite->pixelFormat() == doc::IMAGE_INDEXED;
  if (!indexed && sprite->pixelFormat() != doc::IMAGE_RGB)
    throw std::runtime_error("Painting requires an RGB or indexed sprite.");

  struct ResolvedBatch
  {
    doc::Layer* layer = nullptr;
    gfx::Region region;
    std::vector<PaintPixel> pixels;
  };
  std::vector<ResolvedBatch> resolved;
  resolved.reserve(batches.size());
  gfx::Region totalRegion;

  for (const auto& b : batches)
  {
    auto* layer = resolveWorkshopTargetLayer(sprite, writer.layer(), b.layerIndex, b.layerPath);
    if (!layer)
      throw std::runtime_error("Choose a visible, unlocked image layer.");
    if (layer->isFolder())
      throw std::runtime_error("Cannot paint directly onto layer group '" + layer->fullPath() +
                               "'; choose a child image layer.");
    if (!layer->isImage() || !layer->isVisibleHierarchy() || !layer->isEditableHierarchy())
      throw std::runtime_error("Choose a visible, unlocked image layer (check parent group visibility/lock).");

    gfx::Region reg;
    auto pixels = b.pixels;
    for (auto& p : pixels)
    {
      if (p.x < 0 || p.y < 0 || p.x >= sprite->width() || p.y >= sprite->height())
        throw std::runtime_error("A pixel is outside the sprite.");
      if (indexed)
      {
        auto* pal = sprite->palette(frame);
        const auto c = p.color;
        const int mask = layer->isBackground() ? -1 : sprite->transparentColor();
        const int index = request.nativePixels
                              ? int(c)
                              : (doc::rgba_geta(c) == 0 && mask >= 0
                                     ? mask
                                     : pal->findExactMatch(doc::rgba_getr(c), doc::rgba_getg(c), doc::rgba_getb(c),
                                                           doc::rgba_geta(c), mask));
        if (index < 0 || index >= pal->size() || index > 255)
          throw std::runtime_error("Color outside document palette");
        p.color = index;
      }
      reg |= gfx::Region(gfx::Rect(p.x, p.y, 1, 1));
    }
    totalRegion |= reg;
    resolved.push_back(ResolvedBatch{layer, std::move(reg), std::move(pixels)});
  }

  PaintResult result{frame, resolved.back().layer, {}};
  if (recordBefore)
  {
    for (const auto& batch : resolved)
    {
      const auto cel = batch.layer->cel(frame);
      if (cel && cel->links())
        throw std::runtime_error("Linked cel editing requires structural support");
      PaintBatchSpec inverse;
      inverse.layerIndex = int(sprite->layerToIndex(batch.layer));
      for (auto p : batch.pixels)
      {
        p.color = cel && cel->bounds().contains(gfx::Point(p.x, p.y))
                      ? cel->image()->getPixel(p.x - cel->x(), p.y - cel->y())
                      : sprite->transparentColor();
        inverse.pixels.push_back(p);
      }
      result.before.push_back(std::move(inverse));
    }
  }
  Transaction tx(ctx, "Workshop pixel edit");
  for (const auto& rb : resolved)
  {
    auto site = *writer.site();
    site.layer(rb.layer);
    site.frame(frame);
    ExpandCelCanvas cel(site, rb.layer, filters::TiledMode::NONE, tx, ExpandCelCanvas::NeedsSource);
    cel.validateDestCanvas(rb.region);
    for (const auto& p : rb.pixels)
      put_pixel(cel.getDestCanvas(), p.x - cel.getCel()->x(), p.y - cel.getCel()->y(), p.color);
    cel.commit();
  }
  bool journaled = recordBefore;
#ifdef __EMSCRIPTEN__
  journaled = journaled || sharedProject;
#endif
  if (journaled)
    tx.commitReplica();
  else
    tx.commit();
  document->notifySpritePixelsModified(sprite, totalRegion, frame);

  return result;
}
std::string DocumentEngine::layers(const doc::Sprite* sprite, const doc::Layer* activeLayer, int activeFrame)
{
  const int activeLayerIdx = activeLayer ? int(sprite->layerToIndex(activeLayer)) : -1;
  const std::string activeLayerPath = activeLayer ? activeLayer->fullPath() : std::string();

  std::vector<doc::Layer*> layers;
  sprite->getLayersList(layers);

  std::ostringstream os;
  os << "{"
     << "\"width\":" << sprite->width() << ","
     << "\"height\":" << sprite->height() << ","
     << "\"totalFrames\":" << int(sprite->totalFrames()) << ","
     << "\"activeFrame\":" << int(activeFrame) << ","
     << "\"activeLayerIndex\":" << activeLayerIdx << ","
     << "\"activeLayerPath\":\"" << escapeWorkshopJsonString(activeLayerPath) << "\","
     << "\"indexed\":" << (sprite->pixelFormat() == doc::IMAGE_INDEXED ? "true" : "false") << ","
     << "\"layerCount\":" << layers.size() << ","
     << "\"layers\":[";
  for (size_t i = 0; i < layers.size(); ++i)
  {
    if (i > 0)
      os << ",";
    os << serializeWorkshopLayerJson(sprite, layers[i], activeFrame);
  }
  os << "]}";

  return os.str();
}
} // namespace app

#ifdef __EMSCRIPTEN__
#include "app/document_peer.h"
#include <emscripten.h>
#include <cstring>
extern "C" EMSCRIPTEN_KEEPALIVE void enableSharedDocument()
{
  app::sharedProject = true;
}
void app::sendDocumentIntent(const std::string& json)
{
  auto* data = strdup(json.c_str());
  if (!data)
    throw std::bad_alloc();
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        try
        {
          Module.documentIntent(UTF8ToString($0));
        }
        finally
        {
          _free($0);
        }
      },
      data);
}
#endif
