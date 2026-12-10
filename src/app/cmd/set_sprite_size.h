// Aseprite  | Copyright (C) 2001-2015 David Capello
// Besprited | Copyright (C) 2026      Veritaware
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License version 2 as
// published by the Free Software Foundation.

#pragma once

#include "app/cmd.h"
#include "app/cmd/with_sprite.h"
#include "doc/slice.h"

namespace app::cmd
{
using namespace doc;

class SetSpriteSize : public Cmd,
                      public WithSprite
{
public:
  enum class Slices { Keep, Scale, Translate };
  SetSpriteSize(const Sprite* sprite, int newWidth, int newHeight, Slices mode = Slices::Keep, int dx = 0, int dy = 0);

protected:
  void onExecute() override;
  void onUndo() override;
  void onFireNotifications() override;
  [[nodiscard]] size_t onMemSize() const override { return sizeof(*this); }

private:
  bool m_transformSlices;
  std::vector<doc::Slice> m_otherSlices;
  uint32_t m_oldWidth;
  uint32_t m_oldHeight;
  uint32_t m_newWidth;
  uint32_t m_newHeight;
};

} // namespace app::cmd
