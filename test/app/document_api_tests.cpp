// Aseprite  | Copyright (C) 2001-2015 David Capello
// Besprited | Copyright (C) 2026      Veritaware
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License version 2 as
// published by the Free Software Foundation.

#include "tests.h"

#include "app/app.h"
#include "app/cmd/copy_region.h"
#include "app/context.h"
#include "app/document.h"
#include "app/document_api.h"
#include "app/document_engine.h"
#include "app/document_undo.h"
#include "app/transaction.h"
#include "doc/cel.h"
#include "doc/image.h"
#include "doc/layer.h"
#include "doc/primitives.h"
#include "doc/test_context.h"
#include "render/render.h"

#include <memory>
#include <sstream>

using namespace app;
using namespace doc;

using DocumentPtr = std::unique_ptr<app::Document>;

TEST(DocumentApi, MoveCel)
{
  TestContextT<app::Context> ctx;
  DocumentPtr doc(static_cast<app::Document*>(ctx.documents().add(32, 16)));
  Sprite* sprite = doc->sprite();
  LayerImage* layer1 = dynamic_cast<LayerImage*>(sprite->folder()->getFirstLayer());
  LayerImage* layer2 = new LayerImage(sprite);

  auto cel1 = layer1->cel(frame_t(0));
  cel1->setPosition(2, -2);
  cel1->setOpacity(128);

  Image* image1 = cel1->image();
  EXPECT_EQ(32, image1->width());
  EXPECT_EQ(16, image1->height());
  for (int v = 0; v < image1->height(); ++v)
    for (int u = 0; u < image1->width(); ++u)
      image1->putPixel(u, v, u + v * image1->width());

  // Create a copy for later comparison.
  std::unique_ptr<Image> expectedImage(Image::createCopy(image1));

  Transaction transaction(&ctx, "");
  doc->getApi(transaction).moveCel(layer1, frame_t(0), layer2, frame_t(1));
  transaction.commit();

  EXPECT_EQ(nullptr, layer1->cel(frame_t(0)).get());

  auto cel2 = layer2->cel(frame_t(1));
  ASSERT_TRUE(cel2 != nullptr);

  Image* image2 = cel2->image();
  EXPECT_EQ(32, image2->width());
  EXPECT_EQ(16, image2->height());
  EXPECT_EQ(0, count_diff_between_images(expectedImage.get(), image2));
  EXPECT_EQ(2, cel2->x());
  EXPECT_EQ(-2, cel2->y());
  EXPECT_EQ(128, cel2->opacity());

  doc->close();
}

TEST(DocumentApi, GroupUngroupAndCrossParentMoveLayer)
{
  TestContextT<app::Context> ctx;
  DocumentPtr doc(static_cast<app::Document*>(ctx.documents().add(8, 8)));
  Sprite* sprite = doc->sprite();
  LayerFolder* root = sprite->folder();
  Layer* base = root->getFirstLayer();
  base->setName("Base");

  LayerImage* l1 = nullptr;
  LayerImage* l2 = nullptr;
  LayerFolder* group = nullptr;
  {
    Transaction tx(&ctx, "Add layers");
    DocumentApi api = doc->getApi(tx);
    l1 = api.newLayer(sprite, "A");
    l2 = api.newLayer(sprite, "B");
    tx.commit();
  }
  {
    Transaction tx(&ctx, "Group layers");
    group = doc->getApi(tx).groupLayers(sprite, {l1, l2}, "Outlines");
    tx.commit();
  }

  ASSERT_NE(nullptr, group);
  EXPECT_EQ(root, group->parent());
  EXPECT_EQ(group, l1->parent());
  EXPECT_EQ(group, l2->parent());
  EXPECT_EQ("Outlines/A", l1->fullPath());
  EXPECT_EQ("Outlines/B", l2->fullPath());
  EXPECT_EQ(LayerIndex(4), sprite->countLayers());

  // Undo grouping restores A and B to root
  ASSERT_TRUE(doc->undoHistory()->canUndo());
  doc->undoHistory()->undo();
  EXPECT_EQ(root, l1->parent());
  EXPECT_EQ(root, l2->parent());
  EXPECT_EQ(LayerIndex(3), sprite->countLayers());

  // Redo grouping restores Outlines folder
  ASSERT_TRUE(doc->undoHistory()->canRedo());
  doc->undoHistory()->redo();
  EXPECT_EQ("Outlines/A", l1->fullPath());
  EXPECT_EQ("Outlines/B", l2->fullPath());
  group = static_cast<LayerFolder*>(sprite->findLayerByPath("Outlines"));
  ASSERT_NE(nullptr, group);

  // Ungroup lifts A and B back to root and removes the folder
  {
    Transaction tx(&ctx, "Ungroup");
    doc->getApi(tx).ungroup(group);
    tx.commit();
  }
  EXPECT_EQ(nullptr, sprite->findLayerByPath("Outlines"));
  EXPECT_EQ(root, l1->parent());
  EXPECT_EQ(root, l2->parent());
  EXPECT_EQ(LayerIndex(3), sprite->countLayers());

  doc->close();
}

TEST(DocumentApi, CopyRegionClipsBothImagesAndPreservesHoles)
{
  TestContextT<app::Context> ctx;
  ImageRef src(Image::create(IMAGE_INDEXED, 7, 5));
  ImageRef dst(Image::create(IMAGE_INDEXED, 6, 6));
  clear_image(dst.get(), 42);
  for (int y = 0; y < 5; ++y)
    for (int x = 0; x < 7; ++x)
      put_pixel(src.get(), x, y, y * 7 + x);
  gfx::Region region(gfx::Rect(-3, -2, 14, 10));
  region -= gfx::Region(gfx::Rect(3, 1, 2, 2));
  app::cmd::CopyRegion copy(dst.get(), src.get(), region, gfx::Point(-2, 2));
  auto check = [&](bool applied)
  {
    for (int y = 0; y < 6; ++y)
      for (int x = 0; x < 6; ++x)
      {
        const gfx::Point pt(x + 2, y - 2);
        const bool changed = applied && src->bounds().contains(pt) && region.contains(pt);
        EXPECT_EQ(changed ? src->getPixel(pt.x, pt.y) : 42u, dst->getPixel(x, y));
      }
  };
  copy.execute(&ctx);
  check(true);
  copy.undo();
  check(false);
  copy.redo();
  check(true);
}

TEST(DocumentApi, PaintWireFormat)
{
  std::istringstream input("V4 2 2\r\n0 1\r\n\r\n3 9 4294967295 0\r\n-1 1\nCard\n2 7 42 1");
  auto request = readPaintRequest(input);
  ASSERT_EQ(2u, request.batches.size());
  EXPECT_EQ(0xffffffffu, request.batches[0].pixels.at(0).color);
  EXPECT_FALSE(request.batches[0].pixels.at(0).paletteIndex);
  EXPECT_EQ("Card", request.batches[1].layerPath);
  EXPECT_TRUE(request.batches[1].pixels.at(0).paletteIndex);
  EXPECT_EQ(42u, request.batches[1].pixels.at(0).color);
  for (auto line : {"", "0 1 2", "0 1 2 3", "0 1 4294967296 0", "0 1 2x 0", "0 1 2 0 1"})
  {
    std::istringstream malformed(std::string("V4 0 1\n0 1\n\n") + line);
    EXPECT_THROW(readPaintRequest(malformed), std::runtime_error);
  }
}

TEST(DocumentApi, FixedPaintBoundsPreserveCelAndCachedFrame)
{
  // ExpandCelCanvas and undo need the process-wide app (see fill_stroke_mask_tests).
  static auto* application = new app::App();
  application->initializeCoreModulesForTesting();
  TestContextT<app::Context> ctx;
  DocumentPtr doc(static_cast<app::Document*>(ctx.documents().add(80, 60, ColorMode::RGB)));
  Sprite* sprite = doc->sprite();
  clear_image(sprite->layer(0)->cel(0)->image(), rgba(180, 15, 25, 255));
  auto* layer = new LayerImage(sprite);
  sprite->folder()->addLayer(layer);
  DocumentEngine engine(ctx);
  render::Render viewport;
  viewport.setFlatCacheEnabled(true);
  ImageRef actual(Image::create(IMAGE_RGB, 80, 60));
  ImageRef expected(Image::create(IMAGE_RGB, 80, 60));
  auto compare = [&]
  {
    viewport.renderSprite(actual.get(), sprite, 0);
    render::Render fresh;
    fresh.setFlatCacheEnabled(true);
    fresh.renderSprite(expected.get(), sprite, 0);
    ASSERT_EQ(0, count_diff_between_images(actual.get(), expected.get()));
    ASSERT_NE(0u, viewport.cachedFrameKey(sprite, 0));
  };
  auto paint = [&](std::vector<PaintPixel> pixels)
  {
    PaintRequest request;
    request.frame = 0;
    request.batches.push_back({int(sprite->layerToIndex(layer)), "", std::move(pixels)});
    engine.paint(request, false, &viewport);
    compare();
  };
  const auto a = rgba(21, 42, 80, 125);
  const auto b = rgba(33, 9, 40, 255);
  compare();
  paint({{27, 16, a}, {33, 19, b}});
  ASSERT_TRUE(layer->cel(0));
  EXPECT_EQ(gfx::Rect(27, 16, 7, 4), layer->cel(0)->bounds());
  paint({{15, 30, b}, {61, 8, a}});
  EXPECT_EQ(gfx::Rect(15, 8, 47, 23), layer->cel(0)->bounds());
  EXPECT_EQ(a, layer->cel(0)->image()->getPixel(12, 8));
  EXPECT_EQ(b, layer->cel(0)->image()->getPixel(18, 11));
  paint({{15, 30, 0}, {61, 8, 0}});
  EXPECT_EQ(gfx::Rect(27, 16, 7, 4), layer->cel(0)->bounds());
  paint({{27, 16, 0}, {33, 19, 0}});
  EXPECT_FALSE(layer->cel(0));
  doc->undoHistory()->undo();
  compare();
  EXPECT_EQ(gfx::Rect(27, 16, 7, 4), layer->cel(0)->bounds());

  // Scattered paint must leave gaps intact even when the redraw is
  // coalesced. Repeat a coordinate to check last-write-wins ordering.
  paint({{5, 4, a}, {74, 55, b}});
  std::vector<PaintPixel> patch;
  for (int y = 54; y >= 5; --y)
    for (int x = 6 + (y % 2); x < 74; x += 2)
      patch.push_back({x, y, b});
  patch.push_back({27, 16, b});
  patch.push_back({27, 16, a});
  paint(std::move(patch));
  auto check = [&](bool applied)
  {
    ASSERT_EQ(gfx::Rect(5, 4, 70, 52), layer->cel(0)->bounds());
    auto* image = layer->cel(0)->image();
    for (int y = 5; y <= 54; ++y)
      for (int x = 6; x < 74; ++x)
      {
        auto color = (x == 27 && y == 16) ? a : (x == 33 && y == 19) ? b : 0;
        if (applied && (x + y) % 2 == 0)
          color = b;
        EXPECT_EQ(color, image->getPixel(x - 5, y - 4));
      }
  };
  check(true);
  doc->undoHistory()->undo();
  check(false);
  doc->undoHistory()->redo();
  check(true);
  doc->close();
}
