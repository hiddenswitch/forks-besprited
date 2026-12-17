// Document Library
// Aseprite  | Copyright (C) 2001-2016 David Capello
// Besprited | Copyright (C) 2026      Veritaware
//
// This file is released under the terms of the MIT license.
// Read LICENSE.txt for more information.

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "doc/frame_tag.h"

#include "base/debug.h"
#include "base/exception.h"
#include "base/serialization.h"
#include "doc/frame_tags.h"

namespace doc
{

FrameTag::FrameTag(frame_t from, frame_t to)
  : Object(ObjectType::FrameTag)
  , m_owner(nullptr)
  , m_from(from)
  , m_to(to)
  , m_color(rgba(0, 0, 0, 255))
  , m_name("Tag")
  , m_aniDir(AniDir::FORWARD)
{
}

FrameTag::FrameTag(const FrameTag& other)
  : Object(ObjectType::FrameTag)
  , m_owner(nullptr)
  , m_from(other.m_from)
  , m_to(other.m_to)
  , m_color(other.m_color)
  , m_name(other.m_name)
  , m_aniDir(other.m_aniDir)
  , m_repeat(other.m_repeat)
  , m_aseUserData(other.m_aseUserData)
{
}

FrameTag::~FrameTag()
{
  ASSERT(!m_owner);
}

void FrameTag::setOwner(FrameTags* owner)
{
  m_owner = owner;
}

void FrameTag::setFrameRange(frame_t from, frame_t to)
{
  FrameTags* owner = m_owner;
  if (owner)
    owner->remove(this);

  m_from = from;
  m_to = to;

  if (owner)
    owner->add(this); // Re-add the tag, so it's added in the correct place
}

void FrameTag::setName(const std::string& name)
{
  m_name = name;
}

// The optional text precedes the RGBA bytes. Keep the rest of the
// chunk intact, including property maps the editor does not interpret.
static size_t tagColorOffset(const std::vector<uint8_t>& data)
{
  using namespace base::serialization::little_endian;
  if (data.size() < 4 || ((data[0] & 1) && data.size() < 6))
    throw base::Exception("Truncated ASE tag user data.");
  return (data[0] & 1) ? 6 + read16(data.data() + 4) : 4;
}

void FrameTag::setAseUserData(std::vector<uint8_t> bytes)
{
  const size_t offset = tagColorOffset(bytes);
  const size_t end = offset + ((bytes[0] & 2) ? 4 : 0);
  if (end > bytes.size())
    throw base::Exception("Truncated ASE tag text or color.");
  if (bytes[0] & 2)
    m_color = rgba(bytes[offset], bytes[offset + 1], bytes[offset + 2], bytes[offset + 3]);
  m_aseUserData = std::move(bytes);
}

void FrameTag::setColor(color_t color)
{
  if (!m_aseUserData.empty() && color != m_color)
  {
    const auto offset = tagColorOffset(m_aseUserData);
    if (!(m_aseUserData[0] & 2))
    {
      m_aseUserData.insert(m_aseUserData.begin() + offset, 4, 0);
      m_aseUserData[0] |= 2;
    }
    m_aseUserData[offset] = rgba_getr(color);
    m_aseUserData[offset + 1] = rgba_getg(color);
    m_aseUserData[offset + 2] = rgba_getb(color);
    m_aseUserData[offset + 3] = rgba_geta(color);
  }
  m_color = color;
}

void FrameTag::setAniDir(AniDir aniDir)
{
  ASSERT(m_aniDir == AniDir::FORWARD || m_aniDir == AniDir::REVERSE || m_aniDir == AniDir::PING_PONG);

  m_aniDir = aniDir;
}

} // namespace doc
