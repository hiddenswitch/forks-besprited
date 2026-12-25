// Aseprite    | Copyright (C) 2001-2016 David Capello
// LibreSprite | Copyright (C) 2021-2026 LibreSprite contributors
// Besprited   | Copyright (C) 2026      Veritaware
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License version 2 as
// published by the Free Software Foundation.

#include "app/document_engine.h"
#include <optional>
#include "doc/blend_internals.h"
#include "doc/blend_mode.h"
#include "doc/cel.h"
#include "doc/image.h"
#include "doc/layer.h"
#include "doc/palette.h"
#include "doc/primitives.h"
#include "doc/sprite.h"
#include "gfx/region.h"
#include "render/render.h"
#include <JSON.hpp>
#include <sstream>
#include <cstring>
#include <unordered_set>
#include <unordered_map>

namespace app
{
namespace
{

struct WorkshopVisibilityTable
{
  std::unordered_map<const doc::Layer*, bool> localVis;

  bool isVisible(const doc::Sprite* sprite, const doc::Layer* layer) const
  {
    for (const doc::Layer* cur = layer; cur && cur != sprite->folder(); cur = cur->parent())
    {
      auto it = localVis.find(cur);
      const bool v = (it != localVis.end()) ? it->second : cur->isVisible();
      if (!v)
        return false;
    }
    return true;
  }
};

const doc::Layer* findConstWorkshopLayer(const doc::Sprite* sprite, JSON::Value& selector)
{
  if (selector.isNumber())
  {
    return sprite->indexToLayer(doc::LayerIndex(static_cast<int>(selector)));
  }
  if (selector.isString())
  {
    return sprite->findLayerByPath(selector.string());
  }
  return nullptr;
}

WorkshopVisibilityTable buildWorkshopVisibilityTable(const doc::Sprite* sprite, JSON::Object& query)
{
  WorkshopVisibilityTable table;
  std::vector<doc::Layer*> all;
  sprite->getLayersList(all);

  const bool hasOnly =
      query.contains("onlyLayers") && query["onlyLayers"].isArray() && !query["onlyLayers"].array().empty();
  for (const doc::Layer* l : all)
    table.localVis[l] = hasOnly ? false : l->isVisible();

  auto enableAncestors = [&](const doc::Layer* l)
  {
    for (const doc::LayerFolder* p = l->parent(); p && p != sprite->folder(); p = p->parent())
      table.localVis[p] = true;
  };

  auto enableFolderSubtreeRespectingChildren = [&](const doc::LayerFolder* folder)
  {
    table.localVis[folder] = true;
    enableAncestors(folder);
    for (const doc::Layer* cand : all)
    {
      if (!cand->hasAncestor(folder))
        continue;
      bool ok = cand->isVisible();
      for (const doc::LayerFolder* p = cand->parent(); ok && p && p != folder; p = p->parent())
        ok = p->isVisible();
      if (ok)
      {
        table.localVis[cand] = true;
        for (const doc::LayerFolder* p = cand->parent(); p && p != folder; p = p->parent())
          table.localVis[p] = true;
      }
    }
  };

  if (hasOnly)
  {
    for (auto& sel : query["onlyLayers"].array())
    {
      const doc::Layer* target = findConstWorkshopLayer(sprite, sel);
      if (!target)
        throw std::runtime_error("Layer not found in onlyLayers: " + sel.toString());
      if (target->isFolder())
        enableFolderSubtreeRespectingChildren(static_cast<const doc::LayerFolder*>(target));
      else
      {
        table.localVis[target] = true;
        enableAncestors(target);
      }
    }
  }

  if (query.contains("includeLayers") && query["includeLayers"].isArray())
  {
    for (auto& sel : query["includeLayers"].array())
    {
      const doc::Layer* target = findConstWorkshopLayer(sprite, sel);
      if (!target)
        throw std::runtime_error("Layer not found in includeLayers: " + sel.toString());
      if (target->isFolder())
        enableFolderSubtreeRespectingChildren(static_cast<const doc::LayerFolder*>(target));
      else
      {
        table.localVis[target] = true;
        enableAncestors(target);
      }
    }
  }

  if (query.contains("excludeLayers") && query["excludeLayers"].isArray())
  {
    for (auto& sel : query["excludeLayers"].array())
    {
      const doc::Layer* target = findConstWorkshopLayer(sprite, sel);
      if (target)
        table.localVis[target] = false;
    }
  }

  return table;
}

doc::color_t sampleImageAsRgba(const doc::Palette* pal, const std::vector<doc::color_t>* palEntries,
                               const doc::Image* img, int celX, int celY, int spriteX, int spriteY,
                               bool background = false)
{
  if (!img)
    return 0;
  const int lx = spriteX - celX;
  const int ly = spriteY - celY;
  if (lx < 0 || ly < 0 || lx >= img->width() || ly >= img->height())
    return 0;
  const doc::color_t raw = doc::get_pixel(img, lx, ly);
  switch (img->pixelFormat())
  {
  case doc::IMAGE_RGB:
    return raw;
  case doc::IMAGE_GRAYSCALE:
  {
    const int v = doc::graya_getv(raw);
    return doc::rgba(v, v, v, doc::graya_geta(raw));
  }
  case doc::IMAGE_INDEXED:
    if (!background && raw == img->maskColor())
      return 0;
    if (palEntries && size_t(raw) < palEntries->size())
      return (*palEntries)[size_t(raw)];
    return (pal && int(raw) >= 0 && int(raw) < pal->size()) ? pal->getEntry(int(raw)) : 0;
  default:
    return 0;
  }
}

doc::color_t sampleCelAsRgba(const doc::Sprite* /*sprite*/, const doc::Palette* pal, const doc::Cel* cel, int spriteX,
                             int spriteY)
{
  if (!cel || !cel->image())
    return 0;
  return sampleImageAsRgba(pal, nullptr, cel->image(), cel->x(), cel->y(), spriteX, spriteY,
                           cel->layer()->isBackground());
}

using LayerPatchMap = std::unordered_map<const doc::Layer*, std::unordered_map<uint64_t, doc::color_t>>;
using LayerRecolorMap = std::unordered_map<const doc::Layer*, doc::color_t>;

inline uint64_t packCoordKey(int x, int y)
{
  return (uint64_t(uint32_t(y)) << 32) | uint64_t(uint32_t(x));
}

void compositeFilteredNode(const doc::Sprite* sprite, const doc::Layer* node, doc::frame_t frame, const gfx::Rect& crop,
                           const WorkshopVisibilityTable& vis, const LayerPatchMap& patches,
                           const LayerRecolorMap& recolors, bool skipBackground, doc::Image* dstRgba)
{
  auto visIt = vis.localVis.find(node);
  const bool selfVis =
      (node == sprite->folder()) ? true : ((visIt != vis.localVis.end()) ? visIt->second : node->isVisible());
  if (!selfVis)
    return;

  if (node->isFolder())
  {
    const auto* folder = static_cast<const doc::LayerFolder*>(node);
    const bool groupComp = (node != sprite->folder() && sprite->hasGroupOpacityFlag() &&
                            (folder->opacity() < 255 || folder->blendMode() != doc::BlendMode::NORMAL));
    if (groupComp)
    {
      std::unique_ptr<doc::Image> sub(doc::Image::create(doc::IMAGE_RGB, crop.w, crop.h));
      sub->clear(0);
      for (auto it = folder->getLayerBegin(), end = folder->getLayerEnd(); it != end; ++it)
      {
        compositeFilteredNode(sprite, *it, frame, crop, vis, patches, recolors, skipBackground, sub.get());
      }
      render::composite_image(dstRgba, sub.get(), sprite->palette(frame), 0, 0, folder->opacity(), folder->blendMode());
      return;
    }
    for (auto it = folder->getLayerBegin(), end = folder->getLayerEnd(); it != end; ++it)
    {
      compositeFilteredNode(sprite, *it, frame, crop, vis, patches, recolors, skipBackground, dstRgba);
    }
    return;
  }

  if (!node->isImage())
    return;
  if (skipBackground && node->isBackground())
    return;

  const auto* imgLayer = static_cast<const doc::LayerImage*>(node);
  const auto cel = node->cel(frame);
  const auto patchIt = patches.find(node);
  const auto recolorIt = recolors.find(node);
  if (!cel && patchIt == patches.end())
    return;

  const doc::Palette* pal = sprite->palette(frame);
  if (patchIt == patches.end() && recolorIt == recolors.end() && cel && cel->image() &&
      cel->image()->pixelFormat() == doc::IMAGE_RGB)
  {
    int t;
    const int opacity = imgLayer->isBackground() ? 255 : MUL_UN8(cel->opacity(), imgLayer->opacity(), t);
    const doc::BlendMode bm = imgLayer->isBackground() ? doc::BlendMode::NORMAL : imgLayer->blendMode();
    render::composite_image(dstRgba, cel->image(), pal, cel->x() - crop.x, cel->y() - crop.y, opacity, bm);
    return;
  }

  // Patches may add pixels outside the existing cel. For other layers,
  // only expand the visible portion of the cel to RGBA.
  const auto area = patchIt == patches.end() ? crop.createIntersection(cel->bounds()) : crop;
  if (area.isEmpty())
    return;
  std::unique_ptr<doc::Image> slice(doc::Image::create(doc::IMAGE_RGB, area.w, area.h));
  const bool hasRecolor = (recolorIt != recolors.end());
  const doc::color_t recolor = hasRecolor ? recolorIt->second : 0;

  for (int dy = 0; dy < area.h; ++dy)
  {
    const int sy = area.y + dy;
    auto* row = reinterpret_cast<uint32_t*>(slice->getPixelAddress(0, dy));
    for (int dx = 0; dx < area.w; ++dx)
    {
      const int sx = area.x + dx;
      doc::color_t px = cel ? sampleCelAsRgba(sprite, pal, cel.get(), sx, sy) : 0;
      if (patchIt != patches.end())
      {
        auto p = patchIt->second.find(packCoordKey(sx, sy));
        if (p != patchIt->second.end())
          px = p->second;
      }
      if (hasRecolor && doc::rgba_geta(px) > 0)
        px = recolor;
      row[dx] = px;
    }
  }

  int t;
  const int celOp = cel ? cel->opacity() : 255;
  const int opacity = hasRecolor ? 255 : (imgLayer->isBackground() ? 255 : MUL_UN8(celOp, imgLayer->opacity(), t));
  const doc::BlendMode bm =
      hasRecolor ? doc::BlendMode::NORMAL : (imgLayer->isBackground() ? doc::BlendMode::NORMAL : imgLayer->blendMode());
  render::composite_image(dstRgba, slice.get(), pal, area.x - crop.x, area.y - crop.y, opacity, bm);
}

void writeImageToRgbaBytes(const doc::Image* img, std::vector<uint8_t>& out, size_t dstOffset = 0)
{
  const int w = img->width();
  const int h = img->height();
  if (out.size() < dstOffset + size_t(w) * size_t(h) * 4)
    out.resize(dstOffset + size_t(w) * size_t(h) * 4);
  uint8_t* dst = out.data() + dstOffset;
  for (int y = 0; y < h; ++y)
  {
    const auto* srcRow = reinterpret_cast<const uint32_t*>(img->getPixelAddress(0, y));
    for (int x = 0; x < w; ++x)
    {
      const uint32_t c = srcRow[x];
      dst[0] = doc::rgba_getr(c);
      dst[1] = doc::rgba_getg(c);
      dst[2] = doc::rgba_getb(c);
      dst[3] = doc::rgba_geta(c);
      dst += 4;
    }
  }
}

void appendPaletteJson(std::ostringstream& os, const doc::Palette* pal)
{
  os << "[";
  if (pal)
  {
    for (int i = 0; i < pal->size(); ++i)
    {
      if (i > 0)
        os << ",";
      const doc::color_t c = pal->getEntry(i);
      os << "[" << int(doc::rgba_getr(c)) << "," << int(doc::rgba_getg(c)) << "," << int(doc::rgba_getb(c)) << ","
         << int(doc::rgba_geta(c)) << "]";
    }
  }
  os << "]";
}

struct WorkshopLayerSnapshot
{
  std::string path;
  bool background = false;
  int celX = 0;
  int celY = 0;
  int opacity = 255;
  doc::ImageRef image;
};

struct WorkshopDocumentSnapshot
{
  int width = 0;
  int height = 0;
  doc::frame_t frame = 0;
  std::vector<doc::color_t> paletteEntries;
  doc::ImageRef composite;
  std::unordered_map<std::string, WorkshopLayerSnapshot> layersByPath;
};

static std::unordered_map<std::string, WorkshopDocumentSnapshot> g_workshopSnapshots;

} // namespace

std::pair<std::string, std::vector<uint8_t>> DocumentEngine::inspect(const doc::Sprite* sprite,
                                                                     const doc::Layer* activeLayer, int activeFrame,
                                                                     std::istream& input, const std::string& scope)
{
  JSON::Value rootVal = JSON::parse(std::move(input));
  if (!rootVal.isObject())
    throw std::runtime_error("Expected JSON object for inspection.");
  JSON::Object& q = rootVal.object();
  const std::string mode = q.contains("mode") && q["mode"].isString() ? q["mode"].string() : "composite";

  std::string responseJson;
  std::vector<uint8_t> binaryOut;

  {

    if (!sprite)
      throw std::runtime_error("No active sprite.");

    const int sprW = sprite->width();
    const int sprH = sprite->height();
    doc::frame_t frame = activeFrame;
    if (q.contains("frame") && q["frame"].isNumber())
    {
      const int f = static_cast<int>(q["frame"]);
      if (f < 0 || f >= sprite->totalFrames())
        throw std::runtime_error("Frame index out of range.");
      frame = doc::frame_t(f);
    }
    const doc::Palette* pal = sprite->palette(frame);

    auto parseClampedRect = [&](JSON::Object& obj) -> gfx::Rect
    {
      const int rx = obj.contains("x") && obj["x"].isNumber() ? static_cast<int>(obj["x"]) : 0;
      const int ry = obj.contains("y") && obj["y"].isNumber() ? static_cast<int>(obj["y"]) : 0;
      const int rw = obj.contains("width") && obj["width"].isNumber() ? static_cast<int>(obj["width"]) : sprW - rx;
      const int rh = obj.contains("height") && obj["height"].isNumber() ? static_cast<int>(obj["height"]) : sprH - ry;
      const gfx::Rect clamped = gfx::Rect(rx, ry, rw, rh).createIntersection(gfx::Rect(0, 0, sprW, sprH));
      if (clamped.isEmpty())
        throw std::runtime_error("Crop rectangle is empty or outside sprite bounds.");
      return clamped;
    };

    if (mode == "composite")
    {
      const gfx::Rect crop = parseClampedRect(q);
      const WorkshopVisibilityTable vis = buildWorkshopVisibilityTable(sprite, q);
      const bool skipBackground =
          (q.contains("skipBackground") && q["skipBackground"].isBoolean() && bool(q["skipBackground"]));

      LayerRecolorMap recolors;
      if (q.contains("recolorLayers") && q["recolorLayers"].isArray())
      {
        for (auto& item : q["recolorLayers"].array())
        {
          if (!item.isObject())
            continue;
          auto& robj = item.object();
          if (!robj.contains("layer") || !robj.contains("rgba") || !robj["rgba"].isArray() ||
              robj["rgba"].array().size() != 4)
            continue;
          const doc::Layer* target = findConstWorkshopLayer(sprite, robj["layer"]);
          if (!target)
            continue;
          auto& c = robj["rgba"].array();
          if (!c[0].isNumber() || !c[1].isNumber() || !c[2].isNumber() || !c[3].isNumber())
            throw std::runtime_error("Invalid recolor RGBA");
          const doc::color_t col =
              doc::rgba(static_cast<int>(c[0]), static_cast<int>(c[1]), static_cast<int>(c[2]), static_cast<int>(c[3]));
          if (target->isFolder())
          {
            std::vector<doc::Layer*> all;
            sprite->getLayersList(all);
            for (const doc::Layer* cand : all)
              if (cand->isImage() && cand->hasAncestor(static_cast<const doc::LayerFolder*>(target)))
                recolors[cand] = col;
          }
          else
          {
            recolors[target] = col;
          }
        }
      }

      LayerPatchMap patches;
      if (q.contains("patchBatches") && q["patchBatches"].isArray())
      {
        auto integer = [](auto& v, int limit)
        {
          if (!v.isNumber() || !(v.number() >= 0 && v.number() < limit) || int(v.number()) != v.number())
            throw std::runtime_error("Invalid preview coordinate or color");
          return int(v.number());
        };
        auto parseColor = [&](JSON::Object& obj, std::optional<PaintPixel> fallback) -> std::optional<PaintPixel>
        {
          if (obj.contains("paletteIndex"))
          {
            if (obj.contains("rgba"))
              throw std::runtime_error("Specify either rgba or paletteIndex");
            return PaintPixel{0, 0, doc::color_t(integer(obj["paletteIndex"], 256)), true};
          }
          if (!obj.contains("rgba"))
            return fallback;
          if (!obj["rgba"].isArray())
            throw std::runtime_error("Invalid preview RGBA");
          auto& c = obj["rgba"].array();
          if (c.size() != 4)
            throw std::runtime_error("Invalid preview RGBA");
          return PaintPixel{0, 0,
                            doc::rgba(integer(c[0], 256), integer(c[1], 256), integer(c[2], 256), integer(c[3], 256))};
        };
        const auto sharedColor = parseColor(q, std::nullopt);
        for (auto& bval : q["patchBatches"].array())
        {
          if (!bval.isObject())
            continue;
          auto& bobj = bval.object();
          const doc::Layer* target =
              bobj.contains("layer") ? findConstWorkshopLayer(sprite, bobj["layer"]) : activeLayer;
          if (!target || !target->isImage())
            throw std::runtime_error("Preview patch target must be an existing image layer.");
          if (!bobj.contains("pixels") || !bobj["pixels"].isArray())
            continue;
          const auto batchColor = parseColor(bobj, sharedColor);
          auto& pmap = patches[target];
          for (auto& pval : bobj["pixels"].array())
          {
            if (!pval.isObject())
              throw std::runtime_error("Invalid preview pixel");
            auto& pobj = pval.object();
            if (!pobj.contains("x") || !pobj.contains("y"))
              throw std::runtime_error("Invalid preview coordinate or color");
            const int px = integer(pobj["x"], sprite->width());
            const int py = integer(pobj["y"], sprite->height());
            const auto pixel = parseColor(pobj, batchColor);
            if (!pixel)
              throw std::runtime_error("Missing preview color");
            auto value = resolvePaintColor(sprite, target, frame, *pixel);
            if (sprite->pixelFormat() == doc::IMAGE_INDEXED)
              value = !target->isBackground() && value == sprite->transparentColor() ? 0 : pal->getEntry(value);
            pmap[packCoordKey(px, py)] = value;
          }
        }
      }

      std::unique_ptr<doc::Image> outImg(doc::Image::create(doc::IMAGE_RGB, crop.w, crop.h));
      doc::color_t initColor = 0;
      if (q.contains("bgRgba") && q["bgRgba"].isArray() && q["bgRgba"].array().size() == 4)
      {
        auto& c = q["bgRgba"].array();
        if (!c[0].isNumber() || !c[1].isNumber() || !c[2].isNumber() || !c[3].isNumber())
          throw std::runtime_error("Invalid background RGBA");
        initColor =
            doc::rgba(static_cast<int>(c[0]), static_cast<int>(c[1]), static_cast<int>(c[2]), static_cast<int>(c[3]));
      }
      outImg->clear(initColor);
      compositeFilteredNode(sprite, sprite->folder(), frame, crop, vis, patches, recolors, skipBackground,
                            outImg.get());
      writeImageToRgbaBytes(outImg.get(), binaryOut);

      std::ostringstream os;
      os << "{"
         << "\"spriteWidth\":" << sprW << ","
         << "\"spriteHeight\":" << sprH << ","
         << "\"frame\":" << int(frame) << ","
         << "\"rect\":{\"x\":" << crop.x << ",\"y\":" << crop.y << ",\"width\":" << crop.w << ",\"height\":" << crop.h
         << "},"
         << "\"palette\":";
      appendPaletteJson(os, pal);
      os << "}";
      responseJson = os.str();
    }
    else if (mode == "probe-points")
    {
      const WorkshopVisibilityTable vis = buildWorkshopVisibilityTable(sprite, q);
      if (!q.contains("points") || !q["points"].isArray())
        throw std::runtime_error("probe-points requires points array.");
      auto& pts = q["points"].array();
      if (pts.size() > 1024)
        throw std::runtime_error("probe-points supports up to 1024 points per call.");

      std::unordered_map<uint32_t, int> palLookup;
      if (pal)
      {
        for (int i = pal->size() - 1; i >= 0; --i)
          palLookup[pal->getEntry(i)] = i;
      }

      std::vector<doc::Layer*> layers;
      sprite->getLayersList(layers);
      const LayerPatchMap emptyPatches;
      const LayerRecolorMap emptyRecolors;

      std::ostringstream os;
      os << "{"
         << "\"spriteWidth\":" << sprW << ","
         << "\"spriteHeight\":" << sprH << ","
         << "\"frame\":" << int(frame) << ","
         << "\"palette\":";
      appendPaletteJson(os, pal);
      os << ",\"points\":[";

      for (size_t pi = 0; pi < pts.size(); ++pi)
      {
        if (pi > 0)
          os << ",";
        int px = -1, py = -1;
        if (pts[pi].isArray() && pts[pi].array().size() >= 2 && pts[pi].array()[0].isNumber() &&
            pts[pi].array()[1].isNumber())
        {
          px = static_cast<int>(pts[pi].array()[0]);
          py = static_cast<int>(pts[pi].array()[1]);
        }
        else if (pts[pi].isObject() && pts[pi].object().contains("x") && pts[pi].object().contains("y") &&
                 pts[pi].object()["x"].isNumber() && pts[pi].object()["y"].isNumber())
        {
          px = static_cast<int>(pts[pi].object()["x"]);
          py = static_cast<int>(pts[pi].object()["y"]);
        }
        else
          throw std::runtime_error("Invalid probe point.");
        if (px < 0 || py < 0 || px >= sprW || py >= sprH)
          throw std::runtime_error("Probe point outside sprite bounds.");

        std::unique_ptr<doc::Image> onePx(doc::Image::create(doc::IMAGE_RGB, 1, 1));
        onePx->clear(0);
        compositeFilteredNode(sprite, sprite->folder(), frame, gfx::Rect(px, py, 1, 1), vis, emptyPatches,
                              emptyRecolors, false, onePx.get());
        const doc::color_t comp = doc::get_pixel(onePx.get(), 0, 0);
        const auto compPalIt = palLookup.find(comp);
        const int compPalIdx =
            (doc::rgba_geta(comp) == 0) ? -1 : (compPalIt != palLookup.end() ? compPalIt->second : -2);

        os << "{\"x\":" << px << ",\"y\":" << py << ",\"compositeRgba\":[" << int(doc::rgba_getr(comp)) << ","
           << int(doc::rgba_getg(comp)) << "," << int(doc::rgba_getb(comp)) << "," << int(doc::rgba_geta(comp))
           << "],\"paletteIndex\":" << compPalIdx << ",\"contributions\":[";

        bool firstHit = true;
        for (size_t li = 0; li < layers.size(); ++li)
        {
          const doc::Layer* l = layers[li];
          if (!l->isImage())
            continue;
          const auto cel = l->cel(frame);
          if (!cel)
            continue;
          const doc::color_t raw = sampleCelAsRgba(sprite, pal, cel.get(), px, py);
          if (doc::rgba_geta(raw) == 0)
            continue;
          if (!firstHit)
            os << ",";
          firstHit = false;
          const auto* il = static_cast<const doc::LayerImage*>(l);
          const auto pit = palLookup.find(raw);
          const int pidx = cel->image()->pixelFormat() == doc::IMAGE_INDEXED
                               ? int(cel->image()->getPixel(px - cel->x(), py - cel->y()))
                           : (pit != palLookup.end()) ? pit->second
                                                      : -2;
          os << "{"
             << "\"index\":" << li << ","
             << "\"name\":\"" << escapeWorkshopJsonString(l->name()) << "\","
             << "\"path\":\"" << escapeWorkshopJsonString(l->fullPath()) << "\","
             << "\"visible\":" << (l->isVisible() ? "true" : "false") << ","
             << "\"effectiveVisible\":" << (vis.isVisible(sprite, l) ? "true" : "false") << ","
             << "\"rgba\":[" << int(doc::rgba_getr(raw)) << "," << int(doc::rgba_getg(raw)) << ","
             << int(doc::rgba_getb(raw)) << "," << int(doc::rgba_geta(raw)) << "],"
             << "\"paletteIndex\":" << pidx << ","
             << "\"celOpacity\":" << cel->opacity() << ","
             << "\"layerOpacity\":" << il->opacity() << ","
             << "\"blendMode\":\"" << escapeWorkshopJsonString(doc::blend_mode_to_string(il->blendMode())) << "\""
             << "}";
        }
        os << "]}";
      }
      os << "]}";
      responseJson = os.str();
    }
    else if (mode == "layer-raw")
    {
      if (!q.contains("target"))
        throw std::runtime_error("layer-raw requires target layer selector.");
      const doc::Layer* target = findConstWorkshopLayer(sprite, q["target"]);
      if (!target)
        throw std::runtime_error("Target layer or group not found: " + q["target"].toString());

      const gfx::Rect crop = parseClampedRect(q);
      std::vector<const doc::Layer*> targets;
      if (target->isFolder())
      {
        std::vector<doc::Layer*> all;
        sprite->getLayersList(all);
        const auto* folder = static_cast<const doc::LayerFolder*>(target);
        for (const doc::Layer* cand : all)
          if (cand->isImage() && cand->hasAncestor(folder))
            targets.push_back(cand);
      }
      else if (target->isImage())
      {
        targets.push_back(target);
      }

      std::unique_ptr<doc::Image> rawImg(doc::Image::create(doc::IMAGE_RGB, crop.w, crop.h));
      rawImg->clear(0);
      int opaqueCount = 0;
      int minX = sprW, minY = sprH, maxX = -1, maxY = -1;

      for (const doc::Layer* l : targets)
      {
        const auto cel = l->cel(frame);
        if (!cel || !cel->image())
          continue;
        for (int dy = 0; dy < crop.h; ++dy)
        {
          const int sy = crop.y + dy;
          auto* dstRow = reinterpret_cast<uint32_t*>(rawImg->getPixelAddress(0, dy));
          for (int dx = 0; dx < crop.w; ++dx)
          {
            const int sx = crop.x + dx;
            const doc::color_t px = sampleCelAsRgba(sprite, pal, cel.get(), sx, sy);
            if (doc::rgba_geta(px) > 0)
            {
              if (doc::rgba_geta(dstRow[dx]) == 0)
                ++opaqueCount;
              dstRow[dx] = (targets.size() == 1) ? px : doc::rgba_blender_normal(dstRow[dx], px, 255);
              if (sx < minX)
                minX = sx;
              if (sy < minY)
                minY = sy;
              if (sx > maxX)
                maxX = sx;
              if (sy > maxY)
                maxY = sy;
            }
          }
        }
      }

      writeImageToRgbaBytes(rawImg.get(), binaryOut);
      std::ostringstream os;
      os << "{"
         << "\"spriteWidth\":" << sprW << ","
         << "\"spriteHeight\":" << sprH << ","
         << "\"frame\":" << int(frame) << ","
         << "\"layerPath\":\"" << escapeWorkshopJsonString(target->fullPath()) << "\","
         << "\"visible\":" << (target->isVisible() ? "true" : "false") << ","
         << "\"effectiveVisible\":" << (target->isVisibleHierarchy() ? "true" : "false") << ","
         << "\"rect\":{\"x\":" << crop.x << ",\"y\":" << crop.y << ",\"width\":" << crop.w << ",\"height\":" << crop.h
         << "},"
         << "\"opaqueCount\":" << opaqueCount << ","
         << "\"opaqueBounds\":";
      if (maxX >= minX)
      {
        os << "{\"x\":" << minX << ",\"y\":" << minY << ",\"width\":" << (maxX - minX + 1)
           << ",\"height\":" << (maxY - minY + 1) << "}";
      }
      else
      {
        os << "null";
      }
      os << ",\"palette\":";
      appendPaletteJson(os, pal);
      os << "}";
      responseJson = os.str();
    }
    else if (mode == "validate-groups")
    {
      std::vector<std::string> groupNames = {"Interior outlines", "Exterior outlines"};
      if (q.contains("outlineGroups") && q["outlineGroups"].isArray() && !q["outlineGroups"].array().empty())
      {
        groupNames.clear();
        for (auto& g : q["outlineGroups"].array())
          if (g.isString())
            groupNames.push_back(g.string());
      }

      const bool checkForbiddenIndex0OnFirstGroup =
          !(q.contains("checkInteriorForbiddenIndex0") && q["checkInteriorForbiddenIndex0"].isBoolean() &&
            !bool(q["checkInteriorForbiddenIndex0"]));
      const doc::color_t palColor0 = (pal && pal->size() > 0) ? pal->getEntry(0) : 0;

      std::unordered_set<uint32_t> paletteSet;
      if (pal)
      {
        for (int i = 0; i < pal->size(); ++i)
          paletteSet.insert(pal->getEntry(i));
      }

      // Check outline groups mutual exclusivity and collect ownership map
      const size_t totalPx = size_t(sprW) * size_t(sprH);
      std::vector<int32_t> ownerByPixel(totalPx, -1);
      std::vector<const doc::Layer*> outlineLayers;
      struct GroupStat
      {
        std::string name;
        bool found = false;
        bool visible = false;
        int layerCount = 0;
        int opaquePixels = 0;
      };
      std::vector<GroupStat> groupStats;

      struct OverlapSample
      {
        int x, y;
        std::string layerA, layerB;
      };
      std::vector<OverlapSample> overlapSamples;
      int overlapCount = 0;

      struct ForbiddenSample
      {
        int x, y;
        std::string layerPath;
      };
      std::vector<ForbiddenSample> forbiddenSamples;
      int forbiddenCount = 0;

      std::unordered_set<const doc::Layer*> excludedFromBacking;
      for (size_t gi = 0; gi < groupNames.size(); ++gi)
      {
        GroupStat gs;
        gs.name = groupNames[gi];
        const doc::Layer* gLayer = sprite->findLayerByPath(gs.name);
        if (gLayer && gLayer->isFolder())
        {
          gs.found = true;
          gs.visible = gLayer->isVisibleHierarchy();
          excludedFromBacking.insert(gLayer);
          const auto* folder = static_cast<const doc::LayerFolder*>(gLayer);
          std::vector<doc::Layer*> all;
          sprite->getLayersList(all);
          for (const doc::Layer* child : all)
          {
            if (!child->isImage() || !child->hasAncestor(folder))
              continue;
            ++gs.layerCount;
            excludedFromBacking.insert(child);
            if (!child->isVisible())
              continue;
            const int32_t ownerId = int32_t(outlineLayers.size());
            outlineLayers.push_back(child);
            const auto cel = child->cel(frame);
            if (!cel || !cel->image())
              continue;
            const doc::Image* img = cel->image();
            for (int cy = 0; cy < img->height(); ++cy)
            {
              const int sy = cel->y() + cy;
              if (sy < 0 || sy >= sprH)
                continue;
              for (int cx = 0; cx < img->width(); ++cx)
              {
                const int sx = cel->x() + cx;
                if (sx < 0 || sx >= sprW)
                  continue;
                const doc::color_t px = sampleCelAsRgba(sprite, pal, cel.get(), sx, sy);
                if (doc::rgba_geta(px) == 0)
                  continue;
                ++gs.opaquePixels;
                const size_t k = size_t(sy) * size_t(sprW) + size_t(sx);
                if (ownerByPixel[k] >= 0)
                {
                  ++overlapCount;
                  if (overlapSamples.size() < 32)
                  {
                    overlapSamples.push_back(
                        OverlapSample{sx, sy, outlineLayers[ownerByPixel[k]]->fullPath(), child->fullPath()});
                  }
                }
                else
                {
                  ownerByPixel[k] = ownerId;
                }
                if (gi == 0 && checkForbiddenIndex0OnFirstGroup && pal && pal->size() > 0 && px == palColor0)
                {
                  ++forbiddenCount;
                  if (forbiddenSamples.size() < 32)
                    forbiddenSamples.push_back(ForbiddenSample{sx, sy, child->fullPath()});
                }
              }
            }
          }
        }
        groupStats.push_back(std::move(gs));
      }

      // Exclude background/paper layers when checking backing flats
      WorkshopVisibilityTable backingVis;
      std::vector<doc::Layer*> allLayers;
      sprite->getLayersList(allLayers);
      for (const doc::Layer* l : allLayers)
        backingVis.localVis[l] = (excludedFromBacking.count(l) == 0) ? l->isVisible() : false;

      if (q.contains("backgroundLayers") && q["backgroundLayers"].isArray())
      {
        for (auto& sel : q["backgroundLayers"].array())
        {
          const doc::Layer* bg = findConstWorkshopLayer(sprite, sel);
          if (bg)
            backingVis.localVis[bg] = false;
        }
      }
      else
      {
        // Default: exclude "Paper" or bottom-most root layer so backing flats must cover outlines on their own.
        if (const doc::Layer* paper = sprite->findLayerByPath("Paper"))
          backingVis.localVis[paper] = false;
        else if (const doc::Layer* firstRoot = sprite->folder()->getFirstLayer())
          backingVis.localVis[firstRoot] = false;
      }

      std::unique_ptr<doc::Image> backingImg(doc::Image::create(doc::IMAGE_RGB, sprW, sprH));
      backingImg->clear(0);
      const LayerPatchMap emptyPatches;
      const LayerRecolorMap emptyRecolors;
      compositeFilteredNode(sprite, sprite->folder(), frame, gfx::Rect(0, 0, sprW, sprH), backingVis, emptyPatches,
                            emptyRecolors, false, backingImg.get());

      struct UncoveredSample
      {
        int x, y;
        std::string layerPath;
        int backingAlpha;
      };
      std::vector<UncoveredSample> uncoveredSamples;
      int uncoveredCount = 0;
      for (int y = 0; y < sprH; ++y)
      {
        const auto* bRow = reinterpret_cast<const uint32_t*>(backingImg->getPixelAddress(0, y));
        for (int x = 0; x < sprW; ++x)
        {
          const int32_t owner = ownerByPixel[size_t(y) * size_t(sprW) + size_t(x)];
          if (owner < 0)
            continue;
          const int ba = doc::rgba_geta(bRow[x]);
          if (ba < 255)
          {
            ++uncoveredCount;
            if (uncoveredSamples.size() < 32)
              uncoveredSamples.push_back(UncoveredSample{x, y, outlineLayers[owner]->fullPath(), ba});
          }
        }
      }

      // Check exact palette membership across visible image layers
      struct OffPaletteSample
      {
        int x, y;
        std::string layerPath;
        doc::color_t color;
      };
      std::vector<OffPaletteSample> offPalSamples;
      int offPaletteCount = 0;
      if (!paletteSet.empty())
      {
        for (const doc::Layer* l : allLayers)
        {
          if (!l->isImage() || !l->isVisibleHierarchy())
            continue;
          const auto cel = l->cel(frame);
          if (!cel || !cel->image())
            continue;
          const doc::Image* img = cel->image();
          for (int cy = 0; cy < img->height(); ++cy)
          {
            const int sy = cel->y() + cy;
            if (sy < 0 || sy >= sprH)
              continue;
            for (int cx = 0; cx < img->width(); ++cx)
            {
              const int sx = cel->x() + cx;
              if (sx < 0 || sx >= sprW)
                continue;
              const doc::color_t px = sampleCelAsRgba(sprite, pal, cel.get(), sx, sy);
              if (doc::rgba_geta(px) == 0)
                continue;
              if (paletteSet.find(px) == paletteSet.end())
              {
                ++offPaletteCount;
                if (offPalSamples.size() < 32)
                  offPalSamples.push_back(OffPaletteSample{sx, sy, l->fullPath(), px});
              }
            }
          }
        }
      }

      std::ostringstream os;
      os << "{"
         << "\"spriteWidth\":" << sprW << ","
         << "\"spriteHeight\":" << sprH << ","
         << "\"paletteSize\":" << (pal ? pal->size() : 0) << ","
         << "\"offPalettePixelCount\":" << offPaletteCount << ","
         << "\"outlineOverlapCount\":" << overlapCount << ","
         << "\"interiorForbiddenColor0Count\":" << forbiddenCount << ","
         << "\"uncoveredOutlinePixelCount\":" << uncoveredCount << ","
         << "\"valid\":"
         << ((offPaletteCount == 0 && overlapCount == 0 && forbiddenCount == 0 && uncoveredCount == 0) ? "true"
                                                                                                       : "false")
         << ",\"groups\":[";
      for (size_t i = 0; i < groupStats.size(); ++i)
      {
        if (i > 0)
          os << ",";
        const auto& gs = groupStats[i];
        os << "{\"name\":\"" << escapeWorkshopJsonString(gs.name) << "\","
           << "\"found\":" << (gs.found ? "true" : "false") << ","
           << "\"visible\":" << (gs.visible ? "true" : "false") << ","
           << "\"layerCount\":" << gs.layerCount << ","
           << "\"opaquePixels\":" << gs.opaquePixels << "}";
      }
      os << "],\"overlapSamples\":[";
      for (size_t i = 0; i < overlapSamples.size(); ++i)
      {
        if (i > 0)
          os << ",";
        os << "{\"x\":" << overlapSamples[i].x << ",\"y\":" << overlapSamples[i].y << ",\"layerA\":\""
           << escapeWorkshopJsonString(overlapSamples[i].layerA) << "\",\"layerB\":\""
           << escapeWorkshopJsonString(overlapSamples[i].layerB) << "\"}";
      }
      os << "],\"forbiddenSamples\":[";
      for (size_t i = 0; i < forbiddenSamples.size(); ++i)
      {
        if (i > 0)
          os << ",";
        os << "{\"x\":" << forbiddenSamples[i].x << ",\"y\":" << forbiddenSamples[i].y << ",\"layerPath\":\""
           << escapeWorkshopJsonString(forbiddenSamples[i].layerPath) << "\"}";
      }
      os << "],\"uncoveredSamples\":[";
      for (size_t i = 0; i < uncoveredSamples.size(); ++i)
      {
        if (i > 0)
          os << ",";
        os << "{\"x\":" << uncoveredSamples[i].x << ",\"y\":" << uncoveredSamples[i].y << ",\"layerPath\":\""
           << escapeWorkshopJsonString(uncoveredSamples[i].layerPath)
           << "\",\"backingAlpha\":" << uncoveredSamples[i].backingAlpha << "}";
      }
      os << "],\"offPaletteSamples\":[";
      for (size_t i = 0; i < offPalSamples.size(); ++i)
      {
        if (i > 0)
          os << ",";
        const doc::color_t c = offPalSamples[i].color;
        os << "{\"x\":" << offPalSamples[i].x << ",\"y\":" << offPalSamples[i].y << ",\"layerPath\":\""
           << escapeWorkshopJsonString(offPalSamples[i].layerPath) << "\",\"rgba\":[" << int(doc::rgba_getr(c)) << ","
           << int(doc::rgba_getg(c)) << "," << int(doc::rgba_getb(c)) << "," << int(doc::rgba_geta(c)) << "]}";
      }
      os << "]}";
      responseJson = os.str();
    }
    else if (mode == "snapshot-save")
    {
      const std::string snapName =
          (q.contains("name") && q["name"].isString() && !q["name"].string().empty()) ? q["name"].string() : "default";
      const std::string fullKey = scope + snapName;
      if (g_workshopSnapshots.find(fullKey) == g_workshopSnapshots.end())
      {
        size_t scopeCount = 0;
        auto oldestInScope = g_workshopSnapshots.end();
        for (auto it = g_workshopSnapshots.begin(); it != g_workshopSnapshots.end(); ++it)
        {
          if (it->first.rfind(scope, 0) == 0)
          {
            if (oldestInScope == g_workshopSnapshots.end())
              oldestInScope = it;
            ++scopeCount;
          }
        }
        if (scopeCount >= 8 && oldestInScope != g_workshopSnapshots.end())
          g_workshopSnapshots.erase(oldestInScope);
        else if (g_workshopSnapshots.size() >= 64)
          g_workshopSnapshots.erase(g_workshopSnapshots.begin());
      }

      WorkshopDocumentSnapshot snap;
      snap.width = sprW;
      snap.height = sprH;
      snap.frame = frame;
      if (pal)
      {
        snap.paletteEntries.resize(size_t(pal->size()));
        for (int pi = 0; pi < pal->size(); ++pi)
          snap.paletteEntries[size_t(pi)] = pal->getEntry(pi);
      }
      snap.composite.reset(doc::Image::create(doc::IMAGE_RGB, sprW, sprH));
      snap.composite->clear(0);
      const WorkshopVisibilityTable vis = buildWorkshopVisibilityTable(sprite, q);
      const LayerPatchMap emptyPatches;
      const LayerRecolorMap emptyRecolors;
      compositeFilteredNode(sprite, sprite->folder(), frame, gfx::Rect(0, 0, sprW, sprH), vis, emptyPatches,
                            emptyRecolors, false, snap.composite.get());

      std::vector<doc::Layer*> all;
      sprite->getLayersList(all);
      for (const doc::Layer* l : all)
      {
        if (!l->isImage())
          continue;
        WorkshopLayerSnapshot ls;
        ls.path = l->fullPath();
        ls.background = l->isBackground();
        if (const auto cel = l->cel(frame); cel && cel->image())
        {
          ls.celX = cel->x();
          ls.celY = cel->y();
          ls.opacity = cel->opacity();
          ls.image.reset(doc::Image::createCopy(cel->image()));
        }
        snap.layersByPath[ls.path] = std::move(ls);
      }
      const size_t layerSnapCount = snap.layersByPath.size();
      g_workshopSnapshots[scope + snapName] = std::move(snap);

      std::ostringstream os;
      os << "{\"saved\":true,\"name\":\"" << escapeWorkshopJsonString(snapName) << "\",\"width\":" << sprW
         << ",\"height\":" << sprH << ",\"frame\":" << int(frame) << ",\"layerCount\":" << layerSnapCount << "}";
      responseJson = os.str();
    }
    else if (mode == "snapshot-compare")
    {
      const std::string snapName =
          (q.contains("name") && q["name"].isString() && !q["name"].string().empty()) ? q["name"].string() : "default";
      auto sit = g_workshopSnapshots.find(scope + snapName);
      if (sit == g_workshopSnapshots.end())
        throw std::runtime_error("Snapshot not found: " + snapName + " (save a snapshot first).");
      const WorkshopDocumentSnapshot& baseSnap = sit->second;
      if (baseSnap.width != sprW || baseSnap.height != sprH)
        throw std::runtime_error("Sprite dimensions changed since snapshot '" + snapName + "'.");

      std::unique_ptr<doc::Image> nowComp(doc::Image::create(doc::IMAGE_RGB, sprW, sprH));
      nowComp->clear(0);
      const WorkshopVisibilityTable vis = buildWorkshopVisibilityTable(sprite, q);
      const LayerPatchMap emptyPatches;
      const LayerRecolorMap emptyRecolors;
      compositeFilteredNode(sprite, sprite->folder(), frame, gfx::Rect(0, 0, sprW, sprH), vis, emptyPatches,
                            emptyRecolors, false, nowComp.get());

      int changedCompPixels = 0;
      int minX = sprW, minY = sprH, maxX = -1, maxY = -1;
      for (int y = 0; y < sprH; ++y)
      {
        const auto* rowA = reinterpret_cast<const uint32_t*>(baseSnap.composite->getPixelAddress(0, y));
        const auto* rowB = reinterpret_cast<const uint32_t*>(nowComp->getPixelAddress(0, y));
        for (int x = 0; x < sprW; ++x)
        {
          if (rowA[x] != rowB[x])
          {
            ++changedCompPixels;
            if (x < minX)
              minX = x;
            if (y < minY)
              minY = y;
            if (x > maxX)
              maxX = x;
            if (y > maxY)
              maxY = y;
          }
        }
      }

      struct LayerDiffInfo
      {
        int index = -1;
        std::string path;
        int changedPixels = 0;
        gfx::Rect bounds;
      };
      bool samePalette = pal && size_t(pal->size()) == baseSnap.paletteEntries.size();
      for (int i = 0; samePalette && i < pal->size(); ++i)
        samePalette = pal->getEntry(i) == baseSnap.paletteEntries[i];

      std::vector<LayerDiffInfo> layerDiffs;
      std::vector<doc::Layer*> all;
      sprite->getLayersList(all);
      for (size_t li = 0; li < all.size(); ++li)
      {
        const doc::Layer* l = all[li];
        if (!l->isImage())
          continue;
        const std::string path = l->fullPath();
        const auto bit = baseSnap.layersByPath.find(path);
        const WorkshopLayerSnapshot* oldLs = (bit != baseSnap.layersByPath.end()) ? &bit->second : nullptr;
        const auto nowCel = l->cel(frame);

        int lChanged = 0;
        int lx0 = sprW, ly0 = sprH, lx1 = -1, ly1 = -1;
        // Outside both cels the samples are transparent. Use a union of
        // rectangles so a translation does not scan the intervening canvas.
        const auto* before = oldLs ? oldLs->image.get() : nullptr;
        const auto* after = nowCel ? nowCel->image() : nullptr;
        gfx::Region affected;
        if (before)
          affected |= gfx::Region(gfx::Rect(oldLs->celX, oldLs->celY, before->width(), before->height()));
        if (after)
          affected |= gfx::Region(nowCel->bounds());
        affected &= gfx::Region(gfx::Rect(0, 0, sprW, sprH));

        // Raw equality proves RGBA equality only with matching geometry
        // and color interpretation. Different slots can still look equal.
        const bool comparable =
            before && after && before->pixelFormat() == after->pixelFormat() && before->width() == after->width() &&
            before->height() == after->height() && oldLs->celX == nowCel->x() && oldLs->celY == nowCel->y() &&
            (before->pixelFormat() == doc::IMAGE_RGB || before->pixelFormat() == doc::IMAGE_GRAYSCALE ||
             (before->pixelFormat() == doc::IMAGE_INDEXED && samePalette && oldLs->background == l->isBackground() &&
              before->maskColor() == after->maskColor()));
        for (const auto& rect : affected)
        {
          for (int y = rect.y; y < rect.y2(); ++y)
          {
            if (comparable)
            {
              const int row = y - oldLs->celY;
              const int col = rect.x - oldLs->celX;
              if (std::memcmp(before->getPixelAddress(col, row), after->getPixelAddress(col, row),
                              before->getRowStrideSize(rect.w)) == 0)
                continue;
            }
            for (int x = rect.x; x < rect.x2(); ++x)
            {
              const doc::color_t oldPx = (oldLs && oldLs->image)
                                             ? sampleImageAsRgba(pal, &baseSnap.paletteEntries, oldLs->image.get(),
                                                                 oldLs->celX, oldLs->celY, x, y, oldLs->background)
                                             : 0;
              const doc::color_t newPx = nowCel ? sampleCelAsRgba(sprite, pal, nowCel.get(), x, y) : 0;
              if (oldPx != newPx)
              {
                ++lChanged;
                if (x < lx0)
                  lx0 = x;
                if (y < ly0)
                  ly0 = y;
                if (x > lx1)
                  lx1 = x;
                if (y > ly1)
                  ly1 = y;
              }
            }
          }
        }
        if (lChanged > 0)
        {
          layerDiffs.push_back(
              LayerDiffInfo{int(li), path, lChanged, gfx::Rect(lx0, ly0, lx1 - lx0 + 1, ly1 - ly0 + 1)});
        }
      }

      const int pad =
          q.contains("padding") && q["padding"].isNumber() ? std::max(0, static_cast<int>(q["padding"])) : 12;
      gfx::Rect sheetRect;
      if (q.contains("x") && q["x"].isNumber() && q.contains("width") && q["width"].isNumber())
      {
        sheetRect = parseClampedRect(q);
      }
      else if (maxX >= minX)
      {
        sheetRect = gfx::Rect(minX - pad, minY - pad, (maxX - minX + 1) + pad * 2, (maxY - minY + 1) + pad * 2)
                        .createIntersection(gfx::Rect(0, 0, sprW, sprH));
      }

      if (!sheetRect.isEmpty())
      {
        std::unique_ptr<doc::Image> beforeCrop(doc::Image::create(doc::IMAGE_RGB, sheetRect.w, sheetRect.h));
        std::unique_ptr<doc::Image> afterCrop(doc::Image::create(doc::IMAGE_RGB, sheetRect.w, sheetRect.h));
        for (int dy = 0; dy < sheetRect.h; ++dy)
        {
          const auto* rA =
              reinterpret_cast<const uint32_t*>(baseSnap.composite->getPixelAddress(sheetRect.x, sheetRect.y + dy));
          const auto* rB = reinterpret_cast<const uint32_t*>(nowComp->getPixelAddress(sheetRect.x, sheetRect.y + dy));
          std::memcpy(beforeCrop->getPixelAddress(0, dy), rA, size_t(sheetRect.w) * 4);
          std::memcpy(afterCrop->getPixelAddress(0, dy), rB, size_t(sheetRect.w) * 4);
        }
        const size_t oneBytes = size_t(sheetRect.w) * size_t(sheetRect.h) * 4;
        binaryOut.resize(oneBytes * 2);
        writeImageToRgbaBytes(beforeCrop.get(), binaryOut, 0);
        writeImageToRgbaBytes(afterCrop.get(), binaryOut, oneBytes);
      }

      std::ostringstream os;
      os << "{"
         << "\"name\":\"" << escapeWorkshopJsonString(snapName) << "\","
         << "\"spriteWidth\":" << sprW << ","
         << "\"spriteHeight\":" << sprH << ","
         << "\"changedCompositePixels\":" << changedCompPixels << ","
         << "\"changedCompositeBounds\":";
      if (maxX >= minX)
      {
        os << "{\"x\":" << minX << ",\"y\":" << minY << ",\"width\":" << (maxX - minX + 1)
           << ",\"height\":" << (maxY - minY + 1) << "}";
      }
      else
      {
        os << "null";
      }
      os << ",\"cropRect\":";
      if (!sheetRect.isEmpty())
      {
        os << "{\"x\":" << sheetRect.x << ",\"y\":" << sheetRect.y << ",\"width\":" << sheetRect.w
           << ",\"height\":" << sheetRect.h << "}";
      }
      else
      {
        os << "null";
      }
      os << ",\"perLayerChanges\":[";
      for (size_t i = 0; i < layerDiffs.size(); ++i)
      {
        if (i > 0)
          os << ",";
        const auto& ld = layerDiffs[i];
        os << "{\"index\":" << ld.index << ",\"layerPath\":\"" << escapeWorkshopJsonString(ld.path)
           << "\",\"changedPixels\":" << ld.changedPixels << ",\"bounds\":{\"x\":" << ld.bounds.x
           << ",\"y\":" << ld.bounds.y << ",\"width\":" << ld.bounds.w << ",\"height\":" << ld.bounds.h << "}}";
      }
      os << "]}";
      responseJson = os.str();
    }
    else
    {
      throw std::runtime_error("Unknown inspect-document mode: " + mode);
    }
  }

  return {std::move(responseJson), std::move(binaryOut)};
}
} // namespace app
