// Render Tests
// Aseprite  | Copyright (C) 2001-2014 David Capello
// Besprited | Copyright (C) 2026      Veritaware
//
// This file is released under the terms of the MIT license.
// Read LICENSE.txt for more information.

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "tests.h"

#include "render/render.h"

#include "doc/blend_funcs.h"
#include "doc/blend_mode.h"
#include "doc/cel.h"
#include "doc/context.h"
#include "doc/document.h"
#include "doc/image.h"
#include "doc/layer.h"
#include "doc/palette.h"
#include "doc/primitives.h"
#include "doc/sprite.h"

#include <memory>

using namespace doc;
using namespace render;

TEST(Render, NormalRgbRowsMatchClippedBlend)
{
  ImageRef src(Image::create(IMAGE_RGB, 257, 3));
  ImageRef dst(Image::create(IMAGE_RGB, 259, 4));
  const auto mask = rgba(1, 2, 3, 255);
  src->setMaskColor(mask);
  for (int y = 0; y < 3; ++y)
    for (int x = 0; x < 257; ++x)
      put_pixel(src.get(), x, y, x == 4 ? mask : rgba(17 + y, 24, 209, x & 255));

  for (const int opacity : {0, 1, 128, 254, 255})
    for (const int alpha : {0, 127, 255})
    {
      const auto bg = rgba(220, 57, 90, alpha);
      clear_image(dst.get(), bg);
      composite_image(dst.get(), src.get(), nullptr, -1, 2, opacity, BlendMode::NORMAL);
      for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 259; ++x)
        {
          const auto pixel = y >= 2 && x < 256 ? src->getPixel(x + 1, y - 2) : mask;
          EXPECT_EQ(pixel == mask ? bg : rgba_blender_normal(bg, pixel, opacity), dst->getPixel(x, y));
        }
    }
}

template <typename T> class RenderAllModes : public testing::Test
{
protected:
  RenderAllModes() = default;
};

using ImageAllTraits = testing::Types<RgbTraits, GrayscaleTraits, IndexedTraits>;
TYPED_TEST_CASE(RenderAllModes, ImageAllTraits);

// a b
// c d
#define EXPECT_2X2_PIXELS(image, a, b, c, d)                                                                           \
  EXPECT_EQ(a, get_pixel(image, 0, 0));                                                                                \
  EXPECT_EQ(b, get_pixel(image, 1, 0));                                                                                \
  EXPECT_EQ(c, get_pixel(image, 0, 1));                                                                                \
  EXPECT_EQ(d, get_pixel(image, 1, 1))

// a b c d
// e f g h
// i j k l
// m n o p
#define EXPECT_4X4_PIXELS(image, a, b, c, d, e, f, g, h, i, j, k, l, m, n, o, p)                                       \
  EXPECT_EQ(a, get_pixel(image, 0, 0));                                                                                \
  EXPECT_EQ(b, get_pixel(image, 1, 0));                                                                                \
  EXPECT_EQ(c, get_pixel(image, 2, 0));                                                                                \
  EXPECT_EQ(d, get_pixel(image, 3, 0));                                                                                \
  EXPECT_EQ(e, get_pixel(image, 0, 1));                                                                                \
  EXPECT_EQ(f, get_pixel(image, 1, 1));                                                                                \
  EXPECT_EQ(g, get_pixel(image, 2, 1));                                                                                \
  EXPECT_EQ(h, get_pixel(image, 3, 1));                                                                                \
  EXPECT_EQ(i, get_pixel(image, 0, 2));                                                                                \
  EXPECT_EQ(j, get_pixel(image, 1, 2));                                                                                \
  EXPECT_EQ(k, get_pixel(image, 2, 2));                                                                                \
  EXPECT_EQ(l, get_pixel(image, 3, 2));                                                                                \
  EXPECT_EQ(m, get_pixel(image, 0, 3));                                                                                \
  EXPECT_EQ(n, get_pixel(image, 1, 3));                                                                                \
  EXPECT_EQ(o, get_pixel(image, 2, 3));                                                                                \
  EXPECT_EQ(p, get_pixel(image, 3, 3))

TEST(Render, Basic)
{
  Context ctx;
  Document* doc = ctx.documents().add(2, 2, ColorMode::RGB);

  Image* src = doc->sprite()->layer(0)->cel(0)->image();
  clear_image(src, 2);

  std::unique_ptr<Image> dst(Image::create(IMAGE_RGB, 2, 2));
  clear_image(dst.get(), 1);
  EXPECT_2X2_PIXELS(dst.get(), 1, 1, 1, 1);

  Render render;
  render.renderSprite(dst.get(), doc->sprite(), frame_t(0));
  EXPECT_2X2_PIXELS(dst.get(), 2, 2, 2, 2);
}

TYPED_TEST(RenderAllModes, CheckDefaultBackgroundMode)
{
  using ImageTraits = TypeParam;

  Context ctx;
  Document* doc = ctx.documents().add(2, 2, ColorMode(ImageTraits::pixel_format));

  EXPECT_TRUE(!doc->sprite()->layer(0)->isBackground());
  Image* src = doc->sprite()->layer(0)->cel(0)->image();
  clear_image(src, 0);
  put_pixel(src, 1, 1, 1);

  std::unique_ptr<Image> dst(Image::create(ImageTraits::pixel_format, 2, 2));
  clear_image(dst.get(), 1);
  EXPECT_2X2_PIXELS(dst.get(), 1, 1, 1, 1);

  Render render;
  render.renderSprite(dst.get(), doc->sprite(), frame_t(0));
  // Default background mode is to set all pixels to transparent color
  EXPECT_2X2_PIXELS(dst.get(), 0, 0, 0, 1);
}

TEST(Render, DefaultBackgroundModeWithNonzeroTransparentIndex)
{
  Context ctx;
  Document* doc = ctx.documents().add(2, 2, ColorMode::INDEXED);
  doc->sprite()->setTransparentColor(2); // Transparent color is index 2

  EXPECT_TRUE(!doc->sprite()->layer(0)->isBackground());
  Image* src = doc->sprite()->layer(0)->cel(0)->image();
  clear_image(src, 2);
  put_pixel(src, 1, 1, 1);

  std::unique_ptr<Image> dst(Image::create(IMAGE_INDEXED, 2, 2));
  clear_image(dst.get(), 1);
  EXPECT_2X2_PIXELS(dst.get(), 1, 1, 1, 1);

  Render render;
  render.renderSprite(dst.get(), doc->sprite(), frame_t(0));
  EXPECT_2X2_PIXELS(dst.get(), 2, 2, 2, 1); // Indexed transparent

  dst.reset(Image::create(IMAGE_RGB, 2, 2));
  clear_image(dst.get(), 1);
  EXPECT_2X2_PIXELS(dst.get(), 1, 1, 1, 1);
  render.renderSprite(dst.get(), doc->sprite(), frame_t(0));
  color_t c1 = doc->sprite()->palette(0)->entry(1);
  EXPECT_NE(0, c1);
  EXPECT_2X2_PIXELS(dst.get(), 0, 0, 0, c1); // RGB transparent
}

// Indexed-to-indexed compositing (flatten/merge down) must honor the layer blend mode.
TEST(Render, IndexedBlendModes)
{
  Context ctx;
  Document* doc = ctx.documents().add(2, 1, ColorMode::INDEXED);
  Sprite* sprite = doc->sprite();

  // Tiny palette: index 0 is transparent, multiply(200, 128) is exactly index 3.
  Palette* pal = sprite->palette(frame_t(0));
  pal->resize(4);
  pal->setEntry(1, rgba(200, 200, 200, 255));
  pal->setEntry(2, rgba(128, 128, 128, 255));
  pal->setEntry(3, rgba(100, 100, 100, 255));

  // Bottom layer: content on the left pixel, nothing on the right one.
  Image* bottom = sprite->layer(0)->cel(frame_t(0))->image();
  clear_image(bottom, sprite->transparentColor());
  put_pixel(bottom, 0, 0, 1);

  // Top layer: covers both pixels.
  LayerImage* top = new LayerImage(sprite);
  sprite->folder()->addLayer(top);
  ImageRef topImage(Image::create(IMAGE_INDEXED, 2, 1));
  topImage->setMaskColor(sprite->transparentColor());
  clear_image(topImage.get(), 2);
  top->addCel(std::make_shared<Cel>(frame_t(0), topImage));

  std::unique_ptr<Image> dst(Image::create(IMAGE_INDEXED, 2, 1));
  dst->setMaskColor(sprite->transparentColor());

  Render render;
  render.setBgType(BgType::NONE);

  // Normal blending is still a plain copy of the source indexes.
  top->setBlendMode(BlendMode::NORMAL);
  clear_image(dst.get(), sprite->transparentColor());
  render.renderSprite(dst.get(), sprite, frame_t(0));
  EXPECT_EQ(2, get_pixel(dst.get(), 0, 0));
  EXPECT_EQ(2, get_pixel(dst.get(), 1, 0));

  // Multiply is computed through the palette; without a backdrop it falls back to Normal.
  top->setBlendMode(BlendMode::MULTIPLY);
  clear_image(dst.get(), sprite->transparentColor());
  render.renderSprite(dst.get(), sprite, frame_t(0));
  EXPECT_EQ(3, get_pixel(dst.get(), 0, 0));
  EXPECT_EQ(2, get_pixel(dst.get(), 1, 0));
}

// Over an empty backdrop the source index must survive even with a near-duplicate
// palette entry before it and a partial opacity.
TEST(Render, IndexedBlendOverEmptyBackdrop)
{
  Context ctx;
  Document* doc = ctx.documents().add(1, 1, ColorMode::INDEXED);
  Sprite* sprite = doc->sprite();

  Palette* pal = sprite->palette(frame_t(0));
  pal->resize(3);
  pal->setEntry(1, rgba(130, 130, 130, 255));
  pal->setEntry(2, rgba(128, 128, 128, 255));

  clear_image(sprite->layer(0)->cel(frame_t(0))->image(), sprite->transparentColor());

  LayerImage* top = new LayerImage(sprite);
  sprite->folder()->addLayer(top);
  ImageRef topImage(Image::create(IMAGE_INDEXED, 1, 1));
  topImage->setMaskColor(sprite->transparentColor());
  clear_image(topImage.get(), 2);
  top->addCel(std::make_shared<Cel>(frame_t(0), topImage));
  top->setBlendMode(BlendMode::MULTIPLY);
  top->setOpacity(128);

  std::unique_ptr<Image> dst(Image::create(IMAGE_INDEXED, 1, 1));
  dst->setMaskColor(sprite->transparentColor());
  clear_image(dst.get(), sprite->transparentColor());

  Render render;
  render.setBgType(BgType::NONE);
  render.renderSprite(dst.get(), sprite, frame_t(0));
  EXPECT_EQ(2, get_pixel(dst.get(), 0, 0));
}

TEST(Render, CheckedBackground)
{
  Context ctx;
  Document* doc = ctx.documents().add(4, 4, ColorMode::RGB);

  std::unique_ptr<Image> dst(Image::create(IMAGE_RGB, 4, 4));
  clear_image(dst.get(), 0);

  Render render;
  render.setBgType(BgType::CHECKED);
  render.setBgZoom(true);
  render.setBgColor1(1);
  render.setBgColor2(2);

  render.setBgCheckedSize(gfx::Size(1, 1));
  render.renderSprite(dst.get(), doc->sprite(), frame_t(0));
  EXPECT_4X4_PIXELS(dst.get(), 1, 2, 1, 2, 2, 1, 2, 1, 1, 2, 1, 2, 2, 1, 2, 1);

  render.setBgCheckedSize(gfx::Size(2, 2));
  render.renderSprite(dst.get(), doc->sprite(), frame_t(0));
  EXPECT_4X4_PIXELS(dst.get(), 1, 1, 2, 2, 1, 1, 2, 2, 2, 2, 1, 1, 2, 2, 1, 1);

  render.setBgCheckedSize(gfx::Size(3, 3));
  render.renderSprite(dst.get(), doc->sprite(), frame_t(0));
  EXPECT_4X4_PIXELS(dst.get(), 1, 1, 1, 2, 1, 1, 1, 2, 1, 1, 1, 2, 2, 2, 2, 1);

  render.setBgCheckedSize(gfx::Size(2, 3));
  render.renderSprite(dst.get(), doc->sprite(), frame_t(0));
  EXPECT_4X4_PIXELS(dst.get(), 1, 1, 2, 2, 1, 1, 2, 2, 1, 1, 2, 2, 2, 2, 1, 1);

  render.setBgCheckedSize(gfx::Size(1, 1));
  render.renderSprite(dst.get(), doc->sprite(), frame_t(0), gfx::Clip(dst->bounds()), Zoom(2, 1));
  EXPECT_4X4_PIXELS(dst.get(), 1, 1, 2, 2, 1, 1, 2, 2, 2, 2, 1, 1, 2, 2, 1, 1);

  // With bgZoom on, a checker tile scales together with the zoom factor:
  // size(1,1) at 3x zoom covers the same ground as size(3,3) at 1x zoom.
  render.setBgCheckedSize(gfx::Size(1, 1));
  render.renderSprite(dst.get(), doc->sprite(), frame_t(0), gfx::Clip(dst->bounds()), Zoom(3, 1));
  EXPECT_4X4_PIXELS(dst.get(), 1, 1, 1, 2, 1, 1, 1, 2, 1, 1, 1, 2, 2, 2, 2, 1);

  // With bgZoom off, the tile size is left alone regardless of zoom (as
  // long as it isn't smaller than one zoomed pixel, which would otherwise
  // clamp it back up) - so this is the same span-3-columns pattern as
  // size(3,3) at 1x zoom above, not the fully-covered single tile you'd
  // get if the size were scaled by 2x too.
  render.setBgZoom(false);
  render.setBgCheckedSize(gfx::Size(3, 3));
  render.renderSprite(dst.get(), doc->sprite(), frame_t(0), gfx::Clip(dst->bounds()), Zoom(2, 1));
  EXPECT_4X4_PIXELS(dst.get(), 1, 1, 1, 2, 1, 1, 1, 2, 1, 1, 1, 2, 2, 2, 2, 1);

  // ... while with bgZoom back on, that same size(3,3) tile at 2x zoom
  // becomes a single 6x6 tile - larger than the whole 4x4 canvas, so it's
  // one solid color.
  render.setBgZoom(true);
  render.renderSprite(dst.get(), doc->sprite(), frame_t(0), gfx::Clip(dst->bounds()), Zoom(2, 1));
  EXPECT_4X4_PIXELS(dst.get(), 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1);
}

TEST(Render, CheckedBackgroundWithAnOddViewportOffset)
{
  Context ctx;
  Document* doc = ctx.documents().add(4, 4, ColorMode::RGB);

  std::unique_ptr<Image> dst(Image::create(IMAGE_RGB, 4, 4));

  Render render;
  render.setBgType(BgType::CHECKED);
  render.setBgZoom(true);
  render.setBgColor1(1);
  render.setBgColor2(2);

  // A source-space offset of one tile shifts the checker phase by one
  // step, inverting the pattern relative to an unscrolled view - whether
  // the offset is horizontal or vertical.
  render.setBgCheckedSize(gfx::Size(1, 1));
  clear_image(dst.get(), 0);
  render.renderSprite(dst.get(), doc->sprite(), frame_t(0), gfx::Clip(0, 0, 1, 0, 4, 4));
  EXPECT_4X4_PIXELS(dst.get(), 2, 1, 2, 1, 1, 2, 1, 2, 2, 1, 2, 1, 1, 2, 1, 2);

  clear_image(dst.get(), 0);
  render.renderSprite(dst.get(), doc->sprite(), frame_t(0), gfx::Clip(0, 0, 0, 1, 4, 4));
  EXPECT_4X4_PIXELS(dst.get(), 2, 1, 2, 1, 1, 2, 1, 2, 2, 1, 2, 1, 1, 2, 1, 2);

  // Offsetting by one tile in *both* directions flips the parity twice,
  // landing back on the unscrolled pattern.
  clear_image(dst.get(), 0);
  render.renderSprite(dst.get(), doc->sprite(), frame_t(0), gfx::Clip(0, 0, 1, 1, 4, 4));
  EXPECT_4X4_PIXELS(dst.get(), 1, 2, 1, 2, 2, 1, 2, 1, 1, 2, 1, 2, 2, 1, 2, 1);

  // An offset that isn't a multiple of a (now 2px-wide) tile shifts each
  // tile's visible split point rather than just flipping the parity.
  render.setBgCheckedSize(gfx::Size(2, 2));
  clear_image(dst.get(), 0);
  render.renderSprite(dst.get(), doc->sprite(), frame_t(0), gfx::Clip(0, 0, 1, 0, 4, 4));
  EXPECT_4X4_PIXELS(dst.get(), 1, 2, 2, 1, 1, 2, 2, 1, 2, 1, 1, 2, 2, 1, 1, 2);
}

TEST(Render, ZoomAndDstBounds)
{
  Context ctx;

  // Create this image:
  // 0 0 0
  // 0 4 4
  // 0 4 4
  Document* doc = ctx.documents().add(3, 3, ColorMode::RGB);
  Image* src = doc->sprite()->layer(0)->cel(0)->image();
  clear_image(src, 0);
  // A raw RGB word of 4 has zero alpha and shows the checkerboard.
  const auto ink = rgba(4, 0, 0, 255);
  put_pixel(src, 0, 0, rgba(4, 0, 0, 0));
  fill_rect(src, 1, 1, 2, 2, ink);

  std::unique_ptr<Image> dst(Image::create(IMAGE_RGB, 4, 4));
  clear_image(dst.get(), 0);

  Render render;
  render.setBgType(BgType::CHECKED);
  render.setBgZoom(true);
  render.setBgColor1(1);
  render.setBgColor2(2);
  render.setBgCheckedSize(gfx::Size(1, 1));

  render.renderSprite(dst.get(), doc->sprite(), frame_t(0), gfx::Clip(1, 1, 0, 0, 2, 2), Zoom(1, 1));
  EXPECT_4X4_PIXELS(dst.get(), 0, 0, 0, 0, 0, 1, 2, 0, 0, 2, ink, 0, 0, 0, 0, 0);
}

// Golden-image test for the checkered-background ordering in
// Render::renderSprite: the checkered pattern must be composited *after*
// the layers, onionskin and preview overlay (so blend functions see the
// real per-pixel alpha), yet still end up underneath all of them.
TEST(Render, CheckedBackgroundWithOnionskinAndPreviewGolden)
{
  Context ctx;
  Document* doc = ctx.documents().add(4, 4, ColorMode::RGB);
  Sprite* sprite = doc->sprite();
  sprite->setTotalFrames(2);

  const color_t transparent = rgba(0, 0, 0, 0);
  const color_t red = rgba(255, 0, 0, 255);
  const color_t halfGreen = rgba(0, 255, 0, 128);
  const color_t blue = rgba(0, 0, 255, 255);
  const color_t yellow = rgba(255, 255, 0, 255);

  LayerImage* layer = static_cast<LayerImage*>(sprite->layer(0));

  // Frame 0: an opaque and a half-transparent pixel, rest transparent.
  Image* img0 = layer->cel(0)->image();
  clear_image(img0, transparent);
  put_pixel(img0, 1, 1, red);
  put_pixel(img0, 2, 1, halfGreen);

  // Frame 1 (only visible through the onionskin): a blue pixel over the
  // transparent area and another hidden behind frame 0's opaque red one.
  ImageRef image1(Image::create(IMAGE_RGB, 4, 4));
  clear_image(image1.get(), transparent);
  put_pixel(image1.get(), 0, 0, blue);
  put_pixel(image1.get(), 1, 1, blue);
  layer->addCel(std::make_shared<Cel>(frame_t(1), image1));

  std::unique_ptr<Image> preview(Image::create(IMAGE_RGB, 1, 1));
  put_pixel(preview.get(), 0, 0, yellow);

  Render render;
  render.setBgType(BgType::CHECKED);
  render.setBgZoom(true);
  render.setBgColor1(rgba(10, 10, 10, 255));
  render.setBgColor2(rgba(200, 200, 200, 255));
  render.setBgCheckedSize(gfx::Size(1, 1));

  OnionskinOptions onion(OnionskinType::MERGE);
  onion.position(OnionskinPosition::BEHIND);
  onion.prevFrames(0);
  onion.nextFrames(1);
  onion.opacityBase(128);
  onion.opacityStep(0);
  render.setOnionskin(onion);
  render.setPreviewImage(nullptr, frame_t(0), preview.get(), gfx::Point(3, 3), BlendMode::NORMAL);

  std::unique_ptr<Image> dst(Image::create(IMAGE_RGB, 4, 4));
  clear_image(dst.get(), 0);
  render.renderSprite(dst.get(), sprite, frame_t(0));

  const color_t d = rgba(10, 10, 10, 255);           // dark checker tile
  const color_t l = rgba(200, 200, 200, 255);        // light checker tile
  const color_t onionBlue = rgba(5, 5, 132, 255);    // 50% blue over d
  const color_t greenOnL = rgba(100, 227, 100, 255); // half green over l

  // Expected (golden) output; recorded from a run and checked by hand:
  // - (0,0): onionskin blue at 50% blends against the checker, not
  //          against transparency.
  // - (1,1): opaque red covers the onionskin's blue and the checker.
  // - (2,1): half-transparent green blends with the checker behind it.
  // - (3,3): the opaque preview overlay covers the checker.
  // - everything else is plain checkerboard.
  EXPECT_4X4_PIXELS(dst.get(), onionBlue, l, d, l, l, red, greenOnL, d, d, l, d, l, l, d, l, yellow);
}

TEST(Render, PixelEditsRepairOnlyMatchingComposites)
{
  Context ctx;
  Sprite* sprite = ctx.documents().add(31, 21, ColorMode::RGB)->sprite();
  Image* bottom = sprite->layer(0)->cel(0)->image();
  clear_image(bottom, rgba(10, 30, 50, 255));
  auto* layer = new LayerImage(sprite);
  sprite->folder()->addLayer(layer);
  ImageRef top(Image::create(IMAGE_RGB, 19, 12));
  clear_image(top.get(), rgba(180, 64, 128, 180));
  auto cel = std::make_shared<Cel>(frame_t(0), top);
  cel->setPosition(4, 5);
  layer->addCel(cel);

  Render renderer;
  renderer.setFlatCacheEnabled(true);
  ImageRef result(Image::create(IMAGE_RGB, 31, 21));
  auto check = [&]
  {
    renderer.renderSprite(result.get(), sprite, 0);
    Render fresh;
    fresh.setFlatCacheEnabled(true);
    ImageRef expected(Image::create(IMAGE_RGB, 31, 21));
    fresh.renderSprite(expected.get(), sprite, 0);
    for (int y = 0; y < 21; ++y)
      for (int x = 0; x < 31; ++x)
        ASSERT_EQ(expected->getPixel(x, y), result->getPixel(x, y)) << x << ", " << y;
  };
  check();
  auto edit = [&](int x)
  {
    const auto before = renderer.cachedFrameKey(sprite, 0);
    ASSERT_NE(0u, before);
    put_pixel(top.get(), x, 5, rgba(32, 44, 190, 255));
    top->incrementVersion();
    renderer.notePixelEdit(sprite, 0, before, gfx::Rect(x + 4, 10, 1, 1));
    EXPECT_EQ(0u, renderer.cachedFrameKey(sprite, 0));
  };
  edit(1);
  check();
  edit(4);
  // Another edit landed before the next draw. The pending patch is stale.
  put_pixel(bottom, 27, 7, rgba(11, 99, 27, 255));
  bottom->incrementVersion();
  check();
  edit(7);
  renderer.invalidateFlatCache();
  check();
}

TEST(Render, HoverPatchPreservesSurroundingComposite)
{
  Context ctx;
  Sprite* sprite = ctx.documents().add(64, 1, ColorMode::RGB)->sprite();
  auto* bottom = sprite->layer(0);
  clear_image(bottom->cel(0)->image(), rgba(120, 17, 55, 255));
  for (int n = 0; n < 3; ++n)
  {
    auto* layer = new LayerImage(sprite);
    sprite->folder()->addLayer(layer);
    ImageRef image(Image::create(IMAGE_RGB, 64, 1));
    for (int x = 0; x < 64; ++x)
      put_pixel(image.get(), x, 0, rgba(45 + x, n * 40, 206 - x, 65 + n * 40));
    layer->addCel(std::make_shared<Cel>(frame_t(0), image));
  }

  Render renderer;
  renderer.setFlatCacheEnabled(true);
  ImageRef original(Image::create(IMAGE_RGB, 64, 1));
  renderer.renderSprite(original.get(), sprite, 0);
  ImageRef brush(Image::create(IMAGE_RGB, 1, 1));
  clear_image(brush.get(), rgba(255, 0, 180, 255));
  Cel patch(0, brush);
  patch.setPosition(15, 0);
  renderer.setExtraImage(ExtraType::PATCH, &patch, brush.get(), BlendMode::NORMAL, bottom, 0);
  ImageRef hover(Image::create(IMAGE_RGB, 64, 1));
  renderer.renderSprite(hover.get(), sprite, 0);
  EXPECT_NE(original->getPixel(15, 0), hover->getPixel(15, 0));
  for (int x = 0; x < 64; ++x)
    if (x != 15)
      EXPECT_EQ(original->getPixel(x, 0), hover->getPixel(x, 0)) << x;
}

TEST(Render, StrokeBlocksMatchFullPreviewAcrossEdits)
{
  Context ctx;
  constexpr int w = 99, h = 67;
  Sprite* sprite = ctx.documents().add(w, h, ColorMode::RGB)->sprite();
  auto* bottom = sprite->layer(0);
  clear_image(bottom->cel(0)->image(), rgba(20, 35, 70, 255));
  auto addLayer = [&](int dx, int dy)
  {
    auto* layer = new LayerImage(sprite);
    sprite->folder()->addLayer(layer);
    ImageRef image(Image::create(IMAGE_RGB, w, h));
    for (int y = 0; y < h; ++y)
      for (int x = 0; x < w; ++x)
        put_pixel(image.get(), x, y, rgba(x * 2, y * 3, 90, 135));
    auto cel = std::make_shared<Cel>(frame_t(0), image);
    cel->setPosition(dx, dy);
    layer->addCel(cel);
    return layer;
  };
  auto* middle = addLayer(3, 4);
  auto* top = addLayer(-5, 6);
  ImageRef brush(Image::create(IMAGE_RGB, w, h));
  clear_image(brush.get(), rgba(160, 30, 80, 180));
  Render partial;
  partial.setFlatCacheEnabled(true);
  auto compare = [&](Layer* target)
  {
    Render full;
    full.setFlatCacheEnabled(true);
    for (auto* renderer : {&partial, &full})
      renderer->setPreviewImage(target, 0, brush.get(), gfx::Point(0, 0), BlendMode::NORMAL);
    ImageRef expected(Image::create(IMAGE_RGB, w, h));
    full.renderSprite(expected.get(), sprite, 0);
    for (const gfx::Rect& rect :
         {gfx::Rect(96, 64, 3, 3), gfx::Rect(31, 31, 34, 4), gfx::Rect(7, 4, 35, 42), gfx::Rect(0, 0, w, h)})
    {
      ImageRef result(Image::create(IMAGE_RGB, rect.w, rect.h));
      partial.renderSprite(result.get(), sprite, 0, gfx::Clip(0, 0, rect));
      for (int y = 0; y < rect.h; ++y)
        for (int x = 0; x < rect.w; ++x)
          ASSERT_EQ(expected->getPixel(rect.x + x, rect.y + y), result->getPixel(x, y)) << x << ", " << y;
    }
  };
  compare(middle);
  clear_image(bottom->cel(0)->image(), rgba(200, 210, 110, 255));
  bottom->cel(0)->image()->incrementVersion();
  compare(middle);
  compare(bottom);
  top->setBlendMode(BlendMode::MULTIPLY);
  compare(middle);
  compare(top);
}

TEST(Render, MagnifiedStripsMatchIndependentRows)
{
  Context ctx;
  Sprite* sprite = ctx.documents().add(31, 23, ColorMode::RGB)->sprite();
  auto* layer = new LayerImage(sprite);
  sprite->folder()->addLayer(layer);
  ImageRef image(Image::create(IMAGE_RGB, 31, 23));
  clear_image(sprite->layer(0)->cel(0)->image(), 0);
  for (int y = 0; y < 23; ++y)
    for (int x = 0; x < 31; ++x)
      put_pixel(image.get(), x, y, rgba(x * 7, y * 11, 60, (x % 3) * 110));
  layer->addCel(std::make_shared<Cel>(frame_t(0), image));

  Render renderer;
  renderer.setFlatCacheEnabled(true);
  renderer.setBgType(BgType::CHECKED);
  renderer.setBgCheckedSize(gfx::Size(3, 5));
  renderer.setBgColor1(rgba(23, 20, 30, 255));
  renderer.setBgColor2(rgba(230, 230, 210, 255));
  for (bool scaleChecker : {false, true})
  {
    renderer.setBgZoom(scaleChecker);
    for (auto zoom : {Zoom(1, 1), Zoom(3, 1), Zoom(4, 1), Zoom(8, 1)})
    {
      ImageRef actual(Image::create(IMAGE_RGB, 31, 23));
      ImageRef expected(Image::create(IMAGE_RGB, 31, 23));
      clear_image(actual.get(), 1);
      clear_image(expected.get(), 1);
      const gfx::Rect strip(3, 4, 25, 17);
      renderer.renderSprite(actual.get(), sprite, 0, gfx::Clip(2, 3, strip), zoom);
      for (int y = 0; y < strip.h; ++y)
        renderer.renderSprite(expected.get(), sprite, 0,
                              gfx::Clip(2, 3 + y, gfx::Rect(strip.x, strip.y + y, strip.w, 1)), zoom);
      for (int y = 0; y < 23; ++y)
        for (int x = 0; x < 31; ++x)
          ASSERT_EQ(expected->getPixel(x, y), actual->getPixel(x, y)) << x << ", " << y;
    }
  }
}

TEST(Render, TopLayerOverwritesPreserveGapsAndRespectBlending)
{
  Context ctx;
  Sprite* sprite = ctx.documents().add(31, 21, ColorMode::RGB)->sprite();
  clear_image(sprite->layer(0)->cel(0)->image(), rgba(25, 90, 141, 255));
  auto* layer = new LayerImage(sprite);
  sprite->folder()->addLayer(layer);
  ImageRef image(Image::create(IMAGE_RGB, 19, 12));
  clear_image(image.get(), rgba(200, 20, 90, 123));
  auto cel = std::make_shared<Cel>(frame_t(0), image);
  cel->setPosition(4, 5);
  layer->addCel(cel);
  Render renderer;
  renderer.setFlatCacheEnabled(true);
  ImageRef result(Image::create(IMAGE_RGB, 31, 21));
  ImageRef expected(Image::create(IMAGE_RGB, 31, 21));
  const std::vector<gfx::Point> points{{4, 5}, {15, 11}, {15, 11}, {22, 16}};
  auto edit = [&](int alpha, bool fast)
  {
    renderer.renderSprite(result.get(), sprite, 0);
    const auto before = renderer.cachedFrameKey(sprite, 0);
    ASSERT_NE(0u, before);
    for (const auto& p : points)
      put_pixel(image.get(), p.x - 4, p.y - 5, rgba(p.x, p.y, alpha, p.x == 22 ? alpha : 255));
    image->incrementVersion();
    renderer.notePixelEdit(sprite, 0, before, cel->bounds(), layer, points);
    ASSERT_EQ(fast, renderer.cachedFrameKey(sprite, 0) != 0);
    renderer.renderSprite(result.get(), sprite, 0);
    Render fresh;
    fresh.setFlatCacheEnabled(true);
    fresh.renderSprite(expected.get(), sprite, 0);
    for (int y = 0; y < 21; ++y)
      for (int x = 0; x < 31; ++x)
        ASSERT_EQ(expected->getPixel(x, y), result->getPixel(x, y)) << x << ", " << y;
  };
  edit(255, true);
  edit(129, false);
  edit(0, false);
  cel->setOpacity(200);
  edit(255, false);
  cel->setOpacity(255);
  layer->setBlendMode(BlendMode::MULTIPLY);
  edit(255, false);
  layer->setBlendMode(BlendMode::NORMAL);
  sprite->folder()->addLayer(new LayerImage(sprite));
  edit(255, false);
}

TEST(Render, TopIndexedOverwritesHonorTransparentSlotAndPaletteAlpha)
{
  Context ctx;
  Sprite* sprite = ctx.documents().add(2, 1, ColorMode::INDEXED)->sprite();
  sprite->setTransparentColor(42);
  Palette* palette = sprite->palette(0);
  palette->setEntry(1, rgba(40, 55, 60, 255));
  palette->setEntry(2, rgba(100, 20, 80, 255));
  palette->setEntry(3, rgba(100, 20, 80, 110));
  palette->setEntry(42, palette->getEntry(2));
  clear_image(sprite->layer(0)->cel(0)->image(), 1);
  auto* layer = new LayerImage(sprite);
  sprite->folder()->addLayer(layer);
  ImageRef image(Image::create(IMAGE_INDEXED, 2, 1));
  image->setMaskColor(42);
  clear_image(image.get(), 42);
  layer->addCel(std::make_shared<Cel>(frame_t(0), image));
  Render renderer;
  renderer.setFlatCacheEnabled(true);
  ImageRef result(Image::create(IMAGE_RGB, 2, 1));
  renderer.renderSprite(result.get(), sprite, 0);
  for (int index : {2, 3, 42})
  {
    const auto before = renderer.cachedFrameKey(sprite, 0);
    ASSERT_NE(0u, before);
    put_pixel(image.get(), 0, 0, index);
    image->incrementVersion();
    renderer.notePixelEdit(sprite, 0, before, image->bounds(), layer, {{0, 0}});
    EXPECT_EQ(index == 2, renderer.cachedFrameKey(sprite, 0) != 0);
    renderer.renderSprite(result.get(), sprite, 0);
    const auto bg = palette->getEntry(1);
    EXPECT_EQ(index == 42 ? bg : rgba_blender_normal(bg, palette->getEntry(index), 255), result->getPixel(0, 0));
    EXPECT_EQ(bg, result->getPixel(1, 0));
  }
}
