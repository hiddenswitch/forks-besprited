// SHE library
// Copyright (C) 2026 Veritaware
//
// This file is released under the terms of the MIT license.
// Read LICENSE.txt for more information.

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "she/she.h"
#include "she/system.h"

#include "base/concurrent_queue.h"
#include "base/exception.h"
#include "base/string.h"
#include "she/common/system.h"
#include "she/logger.h"
#include "she/native_cursor.h"
#include "she/sdl3/sdl3_display.h"
#include "she/sdl3/sdl3_surface.h"

#include <SDL3/SDL.h>
#ifdef __EMSCRIPTEN__
#include "she/common/changed_pixels.h"
#include <emscripten/emscripten.h>
#include <cstring>
#endif

#include <cstdint>
#include <sstream>
#include <unordered_map>
#include <memory>
#include <vector>

// Phase 3 of the SDL3 migration (see #73, #263): pen/pressure input drops
// EasyTab (SDL_GetWindowWMInfo/SDL_SYSWMEVENT have no SDL3 equivalent
// reachable without per-platform native message hooks) in favor of SDL3's
// own SDL_EVENT_PEN_* events, handled in she.cpp - no per-window tablet
// loading is needed here anymore. nativeHandle() now goes through
// SDL_GetWindowProperties() instead of the removed SDL_GetWindowWMInfo().

namespace she
{

SDL3Display* unique_display = nullptr;

namespace sdl
{
she::SDL3Surface* screen;
she::SDL3Surface* tempSurface;
extern bool isMaximized;
extern bool isMinimized;
std::unordered_map<int, SDL3Display*> windowIdToDisplay;
} // namespace sdl

#ifdef __EMSCRIPTEN__
void syncInitialCanvasBackingSize(SDL_Window* window, int& outW, int& outH);
#endif

SDL3Display::SDL3Display(int width, int height, int scale)
  : m_window(nullptr)
  , m_renderer(nullptr)
  , m_scale(0)
  , m_nativeCursor(kNoCursor)
  , m_restoredWidth(0)
  , m_restoredHeight(0)
{

  unique_display = this;

  width = 800;
  height = 600;

  instance()->gfx(
      [&]
      {
#ifdef __EMSCRIPTEN__
        const SDL_WindowFlags windowFlags = 0;
#else
        const SDL_WindowFlags windowFlags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
#endif
        m_window = SDL_CreateWindow("", width, height, windowFlags);
        if (!m_window)
          throw DisplayCreationException(SDL_GetError());

        bool createRenderer = gpu;
#ifdef __EMSCRIPTEN__
        m_canvas2D = EM_ASM_INT({ return Module._initTouchCanvas(); }) != 0;
        createRenderer = gpu && !m_canvas2D;
#endif
        if (createRenderer)
          m_renderer = SDL_CreateRenderer(m_window, nullptr);

        sdl::windowIdToDisplay[static_cast<int>(SDL_GetWindowID(m_window))] = this;
        SDL_GetWindowSizeInPixels(m_window, &width, &height);
#ifdef __EMSCRIPTEN__
        syncInitialCanvasBackingSize(m_window, width, height);
#endif
        m_width = width;
        m_height = height;

        SDL_HideCursor();
      },
      true);

  setScale(scale);
}

SDL3Display::~SDL3Display()
{
  unique_display = nullptr;
  if (sdl::tempSurface)
    sdl::tempSurface->dispose();
  if (m_window)
  {
    sdl::windowIdToDisplay.erase(static_cast<int>(SDL_GetWindowID(m_window)));
    m_surface->dispose();
    if (m_doublebuffer)
      m_doublebuffer->dispose();
    if (m_renderer)
      SDL_DestroyRenderer(m_renderer);
    SDL_DestroyWindow(m_window);
  }
}

void SDL3Display::dispose()
{
  delete this;
}

void SDL3Display::toggleFullscreen()
{
  m_isFullscreen = !m_isFullscreen;
  SDL_SetWindowFullscreen(m_window, m_isFullscreen);
}

bool SDL3Display::setIcon(Surface* surface)
{
#ifdef __EMSCRIPTEN__
  (void)surface;
  return true;
#else
  SDL_SetWindowIcon(m_window, static_cast<SDL_Surface*>(static_cast<SDL3Surface*>(surface)->nativeHandle()));
  return true;
#endif
}

int SDL3Display::width() const
{
  return m_width;
}

int SDL3Display::height() const
{
  return m_height;
}

int SDL3Display::originalWidth() const
{
  return m_restoredWidth > 0 ? m_restoredWidth : width();
}

int SDL3Display::originalHeight() const
{
  return m_restoredHeight > 0 ? m_restoredHeight : height();
}

void SDL3Display::setOriginalWidth(int width)
{
  m_restoredWidth = width;
}

void SDL3Display::setOriginalHeight(int height)
{
  m_restoredHeight = height;
}

int SDL3Display::scale() const
{
  return m_scale;
}

void SDL3Display::setScale(int scale)
{
  ASSERT(scale >= 1);
  if (m_scale == scale)
    return;

  m_scale = scale;
  recreateSurface();
}

bool SDL3Display::updatePixelSize()
{
  int w = 0, h = 0;
  SDL_GetWindowSizeInPixels(m_window, &w, &h);
  if (w == m_width && h == m_height)
    return false;
  m_width = w;
  m_height = h;
  recreateSurface();
  return true;
}

float SDL3Display::pixelDensity() const
{
  const float density = SDL_GetWindowPixelDensity(m_window);
  return density > 0.0f ? density : 1.0f;
}

#ifdef __EMSCRIPTEN__
extern "C" void bespritedWatchdogBumpPresent();
extern "C" void bespritedWatchdogBumpWorkerFlip();
#endif

void SDL3Display::recreateSurface()
{
  if (!m_scale)
    return;
#ifdef __EMSCRIPTEN__
  auto newSurface = SDL3Surface::createScreen(width() / m_scale, height() / m_scale);
#else
  auto newSurface = new SDL3Surface(width() / m_scale, height() / m_scale, SDL3Surface::DeleteAndDestroy);
#endif
  SDL_SetSurfaceBlendMode(static_cast<SDL_Surface*>(newSurface->nativeHandle()), SDL_BLENDMODE_NONE);
  if (m_surface)
  {
    m_surface->blitTo(newSurface, 0, 0, 0, 0, width(), height());
    m_surface->dispose();
  }
  m_dirty = true;
  m_surface = newSurface;
  she::sdl::screen = newSurface;

#ifdef __EMSCRIPTEN__
  auto* newDoublebuffer = new SDL3Surface(width() / m_scale, height() / m_scale, SDL3Surface::DeleteAndDestroy);
  SDL_SetSurfaceBlendMode(static_cast<SDL_Surface*>(newDoublebuffer->nativeHandle()), SDL_BLENDMODE_NONE);
  Surface* oldDoublebuffer = nullptr;
  {
    std::lock_guard<std::mutex> lock(m_presentMutex);
    if (m_doublebuffer)
    {
      newSurface->blitTo(newDoublebuffer, 0, 0, 0, 0, width(), height());
      oldDoublebuffer = m_doublebuffer;
    }
    m_scrolls.clear();
    m_doublebuffer = newDoublebuffer;
    m_mirrorScale = m_scale;
    m_staleBounds = gfx::Rect();
    m_fullFlip.store(false, std::memory_order_release);
    m_dirty = true;
    m_dirtyRegion = gfx::Rect(0, 0, newDoublebuffer->width(), newDoublebuffer->height());
    m_hasPendingPresent.store(true, std::memory_order_release);
  }
  if (oldDoublebuffer)
    oldDoublebuffer->dispose();
#endif
}

Surface* SDL3Display::getSurface()
{
  return m_surface;
}

#ifdef __EMSCRIPTEN__
bool SDL3Display::shiftScreen(const gfx::Region& region, const gfx::Point& delta)
{
  return static_cast<SDL3Surface*>(m_surface)->shiftScreen(region, delta);
}

bool SDL3Display::flipScroll(const std::vector<ScreenScroll>& scrolls, const gfx::Region& dirty)
{
  if (!m_renderer || she::instance()->isGfxThread())
    return false;
  std::lock_guard<std::mutex> lock(m_presentMutex);
  if (!m_doublebuffer || m_repaintRequested || m_scrolls.size() + scrolls.size() > 4)
    return false;
  const gfx::Rect canvas(0, 0, m_doublebuffer->width(), m_doublebuffer->height());
  const bool reuse = static_cast<SDL3Surface*>(m_doublebuffer)->canScrollTexture();
  if (m_fullFlip.load(std::memory_order_relaxed) || (!reuse && (!m_staleBounds.isEmpty() || !m_scrolls.empty())))
    return false;

  // Carry unpresented edits through each move. During texture promotion
  // the mirror must still contain the complete post-scroll frame.
  gfx::Region changed(m_dirtyRegion);
  gfx::Rect stale = m_staleBounds;
  for (const auto& scroll : scrolls)
  {
    const auto destination = scroll.destination();
    if (!canvas.contains(scroll.source.bounds()) || !canvas.contains(destination.bounds()))
      return false;
    if (reuse)
    {
      stale |= destination.bounds();
      gfx::Region pending(scroll.source);
      pending &= changed;
      pending.offset(scroll.delta);
      changed -= destination;
      changed |= pending;
    }
    else
      changed |= destination;
  }
  changed |= dirty;
  for (const auto& rect : changed)
  {
    SDL_Rect region{rect.x, rect.y, rect.w, rect.h};
    SDL_Rect dst = region;
    if (!SDL_BlitSurface(static_cast<SDL3Surface*>(m_surface)->surfaceForRows(region.y, region.h), &region,
                         static_cast<SDL_Surface*>(m_doublebuffer->nativeHandle()), &dst))
      return false;
  }
  m_staleBounds = stale;
  m_dirtyRegion = changed;
  // The worker can finish another drag before the browser presents.
  // Replay in order, bounded like Manager::dirtyScroll. The dirty region
  // above is already in the coordinates of the last queued move.
  m_scrolls.insert(m_scrolls.end(), scrolls.begin(), scrolls.end());
  bespritedWatchdogBumpWorkerFlip();
  m_dirty = true;
  m_hasPendingPresent.store(true, std::memory_order_release);
  return true;
}

bool SDL3Display::tryPresentMainThread()
{
  if (!m_surface || !she::instance()->isGfxThread())
    return false;

  static bool s_inMainThreadPresent = false;
  if (s_inMainThreadPresent)
    return false;
  struct ReentrancyGuard
  {
    ReentrancyGuard() { s_inMainThreadPresent = true; }
    ~ReentrancyGuard() { s_inMainThreadPresent = false; }
  } guard;

  // Never block ChromeMain in emscripten_futex_wait on m_presentMutex: if the UI worker
  // pthread is mid-blit in flip(), return false so MessageChannel retries on the next turn.
  std::unique_lock<std::mutex> lock(m_presentMutex, std::try_to_lock);
  if (!lock.owns_lock())
    return false;

  m_immediatePresentScheduled.store(false, std::memory_order_release);
  if (!m_doublebuffer)
  {
    m_hasPendingPresent.store(false, std::memory_order_release);
    return false;
  }
  auto* surface = static_cast<SDL3Surface*>(m_doublebuffer);
  auto requestFullFlip = [&]()
  {
    // Only the UI worker may sample the drawing surface, with overlays in place.
    m_scrolls.clear();
    m_fullFlip.store(true, std::memory_order_release);
    m_hasPendingPresent.store(false, std::memory_order_release);
    return false;
  };
  if (!m_staleBounds.isEmpty() && (m_repaintRequested || !surface->canScrollTexture() || needsFullFlip()))
    return requestFullFlip();
  if (m_repaintRequested)
  {
    m_dirty = true;
    m_dirtyRegion = gfx::Rect(0, 0, m_doublebuffer->width(), m_doublebuffer->height());
    m_repaintRequested = false;
  }
  if (!m_dirty)
  {
    m_hasPendingPresent.store(false, std::memory_order_release);
    return false;
  }
  m_dirty = false;
  m_hasPendingPresent.store(false, std::memory_order_release);

  if (m_canvas2D)
  {
    // flipScroll needs a texture. Without one the worker has already
    // copied every changed pixel into the CPU mirror, including pans.
    auto* bitmap = static_cast<SDL_Surface*>(m_doublebuffer->nativeHandle());
    for (const auto& r : m_dirtyRegion)
    {
      EM_ASM(
          { Module._putTouchPixels($0, $1, $2, $3, $4, $5, $6); }, bitmap->pixels, bitmap->pitch, r.x, r.y, r.w, r.h,
          m_mirrorScale);
    }
    m_dirtyRegion.clear();
    lock.unlock();
    bespritedWatchdogBumpPresent();
    return true;
  }

  SDL_Texture* texture = nullptr;
  gfx::Region oldDirtyToFreeOutsideLock;
  if (m_renderer)
  {
    if (!m_scrolls.empty())
    {
      for (const auto& scroll : m_scrolls)
      {
        texture = surface->scrollTexture(scroll.source, scroll.delta);
        // The first promotion uploads the already complete CPU frame.
        if (m_staleBounds.isEmpty())
          break;
        if (!texture)
          return requestFullFlip();
      }
      m_scrolls.clear();
    }
    int64_t sumArea = 0;
    for (const auto& rect : m_dirtyRegion)
      sumArea += int64_t(rect.w) * int64_t(rect.h);
    const gfx::Rect u = m_dirtyRegion.bounds();
    const int64_t unionArea = int64_t(u.w) * int64_t(u.h);
    if (m_dirtyRegion.size() > 4 && unionArea <= sumArea + (m_staleBounds.isEmpty() ? 32768 : 0))
    {
      const SDL_Rect dirty{u.x, u.y, u.w, u.h};
      texture = static_cast<SDL3Surface*>(m_doublebuffer)->getTexture(&dirty);
    }
    else
    {
      for (const auto& rect : m_dirtyRegion)
      {
        const SDL_Rect dirty{rect.x, rect.y, rect.w, rect.h};
        texture = static_cast<SDL3Surface*>(m_doublebuffer)->getTexture(&dirty);
      }
    }
    std::swap(oldDirtyToFreeOutsideLock, m_dirtyRegion);
  }
  lock.unlock();
  oldDirtyToFreeOutsideLock.clear();

  if (m_renderer)
  {
    if (!texture)
      return false;
    SDL_RenderTexture(m_renderer, texture, nullptr, nullptr);
    SDL_RenderPresent(m_renderer);
  }
  else
  {
    SDL_UpdateWindowSurface(m_window);
  }
  bespritedWatchdogBumpPresent();
  return true;
}
#endif

void SDL3Display::present()
{
  if (!m_surface)
    return;
#ifdef __EMSCRIPTEN__
  if (!she::instance()->isGfxThread())
  {
    if (m_hasPendingPresent.load(std::memory_order_acquire) &&
        !m_immediatePresentScheduled.exchange(true, std::memory_order_acq_rel))
    {
      MAIN_THREAD_ASYNC_EM_ASM({ Module._scheduleImmediatePresent?.(); });
    }
    return;
  }
  (void)tryPresentMainThread();
#else
  if (!she::instance()->isGfxThread())
    return;
  if (!m_dirty)
    return;
  m_dirty = false;

  if (m_renderer)
  {
    const SDL_Rect empty{.x = 0, .y = 0, .w = 0, .h = 0};
    auto texture = static_cast<SDL3Surface*>(m_surface)->getTexture(&empty);
    SDL_RenderTexture(m_renderer, texture, nullptr, nullptr);
    SDL_RenderPresent(m_renderer);
  }
  else
    SDL_UpdateWindowSurface(m_window);
#endif
}

void SDL3Display::flip(const gfx::Rect& bounds)
{
  bool useMirror = !she::instance()->isGfxThread();
#ifdef __EMSCRIPTEN__
  useMirror |= m_canvas2D;
#endif
  if (useMirror)
  {
#ifdef __EMSCRIPTEN__
    {
      std::lock_guard<std::mutex> lock(m_presentMutex);
      if (!m_doublebuffer)
        return;
      auto* src = static_cast<SDL3Surface*>(m_surface)->surfaceForRows(bounds.y, bounds.h);
      auto* mirror = static_cast<SDL_Surface*>(m_doublebuffer->nativeHandle());
      const gfx::Rect screen(0, 0, mirror->w, mirror->h);
      auto area = bounds.createIntersection(screen);
      if (!m_staleBounds.intersects(area) && !needsFullFlip() && area != screen && src->format == mirror->format &&
          SDL_BYTESPERPIXEL(src->format) == 4 && !SDL_MUSTLOCK(src) && !SDL_MUSTLOCK(mirror))
        area = changedPixelBounds(src->pixels, src->pitch, mirror->pixels, mirror->pitch, area);
      if (area.isEmpty())
        return;
      m_dirty = true;
      m_dirtyRegion |= gfx::Region(area);
      const SDL_Rect rect{area.x, area.y, area.w, area.h};
      SDL_Rect dst = rect;
      const bool copied = SDL_BlitSurface(src, &rect, mirror, &dst);
      if (copied && bounds == screen)
      {
        m_staleBounds = gfx::Rect();
        m_fullFlip.store(false, std::memory_order_release);
        m_scrolls.clear();
      }
      m_hasPendingPresent.store(true, std::memory_order_release);
    }
    bespritedWatchdogBumpWorkerFlip();
#else
    const SDL_Rect rect{bounds.x, bounds.y, bounds.w, bounds.h};
    SDL_Rect dst = rect;
    m_dirty = true;
    SDL_BlitSurfaceScaled(static_cast<SDL_Surface*>(m_surface->nativeHandle()), &rect,
                          static_cast<SDL_Surface*>(m_doublebuffer->nativeHandle()), &dst, SDL_SCALEMODE_NEAREST);
#endif
    return;
  }

  m_dirty = true;

  SDL_Rect rect{.x = bounds.x, .y = bounds.y, .w = bounds.w, .h = bounds.h};
  if (m_renderer)
  {
    static_cast<SDL3Surface*>(m_surface)->getTexture(&rect);
    return;
  }

  auto nativeSurface = SDL_GetWindowSurface(m_window);
  SDL_Rect dst{.x = rect.x * m_scale, .y = rect.y * m_scale, .w = rect.w * m_scale, .h = rect.h * m_scale};
  SDL_BlitSurfaceScaled(static_cast<SDL_Surface*>(m_surface->nativeHandle()), &rect, nativeSurface, &dst,
                        SDL_SCALEMODE_NEAREST);
}

void SDL3Display::maximize()
{
  SDL_MaximizeWindow(m_window);
}

bool SDL3Display::isMaximized() const
{
  return sdl::isMaximized;
}

bool SDL3Display::isMinimized() const
{
  return sdl::isMinimized;
}

void SDL3Display::setTitleBar(const std::string& title)
{
  if (m_title == title)
    return;
  m_title = title;
#ifdef __EMSCRIPTEN__
  // The caller's string can be gone before the browser handles the update.
  if (auto* copy = ::strdup(title.c_str()))
    MAIN_THREAD_ASYNC_EM_ASM(
        {
          const text = UTF8ToString($0);
          _free($0);
          document.title = text;
        },
        copy);
#else
  SDL_SetWindowTitle(m_window, title.c_str());
#endif
}

NativeCursor SDL3Display::nativeMouseCursor()
{
  return m_nativeCursor;
}

std::vector<std::shared_ptr<SDL_Cursor>> m_cursors;

void applyCursor(SDL_SystemCursor id)
{
  if (id >= m_cursors.size())
  {
    m_cursors.resize(id + 1);
  }
  if (!m_cursors[id])
  {
    auto ptr = SDL_CreateSystemCursor(id);
    m_cursors[id] = std::shared_ptr<SDL_Cursor>(ptr,
                                                [](SDL_Cursor* ptr)
                                                {
                                                  if (ptr)
                                                  {
                                                    SDL_DestroyCursor(ptr);
                                                  }
                                                });
  }
  SDL_SetCursor(m_cursors[id].get());
  SDL_ShowCursor();
}

bool SDL3Display::setNativeMouseCursor(NativeCursor cursor)
{
  if (m_nativeCursor == cursor)
    return cursor != she::kNoCursor;
  m_nativeCursor = cursor;

#ifdef __EMSCRIPTEN__
  const char* cssCursor = "none";
  bool visible = true;
  switch (cursor)
  {
  case she::kArrowCursor:
    cssCursor = "default";
    break;
  case she::kIBeamCursor:
    cssCursor = "text";
    break;
  case she::kWaitCursor:
    cssCursor = "wait";
    break;
  case she::kLinkCursor:
    cssCursor = "pointer";
    break;
  case she::kHelpCursor:
    cssCursor = "help";
    break;
  case she::kForbiddenCursor:
    cssCursor = "not-allowed";
    break;
  case she::kMoveCursor:
    cssCursor = "move";
    break;
  case she::kSizeNSCursor:
    cssCursor = "ns-resize";
    break;
  case she::kSizeWECursor:
    cssCursor = "ew-resize";
    break;
  case she::kSizeNCursor:
    cssCursor = "n-resize";
    break;
  case she::kSizeSCursor:
    cssCursor = "s-resize";
    break;
  case she::kSizeECursor:
    cssCursor = "e-resize";
    break;
  case she::kSizeWCursor:
    cssCursor = "w-resize";
    break;
  case she::kSizeNWCursor:
    cssCursor = "nw-resize";
    break;
  case she::kSizeSECursor:
    cssCursor = "se-resize";
    break;
  case she::kSizeNECursor:
    cssCursor = "ne-resize";
    break;
  case she::kSizeSWCursor:
    cssCursor = "sw-resize";
    break;
  default:
    cssCursor = "none";
    visible = false;
    break;
  }
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        const css = UTF8ToString($0);
        if (Module._setNativeCssCursor)
          Module._setNativeCssCursor(css);
        else if (Module.canvas)
          Module.canvas.style.cursor = css;
      },
      cssCursor);
  return visible;
#else
  switch (cursor)
  {
  case she::kArrowCursor:
    applyCursor(SDL_SYSTEM_CURSOR_DEFAULT);
    return true;
  case she::kIBeamCursor:
    applyCursor(SDL_SYSTEM_CURSOR_TEXT);
    return true;
  case she::kWaitCursor:
    applyCursor(SDL_SYSTEM_CURSOR_WAIT);
    return true;
  case she::kLinkCursor:
    applyCursor(SDL_SYSTEM_CURSOR_POINTER);
    return true;
  case she::kForbiddenCursor:
    applyCursor(SDL_SYSTEM_CURSOR_NOT_ALLOWED);
    return true;
  case she::kMoveCursor:
    applyCursor(SDL_SYSTEM_CURSOR_MOVE);
    return true;
  case she::kSizeNSCursor:
  case she::kSizeNCursor:
  case she::kSizeSCursor:
    applyCursor(SDL_SYSTEM_CURSOR_NS_RESIZE);
    return true;
  case she::kSizeWECursor:
  case she::kSizeECursor:
  case she::kSizeWCursor:
    applyCursor(SDL_SYSTEM_CURSOR_EW_RESIZE);
    return true;
  case she::kSizeNWCursor:
  case she::kSizeSECursor:
    applyCursor(SDL_SYSTEM_CURSOR_NWSE_RESIZE);
    return true;
  case she::kSizeNECursor:
  case she::kSizeSWCursor:
    applyCursor(SDL_SYSTEM_CURSOR_NESW_RESIZE);
    return true;
  default:
    break;
  }
  SDL_HideCursor();
  return false;
#endif
}

void SDL3Display::setMousePosition(const gfx::Point& position)
{
#ifdef __EMSCRIPTEN__
  (void)position;
#else
  const float density = pixelDensity();
  SDL_WarpMouseInWindow(m_window, m_scale * position.x / density, m_scale * position.y / density);
#endif
}

void SDL3Display::captureMouse()
{
#ifndef __EMSCRIPTEN__
  SDL_CaptureMouse(true);
#endif
}

void SDL3Display::releaseMouse()
{
#ifndef __EMSCRIPTEN__
  SDL_CaptureMouse(false);
#endif
}

std::string SDL3Display::getLayout()
{
  int x, y;
  SDL_GetWindowPosition(m_window, &x, &y);
  return "2 " + std::to_string(x) + " " + std::to_string(y);
}

void SDL3Display::setLayout(const std::string& layout)
{
  std::istringstream s(layout);
  int ver, x, y;
  s >> ver;
  if (ver == 2)
  {
    s >> x >> y;
    SDL_SetWindowPosition(m_window, x, y);
  }
}

void* SDL3Display::nativeHandle()
{
  SDL_PropertiesID props = SDL_GetWindowProperties(m_window);
  if (!props)
    return nullptr;

#if defined(_WIN32)
  return SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
#elif defined(__APPLE__)
  return SDL_GetPointerProperty(props, SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, nullptr);
#elif defined(ANDROID)
  return SDL_GetPointerProperty(props, SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, nullptr);
#elif defined(__linux__)
  // Only meaningful under X11; a Wayland-native session (no XWayland
  // fallback) has no numeric handle here, callers must tolerate nullptr.
  Sint64 xid = SDL_GetNumberProperty(props, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0);
  return xid ? reinterpret_cast<void*>(static_cast<uintptr_t>(xid)) : nullptr;
#else
  return nullptr;
#endif
}

} // namespace she
