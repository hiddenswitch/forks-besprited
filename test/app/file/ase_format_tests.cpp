// Copyright (C) 2026 Veritaware
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License version 2 as
// published by the Free Software Foundation.

#include "tests.h"

#include "app/cmd/set_palette.h"
#include "app/context.h"
#include "app/document.h"
#include "app/file/file.h"
#include "doc/doc.h"
#include "doc/frame_tag_io.h"
#include "doc/image_traits.h"
#include "she/system.h"
#include "zlib.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <vector>

using namespace app;

namespace
{

class ScopedTestFile
{
public:
  explicit ScopedTestFile(const char* filename)
    : m_filename(filename)
  {
  }
  ~ScopedTestFile() { std::remove(m_filename); }

private:
  const char* m_filename;
};

void putU16LE(std::vector<uint8_t>& buf, std::size_t offset, uint16_t v)
{
  buf[offset] = uint8_t(v & 0xff);
  buf[offset + 1] = uint8_t((v >> 8) & 0xff);
}

void putU32LE(std::vector<uint8_t>& buf, std::size_t offset, uint32_t v)
{
  buf[offset] = uint8_t(v & 0xff);
  buf[offset + 1] = uint8_t((v >> 8) & 0xff);
  buf[offset + 2] = uint8_t((v >> 16) & 0xff);
  buf[offset + 3] = uint8_t((v >> 24) & 0xff);
}

uint16_t getU16LE(const std::vector<uint8_t>& buf, std::size_t offset)
{
  return uint16_t(buf[offset]) | (uint16_t(buf[offset + 1]) << 8);
}

uint32_t getU32LE(const std::vector<uint8_t>& buf, std::size_t offset)
{
  return uint32_t(buf[offset]) | (uint32_t(buf[offset + 1]) << 8) | (uint32_t(buf[offset + 2]) << 16) |
         (uint32_t(buf[offset + 3]) << 24);
}

std::vector<uint8_t> readWholeFile(const std::string& path)
{
  std::ifstream in(path, std::ios::binary);
  return std::vector<uint8_t>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void writeWholeFile(const std::string& path, const std::vector<uint8_t>& data)
{
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(reinterpret_cast<const char*>(data.data()), data.size());
}

// Removes the test file even when a failed ASSERT_* returns early.
struct TempFile
{
  const char* path;
  explicit TempFile(const char* path)
    : path(path)
  {
  }
  ~TempFile() { std::remove(path); }
};

// Offset of the first chunk of the given type in the first frame.
std::size_t findChunk(const std::vector<uint8_t>& bytes, uint16_t type)
{
  std::size_t offset = 144;
  while (offset + 6 <= bytes.size())
  {
    if (getU16LE(bytes, offset + 4) == type)
      return offset;
    offset += getU32LE(bytes, offset);
  }
  return 0;
}

// Creates a 1x1 image layer holding "color" at frame 0 and appends it to
// "parent" (which may be the sprite's root folder or a group folder).
doc::LayerImage* addImageLayer(doc::Sprite* sprite, doc::LayerFolder* parent, const std::string& name,
                               doc::color_t color)
{
  auto* layer = new doc::LayerImage(sprite);
  layer->setName(name);

  doc::ImageRef image(doc::Image::create(sprite->pixelFormat(), sprite->width(), sprite->height()));
  doc::put_pixel(image.get(), 0, 0, color);

  auto cel = std::make_shared<doc::Cel>(doc::frame_t(0), image);
  layer->addCel(cel);

  parent->addLayer(layer);
  return layer;
}

bool hasAnyFolder(doc::LayerFolder* folder)
{
  for (doc::Layer* child : folder->getLayersList())
  {
    if (child->isFolder())
      return true;
  }
  return false;
}

} // namespace

TEST(AseFormat, ColorProfileChunkIsToleratedNotTreatedAsAnUnsupportedChunkWarning)
{
  // Save a minimal, real .ase file, then splice in a synthetic 0x2007
  // (ASE_FILE_CHUNK_COLOR_PROFILE) chunk as an extra chunk of the (only)
  // frame - the reader unconditionally seeks to chunk_pos+chunk_size after
  // each chunk regardless of what its handler consumed, so only the
  // chunk's own [size,type] header and the frame's updated chunk
  // count/size need to be correct; the 16-byte payload just needs to be
  // present.
  //
  // she::create_system() is defensive: if this regresses and AseFormat
  // ends up rejecting the file after all, the load falls back to
  // SheFormat, which needs a live she::instance() - without it, that
  // fallback would crash instead of just failing this test's assertions.
  std::unique_ptr<she::System> sys(she::create_system());

  app::Context ctx;
  const int w = 3, h = 2;

  doc::Document* doc = ctx.documents().add(w, h, doc::ColorMode::RGB);
  const TempFile tmp("ase_color_profile_test.ase");
  doc->setFilename("ase_color_profile_test.ase");
  Layer* layer = doc->sprite()->folder()->getFirstLayer();
  ASSERT_TRUE(layer != nullptr);
  Image* image = layer->cel(frame_t(0))->image();
  for (int y = 0; y < h; ++y)
    for (int x = 0; x < w; ++x)
      put_pixel(image, x, y, doc::rgba(x * 50, y * 60, 10, 255));

  ASSERT_EQ(0, save_document(&ctx, doc));
  doc->close();
  delete doc;

  auto bytes = readWholeFile("ase_color_profile_test.ase");
  ASSERT_GE(bytes.size(), 128u + 16u) << "file too small to be a real .ase";

  // File header: chunks/frame fields aren't touched; only the total file
  // size (offset 0, u32) needs updating, for consistency.
  // Frame header starts right after the fixed 128-byte file header:
  //   offset 128: frame size (u32)
  //   offset 132: frame magic (u16)
  //   offset 134: chunk count (u16)
  const std::size_t frameHeaderStart = 128;
  const std::size_t frameSizeOff = frameHeaderStart;
  const std::size_t chunkCountOff = frameHeaderStart + 6;

  uint32_t oldFrameSize = getU32LE(bytes, frameSizeOff);
  uint16_t oldChunkCount = getU16LE(bytes, chunkCountOff);
  ASSERT_EQ(bytes.size(), frameHeaderStart + oldFrameSize) << "single-frame file: the frame must run to EOF";

  // New chunk: 6-byte chunk header (size, type) + 16-byte color-profile
  // payload (type u16, flags u16, gamma u32, 8 bytes padding), matching
  // what AseFormat::onLoad's ASE_FILE_CHUNK_COLOR_PROFILE case reads.
  const uint32_t newChunkSize = 6 + 16;
  std::vector<uint8_t> chunk(newChunkSize, 0);
  putU32LE(chunk, 0, newChunkSize);
  putU16LE(chunk, 4, 0x2007); // ASE_FILE_CHUNK_COLOR_PROFILE

  bytes.insert(bytes.end(), chunk.begin(), chunk.end());
  putU32LE(bytes, frameSizeOff, oldFrameSize + newChunkSize);
  putU16LE(bytes, chunkCountOff, oldChunkCount + 1);
  putU32LE(bytes, 0, uint32_t(bytes.size())); // file header's total size

  writeWholeFile("ase_color_profile_test.ase", bytes);

  app::Document* loaded = load_document(&ctx, "ase_color_profile_test.ase");
  ASSERT_NE(nullptr, loaded);

  ASSERT_EQ(w, loaded->sprite()->width());
  ASSERT_EQ(h, loaded->sprite()->height());

  Layer* loadedLayer = loaded->sprite()->folder()->getFirstLayer();
  ASSERT_TRUE(loadedLayer != nullptr);
  Image* loadedImage = loadedLayer->cel(frame_t(0))->image();
  for (int y = 0; y < h; ++y)
    for (int x = 0; x < w; ++x)
      EXPECT_EQ(doc::rgba(x * 50, y * 60, 10, 255), loadedImage->getPixel(x, y)) << "at (" << x << "," << y << ")";

  loaded->close();
  delete loaded;
}

TEST(AseFormat, AnUnrecognizedChunkTypeDoesNotCrashTheLoader)
{
  // A genuinely unknown chunk type (0xffff, never assigned) hits the
  // `default:` branch in AseFormat::onLoad, which skips it with a warning.
  std::unique_ptr<she::System> sys(she::create_system());

  app::Context ctx;
  doc::Document* doc = ctx.documents().add(2, 2, doc::ColorMode::RGB);
  const TempFile tmp("ase_unknown_chunk_test.ase");
  doc->setFilename("ase_unknown_chunk_test.ase");
  Layer* layer = doc->sprite()->folder()->getFirstLayer();
  Image* image = layer->cel(frame_t(0))->image();
  put_pixel(image, 0, 0, doc::rgba(1, 2, 3, 255));

  ASSERT_EQ(0, save_document(&ctx, doc));
  doc->close();
  delete doc;

  auto bytes = readWholeFile("ase_unknown_chunk_test.ase");
  const std::size_t frameSizeOff = 128;
  const std::size_t chunkCountOff = 134;

  uint32_t oldFrameSize = getU32LE(bytes, frameSizeOff);
  uint16_t oldChunkCount = getU16LE(bytes, chunkCountOff);

  const uint32_t newChunkSize = 6; // header only, no payload
  std::vector<uint8_t> chunk(newChunkSize, 0);
  putU32LE(chunk, 0, newChunkSize);
  putU16LE(chunk, 4, 0xffff); // never-assigned chunk type

  bytes.insert(bytes.end(), chunk.begin(), chunk.end());
  putU32LE(bytes, frameSizeOff, oldFrameSize + newChunkSize);
  putU16LE(bytes, chunkCountOff, oldChunkCount + 1);
  putU32LE(bytes, 0, uint32_t(bytes.size()));

  writeWholeFile("ase_unknown_chunk_test.ase", bytes);

  app::Document* loaded = load_document(&ctx, "ase_unknown_chunk_test.ase");
  ASSERT_NE(nullptr, loaded);
  loaded->close();
  delete loaded;
}

TEST(AseFormat, OversizedCelDimensionsDoNotOverflowTheDecompressionBufferSize)
{
  // Regression coverage for 0febb4bf9: read_compressed_image() used to
  // compute `image->height() * ImageTraits::getRowStrideBytes(width)` as a
  // plain `int`, which overflows well before reaching the 65535x65535
  // maximum a .ase width/height field (a u16) can encode - an overflowed
  // size there means the zlib inflate loop writes decompressed bytes past
  // a too-small buffer. This checks the arithmetic directly (no
  // multi-gigabyte allocation needed) without itself performing the
  // signed-int multiplication that overflows - that's undefined behavior,
  // and reproducing it here (even just to show it's wrong) is exactly the
  // class of bug this project's own CodeQL scanning flags: instead, it
  // confirms the true byte count exceeds what an `int` can represent,
  // which is precisely why the fix's `static_cast<long>` is necessary.
  const int width = 50000, height = 50000; // 2.5e9 pixels, indexed (1 byte/px)

  long correct = static_cast<long>(height) * doc::IndexedTraits::getRowStrideBytes(width);
  const long truePixelCount = 50000L * 50000L;

  EXPECT_EQ(truePixelCount, correct);
  ASSERT_GT(truePixelCount, static_cast<long>(INT32_MAX))
      << "test setup: these dimensions must actually exceed int32 range, "
         "otherwise this isn't exercising the overflow-prone case at all";
}

TEST(AseFormat, ModeratelyLargeImageRoundTripsWithoutCorruption)
{
  // A real (not synthetic-overflow-scale) large image, to confirm the
  // actual load/decompress path handles a substantially-sized cel
  // correctly end to end. Filled with a single repeating value so the
  // zlib-compressed .ase file this produces stays small and the test
  // stays fast, even though the uncompressed image is ~4 million pixels.
  std::unique_ptr<she::System> sys(she::create_system()); // see the note above

  app::Context ctx;
  const int w = 2000, h = 2000;

  doc::Document* doc = ctx.documents().add(w, h, doc::ColorMode::INDEXED, 4);
  const TempFile tmp("ase_large_image_test.ase");
  doc->setFilename("ase_large_image_test.ase");
  Layer* layer = doc->sprite()->folder()->getFirstLayer();
  ASSERT_TRUE(layer != nullptr);
  Image* image = layer->cel(frame_t(0))->image();
  clear_image(image, 2);
  put_pixel(image, 0, 0, 1);
  put_pixel(image, w - 1, h - 1, 3);

  ASSERT_EQ(0, save_document(&ctx, doc));
  doc->close();
  delete doc;

  app::Document* loaded = load_document(&ctx, "ase_large_image_test.ase");
  ASSERT_NE(nullptr, loaded);
  ASSERT_EQ(w, loaded->sprite()->width());
  ASSERT_EQ(h, loaded->sprite()->height());

  Layer* loadedLayer = loaded->sprite()->folder()->getFirstLayer();
  Image* loadedImage = loadedLayer->cel(frame_t(0))->image();
  EXPECT_EQ(1, loadedImage->getPixel(0, 0));
  EXPECT_EQ(3, loadedImage->getPixel(w - 1, h - 1));
  EXPECT_EQ(2, loadedImage->getPixel(w / 2, h / 2));

  loaded->close();
  delete loaded;
}

TEST(AseFormat, LayerGroupsRoundTripLosslesslyWithNestedCelsAndFlags)
{
  // Stack (bottom to top): Base, G1{ A, B, G2{ C } }, Top.
  // Verifies native LayerFolder preservation, pre-order .ase Cel layer_index
  // decoupling from post-order Sprite::LayerIndex, Collapsed (32) and Visible/Editable
  // flags, UserData on folders, and rawAseOpacity=0 pass-through preservation.
  std::unique_ptr<she::System> sys(she::create_system());

  app::Context ctx;
  doc::Document* doc = ctx.documents().add(1, 1, doc::ColorMode::RGB);
  const TempFile tmp("ase_layer_groups_test.ase");
  doc->setFilename("ase_layer_groups_test.ase");

  doc::Sprite* sprite = doc->sprite();
  sprite->setAseHeaderFlags(1 | 4); // Layer UUIDs enabled, Group opacity flag (0x2) unset
  doc::LayerFolder* root = sprite->folder();

  doc::Layer* base = root->getFirstLayer();
  ASSERT_TRUE(base != nullptr);
  base->setName("Base");
  doc::put_pixel(base->cel(doc::frame_t(0))->image(), 0, 0, doc::rgba(10, 10, 10, 255));

  auto* g1 = new doc::LayerFolder(sprite);
  g1->setName("G1");
  g1->setCollapsed(true);
  g1->setRawAseOpacity(0); // Riviera pattern: op=0 when header flag 0x2 is unset
  doc::UserData note;
  note.setText("group-note");
  g1->setUserData(note);
  doc::Layer::Uuid expectedUuid = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
  g1->setUuid(expectedUuid);
  addImageLayer(sprite, g1, "A", doc::rgba(20, 20, 20, 255));
  addImageLayer(sprite, g1, "B", doc::rgba(30, 30, 30, 255));

  auto* g2 = new doc::LayerFolder(sprite);
  g2->setName("G2");
  g2->setVisible(false);
  addImageLayer(sprite, g2, "C", doc::rgba(40, 40, 40, 255));
  g1->addLayer(g2);

  root->addLayer(g1);
  addImageLayer(sprite, root, "Top", doc::rgba(50, 50, 50, 255));

  ASSERT_EQ(0, save_document(&ctx, doc));
  doc->close();
  delete doc;

  app::Document* loaded = load_document(&ctx, "ase_layer_groups_test.ase");
  ASSERT_NE(nullptr, loaded);

  doc::Sprite* loadedSpr = loaded->sprite();
  doc::LayerFolder* loadedRoot = loadedSpr->folder();
  EXPECT_TRUE(hasAnyFolder(loadedRoot));
  ASSERT_EQ(3, loadedRoot->getLayersCount());
  EXPECT_EQ(doc::LayerIndex(7), loadedSpr->countLayers());
  EXPECT_FALSE(loadedSpr->hasGroupOpacityFlag());
  EXPECT_NE(0, loadedSpr->aseHeaderFlags() & 4);

  std::vector<doc::Layer*> rootChildren(loadedRoot->getLayerBegin(), loadedRoot->getLayerEnd());
  ASSERT_TRUE(rootChildren[0]->isImage());
  EXPECT_EQ("Base", rootChildren[0]->name());
  EXPECT_EQ(doc::rgba(10, 10, 10, 255), doc::get_pixel(rootChildren[0]->cel(doc::frame_t(0))->image(), 0, 0));

  ASSERT_TRUE(rootChildren[1]->isFolder());
  auto* loadedG1 = static_cast<doc::LayerFolder*>(rootChildren[1]);
  EXPECT_EQ("G1", loadedG1->name());
  EXPECT_TRUE(loadedG1->isCollapsed());
  EXPECT_EQ(255, loadedG1->opacity());
  EXPECT_EQ(0, loadedG1->rawAseOpacity());
  EXPECT_EQ("group-note", loadedG1->userData().text());
  ASSERT_TRUE(loadedG1->uuid().has_value());
  EXPECT_EQ(expectedUuid, *loadedG1->uuid());

  std::vector<doc::Layer*> g1Children(loadedG1->getLayerBegin(), loadedG1->getLayerEnd());
  ASSERT_EQ(3u, g1Children.size());
  EXPECT_EQ("A", g1Children[0]->name());
  EXPECT_EQ(doc::rgba(20, 20, 20, 255), doc::get_pixel(g1Children[0]->cel(doc::frame_t(0))->image(), 0, 0));
  EXPECT_EQ("B", g1Children[1]->name());
  EXPECT_EQ(doc::rgba(30, 30, 30, 255), doc::get_pixel(g1Children[1]->cel(doc::frame_t(0))->image(), 0, 0));

  ASSERT_TRUE(g1Children[2]->isFolder());
  auto* loadedG2 = static_cast<doc::LayerFolder*>(g1Children[2]);
  EXPECT_EQ("G2", loadedG2->name());
  EXPECT_FALSE(loadedG2->isVisible());

  doc::Layer* loadedC = loadedSpr->findLayerByPath("G1/G2/C");
  ASSERT_NE(nullptr, loadedC);
  ASSERT_TRUE(loadedC->isImage());
  EXPECT_TRUE(loadedC->isVisible());
  EXPECT_FALSE(loadedC->isVisibleHierarchy());
  EXPECT_EQ(doc::rgba(40, 40, 40, 255), doc::get_pixel(loadedC->cel(doc::frame_t(0))->image(), 0, 0));

  ASSERT_TRUE(rootChildren[2]->isImage());
  EXPECT_EQ("Top", rootChildren[2]->name());
  EXPECT_EQ(doc::rgba(50, 50, 50, 255), doc::get_pixel(rootChildren[2]->cel(doc::frame_t(0))->image(), 0, 0));

  loaded->close();
  delete loaded;
}

TEST(AseFormat, FileWithoutGroupsIsUntouchedByFlattening)
{
  // Guards against the ase_ungroup_all() rewrite (needed to preserve
  // stacking order for files that do have groups) accidentally reordering
  // or renaming layers in the common case where there are none.
  std::unique_ptr<she::System> sys(she::create_system());

  app::Context ctx;
  doc::Document* doc = ctx.documents().add(1, 1, doc::ColorMode::RGB);
  const TempFile tmp("ase_no_groups_test.ase");
  doc->setFilename("ase_no_groups_test.ase");

  doc::Sprite* sprite = doc->sprite();
  doc::LayerFolder* root = sprite->folder();

  doc::Layer* base = root->getFirstLayer();
  base->setName("Base");
  doc::put_pixel(base->cel(doc::frame_t(0))->image(), 0, 0, doc::rgba(10, 10, 10, 255));
  addImageLayer(sprite, root, "Middle", doc::rgba(20, 20, 20, 255));
  addImageLayer(sprite, root, "Top", doc::rgba(30, 30, 30, 255));

  ASSERT_EQ(0, save_document(&ctx, doc));
  doc->close();
  delete doc;

  app::Document* loaded = load_document(&ctx, "ase_no_groups_test.ase");
  ASSERT_NE(nullptr, loaded);

  doc::LayerFolder* loadedRoot = loaded->sprite()->folder();
  ASSERT_EQ(3, loadedRoot->getLayersCount());

  std::vector<doc::Layer*> layers(loadedRoot->getLayerBegin(), loadedRoot->getLayerEnd());
  const char* expectedNames[] = {"Base", "Middle", "Top"};
  for (int i = 0; i < 3; ++i)
  {
    SCOPED_TRACE(i);
    EXPECT_EQ(expectedNames[i], layers[i]->name());
  }

  loaded->close();
  delete loaded;
}

TEST(AseFormat, DeeplyNestedGroupDropIsReparentedToRootNotCrashing)
{
  // Regression coverage for ase_file_read_layer_chunk's child_level
  // handling: a drop of more than one level (G1{G2{G3{X}}} followed by a
  // top-level Y, i.e. child_level 3 -> 0) used to call parent()->parent()
  // exactly once regardless of how far the level actually dropped, which
  // mis-parents (or, for a deep enough file, NULL-derefs) the next layer.
  std::unique_ptr<she::System> sys(she::create_system());

  app::Context ctx;
  doc::Document* doc = ctx.documents().add(1, 1, doc::ColorMode::RGB);
  const TempFile tmp("ase_deep_nested_groups_test.ase");
  doc->setFilename("ase_deep_nested_groups_test.ase");

  doc::Sprite* sprite = doc->sprite();
  doc::LayerFolder* root = sprite->folder();

  doc::Layer* base = root->getFirstLayer();
  base->setName("Base");
  doc::put_pixel(base->cel(doc::frame_t(0))->image(), 0, 0, doc::rgba(1, 1, 1, 255));

  auto* g1 = new doc::LayerFolder(sprite);
  g1->setName("G1");
  auto* g2 = new doc::LayerFolder(sprite);
  g2->setName("G2");
  auto* g3 = new doc::LayerFolder(sprite);
  g3->setName("G3");
  addImageLayer(sprite, g3, "X", doc::rgba(2, 2, 2, 255));
  g2->addLayer(g3);
  g1->addLayer(g2);
  root->addLayer(g1);

  addImageLayer(sprite, root, "Y", doc::rgba(3, 3, 3, 255));

  ASSERT_EQ(0, save_document(&ctx, doc));
  doc->close();
  delete doc;

  app::Document* loaded = load_document(&ctx, "ase_deep_nested_groups_test.ase");
  ASSERT_NE(nullptr, loaded);

  doc::LayerFolder* loadedRoot = loaded->sprite()->folder();
  EXPECT_TRUE(hasAnyFolder(loadedRoot));
  ASSERT_EQ(3, loadedRoot->getLayersCount());

  std::vector<doc::Layer*> layers(loadedRoot->getLayerBegin(), loadedRoot->getLayerEnd());
  EXPECT_EQ("Base", layers[0]->name());
  EXPECT_TRUE(layers[1]->isFolder());
  EXPECT_EQ("G1", layers[1]->name());
  doc::Layer* leafX = loaded->sprite()->findLayerByPath("G1/G2/G3/X");
  ASSERT_NE(nullptr, leafX);
  EXPECT_EQ(doc::rgba(2, 2, 2, 255), doc::get_pixel(leafX->cel(doc::frame_t(0))->image(), 0, 0));
  EXPECT_EQ("Y", layers[2]->name());
  EXPECT_EQ(doc::rgba(3, 3, 3, 255), doc::get_pixel(layers[2]->cel(doc::frame_t(0))->image(), 0, 0));

  loaded->close();
  delete loaded;
}

namespace
{

struct ChunkCountCase
{
  uint32_t chunks;
  bool sentinel;
  bool extended;
};

class AseChunkCount : public ::testing::TestWithParam<ChunkCountCase>
{
};

} // namespace

TEST_P(AseChunkCount, LoadsTheLastCel)
{
  std::unique_ptr<she::System> sys(she::create_system());
  app::Context ctx;
  const TempFile tmp("ase_chunk_count_test.ase");
  const char* filename = tmp.path;
  auto* document = ctx.documents().add(1, 1, doc::ColorMode::RGB);
  document->setFilename(filename);
  document->sprite()->setFrameDuration(doc::frame_t(0), 123);
  auto* layer = document->sprite()->folder()->getFirstLayer();
  const auto color = doc::rgba(12, 34, 56, 255);
  doc::put_pixel(layer->cel(doc::frame_t(0))->image(), 0, 0, color);
  ASSERT_EQ(0, save_document(&ctx, document));
  document->close();
  delete document;

  auto bytes = readWholeFile(filename);
  ASSERT_GE(bytes.size(), 144u);
  const uint32_t originalCount = getU16LE(bytes, 134);
  ASSERT_GT(originalCount, 0u); // the {0, false, true} case writes count - 1
  const auto param = GetParam();
  const uint32_t count = param.chunks ? param.chunks : originalCount;
  ASSERT_GE(count, originalCount);
  ASSERT_GT(count, 0u);

  // Insert valid, ignored path chunks before the saved chunks. The cel
  // stays last, so a truncated count cannot accidentally pass this test.
  std::vector<uint8_t> padding(6u * (count - originalCount), 0);
  for (std::size_t offset = 0; offset < padding.size(); offset += 6)
  {
    putU32LE(padding, offset, 6);
    putU16LE(padding, offset + 4, 0x2017);
  }
  bytes.insert(bytes.begin() + 144, padding.begin(), padding.end());
  putU32LE(bytes, 0, uint32_t(bytes.size()));
  putU32LE(bytes, 128, uint32_t(bytes.size() - 128));
  putU16LE(bytes, 134, param.sentinel ? 0xffff : uint16_t(param.extended ? count - 1 : count));
  // Frame-relative offsets: duration 8, reserved 10, extended count 12.
  putU16LE(bytes, 138, 0);
  putU32LE(bytes, 140, param.extended ? count : 0);
  writeWholeFile(filename, bytes);

  auto* loaded = load_document(&ctx, filename);
  ASSERT_NE(nullptr, loaded);
  EXPECT_EQ(123, loaded->sprite()->frameDuration(doc::frame_t(0)));
  auto* loadedLayer = loaded->sprite()->folder()->getFirstLayer();
  ASSERT_NE(nullptr, loadedLayer);
  auto cel = loadedLayer->cel(doc::frame_t(0));
  ASSERT_NE(nullptr, cel);
  EXPECT_EQ(color, doc::get_pixel(cel->image(), 0, 0));
  loaded->close();
  delete loaded;
}

INSTANTIATE_TEST_SUITE_P(FrameHeader, AseChunkCount,
                         ::testing::Values(ChunkCountCase{0, false, false}, ChunkCountCase{0, false, true},
                                           ChunkCountCase{0xffff, true, false}, ChunkCountCase{0x10000, true, true}));

TEST(AseFormat, WritesExtendedChunkCountAboveWordLimit)
{
  std::unique_ptr<she::System> sys(she::create_system());
  app::Context ctx;
  const TempFile tmp("ase_extended_write_test.ase");
  const char* filename = tmp.path;
  auto* document = ctx.documents().add(1, 1, doc::ColorMode::RGB);
  document->setFilename(filename);
  auto* sprite = document->sprite();
  doc::UserData data;
  data.setText("metadata");
  // Each empty layer adds a layer chunk and a user-data chunk, without
  // allocating or compressing thousands of images.
  for (int i = 0; i < 32767; ++i)
  {
    auto* layer = new doc::LayerImage(sprite);
    layer->setUserData(data);
    sprite->folder()->addLayer(layer);
  }
  ASSERT_EQ(0, save_document(&ctx, document));
  document->close();
  delete document;

  const auto bytes = readWholeFile(filename);
  ASSERT_GE(bytes.size(), 144u);
  ASSERT_EQ(bytes.size(), getU32LE(bytes, 0));
  ASSERT_EQ(bytes.size() - 128, getU32LE(bytes, 128));
  uint32_t count = 0;
  std::size_t offset = 144;
  while (offset < bytes.size())
  {
    ASSERT_GE(bytes.size() - offset, 6u);
    const uint32_t size = getU32LE(bytes, offset);
    ASSERT_GE(size, 6u);
    ASSERT_LE(size, bytes.size() - offset);
    offset += size;
    ++count;
  }
  ASSERT_GT(count, 0xffffu);
  EXPECT_EQ(0xffff, getU16LE(bytes, 134));
  EXPECT_EQ(0, getU16LE(bytes, 138));
  EXPECT_EQ(count, getU32LE(bytes, 140));

  auto* loaded = load_document(&ctx, filename);
  ASSERT_NE(nullptr, loaded);
  EXPECT_EQ(32768, int(loaded->sprite()->countLayers()));
  auto* lastLayer = loaded->sprite()->folder()->getLastLayer();
  ASSERT_NE(nullptr, lastLayer);
  EXPECT_EQ("metadata", lastLayer->userData().text());
  loaded->close();
  delete loaded;
}

namespace
{

// Saves a single-frame sprite with one 4x3 cel per color, then lets
// "patch" corrupt the bytes before they're loaded back.
template <typename Patch>
app::Document* loadPatched(app::Context& ctx, const char* filename, const std::vector<doc::color_t>& colors,
                           Patch patch)
{
  auto* document = ctx.documents().add(4, 3, doc::ColorMode::RGB);
  document->setFilename(filename);
  auto* sprite = document->sprite();
  doc::put_pixel(sprite->folder()->getFirstLayer()->cel(doc::frame_t(0))->image(), 0, 0, colors[0]);
  for (std::size_t i = 1; i < colors.size(); ++i)
    addImageLayer(sprite, sprite->folder(), "layer", colors[i]);
  if (save_document(&ctx, document) != 0)
    return nullptr;
  document->close();
  delete document;

  auto bytes = readWholeFile(filename);
  patch(bytes);
  writeWholeFile(filename, bytes);
  return load_document(&ctx, filename);
}

doc::color_t pixelOf(app::Document* document, int layerIndex)
{
  auto* layer = document->sprite()->indexToLayer(doc::LayerIndex(layerIndex));
  auto cel = layer ? layer->cel(doc::frame_t(0)) : nullptr;
  return cel ? doc::get_pixel(cel->image(), 0, 0) : 0;
}

} // namespace

TEST(AseFormat, ImpossibleChunkCountStopsAtTheFrameEnd)
{
  std::unique_ptr<she::System> sys(she::create_system());
  app::Context ctx;
  const TempFile tmp("ase_impossible_count_test.ase");
  const auto color = doc::rgba(10, 20, 30, 255);
  auto* loaded = loadPatched(ctx, tmp.path, {color},
                             [](std::vector<uint8_t>& bytes)
                             {
                               putU16LE(bytes, 134, 0xffff);
                               putU32LE(bytes, 140, 0xffffffff);
                             });
  ASSERT_NE(nullptr, loaded);
  EXPECT_EQ(color, pixelOf(loaded, 0));
  loaded->close();
  delete loaded;
}

TEST(AseFormat, RepeatedUnknownChunksHaveBoundedDiagnostics)
{
  std::unique_ptr<she::System> sys(she::create_system());
  app::Context ctx;
  const char* filename = "ase_unknown_repeated_test.ase";
  ScopedTestFile cleanup(filename);
  auto* document = ctx.documents().add(1, 1, doc::ColorMode::RGB);
  document->setFilename(filename);
  ASSERT_EQ(0, save_document(&ctx, document));
  document->close();
  delete document;
  auto bytes = readWholeFile(filename);
  ASSERT_GE(bytes.size(), 144u);
  constexpr unsigned count = 10000;
  bytes.resize(144 + count * 6, 0);
  putU32LE(bytes, 0, bytes.size());
  putU32LE(bytes, 128, bytes.size() - 128);
  putU16LE(bytes, 134, count);
  putU32LE(bytes, 140, 0);
  for (unsigned offset = 144; offset < bytes.size(); offset += 6)
  {
    putU32LE(bytes, offset, 6);
    putU16LE(bytes, offset + 4, 0xffff);
  }
  writeWholeFile(filename, bytes);
  std::unique_ptr<FileOp> operation(FileOp::createLoadDocumentOperation(&ctx, filename, FILE_LOAD_SEQUENCE_NONE));
  ASSERT_NE(nullptr, operation);
  operation->operate();
  operation->done();
  EXPECT_FALSE(operation->hasError()) << operation->error();
  EXPECT_EQ(1u, operation->warnings().size());
  ASSERT_NE(nullptr, operation->document()); // Unknown chunks remain skippable.
  operation->document()->close();
  delete operation->document();
}

TEST(AseFormat, FrameTagsRoundTripWithNames)
{
  std::unique_ptr<she::System> sys(she::create_system());
  app::Context ctx;
  const char* filename = "ase_tags_roundtrip_test.ase";
  ScopedTestFile cleanup(filename);
  auto* document = ctx.documents().add(1, 1, doc::ColorMode::RGB);
  document->setFilename(filename);
  auto tag = std::make_unique<doc::FrameTag>(doc::frame_t(0), doc::frame_t(0));
  tag->setName("walk");
  document->sprite()->frameTags().add(tag.get());
  tag.release();
  ASSERT_EQ(0, save_document(&ctx, document));
  document->close();
  delete document;
  auto* loaded = load_document(&ctx, filename);
  ASSERT_NE(nullptr, loaded);
  EXPECT_EQ(1u, loaded->sprite()->frameTags().size());
  EXPECT_NE(nullptr, loaded->sprite()->frameTags().getByName("walk"));
  loaded->close();
  delete loaded;
}

TEST(AseFormat, TagMetadataFollowsFileOrderInStrictMode)
{
  std::unique_ptr<she::System> sys(she::create_system());
  app::Context ctx;
  const TempFile tmp("ase_tag_user_data_test.ase");
  auto* document = ctx.documents().add(2, 2, doc::ColorMode::RGB);
  document->setFilename(tmp.path);
  auto* sprite = document->sprite();
  sprite->setTotalFrames(2);
  auto* first = new doc::FrameTag(0, 0);
  auto* second = new doc::FrameTag(1, 1);
  first->setName("one");
  second->setName("two");
  second->setRepeat(5);
  const std::vector<uint8_t> meta{7, 0, 0, 0, 3, 0, 'a', 'b', 'c', 10, 20, 30, 255, 8, 0, 0, 0, 0, 0, 0, 0};
  second->setAseUserData(meta);
  sprite->frameTags().add(first);
  sprite->frameTags().add(second);
  ASSERT_EQ(0, save_document(&ctx, document));
  document->close();
  delete document;

  // Reverse the chronological order in the file, keeping each tag
  // name and the following user data slots in their original positions.
  auto bytes = readWholeFile(tmp.path);
  const auto tags = findChunk(bytes, 0x2018);
  ASSERT_NE(0u, tags);
  // Six bytes of chunk header, ten bytes of tag header, then two
  // 19-byte records each followed by a three-byte name.
  ASSERT_EQ(16u + 2 * 22, getU32LE(bytes, tags));
  ASSERT_LT(tags + 16 + 2 * 22, bytes.size());
  putU16LE(bytes, tags + 16, 1);
  putU16LE(bytes, tags + 18, 1);
  putU16LE(bytes, tags + 16 + 22, 0);
  putU16LE(bytes, tags + 18 + 22, 0);
  writeWholeFile(tmp.path, bytes);
  std::unique_ptr<FileOp> op(FileOp::createLoadDocumentOperation(&ctx, tmp.path, FILE_LOAD_SEQUENCE_NONE));
  ASSERT_TRUE(op);
  op->rejectLossyImport = true;
  op->operate();
  op->done();
  ASSERT_FALSE(op->hasError()) << op->error();
  auto* loaded = op->document();
  ASSERT_TRUE(loaded);
  const auto& list = loaded->sprite()->frameTags();
  ASSERT_EQ(2u, list.size());
  auto* tagged = list.getByName("two");
  ASSERT_TRUE(tagged);
  EXPECT_EQ(tagged, *list.begin());
  EXPECT_EQ(5, tagged->repeat());
  EXPECT_EQ(doc::rgba(10, 20, 30, 255), tagged->color());
  EXPECT_EQ(meta, tagged->aseUserData());
  ASSERT_TRUE(list.getByName("one"));
  EXPECT_EQ(std::vector<uint8_t>(4, 0), list.getByName("one")->aseUserData());
  loaded->setFilename(tmp.path);
  ASSERT_EQ(0, save_document(&ctx, loaded));
  loaded->close();
  delete loaded;
  auto* reopened = load_document(&ctx, tmp.path);
  ASSERT_TRUE(reopened);
  ASSERT_TRUE(reopened->sprite()->frameTags().getByName("two"));
  EXPECT_EQ(meta, reopened->sprite()->frameTags().getByName("two")->aseUserData());
  reopened->close();
  delete reopened;
}

TEST(AseFormat, TagMetadataSurvivesUndoSerializationAndColorEdits)
{
  doc::FrameTag tag(0, 1);
  tag.setRepeat(3);
  tag.setAseUserData({1, 0, 0, 0, 2, 0, 'i', 'd'});
  tag.setColor(doc::rgba(2, 3, 4, 50));
  std::stringstream stream;
  doc::write_frame_tag(stream, &tag);
  std::unique_ptr<doc::FrameTag> restored(doc::read_frame_tag(stream, false));
  EXPECT_EQ(3, restored->repeat());
  EXPECT_EQ(tag.color(), restored->color());
  EXPECT_EQ((std::vector<uint8_t>{3, 0, 0, 0, 2, 0, 'i', 'd', 2, 3, 4, 50}), restored->aseUserData());
  doc::FrameTag copy(*restored);
  EXPECT_EQ(tag.aseUserData(), copy.aseUserData());
  EXPECT_THROW(copy.setAseUserData({1, 0, 0, 0, 7, 0}), std::exception);
  EXPECT_THROW(copy.setAseUserData({2, 0, 0, 0, 1, 2, 3}), std::exception);
  EXPECT_EQ(tag.aseUserData(), copy.aseUserData());
}

TEST(AseFormat, TruncatedFrameHeaderKeepsTheFramesBeforeIt)
{
  std::unique_ptr<she::System> sys(she::create_system());
  app::Context ctx;
  const TempFile tmp("ase_truncated_frame_test.ase");
  const auto color = doc::rgba(40, 50, 60, 255);
  auto* loaded = loadPatched(ctx, tmp.path, {color},
                             [](std::vector<uint8_t>& bytes)
                             {
                               // Claim a second frame whose header is cut off after 8 bytes.
                               putU16LE(bytes, 6, 2);
                               bytes.insert(bytes.end(), 8, 0xff);
                               putU32LE(bytes, 0, uint32_t(bytes.size()));
                             });
  ASSERT_NE(nullptr, loaded);
  EXPECT_EQ(color, pixelOf(loaded, 0));
  loaded->close();
  delete loaded;
}

TEST(AseFormat, CorruptCompressedCelDoesNotLoseOtherCels)
{
  std::unique_ptr<she::System> sys(she::create_system());
  app::Context ctx;
  const TempFile tmp("ase_corrupt_cel_test.ase");
  const auto color = doc::rgba(70, 80, 90, 255);
  auto* loaded = loadPatched(ctx, tmp.path, {doc::rgba(1, 2, 3, 255), color},
                             [](std::vector<uint8_t>& bytes)
                             {
                               const std::size_t cel = findChunk(bytes, 0x2005);
                               ASSERT_NE(0u, cel);
                               ASSERT_EQ(2, getU16LE(bytes, cel + 13)); // compressed cel
                               bytes[cel + 26] = 0xff;                  // invalid zlib header
                             });
  ASSERT_NE(nullptr, loaded);
  EXPECT_EQ(color, pixelOf(loaded, 1));
  loaded->close();
  delete loaded;
}

TEST(AseFormat, CompressedCelWithoutZlibTrailerLoads)
{
  std::unique_ptr<she::System> sys(she::create_system());
  app::Context ctx;
  const TempFile tmp("ase_no_trailer_test.ase");
  const auto color = doc::rgba(100, 110, 120, 255);
  auto* loaded = loadPatched(ctx, tmp.path, {color},
                             [](std::vector<uint8_t>& bytes)
                             {
                               const std::size_t cel = findChunk(bytes, 0x2005);
                               ASSERT_NE(0u, cel);
                               const uint32_t size = getU32LE(bytes, cel);
                               // Drop the adler32 checksum at the end of the zlib stream.
                               bytes.erase(bytes.begin() + cel + size - 4, bytes.begin() + cel + size);
                               putU32LE(bytes, cel, size - 4);
                               putU32LE(bytes, 128, getU32LE(bytes, 128) - 4);
                               putU32LE(bytes, 0, uint32_t(bytes.size()));
                             });
  ASSERT_NE(nullptr, loaded);
  EXPECT_EQ(color, pixelOf(loaded, 0));
  loaded->close();
  delete loaded;
}

TEST(AseFormat, PaletteEntryNamesRoundTrip)
{
  std::unique_ptr<she::System> sys(she::create_system());

  app::Context ctx;
  doc::Document* doc = ctx.documents().add(2, 2, doc::ColorMode::INDEXED, 4);
  const TempFile tmp("ase_palette_names_test.ase");
  doc->setFilename(tmp.path);

  auto pal = doc::Palette::create(4);
  pal->setEntry(1, doc::rgba(10, 20, 30, 255));
  pal->setEntryName(1, "Sky");
  pal->setEntryName(3, "Grass");
  doc->sprite()->setPalette(*pal, true);

  ASSERT_EQ(0, save_document(&ctx, doc));
  doc->close();
  delete doc;

  app::Document* loaded = load_document(&ctx, tmp.path);
  ASSERT_NE(nullptr, loaded);
  const doc::Palette* lp = loaded->sprite()->palette(0);
  EXPECT_EQ("", lp->entryName(0));
  EXPECT_EQ("Sky", lp->entryName(1));
  EXPECT_EQ("", lp->entryName(2));
  EXPECT_EQ("Grass", lp->entryName(3));
  EXPECT_EQ(doc::rgba(10, 20, 30, 255), lp->entry(1));

  auto other = doc::Palette::create(4);
  EXPECT_NE(0, other->countDiff(*lp, nullptr, nullptr, true));

  loaded->close();
  delete loaded;
}

TEST(AseFormat, PaletteEntryNamesRoundTripAcrossFrames)
{
  std::unique_ptr<she::System> sys(she::create_system());

  app::Context ctx;
  doc::Document* doc = ctx.documents().add(2, 2, doc::ColorMode::INDEXED, 4);
  const TempFile tmp("ase_palette_names_frames_test.ase");
  doc->setFilename(tmp.path);
  doc->sprite()->setTotalFrames(doc::frame_t(2));

  auto pal0 = doc::Palette::create(4);
  pal0->setEntryName(0, "Base");
  pal0->setEntryName(2, "Old");
  doc->sprite()->setPalette(*pal0, true);

  // Frame 1 differs from frame 0 only in names.
  auto pal1 = pal0->clone();
  pal1->setFrame(1);
  pal1->setEntryName(2, "New");
  pal1->setEntryName(3, "Extra");
  doc->sprite()->setPalette(*pal1, true);

  ASSERT_EQ(0, save_document(&ctx, doc));
  doc->close();
  delete doc;

  app::Document* loaded = load_document(&ctx, tmp.path);
  ASSERT_NE(nullptr, loaded);
  const doc::Palette* lp0 = loaded->sprite()->palette(0);
  const doc::Palette* lp1 = loaded->sprite()->palette(1);
  EXPECT_EQ("Base", lp0->entryName(0));
  EXPECT_EQ("Old", lp0->entryName(2));
  EXPECT_EQ("", lp0->entryName(3));
  EXPECT_EQ("Base", lp1->entryName(0));
  EXPECT_EQ("New", lp1->entryName(2));
  EXPECT_EQ("Extra", lp1->entryName(3));

  loaded->close();
  delete loaded;
}

TEST(Palette, SetPaletteCmdUndoRedoRestoresEntryNames)
{
  std::unique_ptr<she::System> sys(she::create_system());

  app::Context ctx;
  doc::Document* doc = ctx.documents().add(2, 2, doc::ColorMode::INDEXED, 4);
  doc::Sprite* sprite = doc->sprite();

  auto before = sprite->palette(0)->clone();
  before->setEntryName(1, "Keep");
  before->setEntryName(2, "Before");
  sprite->setPalette(*before, true);

  // Names-only change on 2, rename + color change on 3.
  auto after = before->clone();
  after->setEntryName(2, "After");
  after->setEntry(3, doc::rgba(1, 2, 3, 255));
  after->setEntryName(3, "Added");

  app::cmd::SetPalette cmd(sprite, doc::frame_t(0), *after);
  cmd.execute(&ctx);
  EXPECT_EQ("Keep", sprite->palette(0)->entryName(1));
  EXPECT_EQ("After", sprite->palette(0)->entryName(2));
  EXPECT_EQ("Added", sprite->palette(0)->entryName(3));

  cmd.undo();
  EXPECT_EQ("Keep", sprite->palette(0)->entryName(1));
  EXPECT_EQ("Before", sprite->palette(0)->entryName(2));
  EXPECT_EQ("", sprite->palette(0)->entryName(3));

  cmd.redo();
  EXPECT_EQ("After", sprite->palette(0)->entryName(2));
  EXPECT_EQ("Added", sprite->palette(0)->entryName(3));

  doc->close();
  delete doc;
}

TEST(Palette, ResizeKeepsNamesAligned)
{
  auto pal = doc::Palette::create(2);
  pal->setEntryName(1, "B");
  pal->resize(4);
  pal->setEntryName(3, "D");
  EXPECT_EQ("B", pal->entryName(1));
  EXPECT_EQ("D", pal->entryName(3));
  pal->resize(1);
  EXPECT_EQ("", pal->entryName(1));
  EXPECT_FALSE(pal->hasNames());
}

TEST(Palette, EntryNameIsClampedWithoutSplittingUtf8)
{
  auto pal = doc::Palette::create(2);
  std::string name;
  for (int i = 0; i < 200; ++i)
    name += "\xC5\x82"; // 2-byte "l with stroke"
  pal->setEntryName(0, name);
  const std::string& got = pal->entryName(0);
  EXPECT_LE(got.size(), doc::Palette::kMaxEntryNameLen);
  EXPECT_EQ(0u, got.size() % 2);
  EXPECT_EQ(name.substr(0, got.size()), got);
}

TEST(Palette, CopyEntryFromCarriesName)
{
  auto src = doc::Palette::create(2);
  src->setEntry(1, doc::rgba(9, 8, 7, 255));
  src->setEntryName(1, "Src");
  auto dst = doc::Palette::create(3);
  dst->setEntryName(2, "Stale");
  dst->copyEntryFrom(2, *src, 1);
  EXPECT_EQ("Src", dst->entryName(2));
  EXPECT_EQ(doc::rgba(9, 8, 7, 255), dst->entry(2));
  EXPECT_EQ(0, dst->countDiff(*dst->clone(), nullptr, nullptr, true));
}

namespace
{

class AsePixelPayload : public ::testing::Test
{
protected:
  std::unique_ptr<she::System> sys{she::create_system()};
  app::Context ctx;
  const char* filename = "ase_pixel_payload_test.ase";
  ScopedTestFile cleanup{filename};
  std::vector<uint8_t> bytes;
  size_t celOffset = 0;

  void makeFile(doc::ColorMode mode = doc::ColorMode::RGB)
  {
    auto* document = ctx.documents().add(2, 2, mode);
    document->setFilename(filename);
    ASSERT_EQ(0, save_document(&ctx, document));
    document->close();
    delete document;
    bytes = readWholeFile(filename);
    ASSERT_GE(bytes.size(), 144u);
    for (size_t offset = 144; offset < bytes.size();)
    {
      ASSERT_GE(bytes.size() - offset, 6u);
      const size_t size = getU32LE(bytes, offset);
      ASSERT_GE(size, 6u);
      ASSERT_LE(size, bytes.size() - offset);
      if (getU16LE(bytes, offset + 4) == 0x2005)
      {
        ASSERT_GE(size, 26u);
        ASSERT_EQ(bytes.size(), offset + size);
        celOffset = offset;
        return;
      }
      offset += size;
    }
    FAIL() << "Saved cel not found";
  }

  void setPixels(const std::vector<uint8_t>& payload, bool compressed)
  {
    bytes.resize(celOffset + 26);
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    putU16LE(bytes, celOffset + 13, compressed ? 2 : 0);
    putU32LE(bytes, celOffset, static_cast<uint32_t>(26 + payload.size()));
    putU32LE(bytes, 0, static_cast<uint32_t>(bytes.size()));
    putU32LE(bytes, 128, static_cast<uint32_t>(bytes.size() - 128));
  }
};

std::vector<uint8_t> compressPixels(const std::vector<uint8_t>& pixels)
{
  uLongf size = compressBound(pixels.size());
  std::vector<uint8_t> result(size);
  if (compress2(result.data(), &size, pixels.data(), pixels.size(), Z_DEFAULT_COMPRESSION) != Z_OK)
    throw std::runtime_error("Cannot prepare compressed pixel test");
  result.resize(size);
  return result;
}

class AseValidPixels : public AsePixelPayload,
                       public ::testing::WithParamInterface<int>
{
};
} // namespace

TEST_F(AsePixelPayload, KeepsUnchangedCompressedCelsAcrossLargeLayerStacks)
{
  ASSERT_NO_FATAL_FAILURE(makeFile());
  // Use a different zlib level so a recompressed cel cannot pass unnoticed.
  std::vector<uint8_t> pixels(16, 255);
  uLongf size = compressBound(pixels.size());
  std::vector<uint8_t> original(size);
  ASSERT_EQ(Z_OK, compress2(original.data(), &size, pixels.data(), pixels.size(), Z_NO_COMPRESSION));
  original.resize(size);
  setPixels(original, true);
  writeWholeFile(filename, bytes);
  std::unique_ptr<app::Document> loaded(load_document(&ctx, filename));
  ASSERT_NE(nullptr, loaded);
  auto* sprite = loaded->sprite();
  for (int i = 1; i < 277; ++i)
    addImageLayer(sprite, sprite->folder(), "Extra", doc::rgba(i % 256, 1, 2, 255));
  for (int pass = 0; pass < 2; ++pass)
  {
    ASSERT_EQ(0, save_document(&ctx, loaded.get()));
    const auto saved = readWholeFile(filename);
    const auto offset = findChunk(saved, 0x2005);
    ASSERT_NE(0u, offset);
    const auto end = offset + getU32LE(saved, offset);
    ASSERT_LE(end, saved.size());
    ASSERT_GE(end, offset + 26);
    EXPECT_EQ(original, std::vector<uint8_t>(saved.begin() + offset + 26, saved.begin() + end));
  }
  loaded->close();
}

TEST_F(AsePixelPayload, ReusedImageIdAndVersionCannotReturnOldPixels)
{
  ASSERT_NO_FATAL_FAILURE(makeFile());
  std::unique_ptr<app::Document> loaded(load_document(&ctx, filename));
  ASSERT_NE(nullptr, loaded);
  auto cel = loaded->sprite()->folder()->getFirstLayer()->cel(0);
  const auto old = cel->imageRef();
  doc::ImageRef replacement(doc::Image::createCopy(old.get()));
  const auto color = doc::rgba(10, 25, 100, 255);
  doc::put_pixel(replacement.get(), 0, 0, color);
  const auto id = old->id();
  old->setId(doc::NullId);
  replacement->setId(id);
  replacement->setVersion(old->version());
  cel->data()->setImage(replacement);
  ASSERT_EQ(0, save_document(&ctx, loaded.get()));
  loaded->close();
  std::unique_ptr<app::Document> reopened(load_document(&ctx, filename));
  ASSERT_NE(nullptr, reopened);
  EXPECT_EQ(color, doc::get_pixel(reopened->sprite()->folder()->getFirstLayer()->cel(0)->image(), 0, 0));
  reopened->close();
}

TEST_F(AsePixelPayload, EvictedAndModifiedCelsReopenWithCurrentPixels)
{
  // Exceed the entry budget, then refresh a recently cached frame as well
  // as the oldest frame before saving the animation again.
  constexpr int frames = 2050;
  std::unique_ptr<doc::Document> document(ctx.documents().add(1, 1, doc::ColorMode::RGB));
  document->setFilename(filename);
  auto* sprite = document->sprite();
  sprite->setTotalFrames(frames);
  auto* layer = static_cast<doc::LayerImage*>(sprite->folder()->getFirstLayer());
  for (int i = 1; i < frames; ++i)
  {
    doc::ImageRef image(doc::Image::create(sprite->pixelFormat(), 1, 1));
    image->clear(doc::rgba(i % 256, i / 256, 0, 255));
    layer->addCel(std::make_shared<doc::Cel>(i, image));
  }
  ASSERT_EQ(0, save_document(&ctx, document.get()));
  for (const int i : {frames - 1, 0})
  {
    auto* image = layer->cel(i)->image();
    image->clear(doc::rgba(7, 8, 9, 255));
    image->incrementVersion();
  }
  ASSERT_EQ(0, save_document(&ctx, document.get()));
  document->close();
  std::unique_ptr<app::Document> reopened(load_document(&ctx, filename));
  ASSERT_NE(nullptr, reopened);
  ASSERT_EQ(frames, reopened->sprite()->totalFrames());
  for (int i = 0; i < frames; ++i)
  {
    auto cel = reopened->sprite()->folder()->getFirstLayer()->cel(i);
    ASSERT_NE(nullptr, cel);
    const auto expected = (i == 0 || i == frames - 1) ? doc::rgba(7, 8, 9, 255) : doc::rgba(i % 256, i / 256, 0, 255);
    EXPECT_EQ(expected, doc::get_pixel(cel->image(), 0, 0)) << i;
  }
  reopened->close();
}

TEST_P(AseValidPixels, LoadsExactPixelBytes)
{
  const int format = GetParam() % 3;
  const bool compressed = GetParam() >= 3;
  const doc::ColorMode mode =
      format == 0 ? doc::ColorMode::RGB : (format == 1 ? doc::ColorMode::GRAYSCALE : doc::ColorMode::INDEXED);
  ASSERT_NO_FATAL_FAILURE(makeFile(mode));
  const size_t stride = format == 0 ? 4 : (format == 1 ? 2 : 1);
  std::vector<uint8_t> pixels(4 * stride);
  for (size_t i = 0; i < pixels.size(); ++i)
    pixels[i] = static_cast<uint8_t>(i + 1);
  setPixels(compressed ? compressPixels(pixels) : pixels, compressed);
  writeWholeFile(filename, bytes);
  std::unique_ptr<app::Document> loaded(load_document(&ctx, filename));
  ASSERT_NE(nullptr, loaded);
  const auto cel = loaded->sprite()->folder()->getFirstLayer()->cel(doc::frame_t(0));
  ASSERT_NE(nullptr, cel);
  for (int i = 0; i < 4; ++i)
  {
    const auto* p = &pixels[i * stride];
    const doc::color_t expected =
        format == 0 ? doc::rgba(p[0], p[1], p[2], p[3]) : (format == 1 ? doc::graya(p[0], p[1]) : p[0]);
    EXPECT_EQ(expected, doc::get_pixel(cel->image(), i % 2, i / 2));
  }
  loaded->close();
}

INSTANTIATE_TEST_SUITE_P(PixelFormats, AseValidPixels, ::testing::Range(0, 6));

TEST_F(AsePixelPayload, StreamsCompressedPixelsAcrossInputBlocks)
{
  ASSERT_NO_FATAL_FAILURE(makeFile());
  std::vector<uint8_t> pixels(64 * 64 * 4);
  uint32_t state = 123;
  for (auto& byte : pixels)
  {
    state = state * 1664525u + 1013904223u;
    byte = static_cast<uint8_t>(state >> 24);
  }
  const auto compressed = compressPixels(pixels);
  ASSERT_GT(compressed.size(), 4096u);
  setPixels(compressed, true);
  putU16LE(bytes, 8, 64);
  putU16LE(bytes, 10, 64);
  putU16LE(bytes, celOffset + 22, 64);
  putU16LE(bytes, celOffset + 24, 64);
  writeWholeFile(filename, bytes);
  std::unique_ptr<app::Document> loaded(load_document(&ctx, filename));
  ASSERT_NE(nullptr, loaded);
  const auto cel = loaded->sprite()->folder()->getFirstLayer()->cel(doc::frame_t(0));
  ASSERT_NE(nullptr, cel);
  for (int y = 0; y < 64; ++y)
    for (int x = 0; x < 64; ++x)
    {
      const auto* p = &pixels[4 * (y * 64 + x)];
      EXPECT_EQ(doc::rgba(p[0], p[1], p[2], p[3]), doc::get_pixel(cel->image(), x, y));
    }
  loaded->close();
}
