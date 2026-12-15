// Aseprite Document Library
// Aseprite  | Copyright (C) 2001-2016 David Capello
// Besprited | Copyright (C) 2026      Veritaware
//
// This file is released under the terms of the MIT license.
// Read LICENSE.txt for more information.

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "tests.h"

#include "doc/cel.h"
#include "doc/cels_range.h"
#include "doc/layers_range.h"

#include <memory>
#include <vector>
#include "doc/layer.h"
#include "doc/pixel_format.h"
#include "doc/sprite.h"

using namespace doc;

// lay1 = A _ B
// lay2 = C D E
TEST(Sprite, CelsRange)
{
  Sprite* spr = new Sprite(IMAGE_RGB, 32, 32, 256);
  spr->setTotalFrames(3);

  LayerImage* lay1 = new LayerImage(spr);
  LayerImage* lay2 = new LayerImage(spr);
  spr->folder()->addLayer(lay1);
  spr->folder()->addLayer(lay2);

  ImageRef imgA(Image::create(IMAGE_RGB, 32, 32));
  auto celA = std::make_shared<Cel>(frame_t(0), imgA);
  auto celB = Cel::createLink(celA);
  celB->setFrame(frame_t(2));
  lay1->addCel(celA);
  lay1->addCel(celB);

  ImageRef imgC(Image::create(IMAGE_RGB, 32, 32));
  auto celC = std::make_shared<Cel>(frame_t(0), imgC);
  auto celD = Cel::createCopy(celC);
  auto celE = Cel::createLink(celD);
  celD->setFrame(frame_t(1));
  celE->setFrame(frame_t(2));
  lay2->addCel(celC);
  lay2->addCel(celD);
  lay2->addCel(celE);

  int i = 0;
  for (auto cel : spr->cels())
  {
    switch (i)
    {
    case 0:
      EXPECT_EQ(cel, celA);
      break;
    case 1:
      EXPECT_EQ(cel, celB);
      break;
    case 2:
      EXPECT_EQ(cel, celC);
      break;
    case 3:
      EXPECT_EQ(cel, celD);
      break;
    case 4:
      EXPECT_EQ(cel, celE);
      break;
    }
    ++i;
  }
  EXPECT_EQ(5, i);

  i = 0;
  for (auto cel : spr->uniqueCels())
  {
    switch (i)
    {
    case 0:
      EXPECT_EQ(cel, celA);
      break;
    case 1:
      EXPECT_EQ(cel, celC);
      break;
    case 2:
      EXPECT_EQ(cel, celD);
      break;
    }
    ++i;
  }
  EXPECT_EQ(3, i);

  i = 0;
  for (auto cel : spr->cels(frame_t(0)))
  {
    switch (i)
    {
    case 0:
      EXPECT_EQ(cel, celA);
      break;
    case 1:
      EXPECT_EQ(cel, celC);
      break;
    }
    ++i;
  }
  EXPECT_EQ(2, i);

  i = 0;
  for (auto cel : spr->cels(frame_t(1)))
  {
    switch (i)
    {
    case 0:
      EXPECT_EQ(cel, celD);
      break;
    }
    ++i;
  }
  EXPECT_EQ(1, i);

  i = 0;
  for (auto cel : spr->cels(frame_t(2)))
  {
    switch (i)
    {
    case 0:
      EXPECT_EQ(cel, celB);
      break;
    case 1:
      EXPECT_EQ(cel, celE);
      break;
    }
    ++i;
  }
  EXPECT_EQ(2, i);

  delete spr;
}

TEST(Sprite, NestedLayerGroupsPostOrderAndHierarchy)
{
  std::unique_ptr<Sprite> spr(new Sprite(IMAGE_RGB, 16, 16, 256));

  auto* base = new LayerImage(spr.get());
  base->setName("Base");
  spr->folder()->addLayer(base);

  auto* g1 = new LayerFolder(spr.get());
  g1->setName("Interior outlines");
  auto* childA = new LayerImage(spr.get());
  childA->setName("In - Board");
  auto* childB = new LayerImage(spr.get());
  childB->setName("In - Tomato");
  g1->addLayer(childA);
  g1->addLayer(childB);

  auto* g2 = new LayerFolder(spr.get());
  g2->setName("Subgroup");
  auto* childC = new LayerImage(spr.get());
  childC->setName("Deep leaf");
  g2->addLayer(childC);
  g1->addLayer(g2);
  spr->folder()->addLayer(g1);

  auto* top = new LayerImage(spr.get());
  top->setName("Top");
  spr->folder()->addLayer(top);

  // Add a cel inside nested group g2 -> childC to verify CelsRange visits nested groups.
  ImageRef imgC(Image::create(IMAGE_RGB, 16, 16));
  auto celC = std::make_shared<Cel>(frame_t(0), imgC);
  childC->addCel(celC);

  // Post-order: Base(0), In - Board(1), In - Tomato(2), Deep leaf(3), Subgroup(4), Interior outlines(5), Top(6)
  const Layer* expectedOrder[] = {base, childA, childB, childC, g2, g1, top};
  ASSERT_EQ(LayerIndex(7), spr->countLayers());
  EXPECT_EQ(LayerIndex(6), spr->lastLayer());

  for (int idx = 0; idx < 7; ++idx)
  {
    EXPECT_EQ(expectedOrder[idx], spr->indexToLayer(LayerIndex(idx)));
    EXPECT_EQ(LayerIndex(idx), spr->layerToIndex(expectedOrder[idx]));
  }

  // Contiguous subtree range invariant: [layerToIndex(folder->getFirstDescendant()) .. layerToIndex(folder)]
  EXPECT_EQ(childA, g1->getFirstDescendant());
  EXPECT_EQ(LayerIndex(1), spr->layerToIndex(g1->getFirstDescendant()));
  EXPECT_EQ(LayerIndex(5), spr->layerToIndex(g1));
  EXPECT_EQ(childC, g2->getFirstDescendant());

  // LayersRange and CelsRange walk nested groups
  std::vector<Layer*> walked;
  for (Layer* l : spr->layers())
    walked.push_back(l);
  ASSERT_EQ(7u, walked.size());

  int celCount = 0;
  for (auto c : spr->cels())
  {
    EXPECT_EQ(celC, c);
    ++celCount;
  }
  EXPECT_EQ(1, celCount);

  // Full path & lookup
  EXPECT_EQ("Interior outlines/Subgroup/Deep leaf", childC->fullPath());
  EXPECT_EQ(childC, spr->findLayerByPath("Interior outlines/Subgroup/Deep leaf"));
  EXPECT_EQ(childA, spr->findLayerByPath("Interior outlines/In - Board"));
  EXPECT_EQ(childA, spr->findLayerByPath("In - Board"));
  EXPECT_EQ(g1, spr->findLayerByPath("Interior outlines"));

  // Visibility & editability inheritance
  EXPECT_TRUE(childC->isVisibleHierarchy());
  g1->setVisible(false);
  EXPECT_TRUE(childC->isVisible());
  EXPECT_FALSE(childC->isVisibleHierarchy());
  g1->setVisible(true);

  EXPECT_TRUE(childB->isEditableHierarchy());
  g1->setEditable(false);
  EXPECT_TRUE(childB->isEditable());
  EXPECT_FALSE(childB->isEditableHierarchy());
  g1->setEditable(true);

  // Collapsed group hides descendants in allBrowsableLayers
  g1->setCollapsed(true);
  EXPECT_FALSE(childA->isBrowsable());
  EXPECT_FALSE(g2->isBrowsable());
  EXPECT_FALSE(childC->isBrowsable());
  std::vector<Layer*> browsable;
  spr->allBrowsableLayers(browsable);
  ASSERT_EQ(3u, browsable.size());
  EXPECT_EQ(base, browsable[0]);
  EXPECT_EQ(g1, browsable[1]);
  EXPECT_EQ(top, browsable[2]);
}
