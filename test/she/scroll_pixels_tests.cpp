// Copyright (C) 2026 Veritaware
//
// This file is released under the terms of the GNU General Public License
// version 2 as published by the Free Software Foundation.

#include "tests.h"
#include "gfx/point.h"

#include "she/common/changed_pixels.h"
#include "she/common/scroll_pixels.h"

#include <numeric>
#include <vector>

TEST(ScrollPixels, BoundsLargeScreenTravel)
{
  ASSERT_EQ(192, she::screenMarginRows(3840, 1080, true));
  ASSERT_EQ(384, she::screenMarginRows(5004, 2642, false));
  ASSERT_EQ(384, she::screenMarginRows(2560, 2160, true));
  // A 480 CSS pixel drag at 2x plus a horizontal offset must fit.
  ASSERT_GT(she::screenMarginRows(5004, 2642, true), 960);
  for (int width : {3840, 4096, 5004, 5120, 7680, 8192})
  {
    const int margin = she::screenMarginRows(width, 2642, true);
    ASSERT_LE(2 * margin, 2642);
    ASSERT_LE(2 * margin * width * sizeof(uint32_t), 40u * 1024 * 1024);
  }
}

TEST(ScrollPixels, MatchesSnapshotForClippedPans)
{
  constexpr int w = 83, h = 61, margin = 10 * w;
  const gfx::Region screen(gfx::Rect(0, 0, w, h));
  gfx::Region viewport(gfx::Rect(4, 6, w - 9, h - 11));
  viewport -= gfx::Region(gfx::Rect(8, 21, 5, 19));
  viewport -= gfx::Region(gfx::Rect(40, 24, 3, 2));
  viewport -= gfx::Region(gfx::Rect(65, 20, 8, 10));

  for (int dy = -9; dy <= 9; ++dy)
  {
    for (int dx = -13; dx <= 13; ++dx)
    {
      const int delta = dy * w + dx;
      std::vector<uint32_t> storage(w * h + 2 * margin);
      std::iota(storage.begin(), storage.end(), 1u);
      auto* src = storage.data() + margin;
      auto* dst = src - delta;
      std::vector<uint32_t> expected(src, src + w * h);
      gfx::Region moved(viewport);
      moved.offset(dx, dy);
      moved &= viewport;
      for (const auto& rect : moved)
        for (int y = rect.y; y < rect.y2(); ++y)
          for (int x = rect.x; x < rect.x2(); ++x)
            expected[y * w + x] = src[y * w + x - delta];

      gfx::Region stationary(screen);
      stationary -= moved;
      she::copyStationaryPixels(src, dst, w, stationary);
      ASSERT_EQ(expected, std::vector<uint32_t>(dst, dst + w * h)) << dx << ", " << dy;
    }
  }
}

TEST(ScrollPixels, RecentersOnLongDragsAndReversals)
{
  constexpr int w = 83, h = 61, margin = 10 * w;
  std::vector<uint32_t> storage(w * h + 2 * margin);
  std::iota(storage.begin(), storage.end(), 1u);
  auto* src = storage.data() + margin;
  gfx::Region stationary(gfx::Rect(0, 0, w, h));
  gfx::Region moved(gfx::Rect(4, 6, w - 9, h - 11));
  moved -= gfx::Region(gfx::Rect(8, 21, 5, 19));
  stationary -= moved;
  for (const int direction : {1, -1})
  {
    const int delta = direction * (3 * w + 2);
    for (int step = 0; step < 30; ++step)
    {
      std::vector<uint32_t> expected(src, src + w * h);
      for (const auto& rect : moved)
        for (int y = rect.y; y < rect.y2(); ++y)
          for (int x = rect.x; x < rect.x2(); ++x)
            expected[y * w + x] = src[y * w + x - delta];
      src = she::shiftScreenPixels(storage.data(), src, w, h, 20, delta, stationary);
      ASSERT_NE(nullptr, src);
      ASSERT_EQ(expected, std::vector<uint32_t>(src, src + w * h)) << direction << ", " << step;
      std::iota(src, src + w * h, unsigned(step + 2));
    }
  }
  const auto original = storage;
  ASSERT_EQ(nullptr, she::shiftScreenPixels(storage.data(), src, w, h, 20, margin + 1, stationary));
  ASSERT_EQ(original, storage);
}

TEST(ChangedPixels, HonorsClipAndIndependentRowPitches)
{
  constexpr int srcWidth = 107, mirrorWidth = 113, height = 49;
  const gfx::Rect patch(6, 3, 91, 40);
  std::vector<uint32_t> src(srcWidth * height, 0xff123456);
  std::vector<uint32_t> mirror(mirrorWidth * height, 0xff123456);
  const auto changes = [&]()
  { return she::changedPixelBounds(src.data(), srcWidth * 4, mirror.data(), mirrorWidth * 4, patch); };
  mirror[patch.y * mirrorWidth + patch.x - 1] = 0;
  mirror[patch.y * mirrorWidth + patch.x2()] = 0;
  src[patch.y2() * srcWidth + patch.x] = 0;
  ASSERT_TRUE(changes().isEmpty());
  for (int y = patch.y; y < patch.y2(); ++y)
    for (int x = patch.x; x < patch.x2(); ++x)
    {
      auto& pixel = src[y * srcWidth + x];
      pixel ^= 0xff000000;
      ASSERT_EQ(gfx::Rect(x, y, 1, 1), changes());
      pixel ^= 0xff000000;
    }
  src[10 * srcWidth + 56] = 0;
  mirror[20 * mirrorWidth + 16] = 1;
  src[38 * srcWidth + 87] = 2;
  ASSERT_EQ(gfx::Rect(16, 10, 72, 29), changes());
  mirror[patch.y * mirrorWidth + patch.x] = 0;
  src[(patch.y2() - 1) * srcWidth + patch.x2() - 1] = 0;
  ASSERT_EQ(patch, changes());
}

TEST(ChangedPixels, TrimsTimelineAndDenseRepaints)
{
  const int w = 3357, h = 494;
  const gfx::Rect panel(0, 0, w, h);
  std::vector<uint32_t> src(w * h, 0xff202020);
  auto mirror = src;
  const auto changes = [&]() { return she::changedPixelBounds(src.data(), w * 4, mirror.data(), w * 4, panel); };
  ASSERT_TRUE(changes().isEmpty());
  src[23 * w + 54] = 0;
  src[467 * w + 20] = 0;
  ASSERT_EQ(gfx::Rect(20, 23, 35, 445), changes());
  src[27 * w] = 0;
  src[28 * w - 1] = 0;
  ASSERT_EQ(gfx::Rect(0, 23, w, 445), changes());
  std::fill(src.begin(), src.end(), 1);
  ASSERT_EQ(panel, changes());
}

TEST(ScrollPixels, KeepsStationaryRowsAcrossPansAndPartialWrites)
{
  constexpr int w = 83, h = 93, spare = 40;
  std::vector<uint32_t> storage(w * (h + spare));
  std::iota(storage.begin(), storage.end(), 1u);
  auto* src = storage.data() + w * spare / 2;
  std::vector<uint32_t> expected(src, src + w * h);
  she::StationaryRows rows;
  for (int step = 0; step < 512; ++step)
  {
    const gfx::Point delta(step % 9 - 4, step / 32 % 2 ? -3 : 3);
    const int top = 4 + step / 11 % 20;
    const int bottom = 4 + step / 17 % 20;
    gfx::Region region(gfx::Rect(5, top, w - 10, h - top - bottom));
    region -= gfx::Region(gfx::Rect(20, 35, 6, 9));
    const auto snapshot = expected;
    for (const auto& rect : region)
      for (int y = rect.y; y < rect.y2(); ++y)
        for (int x = rect.x; x < rect.x2(); ++x)
          expected[(y + delta.y) * w + x + delta.x] = snapshot[y * w + x];
    auto active = region.bounds();
    region.offset(delta);
    active |= region.bounds();
    gfx::Region stationary(gfx::Rect(0, 0, w, h));
    stationary -= region;
    src = she::shiftScreenPixels(storage.data(), src, w, h, spare, delta.y * w + delta.x, stationary, &rows, active);
    ASSERT_NE(nullptr, src);
    const int y = step * 17 % (h - 2);
    rows.restore(storage.data(), src, w, h, spare, y, 3);
    for (int i = y * w; i < (y + 3) * w; ++i)
    {
      ASSERT_EQ(expected[i], src[i]);
      expected[i] = src[i] = step;
    }
    auto copy = storage;
    auto pending = rows;
    auto* view = copy.data() + (src - storage.data());
    pending.restore(copy.data(), view, w, h, spare, 0, h);
    ASSERT_EQ(expected, std::vector<uint32_t>(view, view + w * h)) << step;
  }
}

TEST(ScrollPixels, CopiesAdjacentMarginsWithoutCrossingBandEdges)
{
  constexpr int pitch = 29, height = 11, margin = pitch * 3;
  for (int rows : {1, 2, 7})
    for (int left : {1, 5, 14})
      for (int right : {2, 8, 13})
      {
        gfx::Region spans(gfx::Rect(0, 2, left, rows));
        spans |= gfx::Region(gfx::Rect(pitch - right, 2, right, rows));
        for (int shift = -margin; shift <= margin; ++shift)
        {
          std::vector<uint32_t> pixels(pitch * height + 2 * margin);
          std::iota(pixels.begin(), pixels.end(), 1u);
          auto expected = pixels;
          for (const auto& span : spans)
            for (int y = span.y; y < span.y2(); ++y)
              for (int x = span.x; x < span.x2(); ++x)
              {
                const int index = margin + y * pitch + x;
                expected[index + shift] = pixels[index];
              }
          auto* src = pixels.data() + margin;
          she::copyStationaryPixels(src, src + shift, pitch, spans);
          ASSERT_EQ(expected, pixels) << rows << ", " << left << ", " << right << ", " << shift;
        }
      }
}
