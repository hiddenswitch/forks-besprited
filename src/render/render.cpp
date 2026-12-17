// Render Library
// Aseprite  | Copyright (C) 2001-2016 David Capello
// Besprited | Copyright (C) 2026      Veritaware
//
// This file is released under the terms of the MIT license.
// Read LICENSE.txt for more information.

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "render/render.h"

#include "base/base.h"
#include "doc/blend_funcs.h"
#include "doc/blend_internals.h"
#include "doc/blend_mode.h"
#include "doc/color.h"
#include "doc/doc.h"
#include "doc/handle_anidir.h"
#include "doc/image_impl.h"
#include "doc/image_traits.h"
#include "doc/palette.h"
#include "gfx/clip.h"
#include "gfx/region.h"

#include <memory>

namespace render
{

namespace
{

inline uint64_t fnv1a_mix(uint64_t h, uint64_t v)
{
  h ^= v;
  h *= 1099511628211ULL;
  return h;
}

inline int floor_div_pos(int a, int b)
{
  return a >= 0 ? (a / b) : -((-a + b - 1) / b);
}

void hash_layer_tree(const Layer* layer, frame_t frame, uint64_t& h, bool& allCelsAtOrigin, int& visibleImageLayers)
{
  h = fnv1a_mix(h, uint64_t(layer->id()));
  h = fnv1a_mix(h, uint64_t(layer->version()));
  h = fnv1a_mix(h, uint64_t(int(layer->flags()) & ~int(LayerFlags::Collapsed)));
  if (!layer->isVisible())
    return;

  if (layer->isFolder())
  {
    const auto* folder = static_cast<const LayerFolder*>(layer);
    h = fnv1a_mix(h, 0xF01DE2ULL);
    h = fnv1a_mix(h, uint64_t(folder->opacity()));
    h = fnv1a_mix(h, uint64_t(folder->blendMode()));
    auto it = folder->getLayerBegin();
    auto end = folder->getLayerEnd();
    for (; it != end; ++it)
      hash_layer_tree(*it, frame, h, allCelsAtOrigin, visibleImageLayers);
    h = fnv1a_mix(h, 0xE0F01DULL);
  }
  else if (layer->isImage())
  {
    ++visibleImageLayers;
    const auto* imgLayer = static_cast<const LayerImage*>(layer);
    h = fnv1a_mix(h, uint64_t(imgLayer->opacity()));
    h = fnv1a_mix(h, uint64_t(imgLayer->blendMode()));
    h = fnv1a_mix(h, uint64_t(imgLayer->isBackground() ? 1 : 0));
    auto cel = layer->cel(frame);
    if (cel && cel->image())
    {
      const Image* img = cel->image();
      if (cel->x() != 0 || cel->y() != 0)
        allCelsAtOrigin = false;
      h = fnv1a_mix(h, uint64_t(cel->id()));
      h = fnv1a_mix(h, uint64_t(cel->version()));
      h = fnv1a_mix(h, uint64_t(uint32_t(cel->x())));
      h = fnv1a_mix(h, uint64_t(uint32_t(cel->y())));
      h = fnv1a_mix(h, uint64_t(cel->opacity()));
      h = fnv1a_mix(h, uint64_t(img->id()));
      h = fnv1a_mix(h, uint64_t(img->version()));
      h = fnv1a_mix(h, uint64_t(img->maskColor()));
      h = fnv1a_mix(h, uint64_t(uint32_t(img->width())));
      h = fnv1a_mix(h, uint64_t(uint32_t(img->height())));
    }
    else
    {
      h = fnv1a_mix(h, 0);
    }
  }
}

uint64_t compute_flat_scene_key(const Sprite* sprite, frame_t frame, uint64_t epoch, bool& allCelsAtOrigin,
                                int& visibleImageLayers)
{
  uint64_t h = 14695981039346656037ULL;
  h = fnv1a_mix(h, epoch);
  h = fnv1a_mix(h, uint64_t(sprite->id()));
  h = fnv1a_mix(h, uint64_t(sprite->version()));
  h = fnv1a_mix(h, uint64_t(uint32_t(sprite->width())));
  h = fnv1a_mix(h, uint64_t(uint32_t(sprite->height())));
  h = fnv1a_mix(h, uint64_t(sprite->pixelFormat()));
  h = fnv1a_mix(h, uint64_t(sprite->transparentColor()));
  h = fnv1a_mix(h, uint64_t(sprite->aseHeaderFlags()));
  h = fnv1a_mix(h, uint64_t(uint32_t(frame)));
  if (const Palette* pal = sprite->palette(frame))
  {
    h = fnv1a_mix(h, uint64_t(pal->id()));
    h = fnv1a_mix(h, uint64_t(pal->version()));
  }
  allCelsAtOrigin = true;
  visibleImageLayers = 0;
  hash_layer_tree(sprite->folder(), frame, h, allCelsAtOrigin, visibleImageLayers);
  return h ? h : 1ULL;
}

//////////////////////////////////////////////////////////////////////
// Scaled composite

template <class DstTraits, class SrcTraits> class BlenderHelper
{
  BlendFunc m_blendFunc;
  color_t m_mask_color;

public:
  BlenderHelper(const Image* src, const Palette* pal, BlendMode blendMode)
  {
    m_blendFunc = SrcTraits::get_blender(blendMode);
    m_mask_color = src->maskColor();
  }
  inline typename DstTraits::pixel_t operator()(const typename DstTraits::pixel_t& dst,
                                                const typename SrcTraits::pixel_t& src, int opacity)
  {
    if (src != m_mask_color)
      return (*m_blendFunc)(dst, src, opacity);
    else
      return dst;
  }
};

template <> class BlenderHelper<RgbTraits, GrayscaleTraits>
{
  BlendFunc m_blendFunc;
  color_t m_mask_color;

public:
  BlenderHelper(const Image* src, const Palette* pal, BlendMode blendMode)
  {
    m_blendFunc = RgbTraits::get_blender(blendMode);
    m_mask_color = src->maskColor();
  }
  inline RgbTraits::pixel_t operator()(const RgbTraits::pixel_t& dst, const GrayscaleTraits::pixel_t& src, int opacity)
  {
    if (src != m_mask_color)
    {
      int v = graya_getv(src);
      return (*m_blendFunc)(dst, rgba(v, v, v, graya_geta(src)), opacity);
    }
    else
      return dst;
  }
};

template <> class BlenderHelper<RgbTraits, IndexedTraits>
{
  const Palette* m_pal;
  BlendMode m_blendMode;
  BlendFunc m_blendFunc;
  color_t m_mask_color;

public:
  BlenderHelper(const Image* src, const Palette* pal, BlendMode blendMode)
  {
    m_blendMode = blendMode;
    m_blendFunc = RgbTraits::get_blender(blendMode);
    m_mask_color = src->maskColor();
    m_pal = pal;
  }
  inline RgbTraits::pixel_t operator()(const RgbTraits::pixel_t& dst, const IndexedTraits::pixel_t& src, int opacity)
  {
    if (m_blendMode == BlendMode::SRC)
    {
      return m_pal->getEntry(src);
    }
    else
    {
      if (src != m_mask_color)
      {
        return (*m_blendFunc)(dst, m_pal->getEntry(src), opacity);
      }
      else
        return dst;
    }
  }
};

template <> class BlenderHelper<IndexedTraits, IndexedTraits>
{
  const Palette* m_pal;
  BlendMode m_blendMode;
  BlendFunc m_blendFunc;
  color_t m_mask_color;

public:
  BlenderHelper(const Image* src, const Palette* pal, BlendMode blendMode)
  {
    m_pal = pal;
    m_blendMode = blendMode;
    m_blendFunc = RgbTraits::get_blender(blendMode);
    m_mask_color = src->maskColor();
  }
  inline IndexedTraits::pixel_t operator()(const IndexedTraits::pixel_t& dst, const IndexedTraits::pixel_t& src,
                                           int opacity)
  {
    if (m_blendMode == BlendMode::SRC)
      return src;

    if (src == m_mask_color)
      return dst;

    // Nothing to blend with (or Normal blending): plain index copy.
    if (dst == m_mask_color || m_blendMode == BlendMode::NORMAL || !m_pal || !m_blendFunc)
      return src;

    // Blend in RGB through the palette and map back to the closest entry.
    const color_t blended = (*m_blendFunc)(m_pal->getEntry(dst), m_pal->getEntry(src), opacity);
    if (rgba_geta(blended) == 0)
      return m_mask_color;

    return m_pal->findBestfit(rgba_getr(blended), rgba_getg(blended), rgba_getb(blended), rgba_geta(blended),
                              m_mask_color);
  }
};

template <class DstTraits, class SrcTraits>
void composite_image_without_scale(Image* dst, const Image* src, const Palette* pal, const gfx::Clip& _area,
                                   const int opacity, const BlendMode blendMode, const Zoom& zoom)
{
  ASSERT(dst);
  ASSERT(src);
  ASSERT(DstTraits::pixel_format == dst->pixelFormat());
  ASSERT(SrcTraits::pixel_format == src->pixelFormat());

  BlenderHelper<DstTraits, SrcTraits> blender(src, pal, blendMode);

  gfx::Clip area = _area;
  if (!area.clip(dst->width(), dst->height(), src->width(), src->height()))
    return;

  gfx::Rect srcBounds = area.srcBounds();
  gfx::Rect dstBounds = area.dstBounds();
  int bottom = area.dst.y + area.size.h - 1;

  ASSERT(!srcBounds.isEmpty());

  // Cached viewport repairs composite the changed area once per layer.
  // Walk contiguous RGB rows and skip blending fully opaque normal pixels.
  if constexpr (DstTraits::pixel_format == IMAGE_RGB && SrcTraits::pixel_format == IMAGE_RGB)
  {
    if (blendMode == BlendMode::NORMAL)
    {
      const color_t mask = src->maskColor();
      for (int y = 0; y < srcBounds.h; ++y)
      {
        const auto* from = reinterpret_cast<const color_t*>(src->getPixelAddress(srcBounds.x, srcBounds.y + y));
        auto* to = reinterpret_cast<color_t*>(dst->getPixelAddress(dstBounds.x, dstBounds.y + y));
        for (int x = 0; x < srcBounds.w; ++x)
        {
          const auto pixel = from[x];
          if (pixel != mask)
            to[x] = opacity == 255 && rgba_geta(pixel) == 255 ? pixel : rgba_blender_normal(to[x], pixel, opacity);
        }
      }
      return;
    }
  }

  // Lock all necessary bits
  const LockImageBits<SrcTraits> srcBits(src, srcBounds);
  LockImageBits<DstTraits> dstBits(dst, dstBounds);
  typename LockImageBits<SrcTraits>::const_iterator src_it = srcBits.begin();
  typename LockImageBits<DstTraits>::iterator dst_it, dst_end;

  // For each line to draw of the source image...
  dstBounds.h = 1;
  for (int y = 0; y < srcBounds.h; ++y)
  {
    dst_it = dstBits.begin_area(dstBounds);
    dst_end = dstBits.end_area(dstBounds);

    for (int x = 0; x < srcBounds.w; ++x)
    {
      ASSERT(src_it >= srcBits.begin() && src_it < srcBits.end());
      ASSERT(dst_it >= dstBits.begin() && dst_it < dstBits.end());
      *dst_it = blender(*dst_it, *src_it, opacity);
      ++src_it;
      ++dst_it;
    }

    if (++dstBounds.y > bottom)
      break;
  }
}

template <class DstTraits, class SrcTraits>
void composite_image_scale_up(Image* dst, const Image* src, const Palette* pal, const gfx::Clip& _area,
                              const int opacity, const BlendMode blendMode, const Zoom& zoom)
{
  ASSERT(dst);
  ASSERT(src);
  ASSERT(DstTraits::pixel_format == dst->pixelFormat());
  ASSERT(SrcTraits::pixel_format == src->pixelFormat());

  BlenderHelper<DstTraits, SrcTraits> blender(src, pal, blendMode);
  int px_x, px_y;

  gfx::Clip area = _area;
  if (!area.clip(dst->width(), dst->height(), zoom.apply(src->width()), zoom.apply(src->height())))
    return;

  int px_w = zoom.apply(1);
  int px_h = zoom.apply(1);
  int first_px_w = px_w - (area.src.x % px_w);
  int first_px_h = px_h - (area.src.y % px_h);
  gfx::Rect srcBounds = zoom.remove(area.srcBounds());
  gfx::Rect dstBounds = area.dstBounds();
  int bottom = area.dst.y + area.size.h - 1;
  int line_h;

  if ((area.src.x + area.size.w) % px_w > 0)
    ++srcBounds.w;
  if ((area.src.y + area.size.h) % px_h > 0)
    ++srcBounds.h;

  if (srcBounds.isEmpty())
    return;

  // the scanline variable is used to blend src/dst pixels one time for each
  // pixel
  using Scanline = std::vector<typename DstTraits::pixel_t>;
  Scanline scanline(srcBounds.w);
  typename Scanline::iterator scanline_it;
  // Only read inside ASSERT(), which compiles away entirely outside _DEBUG
  // builds (see base/debug.h) - hence [[maybe_unused]] rather than #ifdef
  // _DEBUG, for consistency with the other composite functions below that
  // already declare their end iterators unconditionally.
  [[maybe_unused]] typename Scanline::iterator scanline_end = scanline.end();

  // Lock all necessary bits
  const LockImageBits<SrcTraits> srcBits(src, srcBounds);
  LockImageBits<DstTraits> dstBits(dst, dstBounds);
  typename LockImageBits<SrcTraits>::const_iterator src_it = srcBits.begin();
  [[maybe_unused]] typename LockImageBits<SrcTraits>::const_iterator src_end = srcBits.end();
  typename LockImageBits<DstTraits>::iterator dst_it, dst_end;

  // For each line to draw of the source image...
  dstBounds.h = 1;
  for (int y = 0; y < srcBounds.h; ++y)
  {
    dst_it = dstBits.begin_area(dstBounds);
    dst_end = dstBits.end_area(dstBounds);

    // Read 'src' and 'dst' and blend them, put the result in `scanline'
    scanline_it = scanline.begin();
    for (int x = 0; x < srcBounds.w; ++x)
    {
      ASSERT(src_it >= srcBits.begin() && src_it < src_end);
      ASSERT(dst_it >= dstBits.begin() && dst_it < dst_end);
      ASSERT(scanline_it >= scanline.begin() && scanline_it < scanline_end);

      *scanline_it = blender(*dst_it, *src_it, opacity);
      ++src_it;

      int delta;
      if (x == 0)
        delta = first_px_w;
      else
        delta = px_w;

      while (dst_it != dst_end && delta-- > 0)
        ++dst_it;

      ++scanline_it;
    }

    // Get the 'height' of the line to be painted in 'dst'
    if ((y == 0) && (first_px_h > 0))
      line_h = first_px_h;
    else
      line_h = px_h;

    // Draw the line in 'dst'
    for (px_y = 0; px_y < line_h; ++px_y)
    {
      dst_it = dstBits.begin_area(dstBounds);
      dst_end = dstBits.end_area(dstBounds);
      scanline_it = scanline.begin();

      int x = 0;

      // first pixel
      for (px_x = 0; px_x < first_px_w; ++px_x)
      {
        ASSERT(scanline_it != scanline_end);
        ASSERT(dst_it != dst_end);

        *dst_it = *scanline_it;

        ++dst_it;
        if (dst_it == dst_end)
          goto done_with_line;
      }

      ++scanline_it;
      ++x;

      // the rest of the line
      for (; x < srcBounds.w; ++x)
      {
        for (px_x = 0; px_x < px_w; ++px_x)
        {
          ASSERT(dst_it != dst_end);

          *dst_it = *scanline_it;

          ++dst_it;
          if (dst_it == dst_end)
            goto done_with_line;
        }

        ++scanline_it;
      }

    done_with_line:;
      if (++dstBounds.y > bottom)
        goto done_with_blit;
    }
  }

done_with_blit:;
}

template <class DstTraits, class SrcTraits>
void composite_image_scale_down(Image* dst, const Image* src, const Palette* pal, const gfx::Clip& _area,
                                const int opacity, const BlendMode blendMode, const Zoom& zoom)
{
  ASSERT(dst);
  ASSERT(src);
  ASSERT(DstTraits::pixel_format == dst->pixelFormat());
  ASSERT(SrcTraits::pixel_format == src->pixelFormat());

  BlenderHelper<DstTraits, SrcTraits> blender(src, pal, blendMode);
  int unbox_w = zoom.remove(1);
  int unbox_h = zoom.remove(1);

  gfx::Clip area = _area;
  if (!area.clip(dst->width(), dst->height(), zoom.apply(src->width()), zoom.apply(src->height())))
    return;

  gfx::Rect srcBounds = zoom.remove(area.srcBounds());
  gfx::Rect dstBounds = area.dstBounds();
  int bottom = area.dst.y + area.size.h - 1;

  if (srcBounds.isEmpty())
    return;

  // Lock all necessary bits
  const LockImageBits<SrcTraits> srcBits(src, srcBounds);
  LockImageBits<DstTraits> dstBits(dst, dstBounds);
  typename LockImageBits<SrcTraits>::const_iterator src_it = srcBits.begin();
  typename LockImageBits<SrcTraits>::const_iterator src_end = srcBits.end();
  typename LockImageBits<DstTraits>::iterator dst_it, dst_end;

  // For each line to draw of the source image...
  dstBounds.h = 1;
  for (int y = 0; y < srcBounds.h; y += unbox_h)
  {
    dst_it = dstBits.begin_area(dstBounds);
    dst_end = dstBits.end_area(dstBounds);

    for (int x = 0; x < srcBounds.w; x += unbox_w)
    {
      ASSERT(src_it >= srcBits.begin() && src_it < src_end);
      ASSERT(dst_it >= dstBits.begin() && dst_it < dst_end);

      *dst_it = blender(*dst_it, *src_it, opacity);

      // Skip source pixels
      for (int delta = 0; delta < unbox_w && src_it != src_end; ++delta)
        ++src_it;

      ++dst_it;
    }

    if (++dstBounds.y > bottom)
      break;

    // Skip lines
    for (int delta = 0; delta < srcBounds.w * (unbox_h - 1) && src_it != src_end; ++delta)
      ++src_it;
  }
}

template <class DstTraits, class SrcTraits> CompositeImageFunc get_image_composition_impl(Zoom zoom)
{
  if (zoom.scale() == 1.0)
    return composite_image_without_scale<DstTraits, SrcTraits>;
  else if (zoom.scale() > 1.0)
    return composite_image_scale_up<DstTraits, SrcTraits>;
  else
    return composite_image_scale_down<DstTraits, SrcTraits>;
}

CompositeImageFunc get_image_composition(PixelFormat dstFormat, PixelFormat srcFormat, const Zoom& zoom)
{
  switch (srcFormat)
  {

  case IMAGE_RGB:
    switch (dstFormat)
    {
    case IMAGE_RGB:
      return get_image_composition_impl<RgbTraits, RgbTraits>(zoom);
    case IMAGE_GRAYSCALE:
      return get_image_composition_impl<GrayscaleTraits, RgbTraits>(zoom);
    case IMAGE_INDEXED:
      return get_image_composition_impl<IndexedTraits, RgbTraits>(zoom);
    }
    break;

  case IMAGE_GRAYSCALE:
    switch (dstFormat)
    {
    case IMAGE_RGB:
      return get_image_composition_impl<RgbTraits, GrayscaleTraits>(zoom);
    case IMAGE_GRAYSCALE:
      return get_image_composition_impl<GrayscaleTraits, GrayscaleTraits>(zoom);
    case IMAGE_INDEXED:
      return get_image_composition_impl<IndexedTraits, GrayscaleTraits>(zoom);
    }
    break;

  case IMAGE_INDEXED:
    switch (dstFormat)
    {
    case IMAGE_RGB:
      return get_image_composition_impl<RgbTraits, IndexedTraits>(zoom);
    case IMAGE_GRAYSCALE:
      return get_image_composition_impl<GrayscaleTraits, IndexedTraits>(zoom);
    case IMAGE_INDEXED:
      return get_image_composition_impl<IndexedTraits, IndexedTraits>(zoom);
    }
    break;
  }

  ASSERT(false && "Invalid pixel formats");
  return nullptr;
}

} // anonymous namespace

Render::Render()
  : m_sprite(nullptr)
  , m_currentLayer(nullptr)
  , m_currentFrame(0)
  , m_extraType(ExtraType::NONE)
  , m_extraCel(nullptr)
  , m_extraImage(nullptr)
  , m_bgType(BgType::TRANSPARENT)
  , m_bgCheckedSize(16, 16)
  , m_globalOpacity(255)
  , m_selectedLayer(nullptr)
  , m_selectedFrame(-1)
  , m_previewImage(nullptr)
  , m_previewBlendMode(BlendMode::NORMAL)
  , m_onionskin(OnionskinType::NONE)
{
}

void Render::setBgType(BgType type)
{
  m_bgType = type;
}

void Render::setBgZoom(bool state)
{
  m_bgZoom = state;
}

void Render::setBgColor1(color_t color)
{
  m_bgColor1 = color;
}

void Render::setBgColor2(color_t color)
{
  m_bgColor2 = color;
}

void Render::setBgCheckedSize(const gfx::Size& size)
{
  m_bgCheckedSize = size;
}

void Render::setPreviewImage(const Layer* layer, const frame_t frame, const Image* image, const gfx::Point& pos,
                             const BlendMode blendMode)
{
  m_selectedLayer = layer;
  m_selectedFrame = frame;
  m_previewImage = image;
  m_previewPos = pos;
  m_previewBlendMode = blendMode;
}

void Render::setExtraImage(ExtraType type, const Cel* cel, const Image* image, BlendMode blendMode,
                           const Layer* currentLayer, frame_t currentFrame)
{
  m_extraType = type;
  m_extraCel = cel;
  m_extraImage = image;
  m_extraBlendMode = blendMode;
  m_currentLayer = currentLayer;
  m_currentFrame = currentFrame;
}

void Render::removePreviewImage()
{
  m_previewImage = nullptr;
}

void Render::removeExtraImage()
{
  m_extraType = ExtraType::NONE;
  m_extraCel = nullptr;
}

void Render::setOnionskin(const OnionskinOptions& options)
{
  m_onionskin = options;
}

void Render::disableOnionskin()
{
  m_onionskin.type(OnionskinType::NONE);
}

std::uint64_t Render::cachedFrameKey(const Sprite* sprite, frame_t frame) const
{
  if (!m_flatCacheEnabled || !m_flatCacheImage)
    return 0;
  bool origin = true;
  int visible = 0;
  const auto key = compute_flat_scene_key(sprite, frame, m_flatCacheEpoch, origin, visible);
  return key == m_flatCacheKey ? key : 0;
}

// Only a known pixel-only transaction may reuse the previous composite.
// An intervening change to any layer, cel, palette or frame forces a rebuild.
void Render::notePixelEdit(const Sprite* sprite, frame_t frame, std::uint64_t before, const gfx::Rect& bounds,
                           const Layer* layer, const std::vector<gfx::Point>& points)
{
  if (!before || before != m_flatCacheKey || bounds.isEmpty() || !sprite->bounds().contains(bounds))
    return;
  bool origin = true;
  int visible = 0;
  m_patchKey = compute_flat_scene_key(sprite, frame, m_flatCacheEpoch, origin, visible);
  m_patchBounds = bounds;

  // An opaque overwrite at the top of a normal stack is the final
  // composite. Preserve the gaps in a sparse edit without blending
  // every underlying layer into its entire bounding rectangle.
  if (!layer || points.empty() || layer->parent() != sprite->folder() || layer->getNext() || !layer->isImage() ||
      !layer->isVisibleHierarchy() || layer->isBackground() ||
      (sprite->pixelFormat() != IMAGE_RGB && sprite->pixelFormat() != IMAGE_INDEXED))
    return;
  const auto* top = static_cast<const LayerImage*>(layer);
  const auto cel = layer->cel(frame);
  if (top->opacity() != 255 || top->blendMode() != BlendMode::NORMAL || !cel || cel->opacity() != 255 ||
      !cel->bounds().contains(bounds))
    return;
  const auto* image = cel->image();
  const auto* palette = sprite->pixelFormat() == IMAGE_INDEXED ? sprite->palette(frame) : nullptr;
  const auto colorAt = [&](const gfx::Point& p) -> color_t
  {
    const auto value = image->getPixel(p.x - cel->x(), p.y - cel->y());
    if (value == image->maskColor())
      return 0;
    return palette ? palette->getEntry(value) : value;
  };
  for (const auto& p : points)
  {
    if (!bounds.contains(p))
      return;
    if (rgba_geta(colorAt(p)) != 255)
      return;
  }
  for (const auto& p : points)
    m_flatCacheImage->putPixel(p.x, p.y, colorAt(p));
  m_flatCacheKey = m_patchKey;
  m_patchKey = 0;
}

void Render::renderSprite(Image* dstImage, const Sprite* sprite, frame_t frame)
{
  renderSprite(dstImage, sprite, frame, gfx::Clip(sprite->bounds()), Zoom(1, 1));
}

void Render::renderSprite(Image* dstImage, const Sprite* sprite, frame_t frame, const gfx::Clip& area)
{
  renderSprite(dstImage, sprite, frame, area, Zoom(1, 1));
}

void Render::renderLayer(Image* dstImage, const Layer* layer, frame_t frame)
{
  renderLayer(dstImage, layer, frame, gfx::Clip(layer->sprite()->bounds()));
}

void Render::renderLayer(Image* dstImage, const Layer* layer, frame_t frame, const gfx::Clip& area, BlendMode blendMode)
{
  m_sprite = layer->sprite();

  CompositeImageFunc compositeImage =
      get_image_composition(dstImage->pixelFormat(), m_sprite->pixelFormat(), Zoom(1, 1));
  if (!compositeImage)
    return;

  m_globalOpacity = 255;
  renderLayer(layer, dstImage, area, frame, Zoom(1, 1), compositeImage, true, true, blendMode);
}

void Render::renderSprite(Image* dstImage, const Sprite* sprite, frame_t frame, const gfx::Clip& _area, Zoom zoom)
{
  gfx::Clip area = _area;
  m_sprite = sprite;

  CompositeImageFunc compositeImage = get_image_composition(dstImage->pixelFormat(), m_sprite->pixelFormat(), zoom);
  if (!compositeImage)
    return;

  const LayerImage* bgLayer = m_sprite->backgroundLayer();
  color_t bg_color = 0;
  if (m_sprite->pixelFormat() == IMAGE_INDEXED)
  {
    switch (dstImage->pixelFormat())
    {
    case IMAGE_RGB:
    case IMAGE_GRAYSCALE:
      if (bgLayer && bgLayer->isVisible())
        bg_color = m_sprite->palette(frame)->getEntry(m_sprite->transparentColor());
      break;
    case IMAGE_INDEXED:
      bg_color = m_sprite->transparentColor();
      break;
    }
  }

  // Checked background pattern, composited underneath the sprite (see
  // below) instead of being baked into dstImage up front: if it were
  // baked in now, every genuinely-transparent pixel would look opaque to
  // the layers' blend functions, which use backdrop alpha to decide when
  // to fall back to Normal blending (blend_funcs.cpp).
  const auto computeCheckerTileSize = [&](Zoom z) -> gfx::Size
  {
    int tw = m_bgCheckedSize.w;
    int th = m_bgCheckedSize.h;
    if (m_bgZoom)
    {
      tw = z.apply(tw);
      th = z.apply(th);
    }
    const int minTile = std::max(1, z.apply(1));
    if (tw < minTile)
      tw = minTile;
    if (th < minTile)
      th = minTile;
    return {tw, th};
  };

  // Fast path for persistent interactive viewports (Editor & PreviewEditor):
  // cache the 1x composited IMAGE_RGB sprite frame (pre-checkerboard, preserving
  // true alpha) keyed by doc::Object versions + layer/cel attributes, and fuse
  // zoom + checkerboard blending into a single write-only pass over dstImage.
  // When a transient extraCel (e.g. a 1x1 BrushPreview) is active, serve all
  // non-overlapping regions from the 1x cache without evicting it, and fall
  // through only for the tiny extraCel overlap rectangle.
  if (m_flatCacheEnabled && dstImage->pixelFormat() == IMAGE_RGB &&
      (m_bgType == BgType::CHECKED || m_bgType == BgType::TRANSPARENT) &&
      m_onionskin.type() == OnionskinType::NONE && m_sprite->width() > 0 &&
      m_sprite->height() > 0 && int64_t(m_sprite->width()) * m_sprite->height() <= 4194304)
  {
    const bool hasActivePreview =
        (m_previewImage != nullptr && m_selectedLayer != nullptr && m_selectedLayer->isImage() &&
         m_selectedLayer->isVisibleHierarchy() && m_selectedFrame == frame &&
         (m_extraType == ExtraType::NONE || m_extraImage == nullptr));

    // Split the stack only for an active stroke. Hover patches use the
    // clipped path below so rounding outside the brush matches a repaint.
    if (hasActivePreview)
    {
      const Layer* targetLayer = m_selectedLayer;
      bool hasNonTrivialGroup = false;
      std::vector<const LayerImage*> visibleLayers;
      auto collectFlatVisibleLayers = [&](auto& self, const Layer* node) -> void
      {
        if (!node->isVisible() || hasNonTrivialGroup)
          return;
        if (node->isFolder())
        {
          const auto* folder = static_cast<const LayerFolder*>(node);
          if (node != m_sprite->folder() && m_sprite->hasGroupOpacityFlag() &&
              (folder->opacity() < 255 || folder->blendMode() != BlendMode::NORMAL))
          {
            hasNonTrivialGroup = true;
            return;
          }
          for (auto it = folder->getLayerBegin(), end = folder->getLayerEnd(); it != end; ++it)
            self(self, *it);
        }
        else if (node->isImage())
        {
          visibleLayers.push_back(static_cast<const LayerImage*>(node));
        }
      };
      collectFlatVisibleLayers(collectFlatVisibleLayers, m_sprite->folder());

      int targetPos = -1;
      if (!hasNonTrivialGroup && visibleLayers.size() >= 2)
      {
        for (size_t i = 0; i < visibleLayers.size(); ++i)
        {
          if (visibleLayers[i] == targetLayer)
          {
            targetPos = int(i);
            break;
          }
        }
      }

      CompositeImageFunc comp1x =
          (targetPos >= 0) ? get_image_composition(IMAGE_RGB, m_sprite->pixelFormat(), Zoom(1, 1)) : nullptr;
      CompositeImageFunc compRgb1x =
          (targetPos >= 0) ? get_image_composition(IMAGE_RGB, IMAGE_RGB, Zoom(1, 1)) : nullptr;

      if (targetPos >= 0 && comp1x && compRgb1x)
      {
        bool allCelsAtOrigin = true;
        int visibleCount = 0;
        const uint64_t sceneKey =
            compute_flat_scene_key(m_sprite, frame, m_flatCacheEpoch, allCelsAtOrigin, visibleCount);
        const uint64_t targetId = uint64_t(targetLayer->id());
        const int sprW = m_sprite->width();
        const int sprH = m_sprite->height();
        const Palette* pal = m_sprite->palette(frame);

        if (!m_sandwichBelowImage || m_sandwichBelowImage->width() != sprW ||
            m_sandwichBelowImage->height() != sprH || m_sandwichKey != sceneKey || m_sandwichLayerId != targetId)
        {
          if (!m_sandwichBelowBuffer)
            m_sandwichBelowBuffer.reset(new doc::ImageBuffer());
          m_sandwichBelowImage.reset(Image::create(IMAGE_RGB, sprW, sprH, m_sandwichBelowBuffer));
          m_sandwichValid.clear();
          m_sandwichAboveAllNormal = true;
          for (size_t i = size_t(targetPos + 1); i < visibleLayers.size(); ++i)
          {
            if (visibleLayers[i]->isBackground() || visibleLayers[i]->blendMode() != BlendMode::NORMAL)
            {
              m_sandwichAboveAllNormal = false;
              break;
            }
          }

          if (m_sandwichAboveAllNormal)
          {
            if (!m_sandwichAboveBuffer)
              m_sandwichAboveBuffer.reset(new doc::ImageBuffer());
            m_sandwichAboveImage.reset(Image::create(IMAGE_RGB, sprW, sprH, m_sandwichAboveBuffer));
          }

          m_sandwichKey = sceneKey;
          m_sandwichLayerId = targetId;
        }

        const gfx::Rect dstRect = area.dstBounds().createIntersection(dstImage->bounds());
        if (dstRect.isEmpty())
          return;

        const int offX = area.src.x + (dstRect.x - area.dst.x);
        const int offY = area.src.y + (dstRect.y - area.dst.y);
        const int sx0 = std::clamp(zoom.remove(offX), 0, sprW);
        const int sy0 = std::clamp(zoom.remove(offY), 0, sprH);
        const int sx1 = std::clamp(zoom.remove(offX + dstRect.w - 1) + 1, sx0, sprW);
        const int sy1 = std::clamp(zoom.remove(offY + dstRect.h - 1) + 1, sy0, sprH);
        const int subW = std::max(1, sx1 - sx0);
        const int subH = std::max(1, sy1 - sy0);

        if (!m_sandwichScratchBuffer)
          m_sandwichScratchBuffer.reset(new doc::ImageBuffer());
        std::unique_ptr<Image> patch1x(Image::create(IMAGE_RGB, subW, subH, m_sandwichScratchBuffer));

        if (sx1 > sx0 && sy1 > sy0)
        {
          // Populate only the blocks touched by the stroke. Rendering the entire
          // stack twice (editor and preview) delays the first dab on large files.
          constexpr int block = 32;
          const int x = sx0 / block * block;
          const int y = sy0 / block * block;
          const int endX = std::min(sprW, (sx1 + block - 1) / block * block);
          const int endY = std::min(sprH, (sy1 + block - 1) / block * block);
          gfx::Region missing(gfx::Rect(x, y, endX - x, endY - y));
          missing -= m_sandwichValid;
          for (const gfx::Rect& bounds : missing)
          {
            const color_t initBg =
                (bgLayer && bgLayer->isVisible() && (m_bgType == BgType::TRANSPARENT || rgba_geta(bg_color) == 255))
                    ? bg_color
                    : 0;
            fill_rect(m_sandwichBelowImage.get(), bounds, initBg);

            const gfx::Clip clip(bounds);
            // Background layers first, then transparent layers strictly below targetPos
            for (int pass = 0; pass < 2; ++pass)
            {
              const bool wantBg = (pass == 0);
              for (int i = 0; i < targetPos; ++i)
              {
                const LayerImage* l = visibleLayers[size_t(i)];
                if (l->isBackground() != wantBg)
                  continue;
                auto cel = l->cel(frame);
                if (!cel || !cel->image())
                  continue;
                int t;
                const int op = MUL_UN8(cel->opacity(), l->opacity(), t);
                renderCel(m_sandwichBelowImage.get(), cel->image(), pal, cel->position(), clip, comp1x, op,
                          l->blendMode(), Zoom(1, 1));
              }
            }

            if (m_sandwichAboveAllNormal)
            {
              fill_rect(m_sandwichAboveImage.get(), bounds, 0);
              for (size_t i = size_t(targetPos + 1); i < visibleLayers.size(); ++i)
              {
                const LayerImage* l = visibleLayers[i];
                auto cel = l->cel(frame);
                if (!cel || !cel->image())
                  continue;
                int t;
                const int op = MUL_UN8(cel->opacity(), l->opacity(), t);
                renderCel(m_sandwichAboveImage.get(), cel->image(), pal, cel->position(), clip, comp1x, op,
                          BlendMode::NORMAL, Zoom(1, 1));
              }
            }
          }
          m_sandwichValid |= missing;

          for (int y = 0; y < subH; ++y)
          {
            std::memcpy(patch1x->getPixelAddress(0, y), m_sandwichBelowImage->getPixelAddress(sx0, sy0 + y),
                        size_t(subW) * sizeof(uint32_t));
          }
          const gfx::Clip patchClip(0, 0, sx0, sy0, subW, subH);
          const auto* targetImgLayer = static_cast<const LayerImage*>(targetLayer);
          auto targetCel = targetLayer->cel(frame);

          if (targetCel)
          {
            int t;
            const int op = MUL_UN8(targetCel->opacity(), targetImgLayer->opacity(), t);
            renderCel(patch1x.get(), m_previewImage, pal, m_previewPos, patchClip, comp1x, op,
                      targetImgLayer->blendMode(), Zoom(1, 1));
          }

          if (m_sandwichAboveAllNormal && m_sandwichAboveImage)
          {
            compRgb1x(patch1x.get(), m_sandwichAboveImage.get(), pal, patchClip, 255, BlendMode::NORMAL, Zoom(1, 1));
          }
          else
          {
            for (size_t i = size_t(targetPos + 1); i < visibleLayers.size(); ++i)
            {
              const LayerImage* l = visibleLayers[i];
              if (l->isBackground())
                continue;
              auto cel = l->cel(frame);
              if (!cel || !cel->image())
                continue;
              int t;
              const int op = MUL_UN8(cel->opacity(), l->opacity(), t);
              renderCel(patch1x.get(), cel->image(), pal, cel->position(), patchClip, comp1x, op, l->blendMode(),
                        Zoom(1, 1));
            }
          }
        }
        else
        {
          fill_rect(patch1x.get(), patch1x->bounds(), 0);
        }

        const bool useChecker =
            (m_bgType == BgType::CHECKED) && !(bgLayer && bgLayer->isVisible() && rgba_geta(bg_color) == 255);
        color_t c1 = bg_color;
        color_t c2 = bg_color;
        gfx::Size tile{1, 1};
        if (m_bgType == BgType::CHECKED)
        {
          if (!useChecker)
          {
            c1 = c2 = bg_color;
          }
          else if (bgLayer && bgLayer->isVisible() && rgba_geta(bg_color) > 0)
          {
            c1 = rgba_blender_normal(m_bgColor1, bg_color, 255);
            c2 = rgba_blender_normal(m_bgColor2, bg_color, 255);
            tile = computeCheckerTileSize(zoom);
          }
          else
          {
            c1 = m_bgColor1;
            c2 = m_bgColor2;
            tile = computeCheckerTileSize(zoom);
          }
        }

        for (int dy = 0; dy < dstRect.h; ++dy)
        {
          const int sy = offY + dy;
          const int srcY = zoom.remove(sy);
          const uint32_t* srcRow =
              (srcY >= sy0 && srcY < sy1)
                  ? reinterpret_cast<const uint32_t*>(patch1x->getPixelAddress(0, srcY - sy0))
                  : nullptr;
          uint32_t* dstRow = reinterpret_cast<uint32_t*>(dstImage->getPixelAddress(dstRect.x, dstRect.y + dy));
          const int vTile = useChecker ? floor_div_pos(sy, tile.h) : 0;

          for (int dx = 0; dx < dstRect.w; ++dx)
          {
            const int sx = offX + dx;
            const int srcX = zoom.remove(sx);
            const uint32_t fg = (srcRow && srcX >= sx0 && srcX < sx1) ? srcRow[srcX - sx0] : 0;
            const uint32_t a = rgba_geta(fg);
            if (a == 255)
            {
              dstRow[dx] = fg;
            }
            else
            {
              const color_t bg = (useChecker && (((floor_div_pos(sx, tile.w) + vTile) & 1) != 0)) ? c2 : c1;
              dstRow[dx] = (a == 0) ? bg : rgba_blender_normal(bg, fg, 255);
            }
          }
        }
        return;
      }
    }
  }

  if (m_flatCacheEnabled && dstImage->pixelFormat() == IMAGE_RGB &&
      (m_bgType == BgType::CHECKED || m_bgType == BgType::TRANSPARENT) &&
      m_previewImage == nullptr && m_onionskin.type() == OnionskinType::NONE && m_sprite->width() > 0 &&
      m_sprite->height() > 0 && int64_t(m_sprite->width()) * m_sprite->height() <= 4194304)
  {
    gfx::Rect extraOverlap;
    if (m_extraType != ExtraType::NONE && m_extraCel != nullptr && m_extraImage != nullptr &&
        m_extraCel->frame() == frame && frame == m_currentFrame)
    {
      gfx::Rect extraArea(m_extraCel->x(), m_extraCel->y(), m_extraImage->width(), m_extraImage->height());
      extraArea = zoom.apply(extraArea);
      if (zoom.scale() < 1.0)
      {
        extraArea.w--;
        extraArea.h--;
      }
      if (extraArea.w < 1)
        extraArea.w = 1;
      if (extraArea.h < 1)
        extraArea.h = 1;
      extraOverlap = area.srcBounds().createIntersection(extraArea);
    }

    if (extraOverlap != area.srcBounds())
    {
      bool allCelsAtOrigin = true;
      int visibleImageLayers = 0;
      const uint64_t sceneKey =
          compute_flat_scene_key(m_sprite, frame, m_flatCacheEpoch, allCelsAtOrigin, visibleImageLayers);
      if (visibleImageLayers >= 2)
      {
        const int sprW = m_sprite->width();
        const int sprH = m_sprite->height();
        if (!m_flatCacheImage || m_flatCacheImage->width() != sprW || m_flatCacheImage->height() != sprH ||
            m_flatCacheKey != sceneKey)
        {
          CompositeImageFunc comp1x = get_image_composition(IMAGE_RGB, m_sprite->pixelFormat(), Zoom(1, 1));
          if (comp1x)
          {
            const bool repair = m_flatCacheImage && m_patchKey && m_patchKey == sceneKey &&
                                m_flatCacheImage->width() == sprW && m_flatCacheImage->height() == sprH;
            const auto bounds = repair ? m_patchBounds : m_sprite->bounds();
            m_patchKey = 0;
            if (!repair)
            {
              if (!m_flatCacheBuffer)
                m_flatCacheBuffer.reset(new doc::ImageBuffer());
              m_flatCacheImage.reset(Image::create(IMAGE_RGB, sprW, sprH, m_flatCacheBuffer));
            }
            const gfx::Clip clip(bounds.x, bounds.y, bounds);
            const color_t initBg = (bgLayer && bgLayer->isVisible() &&
                                    (m_bgType == BgType::TRANSPARENT || rgba_geta(bg_color) == 255))
                                       ? bg_color
                                       : 0;
            fill_rect(m_flatCacheImage.get(), bounds, initBg);
            const ExtraType savedExtraType = m_extraType;
            const Cel* savedExtraCel = m_extraCel;
            m_extraType = ExtraType::NONE;
            m_extraCel = nullptr;
            m_globalOpacity = 255;
            renderLayer(m_sprite->folder(), m_flatCacheImage.get(), clip, frame, Zoom(1, 1), comp1x, true, false,
                        BlendMode::UNSPECIFIED);
            m_globalOpacity = 255;
            renderLayer(m_sprite->folder(), m_flatCacheImage.get(), clip, frame, Zoom(1, 1), comp1x, false, true,
                        BlendMode::UNSPECIFIED);
            m_extraType = savedExtraType;
            m_extraCel = savedExtraCel;
            m_flatCacheKey = sceneKey;
          }
        }

        if (m_flatCacheImage && m_flatCacheKey == sceneKey)
        {
          const bool useChecker =
              (m_bgType == BgType::CHECKED) && !(bgLayer && bgLayer->isVisible() && rgba_geta(bg_color) == 255);
          color_t c1 = bg_color;
          color_t c2 = bg_color;
          gfx::Size tile{1, 1};
          if (m_bgType == BgType::CHECKED)
          {
            if (!useChecker)
            {
              c1 = c2 = bg_color;
            }
            else if (bgLayer && bgLayer->isVisible() && rgba_geta(bg_color) > 0)
            {
              c1 = rgba_blender_normal(m_bgColor1, bg_color, 255);
              c2 = rgba_blender_normal(m_bgColor2, bg_color, 255);
              tile = computeCheckerTileSize(zoom);
            }
            else
            {
              c1 = m_bgColor1;
              c2 = m_bgColor2;
              tile = computeCheckerTileSize(zoom);
            }
          }

          auto blitCachedSubClip = [&](const gfx::Clip& subArea)
          {
            const gfx::Rect dstRect = subArea.dstBounds().createIntersection(dstImage->bounds());
            if (dstRect.isEmpty())
              return;

            const int offX = subArea.src.x + (dstRect.x - subArea.dst.x);
            const int offY = subArea.src.y + (dstRect.y - subArea.dst.y);
            const uint32_t* previous = nullptr;
            int previousY = 0, previousTile = 0;
            for (int dy = 0; dy < dstRect.h; ++dy)
            {
              const int sy = offY + dy;
              const int srcY = zoom.remove(sy);
              uint32_t* dstRow = reinterpret_cast<uint32_t*>(dstImage->getPixelAddress(dstRect.x, dstRect.y + dy));
              const int vTile = useChecker ? floor_div_pos(sy, tile.h) : 0;
              // A magnified row repeats until the source or checker changes.
              // Limit reuse to this clip so decorations and hover patches stay intact.
              if (previous && srcY == previousY && vTile == previousTile)
              {
                std::memcpy(dstRow, previous, size_t(dstRect.w) * sizeof(uint32_t));
                continue;
              }
              previous = dstRow;
              previousY = srcY;
              previousTile = vTile;
              const uint32_t* srcRow =
                  (srcY >= 0 && srcY < sprH)
                      ? reinterpret_cast<const uint32_t*>(m_flatCacheImage->getPixelAddress(0, srcY))
                      : nullptr;

              for (int dx = 0; dx < dstRect.w; ++dx)
              {
                const int sx = offX + dx;
                const int srcX = zoom.remove(sx);
                const uint32_t fg = (srcRow && srcX >= 0 && srcX < sprW) ? srcRow[srcX] : 0;
                const uint32_t a = rgba_geta(fg);
                if (a == 255)
                {
                  dstRow[dx] = fg;
                }
                else
                {
                  const color_t bg =
                      (useChecker && (((floor_div_pos(sx, tile.w) + vTile) & 1) != 0)) ? c2 : c1;
                  dstRow[dx] = (a == 0) ? bg : rgba_blender_normal(bg, fg, 255);
                }
              }
            }
          };

          if (extraOverlap.isEmpty())
          {
            blitCachedSubClip(area);
            return;
          }

          gfx::Region cachedRgn(area.srcBounds());
          cachedRgn.createSubtraction(cachedRgn, gfx::Region(extraOverlap));
          for (const gfx::Rect& rc : cachedRgn)
          {
            blitCachedSubClip(gfx::Clip(area.dst.x + rc.x - area.src.x, area.dst.y + rc.y - area.src.y, rc));
          }
          area = gfx::Clip(area.dst.x + extraOverlap.x - area.src.x, area.dst.y + extraOverlap.y - area.src.y,
                           extraOverlap);
        }
      }
    }
  }

  std::unique_ptr<Image> checkeredBg;
  bool inlineRgbChecker = false;

  // Draw checked background
  switch (m_bgType)
  {

  case BgType::CHECKED:
    if (bgLayer && bgLayer->isVisible() && rgba_geta(bg_color) == 255)
    {
      fill_rect(dstImage, area.dstBounds(), bg_color);
    }
    else if (dstImage->pixelFormat() == IMAGE_RGB)
    {
      inlineRgbChecker = true;
      fill_rect(dstImage, area.dstBounds(), 0);
    }
    else
    {
      if (!m_checkeredBgBuffer)
        m_checkeredBgBuffer.reset(new doc::ImageBuffer());
      checkeredBg.reset(Image::create(dstImage->pixelFormat(), dstImage->width(), dstImage->height(),
                                      m_checkeredBgBuffer));
      checkeredBg->clear(0);
      renderBackground(checkeredBg.get(), area, zoom);
      if (bgLayer && bgLayer->isVisible() && rgba_geta(bg_color) > 0)
      {
        blend_rect(checkeredBg.get(), area.dst.x, area.dst.y, area.dst.x + area.size.w - 1,
                   area.dst.y + area.size.h - 1, bg_color, 255);
      }
      fill_rect(dstImage, area.dstBounds(), 0);
    }
    break;

  case BgType::TRANSPARENT:
    fill_rect(dstImage, area.dstBounds(), bg_color);
    break;
  }

  // Draw the background layer.
  m_globalOpacity = 255;
  renderLayer(m_sprite->folder(), dstImage, area, frame, zoom, compositeImage, true, false, BlendMode::UNSPECIFIED);

  // Draw onion skin behind the sprite.
  if (m_onionskin.position() == OnionskinPosition::BEHIND)
    renderOnionskin(dstImage, area, frame, zoom, compositeImage);

  // Draw the transparent layers.
  m_globalOpacity = 255;
  renderLayer(m_sprite->folder(), dstImage, area, frame, zoom, compositeImage, false, true, BlendMode::UNSPECIFIED);

  // Draw onion skin in front of the sprite.
  if (m_onionskin.position() == OnionskinPosition::INFRONT)
    renderOnionskin(dstImage, area, frame, zoom, compositeImage);

  // Overlay preview image
  if (m_previewImage && m_selectedLayer == nullptr && m_selectedFrame == frame)
  {
    renderImage(dstImage, m_previewImage, m_sprite->palette(frame), m_previewPos.x, m_previewPos.y, area,
                compositeImage, 255, m_previewBlendMode, zoom);
  }

  // Now that the sprite has been fully composited with its real,
  // per-pixel alpha, drop the checkered pattern in behind it (display
  // purposes only) so transparent pixels still show the checkerboard.
  if (inlineRgbChecker)
  {
    const gfx::Rect dstRect = area.dstBounds().createIntersection(dstImage->bounds());
    if (!dstRect.isEmpty())
    {
      color_t c1 = m_bgColor1;
      color_t c2 = m_bgColor2;
      if (bgLayer && bgLayer->isVisible() && rgba_geta(bg_color) > 0)
      {
        c1 = rgba_blender_normal(m_bgColor1, bg_color, 255);
        c2 = rgba_blender_normal(m_bgColor2, bg_color, 255);
      }
      const gfx::Size tile = computeCheckerTileSize(zoom);
      const int offX = area.src.x + (dstRect.x - area.dst.x);
      const int offY = area.src.y + (dstRect.y - area.dst.y);
      for (int dy = 0; dy < dstRect.h; ++dy)
      {
        const int sy = offY + dy;
        const int vTile = floor_div_pos(sy, tile.h);
        uint32_t* dstRow = reinterpret_cast<uint32_t*>(dstImage->getPixelAddress(dstRect.x, dstRect.y + dy));
        for (int dx = 0; dx < dstRect.w; ++dx)
        {
          const uint32_t fg = dstRow[dx];
          const uint32_t a = rgba_geta(fg);
          if (a == 255)
            continue;
          const int sx = offX + dx;
          const color_t bg = (((floor_div_pos(sx, tile.w) + vTile) & 1) != 0) ? c2 : c1;
          dstRow[dx] = (a == 0) ? bg : rgba_blender_normal(bg, fg, 255);
        }
      }
    }
  }
  else if (checkeredBg)
  {
    CompositeImageFunc composeBg =
        get_image_composition(checkeredBg->pixelFormat(), dstImage->pixelFormat(), Zoom(1, 1));
    if (composeBg)
    {
      composeBg(checkeredBg.get(), dstImage, m_sprite->palette(frame), gfx::Clip(area.dst, area.dstBounds()), 255,
                BlendMode::NORMAL, Zoom(1, 1));
      dstImage->copy(checkeredBg.get(), gfx::Clip(area.dstBounds()));
    }
  }
}

void Render::renderOnionskin(Image* dstImage, const gfx::Clip& area, frame_t frame, Zoom zoom,
                             CompositeImageFunc compositeImage)
{
  // Onion-skin feature: Draw previous/next frames with different
  // opacity (<255)
  if (m_onionskin.type() != OnionskinType::NONE)
  {
    const FrameTag* loop = m_onionskin.loopTag();
    const Layer* onionLayer = (m_onionskin.layer() ? m_onionskin.layer() : m_sprite->folder());
    frame_t frameIn;

    for (frame_t frameOut = frame - m_onionskin.prevFrames(); frameOut <= frame + m_onionskin.nextFrames(); ++frameOut)
    {
      if (loop)
      {
        bool pingPongForward = true;
        frameIn = calculate_next_frame(m_sprite, frame, frameOut - frame, loop, pingPongForward);
      }
      else
      {
        frameIn = frameOut;
      }

      if (frameIn == frame || frameIn < 0 || frameIn > m_sprite->lastFrame())
      {
        continue;
      }

      if (frameOut < frame)
      {
        m_globalOpacity = m_onionskin.opacityBase() - m_onionskin.opacityStep() * ((frame - frameOut) - 1);
      }
      else
      {
        m_globalOpacity = m_onionskin.opacityBase() - m_onionskin.opacityStep() * ((frameOut - frame) - 1);
      }

      m_globalOpacity = MID(0, m_globalOpacity, 255);
      if (m_globalOpacity > 0)
      {
        BlendMode blendMode = BlendMode::UNSPECIFIED;
        if (m_onionskin.type() == OnionskinType::MERGE)
          blendMode = BlendMode::NORMAL;
        else if (m_onionskin.type() == OnionskinType::RED_BLUE_TINT)
          blendMode = (frameOut < frame ? BlendMode::RED_TINT : BlendMode::BLUE_TINT);

        renderLayer(onionLayer, dstImage, area, frameIn, zoom, compositeImage,
                    // Render background only for "in-front" onion skinning and
                    // when opacity is < 255
                    (m_globalOpacity < 255 && m_onionskin.position() == OnionskinPosition::INFRONT), true, blendMode);
      }
    }
  }
}

void Render::renderBackground(Image* image, const gfx::Clip& area, Zoom zoom)
{
  int x, y, u, v;
  int tile_w = m_bgCheckedSize.w;
  int tile_h = m_bgCheckedSize.h;

  if (m_bgZoom)
  {
    tile_w = zoom.apply(tile_w);
    tile_h = zoom.apply(tile_h);
  }

  // Tile size
  if (tile_w < zoom.apply(1))
    tile_w = zoom.apply(1);
  if (tile_h < zoom.apply(1))
    tile_h = zoom.apply(1);

  if (tile_w < 1)
    tile_w = 1;
  if (tile_h < 1)
    tile_h = 1;

  // Tile position (u,v) is the number of tile we start in "area.src" coordinate
  u = (area.src.x / tile_w);
  v = (area.src.y / tile_h);

  // Position where we start drawing the first tile in "image"
  int x_start = -(area.src.x % tile_w);
  int y_start = -(area.src.y % tile_h);

  gfx::Rect dstBounds = area.dstBounds();

  // Draw checked background (tile by tile)
  int u_start = u;
  for (y = y_start - tile_h; y < image->height() + tile_h; y += tile_h)
  {
    for (x = x_start - tile_w; x < image->width() + tile_w; x += tile_w)
    {
      gfx::Rect fillRc = dstBounds.createIntersection(gfx::Rect(x, y, tile_w, tile_h));
      if (!fillRc.isEmpty())
        fill_rect(image, fillRc.x, fillRc.y, fillRc.x + fillRc.w - 1, fillRc.y + fillRc.h - 1,
                  (((u + v)) & 1) ? m_bgColor2 : m_bgColor1);
      ++u;
    }
    u = u_start;
    ++v;
  }
}

void Render::renderImage(Image* dst_image, const Image* src_image, const Palette* pal, int x, int y, Zoom zoom,
                         int opacity, BlendMode blendMode)
{
  CompositeImageFunc compositeImage = get_image_composition(dst_image->pixelFormat(), src_image->pixelFormat(), zoom);
  if (!compositeImage)
    return;

  compositeImage(dst_image, src_image, pal,
                 gfx::Clip(x, y, 0, 0, zoom.apply(src_image->width()), zoom.apply(src_image->height())), opacity,
                 blendMode, zoom);
}

void Render::renderLayer(const Layer* layer, Image* image, const gfx::Clip& area, frame_t frame, Zoom zoom,
                         CompositeImageFunc compositeImage, bool render_background, bool render_transparent,
                         BlendMode blendMode)
{
  // we can't read from this layer
  if (!layer->isVisible())
    return;

  gfx::Rect extraArea;
  bool drawExtra = (m_extraCel && m_extraCel->frame() == frame && m_extraImage && layer == m_currentLayer &&
                    frame == m_currentFrame &&
                    ((layer->isBackground() && render_background) || (!layer->isBackground() && render_transparent)));
  if (drawExtra)
  {
    extraArea = gfx::Rect(m_extraCel->x(), m_extraCel->y(), m_extraImage->width(), m_extraImage->height());
    extraArea = zoom.apply(extraArea);
    if (zoom.scale() < 1.0)
    {
      extraArea.w--;
      extraArea.h--;
    }
    if (extraArea.w < 1)
      extraArea.w = 1;
    if (extraArea.h < 1)
      extraArea.h = 1;
  }

  switch (layer->type())
  {

  case ObjectType::LayerImage:
  {
    if ((!render_background && layer->isBackground()) || (!render_transparent && !layer->isBackground()))
      break;

    auto cel = layer->cel(frame);
    if (cel)
    {
      const Palette* pal = m_sprite->palette(frame);
      const Image* celImage;
      gfx::Point celPos;

      // Is the 'm_previewImage' set to be used with this layer?
      if ((m_previewImage) && (m_selectedLayer == layer) && (m_selectedFrame == frame))
      {
        celImage = m_previewImage;
        celPos = m_previewPos;

        ASSERT(celImage->pixelFormat() == cel->image()->pixelFormat());
      }
      // If not, we use the original cel-image from the images' stock
      else
      {
        celImage = cel->image();
        celPos = cel->position();
      }

      if (celImage)
      {
        const LayerImage* imgLayer = static_cast<const LayerImage*>(layer);
        const BlendMode layerBlendMode = (blendMode == BlendMode::UNSPECIFIED ? imgLayer->blendMode() : blendMode);

        ASSERT(cel->opacity() >= 0);
        ASSERT(cel->opacity() <= 255);
        ASSERT(imgLayer->opacity() >= 0);
        ASSERT(imgLayer->opacity() <= 255);

        // Multiple three opacities: cel*layer*global
        int t;
        int opacity = cel->opacity();
        opacity = MUL_UN8(opacity, imgLayer->opacity(), t);
        opacity = MUL_UN8(opacity, m_globalOpacity, t);

        ASSERT(celImage->maskColor() == m_sprite->transparentColor());

        // Draw parts outside the "m_extraCel" area
        if (drawExtra && m_extraType == ExtraType::PATCH)
        {
          gfx::Region originalAreas(area.srcBounds());
          originalAreas.createSubtraction(originalAreas, gfx::Region(extraArea));

          for (const auto& rc : originalAreas)
          {
            renderCel(image, celImage, pal, celPos,
                      gfx::Clip(area.dst.x + rc.x - area.src.x, area.dst.y + rc.y - area.src.y, rc), compositeImage,
                      opacity, layerBlendMode, zoom);
          }
        }
        // Draw the whole cel
        else
        {
          renderCel(image, celImage, pal, celPos, area, compositeImage, opacity, layerBlendMode, zoom);
        }
      }
    }
    break;
  }

  case ObjectType::LayerFolder:
  {
    const auto* folder = static_cast<const LayerFolder*>(layer);
    const bool useGroupComposite =
        (layer != m_sprite->folder() && render_transparent && m_sprite->hasGroupOpacityFlag() &&
         blendMode == BlendMode::UNSPECIFIED && (folder->opacity() < 255 || folder->blendMode() != BlendMode::NORMAL));

    if (useGroupComposite)
    {
      gfx::Rect dstBounds = area.dstBounds().createIntersection(image->bounds());
      if (!dstBounds.isEmpty())
      {
        std::unique_ptr<Image> groupImage(Image::create(image->pixelFormat(), dstBounds.w, dstBounds.h));
        groupImage->setMaskColor(image->maskColor());
        groupImage->clear(image->maskColor());

        gfx::Clip subArea(0, 0, area.src.x + (dstBounds.x - area.dst.x), area.src.y + (dstBounds.y - area.dst.y),
                          dstBounds.w, dstBounds.h);
        const int savedGlobalOpacity = m_globalOpacity;
        m_globalOpacity = 255;
        for (auto it = folder->getLayerBegin(), end = folder->getLayerEnd(); it != end; ++it)
        {
          renderLayer(*it, groupImage.get(), subArea, frame, zoom, compositeImage, false, true, BlendMode::UNSPECIFIED);
        }
        m_globalOpacity = savedGlobalOpacity;

        CompositeImageFunc groupComp =
            get_image_composition(image->pixelFormat(), groupImage->pixelFormat(), Zoom(1, 1));
        if (groupComp)
        {
          int t;
          int opacity = MUL_UN8(folder->opacity(), m_globalOpacity, t);
          groupComp(image, groupImage.get(), m_sprite->palette(frame),
                    gfx::Clip(dstBounds.x, dstBounds.y, 0, 0, dstBounds.w, dstBounds.h), opacity, folder->blendMode(),
                    Zoom(1, 1));
        }
      }
      break;
    }

    LayerConstIterator it = folder->getLayerBegin();
    LayerConstIterator end = folder->getLayerEnd();

    for (; it != end; ++it)
    {
      renderLayer(*it, image, area, frame, zoom, compositeImage, render_background, render_transparent, blendMode);
    }
    break;
  }
  }

  // Draw extras
  if (drawExtra && m_extraType != ExtraType::NONE)
  {
    if (m_extraCel->opacity() > 0)
    {
      renderCel(image, m_extraImage, m_sprite->palette(frame), m_extraCel->position(),
                gfx::Clip(area.dst.x + extraArea.x - area.src.x, area.dst.y + extraArea.y - area.src.y, extraArea),
                compositeImage, m_extraCel->opacity(), m_extraBlendMode, zoom);
    }
  }
}

void Render::renderCel(Image* dst_image, const Image* cel_image, const Palette* pal, const gfx::Point& celPos,
                       const gfx::Clip& area, CompositeImageFunc compositeImage, int opacity, BlendMode blendMode,
                       Zoom zoom)
{
  renderImage(dst_image, cel_image, pal, celPos.x, celPos.y, area, compositeImage, opacity, blendMode, zoom);
}

void Render::renderImage(Image* dst_image, const Image* cel_image, const Palette* pal, const int x, const int y,
                         const gfx::Clip& area, CompositeImageFunc compositeImage, int opacity, BlendMode blendMode,
                         Zoom zoom)
{
  int cel_x = zoom.apply(x);
  int cel_y = zoom.apply(y);

  gfx::Rect src_bounds = area.srcBounds().createIntersection(
      gfx::Rect(cel_x, cel_y, zoom.apply(cel_image->width()), zoom.apply(cel_image->height())));
  if (src_bounds.isEmpty())
    return;

  (*compositeImage)(dst_image, cel_image, pal,
                    gfx::Clip(area.dst.x + src_bounds.x - area.src.x, area.dst.y + src_bounds.y - area.src.y,
                              src_bounds.x - cel_x, src_bounds.y - cel_y, src_bounds.w, src_bounds.h),
                    opacity, blendMode, zoom);
}

void composite_image(Image* dst, const Image* src, const Palette* pal, const int x, const int y, const int opacity,
                     const BlendMode blendMode)
{
  // As the background is not rendered in renderImage(), we don't need
  // to configure the Render instance's BgType.
  Render().renderImage(dst, src, pal, x, y, Zoom(1, 1), opacity, blendMode);
}

} // namespace render
