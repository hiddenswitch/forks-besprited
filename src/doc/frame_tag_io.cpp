// Document Library
// Aseprite  | Copyright (C) 2001-2015 David Capello
// Besprited | Copyright (C) 2026      Veritaware
//
// This file is released under the terms of the MIT license.
// Read LICENSE.txt for more information.

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "doc/frame_tag_io.h"

#include "base/serialization.h"
#include "base/exception.h"
#include "doc/frame_tag.h"
#include "doc/string_io.h"

#include <iostream>
#include <memory>

namespace doc
{

using namespace base::serialization;
using namespace base::serialization::little_endian;

void write_frame_tag(std::ostream& os, const FrameTag* tag)
{
  write32(os, tag->id());
  write32(os, tag->fromFrame());
  write32(os, tag->toFrame());
  write32(os, tag->color());
  write8(os, static_cast<int>(tag->aniDir()));
  write_string(os, tag->name());
  write16(os, tag->repeat());
  const auto& bytes = tag->aseUserData();
  write32(os, bytes.size());
  if (!bytes.empty())
    os.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

FrameTag* read_frame_tag(std::istream& is, bool setId)
{
  const ObjectId id = read32(is);
  const frame_t from = read32(is);
  const frame_t to = read32(is);
  const color_t color = read32(is);
  auto aniDir = static_cast<AniDir>(read8(is));
  const std::string name = read_string(is);

  std::unique_ptr<FrameTag> tag = std::make_unique<FrameTag>(from, to);
  tag->setColor(color);
  tag->setAniDir(aniDir);
  tag->setName(name);
  // Older recovery files end immediately after the tag name.
  if (is.rdbuf()->sgetc() != std::char_traits<char>::eof())
  {
    tag->setRepeat(read16(is));
    const auto size = read32(is);
    if (!is || size > 16 * 1024 * 1024)
      throw base::Exception("Invalid frame tag metadata length.");
    if (size)
    {
      std::vector<uint8_t> bytes(size);
      if (!is.read(reinterpret_cast<char*>(bytes.data()), size))
        throw base::Exception("Truncated frame tag metadata.");
      tag->setAseUserData(std::move(bytes));
    }
  }
  if (setId)
    tag->setId(id);
  return tag.release();
}

} // namespace doc
