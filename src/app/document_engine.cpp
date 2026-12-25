// Copyright (C) 2026 Veritaware
// SPDX-License-Identifier: GPL-2.0-or-later
#include "app/document_engine.h"
#include "app/document_peer.h"
#include "app/document_api.h"
#include "app/cmd_transaction.h"
#include "app/cmd/copy_region.h"
#include <charconv>
#include "doc/frame_tag.h"
#include "app/cmd/add_frame_tag.h"
#include "app/cmd/set_frame_tag_anidir.h"
#include "app/cmd/set_frame_tag_range.h"
#include "app/cmd/set_frame_tag_name.h"
#include "app/cmd/set_frame_tag_color.h"
#include "app/cmd/set_layer_opacity.h"

#include <algorithm>
#include "app/cmd/set_layer_name.h"
#include "app/cmd/set_layer_flags.h"
#include "app/context_access.h"
#include "app/document.h"
#include "app/transaction.h"
#include "app/util/expand_cel_canvas.h"
#include "doc/blend_mode.h"
#include "doc/blend_funcs.h"
#include "base/base64.h"
#include <zlib.h>
#include "doc/cel.h"
#include "doc/layer.h"
#include "doc/palette.h"
#include "doc/primitives.h"
#include "doc/sprite.h"
#include "render/render.h"
#include <limits>
#include <map>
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

// Numeric wire pixels contain only unsigned decimal fields. Read the
// buffered bytes directly to avoid per-field locale and line allocations
// on the UI worker. Reject overflow before narrowing to a coordinate.
static void readPaintPixel(std::streambuf& in, PaintPixel& pixel, bool mixed)
{
  auto c = in.sgetc();
  auto number = [&]<typename T>(T& value)
  {
    while (c == ' ' || c == '\t')
      c = in.snextc();
    if (c < '0' || c > '9')
      throw std::runtime_error("Malformed pixel entry.");
    uint64_t n = 0;
    do
    {
      n = n * 10 + (c - '0');
      if (n > std::numeric_limits<T>::max())
        throw std::runtime_error("Pixel value out of range.");
      c = in.snextc();
    } while (c >= '0' && c <= '9');
    value = n;
  };
  number(pixel.x);
  number(pixel.y);
  number(pixel.color);
  if (mixed)
  {
    int kind;
    number(kind);
    if (kind > 1)
      throw std::runtime_error("Invalid pixel color kind");
    pixel.paletteIndex = kind == 1;
  }
  while (c == ' ' || c == '\t' || c == '\r')
    c = in.snextc();
  if (c == '\n')
    in.sbumpc();
  else if (c != std::char_traits<char>::eof())
    throw std::runtime_error("Unexpected pixel data.");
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
  if (nativePixels || firstToken == "V2" || firstToken == "V4")
  {
    int batchCount = 0;
    if (!(input >> frame >> batchCount) || batchCount < 1 || batchCount > 64)
      throw std::runtime_error("Invalid paint transaction header.");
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
      for (auto& pixel : spec.pixels)
        readPaintPixel(*input.rdbuf(), pixel, firstToken == "V4");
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
// Structural changes are ordered by the document journal. Retain native inverse
// commands by journal revision so replay also reconstructs destructive undo.
// Recover the rejected inverse on independent, hidden layers. Keep current
// pixels outside the inverse, including the off-canvas part of an offset cel.
static void recoverLayers(DocumentApi& api, doc::Sprite* sprite, int revision, std::string body)
{
  std::replace(body.begin(), body.end(), '|', '\n');
  std::istringstream stream(body);
  const auto patch = readPaintRequest(stream);
  if (!patch.nativePixels || patch.frame < 0 || patch.frame >= sprite->totalFrames())
    throw std::runtime_error("Invalid recovery frame");
  std::map<int, std::vector<PaintPixel>> groups;
  for (const auto& batch : patch.batches)
  {
    auto& pixels = groups[batch.layerIndex];
    pixels.insert(pixels.end(), batch.pixels.begin(), batch.pixels.end());
  }

  std::vector<doc::Layer*> layers;
  sprite->getLayersList(layers);
  if (layers.size() + groups.size() > 65535)
    throw std::runtime_error("Too many recovery layers");
  int64_t remaining = 16 * 1024 * 1024;
  for (const auto& [index, pixels] : groups)
  {
    auto* source = dynamic_cast<doc::LayerImage*>(sprite->indexToLayer(doc::LayerIndex(index)));
    if (!source)
      throw std::runtime_error("Missing recovery source");
    auto current = source->cel(patch.frame);
    gfx::Rect bounds = current ? current->bounds() : gfx::Rect();
    for (const auto& pixel : pixels)
    {
      if (!sprite->bounds().contains(gfx::Point(pixel.x, pixel.y)))
        throw std::runtime_error("Invalid recovery pixel");
      bounds |= gfx::Rect(pixel.x, pixel.y, 1, 1);
    }
    remaining -= int64_t(bounds.w) * bounds.h;
    if (remaining < 0 || bounds.w > 65535 || bounds.h > 65535)
      throw std::runtime_error("Recovery exceeds image budget");

    doc::ImageRef image(doc::Image::create(sprite->pixelFormat(), bounds.w, bounds.h));
    image->setMaskColor(sprite->transparentColor());
    image->clear(sprite->transparentColor());
    if (current)
      doc::copy_image(image.get(), current->image(), current->x() - bounds.x, current->y() - bounds.y);
    for (const auto& pixel : pixels)
      put_pixel(image.get(), pixel.x - bounds.x, pixel.y - bounds.y,
                resolvePaintColor(sprite, source, patch.frame, pixel, true));

    auto layer = std::make_unique<doc::LayerImage>(sprite);
    layer->setName("Recovery " + std::to_string(revision) + " - Layer " + std::to_string(index));
    layer->setVisible(false);
    layer->setOpacity(source->opacity());
    layer->setBlendMode(source->blendMode());
    auto cel = std::make_shared<doc::Cel>(patch.frame, image);
    cel->setPosition(bounds.origin());
    if (current)
      cel->setOpacity(current->opacity());
    layer->addCel(cel);
    api.addLayer(sprite->folder(), layer.get(), sprite->folder()->getLastLayer());
    layer.release();
  }
}

// Lua runs only in the supervisor's isolated process. The native authority
// and every browser execute the same bounded, declarative transaction.
static void applyScript(doc::Sprite* sprite, DocumentApi& api, Transaction& tx, const std::string& body)
{
  std::istringstream stream(body);
  auto number = [&](int min, int max)
  {
    int n;
    if (!(stream >> n) || n < min || n > max)
      throw std::runtime_error("Invalid script operand");
    return n;
  };
  auto color = [&]()
  {
    uint64_t c;
    if (!(stream >> c) || c > UINT32_MAX)
      throw std::runtime_error("Invalid script color");
    return doc::color_t(c);
  };
  auto label = [&]()
  {
    std::string hex, text;
    if (!(stream >> hex) || hex.empty() || hex.size() > 510 || hex.size() % 2)
      throw std::runtime_error("Expected a name of 1-255 bytes");
    for (size_t i = 0; i < hex.size(); i += 2)
    {
      unsigned byte = 0;
      if (std::from_chars(hex.data() + i, hex.data() + i + 2, byte, 16).ptr != hex.data() + i + 2 || byte < 32 ||
          byte == 127)
        throw std::runtime_error("Invalid script name");
      text.push_back(char(byte));
    }
    return text;
  };
  std::vector<doc::Layer*> order;
  sprite->getLayersList(order);
  for (int i = 0; i < int(order.size()); ++i)
    order[i] = sprite->indexToLayer(doc::LayerIndex(i));
  auto layer = [&]() { return order[number(0, int(order.size()) - 1)]; };
  auto folder = [&]()
  {
    int p = number(-1, int(order.size()) - 1);
    auto* group = p < 0 ? sprite->folder() : dynamic_cast<doc::LayerFolder*>(order[p]);
    if (!group)
      throw std::runtime_error("Invalid script group");
    return group;
  };
  auto frame = [&]() { return number(0, sprite->totalFrames() - 1); };
  std::vector<doc::FrameTag*> tags(sprite->frameTags().begin(), sprite->frameTags().end());
  int64_t budget = 4194304;
  int ops = 0;
  std::string op;
  while (stream >> op)
  {
    if (++ops > 8192)
      throw std::runtime_error("Script transaction too large");
    if (op == "L" || op == "G")
    {
      auto* parent = folder();
      if (order.size() >= 65535 || parent->ancestorDepth() >= 64)
        throw std::runtime_error("Layer limit exceeded");
      std::unique_ptr<doc::Layer> item;
      if (op == "G")
        item = std::make_unique<doc::LayerFolder>(sprite);
      else
        item = std::make_unique<doc::LayerImage>(sprite);
      item->setName(label());
      api.addLayer(parent, item.get(), parent->getLastLayer());
      order.push_back(item.release());
    }
    else if (op == "R")
    {
      auto* item = layer();
      auto* parent = folder();
      if (item->parent() != parent)
      {
        if (!item->isMovable() || item == parent ||
            (item->isFolder() && parent->hasAncestor(static_cast<doc::LayerFolder*>(item))))
          throw std::runtime_error("Invalid script layer move");
        api.restackLayerAfter(item, parent, parent->getLastLayer());
      }
      const int visible = number(0, 1);
      const int opacity = number(0, 255);
      auto name = label();
      if (name != item->name())
        tx.execute(new cmd::SetLayerName(item, name));
      if (visible != item->isVisible())
        tx.execute(new cmd::SetLayerFlags(item, doc::LayerFlags(int(item->flags()) ^ int(doc::LayerFlags::Visible))));
      if (auto* image = dynamic_cast<doc::LayerImage*>(item))
      {
        if (opacity != image->opacity())
          tx.execute(new cmd::SetLayerOpacity(image, opacity));
      }
      else if (opacity != static_cast<doc::LayerFolder*>(item)->opacity())
        throw std::runtime_error("Group opacity changes are unavailable");
    }
    else if (op == "F")
    {
      if (sprite->totalFrames() >= 65535)
        throw std::runtime_error("Too many frames");
      api.addEmptyFrame(sprite, sprite->totalFrames());
    }
    else if (op == "D")
    {
      auto f = frame();
      api.setFrameDuration(sprite, f, number(1, 65535));
    }
    else if (op == "P")
    {
      auto f = frame();
      auto pal = sprite->palette(f)->clone();
      const int count = number(1, 256);
      pal->resize(count);
      for (int i = 0; i < count; ++i)
        pal->setEntry(i, color());
      api.setPalette(sprite, f, pal.get());
    }
    else if (op == "M")
    {
      if (sprite->pixelFormat() != doc::IMAGE_INDEXED)
        throw std::runtime_error("Expected indexed document");
      api.setSpriteTransparentColor(sprite, number(0, 255));
    }
    else if (op == "T")
    {
      int index = number(-1, int(tags.size()) - 1);
      int from = frame(), to = frame();
      if (from > to)
        throw std::runtime_error("Reversed tag range");
      int repeat = number(0, 65535);
      auto dir = doc::AniDir(number(0, 2));
      auto tint = color();
      auto name = label();
      if (index < 0)
      {
        auto tag = std::make_unique<doc::FrameTag>(from, to);
        tag->setName(name);
        tag->setRepeat(repeat);
        tag->setAniDir(dir);
        tag->setColor(tint);
        tx.execute(new cmd::AddFrameTag(sprite, tag.get()));
        tag.release();
      }
      else
      {
        auto* tag = tags[index];
        if (tag->repeat() != repeat)
          throw std::runtime_error("Cannot change an existing repeat count");
        if (tag->fromFrame() != from || tag->toFrame() != to)
          tx.execute(new cmd::SetFrameTagRange(tag, from, to));
        if (tag->name() != name)
          tx.execute(new cmd::SetFrameTagName(tag, name));
        if (tag->aniDir() != dir)
          tx.execute(new cmd::SetFrameTagAniDir(tag, dir));
        if (tag->color() != tint)
          tx.execute(new cmd::SetFrameTagColor(tag, tint));
      }
    }
    else if (op == "I")
    {
      // A single compressed, straight-alpha RGBA plane. The authority and
      // WASM peers perform identical native blending, including indexed lookup.
      auto* target = dynamic_cast<doc::LayerImage*>(layer());
      if (!target || !target->isEditableHierarchy() || target->isBackground())
        throw std::runtime_error("Import requires an editable non-background image layer");
      const int f = frame();
      auto cel = target->cel(f);
      if (cel && cel->links())
        throw std::runtime_error("Unlink the target cel before importing");
      const int x = number(-32768, 32767), y = number(-32768, 32767);
      const int w = number(1, 65535), h = number(1, 65535);
      const bool overlay = number(0, 1);
      const int visible = number(-1, 1), opacity = number(-1, 255);
      gfx::Rect bounds(x, y, w, h);
      if (overlay && cel)
        bounds |= cel->bounds();
      if (bounds.w > 65535 || bounds.h > 65535 || (budget -= int64_t(bounds.w) * bounds.h) < 0)
        throw std::runtime_error("Import exceeds cel size limit");
      std::string encoded;
      if (!(stream >> encoded) || encoded.size() > (24u << 20))
        throw std::runtime_error("Invalid import data");
      base::buffer compressed;
      base::decode_base64(encoded, compressed);
      base::buffer pixels(size_t(w) * h * 4);
      uLongf size = pixels.size();
      if (compressed.empty() || uncompress(pixels.data(), &size, compressed.data(), compressed.size()) != Z_OK ||
          size != pixels.size())
        throw std::runtime_error("Invalid compressed RGBA plane");

      const bool indexed = sprite->pixelFormat() == doc::IMAGE_INDEXED;
      if (!indexed && sprite->pixelFormat() != doc::IMAGE_RGB)
        throw std::runtime_error("Import requires an RGB or indexed sprite");
      const auto mask = indexed ? doc::color_t(sprite->transparentColor()) : doc::color_t(0);
      auto* palette = sprite->palette(f);
      doc::ImageRef image(doc::Image::create(sprite->pixelFormat(), bounds.w, bounds.h));
      image->setMaskColor(mask);
      clear_image(image.get(), mask);
      if (overlay && cel)
        copy_image(image.get(), cel->image(), cel->x() - bounds.x, cel->y() - bounds.y);
      for (int row = 0; row < h; ++row)
        for (int col = 0; col < w; ++col)
        {
          const auto* p = pixels.data() + 4 * (row * w + col);
          if (overlay && !p[3])
            continue;
          const int dx = x + col - bounds.x, dy = y + row - bounds.y;
          auto color = doc::rgba(p[0], p[1], p[2], p[3]);
          if (overlay && p[3] < 255)
          {
            auto old = get_pixel(image.get(), dx, dy);
            if (indexed)
            {
              if (old != mask && old >= unsigned(palette->size()))
                throw std::runtime_error("Existing pixel outside palette");
              old = old == mask ? 0 : palette->getEntry(old);
            }
            color = doc::rgba_blender_normal(old, color, 255);
          }
          if (indexed)
            color = resolvePaintColor(sprite, target, f, PaintPixel{dx, dy, color});
          put_pixel(image.get(), dx, dy, color);
        }
      if (cel)
      {
        api.replaceImage(sprite, cel->imageRef(), image);
        api.setCelPosition(sprite, cel, bounds.x, bounds.y);
      }
      else
      {
        auto created = std::make_shared<doc::Cel>(f, image);
        created->setPosition(bounds.x, bounds.y);
        api.addCel(target, created);
      }
      if (visible >= 0 && visible != target->isVisible())
        tx.execute(
            new cmd::SetLayerFlags(target, doc::LayerFlags(int(target->flags()) ^ int(doc::LayerFlags::Visible))));
      if (opacity >= 0 && opacity != target->opacity())
        tx.execute(new cmd::SetLayerOpacity(target, opacity));
    }
    else if (op == "C")
    {
      auto* target = dynamic_cast<doc::LayerImage*>(layer());
      if (!target || !target->isEditableHierarchy())
        throw std::runtime_error("Invalid or locked script layer");
      int f = frame();
      int x = number(-32768, 32767), y = number(-32768, 32767);
      int w = number(1, 65535), h = number(1, 65535), opacity = number(0, 255);
      if ((budget -= int64_t(w) * h) < 0)
        throw std::runtime_error("Script image budget exceeded");
      if (target->isBackground() && (x || y || w != sprite->width() || h != sprite->height()))
        throw std::runtime_error("Invalid background bounds");
      doc::ImageRef image(doc::Image::create(sprite->pixelFormat(), w, h));
      image->setMaskColor(sprite->transparentColor());
      for (int i = 0; i < w * h;)
      {
        int n = number(1, w * h - i);
        auto c = color();
        if (sprite->pixelFormat() == doc::IMAGE_INDEXED && c >= unsigned(sprite->palette(f)->size()))
          throw std::runtime_error("Script pixel outside palette");
        for (int stop = i + n; i < stop; ++i)
          put_pixel(image.get(), i % w, i / w, c);
      }
      if (auto cel = target->cel(f))
      {
        if (cel->links())
          throw std::runtime_error("Unlink the target cel before editing via script");
        api.replaceImage(sprite, cel->imageRef(), image);
        api.setCelPosition(sprite, cel, x, y);
        if (cel->opacity() != opacity)
        {
          if (!sprite->supportAlpha())
            throw std::runtime_error("Cannot change cel opacity on a sprite without alpha");
          api.setCelOpacity(sprite, cel, opacity);
        }
      }
      else
      {
        auto created = std::make_shared<doc::Cel>(f, image);
        created->setPosition(x, y);
        created->setOpacity(opacity);
        api.addCel(target, created);
      }
    }
    else
      throw std::runtime_error("Unknown script command");
  }
  if (!ops)
    throw std::runtime_error("Empty script transaction");
}

std::string DocumentEngine::structure(std::istream& input, bool journaled, int* localFrame)
{
  std::string version, op, name;
  int revision, index, parentIndex, afterIndex, visible, editable, collapsed;
  if (!(input >> version >> revision >> op >> index >> parentIndex >> afterIndex >> visible >> editable >> collapsed) ||
      version != "S1" || revision <= 0 || ExpandCelCanvas::busy())
    throw std::runtime_error("Invalid structural operation");
  input.get();
  std::getline(input, name);
  auto* doc = m_ctx.activeDocument();
  if (!doc)
    throw std::runtime_error("No active document");
  ContextWriter writer(&m_ctx, 0);
  auto* sprite = writer.sprite();
  std::vector<doc::Layer*> layers;
  sprite->getLayersList(layers);
  std::unordered_map<doc::ObjectId, int> previous;
  for (auto* layer : layers)
    previous[layer->id()] = int(sprite->layerToIndex(layer));

  auto resolve = [&](int i) -> doc::Layer*
  {
    auto* layer = sprite->indexToLayer(doc::LayerIndex(i));
    if (!layer)
      throw std::runtime_error("Missing layer");
    return layer;
  };
  if (op == "undo" || op == "redo")
  {
    if (!journaled)
      throw std::runtime_error("Use local undo history");
    auto& command = m_structures.at(index);
    if (op == "undo")
      command->undo();
    else
      command->redo();
  }
  else
  {
    if (m_structures.contains(revision))
      throw std::runtime_error("Repeated structure revision");
    Transaction tx(&m_ctx, "Document structure", journaled ? DoesntModifyDocument : ModifyDocument);
    DocumentApi api(doc, tx);
    if (op == "script" && journaled)
      applyScript(sprite, api, tx, name);
    else if (op == "recover" && journaled)
      recoverLayers(api, sprite, revision, name);
    else if (op == "insert-frame" || op == "delete-frame" || op == "move-frame")
    {
      const int count = sprite->totalFrames();
      if (index < 0 || index > count || (index == count && op != "insert-frame"))
        throw std::runtime_error("Invalid frame");
      if (op == "insert-frame" && count < 65535)
        api.addEmptyFrame(sprite, index);
      else if (op == "delete-frame" && count > 1)
        api.removeFrame(sprite, index);
      else if (op == "move-frame" && afterIndex >= 0 && afterIndex < count && index != afterIndex)
        api.moveFrame(sprite, index, afterIndex + (index < afterIndex));
      else
        throw std::runtime_error("Invalid frame change");
    }
    else if (op == "add-layer" || op == "add-group" || op == "move-layer")
    {
      auto* parent = parentIndex == -1 ? sprite->folder() : dynamic_cast<doc::LayerFolder*>(resolve(parentIndex));
      auto* after = afterIndex == -1 ? nullptr : resolve(afterIndex);
      if (!parent || (after && after->parent() != parent) ||
          (!after && parent == sprite->folder() && sprite->backgroundLayer()))
        throw std::runtime_error("Invalid stack position");
      if (op == "move-layer")
      {
        auto* layer = resolve(index);
        if (!layer->isMovable() || layer == parent || layer == after ||
            (layer->isFolder() && parent->hasAncestor(static_cast<doc::LayerFolder*>(layer))))
          throw std::runtime_error("Invalid layer move");
        api.restackLayerAfter(layer, parent, after);
      }
      else
      {
        if (name.empty() || layers.size() >= 65535)
          throw std::runtime_error("Invalid new layer");
        std::unique_ptr<doc::Layer> layer;
        if (op == "add-group")
          layer = std::make_unique<doc::LayerFolder>(sprite);
        else
          layer = std::make_unique<doc::LayerImage>(sprite);
        layer->setName(name);
        api.addLayer(parent, layer.get(), after);
        layer.release();
      }
    }
    else
    {
      auto* layer = resolve(index);
      if (op == "rename-layer" && !name.empty())
        tx.execute(new cmd::SetLayerName(layer, name));
      else if (op == "delete-layer")
      {
        bool remaining = false;
        for (auto* other : layers)
          if (other->isImage() && other != layer &&
              (!layer->isFolder() || !other->hasAncestor(static_cast<doc::LayerFolder*>(layer))))
            remaining = true;
        if (!remaining)
          throw std::runtime_error("Cannot remove the last image layer");
        api.removeLayer(layer);
      }
      else if (op == "flags")
      {
        int flags = int(layer->flags());
        auto set = [&](doc::LayerFlags flag, int value)
        {
          if (value != -1)
            flags = value ? flags | int(flag) : flags & ~int(flag);
        };
        set(doc::LayerFlags::Visible, visible);
        set(doc::LayerFlags::Editable, editable);
        if (layer->isFolder())
          set(doc::LayerFlags::Collapsed, collapsed);
        tx.execute(new cmd::SetLayerFlags(layer, doc::LayerFlags(flags)));
      }
      else
        throw std::runtime_error("Unknown layer change");
    }
    if (journaled)
      m_structures.emplace(revision, tx.takeReplicaCommands());
    else
      tx.commit();
  }
  if (localFrame && journaled)
  {
    // A move issues native remove/add notifications. Preserve the peer's
    // logical frame, including when another author undoes or redoes the move.
    if (op == "move-frame")
      m_frameMoves.emplace(revision, std::pair{index, afterIndex});
    const auto it = m_frameMoves.find(op == "undo" || op == "redo" ? index : revision);
    if (it != m_frameMoves.end())
    {
      auto [from, to] = it->second;
      if (op == "undo")
        std::swap(from, to);
      if (*localFrame == from)
        *localFrame = to;
      else if (from < *localFrame && *localFrame <= to)
        --*localFrame;
      else if (to <= *localFrame && *localFrame < from)
        ++*localFrame;
    }
    else
      *localFrame = -1; // Inserts and removals are handled by DocumentView.
  }
  doc->notifyGeneralUpdate();
  layers.clear();
  sprite->getLayersList(layers);
  std::ostringstream out;
  out << "[";
  for (int i = 0; i < int(layers.size()); ++i)
  {
    const auto id = resolve(i)->id();
    if (i)
      out << ",";
    out << (previous.contains(id) ? previous.at(id) : -1);
  }
  out << "]";
  return out.str();
}

doc::color_t resolvePaintColor(const doc::Sprite* sprite, const doc::Layer* layer, int frame, const PaintPixel& pixel,
                               bool native)
{
  const auto c = pixel.color;
  if (sprite->pixelFormat() != doc::IMAGE_INDEXED)
  {
    if (pixel.paletteIndex || sprite->pixelFormat() != doc::IMAGE_RGB)
      throw std::runtime_error("paletteIndex requires an indexed sprite; RGBA requires RGB or indexed.");
    return c;
  }
  const auto* pal = sprite->palette(frame);
  const int mask = layer->isBackground() ? -1 : sprite->transparentColor();
  if (native || pixel.paletteIndex)
  {
    if (c > 255 || int(c) >= pal->size())
      throw std::runtime_error("Index outside document palette");
    return c;
  }
  const int index =
      doc::rgba_geta(c) == 0 && mask >= 0
          ? mask
          : pal->findExactMatch(doc::rgba_getr(c), doc::rgba_getg(c), doc::rgba_getb(c), doc::rgba_geta(c), mask);
  if (index < 0 || index >= pal->size() || index > 255)
    throw std::runtime_error("Color outside document palette; supply exact RGBA or paletteIndex");
  return index;
}

// Merge similarly sized regions. Appending individual scattered pixels
// repeatedly scans the growing region and becomes quadratic. Preserve the
// input order for duplicate pixels and for the inverse paint journal.
static gfx::Region paintRegion(const PaintPixel* pixels, size_t count)
{
  if (count == 1)
    return gfx::Region(gfx::Rect(pixels->x, pixels->y, 1, 1));
  const auto mid = count / 2;
  auto region = paintRegion(pixels, mid);
  region |= paintRegion(pixels + mid, count - mid);
  return region;
}

PaintResult DocumentEngine::paint(const PaintRequest& request, bool recordBefore, render::Render* viewport)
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
    gfx::Rect bounds;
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

    if (b.pixels.empty())
      throw std::runtime_error("Empty paint batch");
    gfx::Rect extent;
    auto pixels = b.pixels;
    for (auto& p : pixels)
    {
      if (p.x < 0 || p.y < 0 || p.x >= sprite->width() || p.y >= sprite->height())
        throw std::runtime_error("A pixel is outside the sprite.");
      extent |= gfx::Rect(p.x, p.y, 1, 1);
      p.color = resolvePaintColor(sprite, layer, frame, p, request.nativePixels);
    }
    resolved.push_back(ResolvedBatch{layer, {}, std::move(pixels), extent});
  }

  PaintResult result{frame, resolved.back().layer, {}};
  if (recordBefore)
  {
    for (const auto& batch : resolved)
    {
      const auto cel = batch.layer->cel(frame);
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
  const auto cached = viewport ? viewport->cachedFrameKey(sprite, frame) : 0;
  gfx::Rect repaint;
  std::vector<gfx::Point> overwrites;
  Transaction tx(ctx, "Workshop pixel edit");
  for (auto& rb : resolved)
  {
    // Interior overwrites cannot change cel bounds. Avoid an entire
    // canvas expansion and trim for a tiny patch on a large image.
    const auto existing = rb.layer->cel(frame);
    const auto bounds = rb.bounds;
    repaint |= bounds;
    const auto area = int64_t(bounds.w) * bounds.h;
    const bool interior = existing && existing->bounds().contains(bounds) && area <= 262144 &&
                          std::none_of(rb.pixels.begin(), rb.pixels.end(),
                                       [&](const PaintPixel& p) { return p.color == existing->image()->maskColor(); });
    // Copy gaps from the current cel for compact batches. Check at execution
    // time since an earlier batch can grow, trim or delete the same cel.
    const bool rectangularCopy = interior && rb.pixels.size() > 64 && area <= 8 * int64_t(rb.pixels.size());
    rb.region = rectangularCopy ? gfx::Region(bounds) : paintRegion(rb.pixels.data(), rb.pixels.size());
    totalRegion |= rb.region;
    if (interior)
    {
      if (cached && rectangularCopy && resolved.size() == 1 && !rb.layer->getNext())
      {
        overwrites.reserve(rb.pixels.size());
        for (const auto& p : rb.pixels)
          overwrites.emplace_back(p.x, p.y);
      }
      doc::ImageRef patch(doc::Image::create(sprite->pixelFormat(), bounds.w, bounds.h));
      if (rectangularCopy)
        patch->copy(existing->image(),
                    gfx::Clip(0, 0, bounds.x - existing->x(), bounds.y - existing->y(), bounds.w, bounds.h));
      for (const auto& p : rb.pixels)
        put_pixel(patch.get(), p.x - bounds.x, p.y - bounds.y, p.color);
      auto local = rb.region;
      local.offset(-bounds.origin());
      tx.execute(new cmd::CopyRegion(existing->image(), patch.get(), local, bounds.origin() - existing->position()));
      continue;
    }
    // Growth and trimming can change the cel's footprint. Include both
    // extents when repairing the cached frame, including the last erase.
    if (cached && existing)
      repaint |= existing->bounds().createIntersection(sprite->bounds());
    auto site = *writer.site();
    site.layer(rb.layer);
    site.frame(frame);
    ExpandCelCanvas cel(site, rb.layer, filters::TiledMode::NONE, tx, ExpandCelCanvas::NeedsSource, bounds);
    cel.validateDestCanvas(rb.region);
    for (const auto& p : rb.pixels)
      put_pixel(cel.getDestCanvas(), p.x - cel.getCel()->x(), p.y - cel.getCel()->y(), p.color);
    cel.commit();
    if (cached)
      if (const auto current = rb.layer->cel(frame))
        repaint |= current->bounds().createIntersection(sprite->bounds());
  }
  bool journaled = recordBefore;
#ifdef __EMSCRIPTEN__
  journaled = journaled || sharedProject;
#endif
  if (journaled)
    tx.commitReplica();
  else
    tx.commit();
  if (viewport && cached)
    viewport->notePixelEdit(sprite, frame, cached, repaint, resolved.front().layer, overwrites);
  document->notifySpritePixelsModified(sprite, totalRegion, frame);
  for (const auto& batch : resolved)
    if (const auto cel = batch.layer->cel(frame); cel && cel->links())
      for (int other = 0; other < sprite->totalFrames(); ++other)
        if (const auto linked = batch.layer->cel(other); other != frame && linked && linked->data() == cel->data())
          document->notifySpritePixelsModified(sprite, batch.region, other);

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
     << "\"transparentIndex\":" << (sprite->pixelFormat() == doc::IMAGE_INDEXED ? int(sprite->transparentColor()) : -1)
     << ","
     << "\"indexed\":" << (sprite->pixelFormat() == doc::IMAGE_INDEXED ? "true" : "false") << ","
     << "\"layerCount\":" << layers.size() << ","
     << "\"layers\":[";
  for (size_t i = 0; i < layers.size(); ++i)
  {
    if (i > 0)
      os << ",";
    os << serializeWorkshopLayerJson(sprite, layers[i], activeFrame);
  }
  os << "],\"links\":[";
  bool first = true;
  for (auto* layer : layers)
    if (layer->isImage() && sprite->totalFrames() > 1)
    {
      std::unordered_map<const doc::CelData*, int> origins;
      for (int f = 0; f < sprite->totalFrames(); ++f)
        if (auto cel = layer->cel(f))
        {
          auto [it, inserted] = origins.emplace(cel->data(), f);
          if (!inserted)
          {
            if (!first)
              os << ",";
            first = false;
            os << "[" << int(sprite->layerToIndex(layer)) << "," << f << "," << it->second << "]";
          }
        }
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
  if (sharedViewer)
    return;
  auto* data = strdup(json.c_str());
  if (!data)
    throw std::bad_alloc();
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        try
        {
          Module.documentIntent(UTF8ToString($0), $1);
        }
        finally
        {
          _free($0);
        }
      },
      data, app::sharedSlot);
}
#endif
