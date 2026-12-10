// Aseprite  | Copyright (C) 2001-2015 David Capello
// Besprited | Copyright (C) 2026      Veritaware
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License version 2 as
// published by the Free Software Foundation.

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "app/cmd/set_sprite_size.h"

#include "app/document.h"
#include "doc/document_event.h"
#include "doc/sprite.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace app::cmd
{

SetSpriteSize::SetSpriteSize(const Sprite* sprite, const int newWidth, const int newHeight, Slices mode, int dx, int dy)
  : WithSprite(sprite)
  , m_transformSlices(mode != Slices::Keep && !sprite->slices().empty())
  , m_oldWidth(sprite->width())
  , m_oldHeight(sprite->height())
  , m_newWidth(newWidth)
  , m_newHeight(newHeight)
{
  ASSERT(m_newWidth > 0);
  ASSERT(m_newHeight > 0);
  if (!m_transformSlices)
    return;
  m_otherSlices = sprite->slices();
  auto transform = [](auto value, double scale, int offset = 0) {
    using T = decltype(value);
    double result = std::round(static_cast<double>(value) * scale + offset);
    return static_cast<T>(std::clamp(result, static_cast<double>(std::numeric_limits<T>::min()),
                                     static_cast<double>(std::numeric_limits<T>::max())));
  };
  const double sx = double(newWidth) / m_oldWidth, sy = double(newHeight) / m_oldHeight;
  for (auto& slice : m_otherSlices)
    for (auto& key : slice.keys)
    {
      if (mode == Slices::Translate)
      {
        key.x = transform(key.x, 1.0, dx);
        key.y = transform(key.y, 1.0, dy);
        continue;
      }
      key.x = transform(key.x, sx);
      key.y = transform(key.y, sy);
      key.width = transform(key.width, sx);
      key.height = transform(key.height, sy);
      if (slice.flags & 1)
      {
        key.center[0] = static_cast<uint32_t>(transform(static_cast<int32_t>(key.center[0]), sx));
        key.center[1] = static_cast<uint32_t>(transform(static_cast<int32_t>(key.center[1]), sy));
        key.center[2] = transform(key.center[2], sx);
        key.center[3] = transform(key.center[3], sy);
      }
      if (slice.flags & 2)
      {
        key.pivot[0] = transform(key.pivot[0], sx);
        key.pivot[1] = transform(key.pivot[1], sy);
      }
    }
}

void SetSpriteSize::onExecute()
{
  Sprite* spr = sprite();
  if (m_transformSlices) spr->slices().swap(m_otherSlices);
  spr->setSize(static_cast<int>(m_newWidth), static_cast<int>(m_newHeight));
  spr->incrementVersion();
}

void SetSpriteSize::onUndo()
{
  Sprite* spr = sprite();
  if (m_transformSlices) spr->slices().swap(m_otherSlices);
  spr->setSize(static_cast<int>(m_oldWidth), static_cast<int>(m_oldHeight));
  spr->incrementVersion();
}

void SetSpriteSize::onFireNotifications()
{
  Sprite* sprite = this->sprite();
  DocumentEvent ev(sprite->document());
  ev.sprite(sprite);
  sprite->document()->notifyObservers<DocumentEvent&>(&DocumentObserver::onSpriteSizeChanged, ev);
}

} // namespace app::cmd
