// Aseprite  | Copyright (C) 2001-2015 David Capello
// Besprited | Copyright (C) 2026      Veritaware
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License version 2 as
// published by the Free Software Foundation.

#include "tests.h"

#include "app/app.h"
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
  doc->close();
}
