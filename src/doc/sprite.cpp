// Document Library
// Aseprite  | Copyright (C) 2001-2016 David Capello
// Besprited | Copyright (C) 2026      Veritaware
//
// This file is released under the terms of the MIT license.
// Read LICENSE.txt for more information.

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "doc/sprite.h"

#include "base/base.h"
#include "base/memory.h"
#include "base/remove_from_container.h"
#include "doc/cel.h"
#include "doc/cels_range.h"
#include "doc/frame_tag.h"
#include "doc/image_impl.h"
#include "doc/layer.h"
#include "doc/layers_range.h"
#include "doc/palette.h"
#include "doc/primitives.h"
#include "doc/remap.h"
#include "doc/rgbmap.h"

#include <cstring>
#include <memory>
#include <vector>
#include <memory>

namespace doc
{

static void collect_post_order_layers(const LayerFolder* folder, std::vector<Layer*>& out)
{
  for (auto it = folder->getLayerBegin(), end = folder->getLayerEnd(); it != end; ++it)
  {
    Layer* child = *it;
    if (child->isFolder())
      collect_post_order_layers(static_cast<const LayerFolder*>(child), out);
    out.push_back(child);
  }
}

static int count_post_order_layers(const LayerFolder* folder)
{
  int total = 0;
  for (auto it = folder->getLayerBegin(), end = folder->getLayerEnd(); it != end; ++it)
  {
    const Layer* child = *it;
    if (child->isFolder())
      total += count_post_order_layers(static_cast<const LayerFolder*>(child));
    ++total;
  }
  return total;
}

static Layer* index2layer(const LayerFolder* folder, const LayerIndex& index, int* index_count);
static LayerIndex layer2index(const LayerFolder* folder, const Layer* find_layer, int* index_count);

//////////////////////////////////////////////////////////////////////
// Constructors/Destructor

Sprite::Sprite(PixelFormat format, int width, int height, int ncolors)
  : Object(ObjectType::Sprite)
  , m_document(nullptr)
  , m_format(format)
  , m_width(width)
  , m_height(height)
  , m_frames(1)
  , m_frameTags(this)
{
  ASSERT(width > 0 && height > 0);

  m_frlens.push_back(100); // First frame with 100 msecs of duration
  m_folder = new LayerFolder(this);

  // Generate palette
  switch (format)
  {
  case IMAGE_GRAYSCALE:
    ncolors = 256;
    break;
  case IMAGE_BITMAP:
    ncolors = 2;
    break;
  }

  auto pal = Palette::create(ncolors);

  // For black and white images
  if (format == IMAGE_GRAYSCALE || format == IMAGE_BITMAP)
  {
    for (int c = 0; c < ncolors; c++)
    {
      int g = 255 * c / (ncolors - 1);
      g = MID(0, g, 255);
      pal->setEntry(c, rgba(g, g, g, 255));
    }
  }

  // Initial RGB map
  m_rgbMap = nullptr;

  // The transparent color for indexed images is 0 by default
  m_transparentColor = 0;

  setPalette(*pal, true);
}

Sprite::~Sprite()
{
  // Destroy layers
  delete m_folder;

  // Destroy RGB map
  delete m_rgbMap;
}

// static
Sprite* Sprite::createBasicSprite(doc::PixelFormat format, int width, int height, int ncolors)
{
  // Create the sprite.
  std::unique_ptr<doc::Sprite> sprite = std::make_unique<doc::Sprite>(format, width, height, ncolors);
  sprite->setTotalFrames(static_cast<doc::frame_t>(1));

  // Create the main image.
  const doc::ImageRef image(doc::Image::create(format, width, height));
  doc::clear_image(image.get(), 0);

  // Create the first transparent layer.
  {
    std::unique_ptr<doc::LayerImage> layer = std::make_unique<doc::LayerImage>(sprite.get());
    layer->setName("Layer 1");

    // Create the cel.
    {
      auto cel = std::make_shared<doc::Cel>(static_cast<doc::frame_t>(0), image);
      cel->setPosition(0, 0);

      // Add the cel in the layer.
      layer->addCel(cel);
    }

    // Add the layer in the sprite.
    sprite->folder()->addLayer(layer.release()); // Release the layer because it's owned by the sprite
  }

  return sprite.release();
}

//////////////////////////////////////////////////////////////////////
// Main properties

void Sprite::setPixelFormat(PixelFormat format)
{
  m_format = format;
}

void Sprite::setSize(int width, int height)
{
  ASSERT(width > 0);
  ASSERT(height > 0);

  m_width = width;
  m_height = height;
}

bool Sprite::needAlpha() const
{
  switch (m_format)
  {
  case IMAGE_RGB:
  case IMAGE_GRAYSCALE:
  {
    const Layer* bg = backgroundLayer();
    return (!bg || !bg->isVisible());
  }
  }
  return false;
}

bool Sprite::supportAlpha() const
{
  switch (m_format)
  {
  case IMAGE_RGB:
  case IMAGE_GRAYSCALE:
    return true;
  }
  return false;
}

void Sprite::setTransparentColor(color_t color)
{
  m_transparentColor = color;

  // Change the mask color of all images.
  std::vector<Image*> images;
  getImages(images);
  for (Image* image : images)
    image->setMaskColor(color);
}

size_t Sprite::getMemSize() const
{
  size_t size = 0;

  std::vector<Image*> images;
  getImages(images);
  for (const Image* image : images)
    size += static_cast<size_t>(image->getRowStrideSize()) * static_cast<size_t>(image->height());

  return size;
}

//////////////////////////////////////////////////////////////////////
// Layers

LayerFolder* Sprite::folder() const
{
  return m_folder;
}

LayerImage* Sprite::backgroundLayer() const
{
  if (folder()->getLayersCount() > 0)
  {
    Layer* bglayer = *folder()->getLayerBegin();

    if (bglayer->isBackground())
    {
      ASSERT(bglayer->isImage());
      return static_cast<LayerImage*>(bglayer);
    }
  }
  return nullptr;
}

LayerIndex Sprite::countLayers() const
{
  return LayerIndex(count_post_order_layers(folder()));
}

LayerIndex Sprite::firstLayer() const
{
  return LayerIndex(0);
}

LayerIndex Sprite::lastLayer() const
{
  return LayerIndex(int(countLayers()) - 1);
}

Layer* Sprite::layer(int layerIndex) const
{
  return indexToLayer(LayerIndex(layerIndex));
}

Layer* Sprite::indexToLayer(LayerIndex index) const
{
  if (index < LayerIndex(0))
    return nullptr;

  int index_count = 0;
  return index2layer(folder(), index, &index_count);
}

LayerIndex Sprite::layerToIndex(const Layer* layer) const
{
  if (!layer || layer == folder())
    return LayerIndex::NoLayer;
  int index_count = 0;
  return layer2index(folder(), layer, &index_count);
}

void Sprite::getLayersList(std::vector<Layer*>& layers) const
{
  collect_post_order_layers(m_folder, layers);
}

void Sprite::allLayers(std::vector<Layer*>& layers) const
{
  collect_post_order_layers(m_folder, layers);
}

void Sprite::allImageLayers(std::vector<Layer*>& layers) const
{
  std::vector<Layer*> all;
  collect_post_order_layers(m_folder, all);
  for (Layer* layer : all)
  {
    if (layer->isImage())
      layers.push_back(layer);
  }
}

void Sprite::allVisibleImageLayers(std::vector<Layer*>& layers) const
{
  std::vector<Layer*> all;
  collect_post_order_layers(m_folder, all);
  for (Layer* layer : all)
  {
    if (layer->isImage() && layer->isVisibleHierarchy())
      layers.push_back(layer);
  }
}

void Sprite::allBrowsableLayers(std::vector<Layer*>& layers) const
{
  std::vector<Layer*> all;
  collect_post_order_layers(m_folder, all);
  for (Layer* layer : all)
  {
    if (layer->isBrowsable())
      layers.push_back(layer);
  }
}

Layer* Sprite::findLayerByPath(std::string_view pathOrName) const
{
  if (pathOrName.empty())
    return nullptr;
  std::vector<Layer*> all;
  collect_post_order_layers(m_folder, all);
  for (Layer* layer : all)
  {
    if (layer->fullPath() == pathOrName)
      return layer;
  }
  Layer* uniqueLeaf = nullptr;
  int leafMatches = 0;
  for (Layer* layer : all)
  {
    if (layer->name() == pathOrName)
    {
      uniqueLeaf = layer;
      ++leafMatches;
    }
  }
  return (leafMatches == 1) ? uniqueLeaf : nullptr;
}

//////////////////////////////////////////////////////////////////////
// Palettes

Palette* Sprite::palette(frame_t frame) const
{
  ASSERT(frame >= 0);

  Palette* found{};

  for (auto& pal : m_palettes)
  {
    if (frame < pal->frame())
      break;

    found = pal.get();
    if (frame == pal->frame())
      break;
  }

  ASSERT(found);
  return found;
}

const PalettesList& Sprite::getPalettes() const
{
  return m_palettes;
}

void Sprite::setPalette(const Palette& pal, bool truncate)
{
  if (!truncate)
  {
    if (auto sprite_pal = palette(pal.frame()))
      pal.copyColorsTo(*sprite_pal);
    return;
  }

  auto end = m_palettes.end();
  auto it = m_palettes.begin();
  for (; it != end; ++it)
  {
    auto other = *it;
    if (pal.frame() == other->frame())
    {
      pal.copyColorsTo(*other);
      return;
    }
    if (pal.frame() < other->frame())
      break;
  }

  m_palettes.insert(it, pal.clone());
}

void Sprite::resetPalettes()
{
  while (m_palettes.size() > 1)
  {
    m_palettes.pop_back();
  }
}

void Sprite::deletePalette(frame_t frame)
{
  auto it = m_palettes.begin(), end = m_palettes.end();
  for (; it != end; ++it)
  {
    auto pal = *it;
    if (pal->frame() == frame)
    {
      m_palettes.erase(it);
      break;
    }
  }
}

RgbMap* Sprite::rgbMap(frame_t frame) const
{
  return rgbMap(frame, backgroundLayer() ? RgbMapFor::OpaqueLayer : RgbMapFor::TransparentLayer);
}

RgbMap* Sprite::rgbMap(frame_t frame, RgbMapFor forLayer) const
{
  const int maskIndex = (forLayer == RgbMapFor::OpaqueLayer ? -1 : transparentColor());

  if (m_rgbMap == nullptr)
  {
    m_rgbMap = new RgbMap();
    m_rgbMap->regenerate(palette(frame), maskIndex);
  }
  else if (!m_rgbMap->match(palette(frame)) || m_rgbMap->maskIndex() != maskIndex)
  {
    m_rgbMap->regenerate(palette(frame), maskIndex);
  }

  return m_rgbMap;
}

//////////////////////////////////////////////////////////////////////
// Frames

void Sprite::addFrame(frame_t newFrame)
{
  setTotalFrames(m_frames + 1);
  for (frame_t i = m_frames - 1; i >= newFrame; --i)
    setFrameDuration(i, frameDuration(i - 1));

  folder()->displaceFrames(newFrame, +1);
}

void Sprite::removeFrame(frame_t frame)
{
  folder()->displaceFrames(frame, -1);

  const frame_t newTotal = m_frames - 1;
  for (frame_t i = frame; i < newTotal; ++i)
    setFrameDuration(i, frameDuration(i + 1));
  setTotalFrames(newTotal);
}

void Sprite::setTotalFrames(frame_t frames)
{
  frames = MAX(frame_t(1), frames);
  m_frlens.resize(frames);

  if (frames > m_frames)
  {
    for (frame_t c = m_frames; c < frames; ++c)
      m_frlens[c] = m_frlens[m_frames - 1];
  }

  m_frames = frames;
}

int Sprite::frameDuration(frame_t frame) const
{
  if (frame >= 0 && frame < m_frames)
    return m_frlens[frame];
  else
    return 0;
}

void Sprite::setFrameDuration(frame_t frame, int msecs)
{
  if (frame >= 0 && frame < m_frames)
    m_frlens[frame] = MID(1, msecs, 65535);
}

void Sprite::setFrameRangeDuration(frame_t from, frame_t to, int msecs)
{
  std::fill(m_frlens.begin() + static_cast<std::size_t>(from), m_frlens.begin() + static_cast<std::size_t>(to) + 1,
            MID(1, msecs, 65535));
}

void Sprite::setDurationForAllFrames(int msecs)
{
  std::fill(m_frlens.begin(), m_frlens.end(), MID(1, msecs, 65535));
}

//////////////////////////////////////////////////////////////////////
// Shared Images and CelData (for linked Cels)

ImageRef Sprite::getImageRef(ObjectId imageId)
{
  for (auto cel : cels())
  {
    if (cel->image()->id() == imageId)
      return cel->imageRef();
  }
  return {nullptr};
}

CelDataRef Sprite::getCelDataRef(ObjectId celDataId)
{
  for (auto cel : cels())
  {
    if (cel->dataRef()->id() == celDataId)
      return cel->dataRef();
  }
  return CelDataRef(nullptr);
}

//////////////////////////////////////////////////////////////////////
// Images

void Sprite::replaceImage(ObjectId curImageId, const ImageRef& newImage)
{
  for (auto cel : cels())
  {
    if (cel->image()->id() == curImageId)
      cel->data()->setImage(newImage);
  }
}

// TODO replace it with a images iterator
void Sprite::getImages(std::vector<Image*>& images) const
{
  for (const auto& cel : uniqueCels())
    images.push_back(cel->image());
}

void Sprite::remapImages(frame_t frameFrom, frame_t frameTo, const Remap& remap)
{
  ASSERT(m_format == IMAGE_INDEXED);
  // ASSERT(remap.size() == 256);

  for (auto cel : uniqueCels())
  {
    // Remap this Cel because is inside the specified range
    if (cel->frame() >= frameFrom && cel->frame() <= frameTo)
    {
      remap_image(cel->image(), remap);
    }
  }
}

//////////////////////////////////////////////////////////////////////
// Drawing

void Sprite::pickCels(int x, int y, frame_t frame, int opacityThreshold, CelList& cels) const
{
  std::vector<Layer*> layers;
  getLayersList(layers);

  for (int i = static_cast<int>(layers.size()) - 1; i >= 0; --i)
  {
    const Layer* layer = layers[i];
    if (!layer->isImage() || !layer->isVisibleHierarchy())
      continue;

    auto cel = layer->cel(frame);
    if (!cel)
      continue;

    const Image* image = cel->image();
    if (!image)
      continue;

    if (!cel->bounds().contains(gfx::Point(x, y)))
      continue;

    const color_t color = get_pixel(image, x - cel->x(), y - cel->y());

    bool isOpaque = true;

    switch (image->pixelFormat())
    {
    case IMAGE_RGB:
      isOpaque = (rgba_geta(color) >= opacityThreshold);
      break;
    case IMAGE_INDEXED:
      isOpaque = (color != image->maskColor());
      break;
    case IMAGE_GRAYSCALE:
      isOpaque = (graya_geta(color) >= opacityThreshold);
      break;
    }

    if (!isOpaque)
      continue;

    cels.push_back(cel);
  }
  fflush(stdout);
}

//////////////////////////////////////////////////////////////////////
// Iterators

LayersRange Sprite::layers() const
{
  return {this, LayerIndex(0), LayerIndex(countLayers() - 1)};
}

CelsRange Sprite::cels() const
{
  return {this, static_cast<frame_t>(0), lastFrame()};
}

CelsRange Sprite::cels(frame_t frame) const
{
  return {this, frame, frame};
}

CelsRange Sprite::uniqueCels() const
{
  return {this, static_cast<frame_t>(0), lastFrame(), CelsRange::UNIQUE};
}

CelsRange Sprite::uniqueCels(frame_t from, frame_t to) const
{
  return {this, from, to, CelsRange::UNIQUE};
}

//////////////////////////////////////////////////////////////////////

static Layer* index2layer(const LayerFolder* folder, const LayerIndex& index, int* index_count)
{
  for (auto it = folder->getLayerBegin(), end = folder->getLayerEnd(); it != end; ++it)
  {
    Layer* child = *it;
    if (child->isFolder())
    {
      if (Layer* found = index2layer(static_cast<const LayerFolder*>(child), index, index_count))
        return found;
    }
    if (index == *index_count)
      return child;
    (*index_count)++;
  }
  return nullptr;
}

static LayerIndex layer2index(const LayerFolder* folder, const Layer* find_layer, int* index_count)
{
  for (auto it = folder->getLayerBegin(), end = folder->getLayerEnd(); it != end; ++it)
  {
    const Layer* child = *it;
    if (child->isFolder())
    {
      LayerIndex found = layer2index(static_cast<const LayerFolder*>(child), find_layer, index_count);
      if (found >= LayerIndex(0))
        return found;
    }
    if (child == find_layer)
      return LayerIndex(*index_count);
    (*index_count)++;
  }
  return LayerIndex(-1);
}

} // namespace doc
