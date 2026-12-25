// Copyright (C) 2026 Veritaware
// SPDX-License-Identifier: GPL-2.0-or-later
#include "app/app.h"
#include "app/context.h"
#include "app/document.h"
#include "app/document_engine.h"
#include "app/file/file.h"
#include "doc/frame_tag.h"
#include "doc/layer.h"
#include "doc/site.h"
#include "doc/sprite.h"
#include "render/render.h"
#include <iostream>
#include <algorithm>
#include "doc/image.h"
#include "doc/cel.h"
#include "doc/palette.h"
#include "doc/primitives.h"
#include <sstream>
#include <memory>

namespace
{
class WorkerContext final : public app::Context
{
  void onGetActiveSite(doc::Site* site) const override
  {
    if (documents().empty())
      return;
    auto* d = documents().back();
    site->document(d);
    site->sprite(d->sprite());
    site->frame(0);
    site->layer(d->sprite()->folder()->getFirstLayer());
  }
};

static void scriptState(std::ostream& out, doc::Sprite* sprite)
{
  const bool indexed = sprite->pixelFormat() == doc::IMAGE_INDEXED;
  if (!indexed && sprite->pixelFormat() != doc::IMAGE_RGB)
    throw std::runtime_error("Scripts require RGB or indexed sprites");
  out << R"({"durations":[)";
  for (int f = 0; f < sprite->totalFrames(); ++f)
    out << (f ? "," : "") << sprite->frameDuration(f);
  out << R"(],"palettes":[)";
  for (int f = 0; f < sprite->totalFrames(); ++f)
  {
    auto* pal = sprite->palette(f);
    if (f && pal == sprite->palette(f - 1))
      continue;
    out << (f ? "," : "") << "[" << f;
    for (int i = 0; i < pal->size(); ++i)
      out << "," << pal->entry(i);
    out << "]";
  }
  out << R"(],"tags":[)";
  bool first = true;
  for (auto* t : sprite->frameTags())
  {
    if (!first)
      out << ",";
    first = false;
    out << "[" << t->fromFrame() << "," << t->toFrame() << "," << t->repeat() << "," << int(t->aniDir()) << ","
        << t->color() << ",\"" << app::escapeWorkshopJsonString(t->name()) << "\"]";
  }
  out << R"(],"cels":[)";
  first = true;
  constexpr char hex[] = "0123456789abcdef";
  std::vector<doc::Layer*> layers;
  sprite->getLayersList(layers);
  int64_t budget = 4194304;
  for (auto* layer : layers)
  {
    if (!layer->isImage())
      continue;
    for (int f = 0; f < sprite->totalFrames(); ++f)
    {
      auto cel = layer->cel(f);
      if (!cel)
        continue;
      auto* image = cel->image();
      if ((budget -= int64_t(image->width()) * image->height()) < 0)
        throw std::runtime_error("Lua snapshot exceeds 4 Mi pixels");
      if (!first)
        out << ",";
      first = false;
      out << "[" << int(sprite->layerToIndex(layer)) << "," << f << "," << cel->x() << "," << cel->y() << ","
          << image->width() << "," << image->height() << "," << cel->opacity() << ",\"";
      for (int y = 0; y < image->height(); ++y)
        for (int x = 0; x < image->width(); ++x)
        {
          auto c = image->getPixel(x, y);
          for (int n = indexed ? 4 : 28; n >= 0; n -= 4)
            out << hex[(c >> n) & 15];
        }
      out << "\"]";
    }
  }
  out << "]}";
}

bool equivalentTag(const doc::FrameTag* a, const doc::FrameTag* b)
{
  if (a->fromFrame() != b->fromFrame() || a->toFrame() != b->toFrame() || a->name() != b->name() ||
      a->color() != b->color() || a->aniDir() != b->aniDir() || a->repeat() != b->repeat())
    return false;
  // When only some tags carry metadata the writer fills missing slots
  // with an empty flags word to keep subsequent chunks aligned.
  const auto& bytes = b->aseUserData();
  return a->aseUserData() == bytes || (a->aseUserData().empty() && bytes.size() == 4 &&
                                       std::all_of(bytes.begin(), bytes.end(), [](uint8_t byte) { return byte == 0; }));
}

bool equivalent(doc::Sprite* a, doc::Sprite* b)
{
  if (a->pixelFormat() != b->pixelFormat() || a->transparentColor() != b->transparentColor() ||
      app::DocumentEngine::layers(a, nullptr, 0) != app::DocumentEngine::layers(b, nullptr, 0))
    return false;
  if (a->totalFrames() != b->totalFrames() || !std::equal(a->frameTags().begin(), a->frameTags().end(),
                                                          b->frameTags().begin(), b->frameTags().end(), equivalentTag))
    return false;
  if (a->slices().size() != b->slices().size())
    return false;
  for (size_t i = 0; i < a->slices().size(); ++i)
  {
    const auto& left = a->slices()[i];
    const auto& right = b->slices()[i];
    if (left.name != right.name || left.flags != right.flags || left.reserved != right.reserved ||
        left.userData != right.userData || left.keys.size() != right.keys.size())
      return false;
    for (size_t j = 0; j < left.keys.size(); ++j)
    {
      const auto& x = left.keys[j];
      const auto& y = right.keys[j];
      if (x.frame != y.frame || x.x != y.x || x.y != y.y || x.width != y.width || x.height != y.height ||
          x.center != y.center || x.pivot != y.pivot)
        return false;
    }
  }
  std::vector<doc::Layer*> layers;
  a->getLayersList(layers);
  for (auto* layer : layers)
  {
    auto* other = b->indexToLayer(a->layerToIndex(layer));
    if (!other || layer->userData() != other->userData())
      return false;
  }
  for (int frame = 0; frame < a->totalFrames(); ++frame)
  {
    if (a->frameDuration(frame) != b->frameDuration(frame) ||
        (a->pixelFormat() == doc::IMAGE_INDEXED && !(*a->palette(frame) == *b->palette(frame))))
      return false;
    for (auto* layer : layers)
    {
      if (!layer->isImage())
        continue;
      auto first = layer->cel(frame);
      auto other = b->indexToLayer(a->layerToIndex(layer))->cel(frame);
      if (bool(first) != bool(other))
        return false;
      if (first && (first->bounds() != other->bounds() || first->opacity() != other->opacity() ||
                    first->data()->userData() != other->data()->userData() || first->links() != other->links() ||
                    doc::count_diff_between_images(first->image(), other->image()) != 0))
        return false;
    }
  }
  return true;
}
} // namespace

// Private stdio protocol. The supervisor owns paths, access, ordering and journal.
int app_main(int argc, char** argv)
{
  if (argc != 3)
    return 2;
  app::App runtime;
  runtime.initializeCoreModulesForTesting();
  WorkerContext ctx;
  std::unique_ptr<app::Document> doc(app::load_document(&ctx, argv[1], true));
  if (!doc)
    return 3;
  app::DocumentEngine engine(ctx);
  auto* sprite = doc->sprite();
  std::string line;
  while (std::getline(std::cin, line))
  {
    try
    {
      std::istringstream in(line);
      std::string op;
      in >> op;
      std::ostringstream out;
      if (op == "ping")
        out << "true";
      else if (op == "lua-state")
        scriptState(out, sprite);
      else if (op == "layers")
        out << engine.layers(sprite, nullptr, 0);
      else if (op == "S1")
      {
        std::istringstream command(line);
        out << engine.structure(command);
      }
      else if (op == "save")
      {
        doc->setFilename(argv[2]);
        if (app::save_document(&ctx, doc.get()))
          throw std::runtime_error("Checkpoint failed");
        WorkerContext check;
        std::unique_ptr<app::Document> copy(app::load_document(&check, argv[2], true));
        if (!copy)
          throw std::runtime_error("Cannot reopen checkpoint");
        const bool same = equivalent(sprite, copy->sprite());
        copy->close();
        if (!same)
          throw std::runtime_error("Layer, metadata, palette or pixel mismatch after export");
        out << "true";
      }
      else if (op == "paint")
      {
        std::string body;
        std::getline(in, body);
        std::replace(body.begin(), body.end(), '|', '\n');
        std::istringstream stream(body);
        auto result = engine.paint(app::readPaintRequest(stream), true);
        out << "[";
        bool first = true;
        for (auto& batch : result.before)
          for (auto p : batch.pixels)
          {
            if (!first)
              out << ",";
            first = false;
            out << "[" << batch.layerIndex << "," << p.x << "," << p.y << "," << p.color << "]";
          }
        out << "]";
      }
      else if (op == "inspect")
      {
        std::string scope;
        in >> scope;
        const auto [data, bytes] = engine.inspect(sprite, nullptr, 0, in, scope);
        if (bytes.size() > 30u * 1024u * 1024u)
          throw std::runtime_error("Inspect response exceeds 30 MiB binary limit");
        constexpr char hex[] = "0123456789abcdef";
        out << R"({"data":)" << data << R"(,"bytes":")";
        for (const auto byte : bytes)
          out << hex[byte >> 4] << hex[byte & 15];
        out << "\"}";
      }
      else if (op == "render" || op == "render-rgba")
      {
        int frame;
        if (!(in >> frame) || frame < 0 || frame >= sprite->totalFrames())
          throw std::runtime_error("Invalid frame");
        const auto size = int64_t(sprite->width()) * sprite->height() * 4;
        if (op == "render-rgba" && size > 64 * 1024 * 1024)
          throw std::runtime_error("Render exceeds 64 MiB");
        if (op == "render" && size > 30 * 1024 * 1024)
          throw std::runtime_error("Hex render exceeds 30 MiB; use render-rgba");
        std::unique_ptr<doc::Image> image(doc::Image::create(doc::IMAGE_RGB, sprite->width(), sprite->height()));
        image->clear(0);
        render::Render().renderSprite(image.get(), sprite, frame, gfx::Clip(sprite->bounds()), render::Zoom(1, 1));
        if (op == "render-rgba")
        {
          // The length line is followed by exactly that many raw bytes.
          // Skip row padding and never delimit image data with newlines.
          std::cout << "{\"result\":" << size << "}\n";
          for (int y = 0; y < image->height(); ++y)
            std::cout.write(reinterpret_cast<const char*>(image->getPixelAddress(0, y)), image->width() * 4);
          std::cout.flush();
          continue;
        }
        constexpr char digits[] = "0123456789abcdef";
        out << '"';
        for (int y = 0; y < image->height(); ++y)
        {
          const auto* bytes = reinterpret_cast<const unsigned char*>(image->getPixelAddress(0, y));
          for (int i = 0; i < image->width() * 4; ++i)
            out << digits[bytes[i] >> 4] << digits[bytes[i] & 15];
        }
        out << '"';
      }
      else
        throw std::runtime_error("Unknown operation");
      std::cout << "{\"result\":" << out.str() << "}" << std::endl;
    }
    catch (const std::exception& e)
    {
      std::cout << "{\"error\":\"" << app::escapeWorkshopJsonString(e.what()) << "\"}" << std::endl;
    }
  }
  doc->close();
  return 0;
}
