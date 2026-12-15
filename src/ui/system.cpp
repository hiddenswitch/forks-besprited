// UI Library
// Aseprite  | Copyright (C) 2001-2016 David Capello
// Besprited | Copyright (C) 2026      Veritaware
//
// This file is released under the terms of the MIT license.
// Read LICENSE.txt for more information.

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "ui/system.h"

#include "gfx/point.h"
#include "she/display.h"
#include "she/surface.h"
#include "she/system.h"
#include "ui/cursor.h"
#include "ui/intern.h"
#include "ui/intern.h"
#include "ui/manager.h"
#include "ui/overlay.h"
#include "ui/overlay_manager.h"
#include "ui/theme.h"
#include "ui/widget.h"
#ifdef __EMSCRIPTEN__
#include <cstring>
#include <emscripten/emscripten.h>
#include <vector>
#endif

namespace ui
{

// Current mouse cursor type.

static CursorType mouse_cursor_type = kOutsideDisplay;
static Cursor* mouse_cursor = nullptr;
static she::Display* mouse_display = nullptr;
static Overlay* mouse_cursor_overlay = nullptr;
static bool use_native_mouse_cursor = false;

// Mouse information (button and position).

static volatile MouseButtons m_buttons;
static gfx::Point m_mouse_pos;

static int mouse_scares = 0;

static void update_mouse_overlay(Cursor* cursor)
{
  mouse_cursor = cursor;

#ifdef __EMSCRIPTEN__
  static std::vector<uint8_t> s_webCursorRgba;
  static int s_webCursorGen = 0;
  static bool s_webCustomCursorActive = false;

  if (mouse_cursor && mouse_scares == 0)
  {
    she::Surface* surf = mouse_cursor->getSurface();
    if (surf && surf->width() > 0 && surf->height() > 0)
    {
      const int w = surf->width();
      const int h = surf->height();
      s_webCursorRgba.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
      {
        she::SurfaceLock lock(surf);
        for (int y = 0; y < h; ++y)
        {
          const uint8_t* srcRow = surf->getData(0, y);
          std::memcpy(s_webCursorRgba.data() + static_cast<size_t>(y) * static_cast<size_t>(w) * 4u,
                      srcRow,
                      static_cast<size_t>(w) * 4u);
        }
      }
      const gfx::Point& focus = mouse_cursor->getFocus();
      const int dispScale = mouse_display ? std::max(1, mouse_display->scale()) : 1;
      const int gen = ++s_webCursorGen;
      s_webCustomCursorActive = true;
      MAIN_THREAD_ASYNC_EM_ASM(
          { Module._setCustomBitmapCursor?.($0, $1, $2, $3, $4, $5, $6); },
          gen,
          s_webCursorRgba.data(),
          w,
          h,
          focus.x,
          focus.y,
          dispScale);
    }
    return;
  }

  if (s_webCustomCursorActive)
  {
    s_webCustomCursorActive = false;
    MAIN_THREAD_ASYNC_EM_ASM({ Module._clearCustomBitmapCursor?.(); });
  }
  return;
#else
  if (mouse_cursor && mouse_scares == 0)
  {
    if (!mouse_cursor_overlay)
    {
      mouse_cursor_overlay = new Overlay(mouse_cursor->getSurface(), get_mouse_position(), Overlay::MouseZOrder);

      OverlayManager::instance()->addOverlay(mouse_cursor_overlay);
    }
    else
    {
      mouse_cursor_overlay->setSurface(mouse_cursor->getSurface());
      update_cursor_overlay();
    }
  }
  else if (mouse_cursor_overlay)
  {
    OverlayManager::instance()->removeOverlay(mouse_cursor_overlay);
    mouse_cursor_overlay->setSurface(nullptr);
    delete mouse_cursor_overlay;
    mouse_cursor_overlay = nullptr;
  }
#endif
}

static void update_mouse_cursor()
{
  // Use native cursor when it's possible/available/configured to do so.

  she::NativeCursor nativeCursor = she::kNoCursor;
  Cursor* cursor = nullptr;

  if (use_native_mouse_cursor || mouse_cursor_type == kOutsideDisplay)
  {
    switch (mouse_cursor_type)
    {
    case ui::kOutsideDisplay:
      nativeCursor = she::kArrowCursor;
      break;
    case ui::kNoCursor:
      break;
    case ui::kArrowCursor:
    case ui::kArrowPlusCursor:
      nativeCursor = she::kArrowCursor;
      break;
    case ui::kForbiddenCursor:
      nativeCursor = she::kForbiddenCursor;
      break;
    case ui::kHandCursor:
      nativeCursor = she::kLinkCursor;
      break;
    case ui::kScrollCursor:
    case ui::kMoveCursor:
      nativeCursor = she::kMoveCursor;
      break;
    case ui::kSizeNSCursor:
      nativeCursor = she::kSizeNSCursor;
      break;
    case ui::kSizeWECursor:
      nativeCursor = she::kSizeWECursor;
      break;
    case ui::kSizeNCursor:
      nativeCursor = she::kSizeNCursor;
      break;
    case ui::kSizeNECursor:
      nativeCursor = she::kSizeNECursor;
      break;
    case ui::kSizeECursor:
      nativeCursor = she::kSizeECursor;
      break;
    case ui::kSizeSECursor:
      nativeCursor = she::kSizeSECursor;
      break;
    case ui::kSizeSCursor:
      nativeCursor = she::kSizeSCursor;
      break;
    case ui::kSizeSWCursor:
      nativeCursor = she::kSizeSWCursor;
      break;
    case ui::kSizeWCursor:
      nativeCursor = she::kSizeWCursor;
      break;
    case ui::kSizeNWCursor:
      nativeCursor = she::kSizeNWCursor;
      break;
    }
  }

  // Set native cursor
  if (mouse_display)
  {
    bool ok = mouse_display->setNativeMouseCursor(nativeCursor);

    // It looks like the specific native cursor is not supported,
    // so we can should use the internal overlay (even when we
    // have use_native_mouse_cursor flag enabled).
    if (!ok)
      nativeCursor = she::kNoCursor;
  }

#ifdef __EMSCRIPTEN__
  if (mouse_cursor_type != ui::kNoCursor)
  {
    // Disable the canvas crosshair overlay whenever a UI/tool cursor is active.
    MAIN_THREAD_ASYNC_EM_ASM({ Module._updateCanvasCursorState?.(0, 1, 1, 0, 0, 0, 0, 0); });
  }
#endif

  // Use a software cursor with the overlay.
  if (nativeCursor == she::kNoCursor && mouse_cursor_type != ui::kOutsideDisplay && CurrentTheme::get())
  {
    cursor = CurrentTheme::get()->getCursor(mouse_cursor_type);
  }

  // Set internal overlay
  update_mouse_overlay(cursor);
}

UISystem::UISystem()
{
  mouse_cursor_type = kOutsideDisplay;

  details::initWidgets();
}

UISystem::~UISystem()
{
  OverlayManager::destroyInstance();

  // finish theme
  CurrentTheme::set(nullptr);

  details::exitWidgets();

  _internal_set_mouse_display(nullptr);
  update_mouse_overlay(nullptr);
}

void _internal_set_mouse_display(she::Display* display)
{
  CursorType cursor = get_mouse_cursor();
  set_mouse_cursor(kNoCursor);
  mouse_display = display;
  if (display)
    set_mouse_cursor(cursor); // Restore mouse cursor
}

int display_w()
{
  if (mouse_display)
    return mouse_display->width() / mouse_display->scale();
  else
    return 1;
}

int display_h()
{
  if (mouse_display)
    return mouse_display->height() / mouse_display->scale();
  else
    return 1;
}

void update_cursor_overlay()
{
  if (mouse_cursor_overlay != nullptr && mouse_scares == 0)
  {
    gfx::Point newPos = get_mouse_position() - mouse_cursor->getFocus();

    if (newPos != mouse_cursor_overlay->position())
    {
      mouse_cursor_overlay->moveOverlay(newPos);
    }
  }
}

void set_use_native_cursors(bool state)
{
  use_native_mouse_cursor = state;
  update_mouse_cursor();
}

CursorType get_mouse_cursor()
{
  return mouse_cursor_type;
}

void set_mouse_cursor(CursorType type)
{
  if (mouse_cursor_type == type)
    return;

  mouse_cursor_type = type;
  update_mouse_cursor();
}

void hide_mouse_cursor()
{
  ASSERT(mouse_scares >= 0);
  mouse_scares++;
}

void show_mouse_cursor()
{
  ASSERT(mouse_scares > 0);
  mouse_scares--;

  if (mouse_scares == 0)
    update_mouse_cursor();
}

void _internal_no_mouse_position()
{
  update_mouse_overlay(nullptr);
}

void _internal_set_mouse_position(const gfx::Point& newPos)
{
  m_mouse_pos = newPos;
}

void _internal_set_mouse_buttons(MouseButtons buttons)
{
  m_buttons = buttons;
}

MouseButtons _internal_get_mouse_buttons()
{
  return m_buttons;
}

const gfx::Point& get_mouse_position()
{
  return m_mouse_pos;
}

void set_mouse_position(const gfx::Point& newPos)
{
  if (mouse_display)
    mouse_display->setMousePosition(newPos);

  _internal_set_mouse_position(newPos);
}

} // namespace ui
