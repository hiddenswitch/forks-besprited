// Aseprite    | Copyright (C) 2001-2016 David Capello
// LibreSprite | Copyright (C) 2021-2026 LibreSprite contributors
// Besprited   | Copyright (C) 2026      Veritaware
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License version 2 as
// published by the Free Software Foundation.

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "app/app.h"
#include "app/commands/command.h"
#include "app/commands/commands.h"
#include "app/commands/param_names.h"
#include "app/commands/params.h"
#include "app/console.h"
#include "app/document.h"
#include "app/ini_file.h"
#include "app/modules/editors.h"
#include "app/modules/gfx.h"
#include "app/modules/gui.h"
#include "app/modules/i18n.h"
#include "app/modules/palettes.h"
#include "app/pref/preferences.h"
#include "app/resource_finder.h"
#include "app/tools/ink.h"
#include "app/tools/tool_box.h"
#include "app/ui/editor/editor.h"
#include "app/ui/keyboard_shortcuts.h"
#include "app/ui/main_menu_bar.h"
#include "app/ui/main_menu_bar.h"
#include "app/ui/main_window.h"
#include "app/ui/skin/skin_property.h"
#include "app/ui/skin/skin_theme.h"
#include "app/ui/status_bar.h"
#include "app/ui/toolbar.h"
#include "app/ui_context.h"
#include "base/memory.h"
#include "base/path.h"
#include "base/string.h"
#include "doc/sprite.h"
#include "she/display.h"
#include "she/error.h"
#include "she/surface.h"
#include "she/system.h"
#include "ui/intern.h"
#include "ui/ui.h"

#ifdef __EMSCRIPTEN__
#include "app/context_access.h"
#include "app/document_engine.h"
#include "app/document_access.h"
#include "app/document_peer.h"
#include "app/transaction.h"
#include "app/ui/editor/drawing_state.h"
#include "app/ui/preview_editor.h"
#include "app/ui/timeline.h"
#include "app/ui/workspace_tabs.h"
#include "app/util/expand_cel_canvas.h"
#include "doc/blend_internals.h"
#include "doc/blend_mode.h"
#include "doc/cel.h"
#include "doc/color.h"
#include "doc/image.h"
#include "doc/layer.h"
#include "doc/palette.h"
#include "doc/primitives.h"
#include "filters/tiled_mode.h"
#include "render/render.h"
#include <JSON.hpp>
#include <emscripten.h>
#include <fstream>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#endif

#include <algorithm>
#include <list>
#include <vector>

namespace app
{

using namespace gfx;
using namespace ui;
using namespace app::skin;

static struct
{
  int width;
  int height;
  int scale;
} try_resolutions[] = {{1024, 768, 1}, {800, 600, 1}, {640, 480, 1}, {320, 240, 1}, {320, 200, 1}, {0, 0, 0}};

//////////////////////////////////////////////////////////////////////

class CustomizedGuiManager : public Manager,
                             public LayoutIO
{
protected:
  bool onProcessMessage(Message* msg) override;
  LayoutIO* onGetLayoutIO() override { return this; }
  void onNewDisplayConfiguration() override;

  // LayoutIO implementation
  std::string loadLayout(Widget* widget) override;
  void saveLayout(Widget* widget, const std::string& str) override;
};

static she::Display* main_display = nullptr;
static CustomizedGuiManager* manager = nullptr;
static Theme* gui_theme = nullptr;

// GUI mode (a real display, not the dummy driver's): captured in
// init_module_gui because App::instance() is null during the module exit.
static bool gui_mode = false;

static ui::Timer* defered_invalid_timer = nullptr;
static gfx::Region defered_invalid_region;

// Load & save graphics configuration
static void load_gui_config(int& w, int& h, bool& maximized, std::string& windowLayout);
static void save_gui_config();

static bool create_main_display(bool gpuAccel, bool& maximized, std::string& lastError)
{
  int w, h;
  std::string windowLayout;
  load_gui_config(w, h, maximized, windowLayout);

  // Scale is equal to 0 when it's the first time the program is
  // executed.
  int scale = Preferences::instance().general.screenScale();
  she::instance()->setGpuAcceleration(gpuAccel);

  try
  {
    if (w > 0 && h > 0)
    {
      main_display = she::instance()->createDisplay(w, h, (scale == 0 ? 1 : MID(1, scale, 4)));
    }
  }
  catch (const she::DisplayCreationException& e)
  {
    lastError = e.what();
  }

  if (!main_display)
  {
    for (int c = 0; try_resolutions[c].width; ++c)
    {
      try
      {
        main_display = she::instance()->createDisplay(try_resolutions[c].width, try_resolutions[c].height,
                                                      (scale == 0 ? try_resolutions[c].scale : scale));
        break;
      }
      catch (const she::DisplayCreationException& e)
      {
        lastError = e.what();
      }
    }
  }

  if (main_display)
  {
    // Change the scale value only in the first run (this will be
    // saved when the program is closed).
    if (scale == 0)
      Preferences::instance().general.screenScale(main_display->scale());

#if !(defined(__APPLE__) && defined(MACOS_APP_BUNDLE))
    ResourceFinder rf;
    rf.includeDataDir("icons/besprited128.png");
    if (rf.findFirst())
      main_display->setIcon(she::instance()->loadRgbaSurface(rf.filename().c_str()));
#endif

    if (!windowLayout.empty())
    {
      main_display->setLayout(windowLayout);
      if (main_display->isMinimized())
        main_display->maximize();
    }
  }

  return (main_display != nullptr);
}

int guessUiScale(int screenH, int fallbackH)
{
  if (screenH <= 0)
    screenH = fallbackH;
  return MID(1, 1 + (screenH >= 1000) + (screenH >= 1800), 3);
}

// Initializes GUI.
int init_module_gui()
{
  ui::setTranslator([](std::string_view key, std::string_view fallback)
                    { return app::i18n(std::string(key), std::string(fallback)); });

  bool maximized = false;
  std::string lastError = "Unknown error";
  gui_mode = App::instance()->isGui();
  // Headless runs use the dummy video driver: no GPU renderer.
  bool gpuAccel = Preferences::instance().general.gpuAcceleration();
  if (!gui_mode)
    gpuAccel = false;

  if (!create_main_display(gpuAccel, maximized, lastError))
  {
    // If we've created the display with hardware acceleration,
    // now we try to do it without hardware acceleration.
    if (gpuAccel && (int(she::instance()->capabilities()) & int(she::Capabilities::GpuAccelerationSwitch)) ==
                        int(she::Capabilities::GpuAccelerationSwitch))
    {
      if (create_main_display(false, maximized, lastError))
      {
        // Disable hardware acceleration
        Preferences::instance().general.gpuAcceleration(false);
      }
    }
  }

  if (!main_display)
  {
    she::error_message(("Unable to create a user-interface display.\nDetails: " + lastError + "\n").c_str());
    return -1;
  }

  // Create the default-manager
  manager = new CustomizedGuiManager();
  manager->setDisplay(main_display);

  setLanguage(Preferences::instance().general.language());

  // Setup the GUI theme for all widgets
  gui_theme = new SkinTheme();
  {
    auto uiScale = Preferences::instance().experimental.uiScale();
#ifdef __EMSCRIPTEN__
    // Choose theme pixels once, independently of sprite zoom and display
    // resolution. The worker's own URL is not the embedding page's URL.
    if (gui_mode)
    {
      // clang-format off
      const int scaleHint = MAIN_THREAD_EM_ASM_INT({
        const mode = new URLSearchParams(window.location.search).get('uiScale');
        if (mode === 'auto') return window.innerWidth < 768 ? 1 : 2;
        return mode === 'compact' ? 1 : mode === 'normal' ? 2 : 0;
      });
      // clang-format on
      if (scaleHint == 1)
      {
        const double dpr = emscripten_get_device_pixel_ratio();
        uiScale = std::clamp(int(dpr + 0.5), 1, 6);
      }
      else if (scaleHint == 2)
        uiScale = 0; // Use the standard web calculation below, even with a saved preference.
    }
#endif
    if (uiScale < 1)
    {
      if (gui_mode)
      {
#if defined(__EMSCRIPTEN__)
        const double dpr = emscripten_get_device_pixel_ratio();
        uiScale = std::clamp(int(2.0 * (dpr > 0.0 ? dpr : 1.0) + 0.4), 2, 6);
#elif defined(EMSCRIPTEN)
        uiScale = 2;
        Preferences::instance().experimental.uiScale(uiScale);
#else
        // The initial window is only a small fallback size, so prefer the
        // real desktop height and only fall back to the window height when
        // it's unavailable.
        uiScale = guessUiScale(she::instance()->desktopSize().h, ui::display_h());
        Preferences::instance().experimental.uiScale(uiScale);
#endif
      }
      else
      {
        // Headless: the dummy driver's size is not the desktop's,
        // so do not guess (or persist) a scale.
        uiScale = 1;
      }
    }
    gui_theme->setScale(uiScale);
  }
  CurrentTheme::set(gui_theme);

  if (maximized)
    main_display->maximize();

  // Set graphics options for next time
  save_gui_config();

  return 0;
}

void exit_module_gui()
{
  save_gui_config();

  delete defered_invalid_timer;
  delete manager;

  // Now we can destroy theme
  CurrentTheme::set(nullptr);
  delete gui_theme;

  main_display->dispose();
}

static void load_gui_config(int& w, int& h, bool& maximized, std::string& windowLayout)
{
  gfx::Size defSize = she::instance()->defaultNewDisplaySize();

  w = get_config_int("GfxMode", "Width", defSize.w);
  h = get_config_int("GfxMode", "Height", defSize.h);
  maximized = get_config_bool("GfxMode", "Maximized", false);
  windowLayout = get_config_string("GfxMode", "WindowLayout", "");
}

static void save_gui_config()
{
  // Headless runs must not persist the dummy display's hardcoded size.
  if (!gui_mode)
    return;

  she::Display* display = manager->getDisplay();
  if (display)
  {
    set_config_bool("GfxMode", "Maximized", display->isMaximized());
    set_config_int("GfxMode", "Width", display->originalWidth());
    set_config_int("GfxMode", "Height", display->originalHeight());

    std::string windowLayout = display->getLayout();
    if (!windowLayout.empty())
      set_config_string("GfxMode", "WindowLayout", windowLayout.c_str());
  }
}

void update_screen_for_document(const Document* document)
{
  // Without document.
  if (!document)
  {
    // Well, change to the default palette.
    if (set_current_palette(nullptr, false))
    {
      // If the palette changes, refresh the whole screen.
      manager->invalidate();
    }
  }
  // With a document.
  else
  {
    const_cast<Document*>(document)->notifyGeneralUpdate();

    // Update the tabs (maybe the modified status has been changed).
    app_rebuild_documents_tabs();
  }
}

void load_window_pos(Widget* window, const char* section)
{
  // Default position
  Rect orig_pos = window->bounds();
  Rect pos = orig_pos;

  // Load configurated position
  pos = get_config_rect(section, "WindowPos", pos);

  pos.w = MID(orig_pos.w, pos.w, ui::display_w());
  pos.h = MID(orig_pos.h, pos.h, ui::display_h());

  pos.setOrigin(Point(MID(0, pos.x, ui::display_w() - pos.w), MID(0, pos.y, ui::display_h() - pos.h)));

  window->setBounds(pos);
}

void save_window_pos(Widget* window, const char* section)
{
  set_config_rect(section, "WindowPos", window->bounds());
}

Widget* setup_mini_font(Widget* widget)
{
  SkinPropertyPtr skinProp = get_skin_property(widget);
  skinProp->setMiniFont();
  return widget;
}

Widget* setup_mini_look(Widget* widget)
{
  return setup_look(widget, MiniLook);
}

Widget* setup_look(Widget* widget, LookType lookType)
{
  SkinPropertyPtr skinProp = get_skin_property(widget);
  skinProp->setLook(lookType);
  return widget;
}

void setup_bevels(Widget* widget, int b1, int b2, int b3, int b4)
{
  SkinPropertyPtr skinProp = get_skin_property(widget);
  skinProp->setUpperLeft(b1);
  skinProp->setUpperRight(b2);
  skinProp->setLowerLeft(b3);
  skinProp->setLowerRight(b4);
}

//////////////////////////////////////////////////////////////////////
// Button style (convert radio or check buttons and draw it like
// normal buttons)

CheckBox* check_button_new(const char* text, int b1, int b2, int b3, int b4)
{
  CheckBox* widget = new CheckBox(text, kButtonWidget);

  widget->setAlign(CENTER | MIDDLE);

  setup_mini_look(widget);
  setup_bevels(widget, b1, b2, b3, b4);
  return widget;
}

void defer_invalid_rect(const gfx::Rect& rc)
{
  if (!defered_invalid_timer)
    defered_invalid_timer = new ui::Timer(250, manager);

  defered_invalid_timer->stop();
  defered_invalid_timer->start();
  defered_invalid_region.createUnion(defered_invalid_region, gfx::Region(rc));
}

#ifdef __EMSCRIPTEN__
extern "C" void bespritedWatchdogSetWorkshopOp(uint32_t opCode);
extern "C" void bespritedWatchdogRecordBreadcrumb(uint16_t code);

extern bool g_workshopAsyncSaveActive;
extern bool g_workshopAsyncSaveQueued;

struct ScopedWorkshopAsyncSave
{
  bool prev;
  ScopedWorkshopAsyncSave() : prev(g_workshopAsyncSaveActive)
  {
    g_workshopAsyncSaveActive = true;
    g_workshopAsyncSaveQueued = false;
  }
  ~ScopedWorkshopAsyncSave() { g_workshopAsyncSaveActive = prev; }
  [[nodiscard]] bool queued() const { return g_workshopAsyncSaveQueued; }
};

struct ScopedWorkshopWatchdogOp
{
  explicit ScopedWorkshopWatchdogOp(uint32_t opCode)
  {
    bespritedWatchdogSetWorkshopOp(opCode);
    bespritedWatchdogRecordBreadcrumb(uint16_t(0x100u | (opCode & 0xFFu)));
  }
  ~ScopedWorkshopWatchdogOp()
  {
    bespritedWatchdogRecordBreadcrumb(0x1FFu);
    bespritedWatchdogSetWorkshopOp(0);
  }
};

static void emitWorkshopFailedAsync(const std::string& msg)
{
  static std::string s_errRing[4];
  static size_t s_errSlot = 0;
  auto& slot = s_errRing[s_errSlot];
  s_errSlot = (s_errSlot + 1) & 3;
  slot = msg;
  MAIN_THREAD_ASYNC_EM_ASM({ Module.workshopFailed(UTF8ToString($0)); }, slot.c_str());
}

static void emitWorkshopSetDataAsync(const std::string& json)
{
  static std::string s_dataRing[4];
  static size_t s_dataSlot = 0;
  auto& slot = s_dataRing[s_dataSlot];
  s_dataSlot = (s_dataSlot + 1) & 3;
  slot = json;
  MAIN_THREAD_ASYNC_EM_ASM({ Module.workshopSetData(UTF8ToString($0)); }, slot.c_str());
}

static void emitWorkshopResultAsync(const std::string& json)
{
  static std::string s_resRing[4];
  static size_t s_resSlot = 0;
  auto& slot = s_resRing[s_resSlot];
  s_resSlot = (s_resSlot + 1) & 3;
  slot = json;
  MAIN_THREAD_ASYNC_EM_ASM({ Module.workshopResult(UTF8ToString($0)); }, slot.c_str());
}

static void emitWorkshopBinaryResultAsync(std::string&& json, std::vector<uint8_t>&& bin)
{
  static std::string s_binJsonRing[4];
  static std::vector<uint8_t> s_binDataRing[4];
  static size_t s_binSlot = 0;
  const size_t idx = s_binSlot;
  s_binSlot = (s_binSlot + 1) & 3;
  s_binJsonRing[idx] = std::move(json);
  s_binDataRing[idx] = std::move(bin);
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        Module.workshopBinaryResult(UTF8ToString($0), $1, $2);
      },
      s_binJsonRing[idx].c_str(),
      s_binDataRing[idx].empty() ? nullptr : s_binDataRing[idx].data(),
      static_cast<int>(s_binDataRing[idx].size()));
}

static void emitWorkshopFrameAsync(bool waitPresent)
{
  auto* surface = main_display->getSurface();
  she::SurfaceLock lock(surface);
  const int w = surface->width(), h = surface->height();
  if (w < 1 || h < 2 || size_t(w) * h > 33554432)
    throw std::runtime_error("Editor viewport is unavailable or exceeds 32 megapixels.");
  // Keep 1:1 viewport screenshots up to 1920x1200; on 4K/5K HiDPI displays (e.g. 5004x2642
  // where ui::guiscale() == 4), divide by ui::guiscale() so every 1px UI border/font glyph lands
  // on an exact integer boundary (1251x660 logical 1:1 UI) without 53 MB copies during 120 Hz input.
  const int step = (w > 1920 || h > 1200) ? std::max(2, ui::guiscale()) : 1;
  const int outW = std::max(1, w / step);
  const int outH = std::max(1, h / step);

  // The bridge admits one operation until its PNG worker has consumed
  // the pixels. Keep that output and sample only changes since the previous
  // request. The first capture, resize and fragmented updates copy fully.
  static std::vector<uint32_t> captureRgba;
  static int lastWidth = 0, lastHeight = 0, lastStep = 0;
  const gfx::Rect screen(0, 0, w, h);
  auto changed = manager->takeCaptureChanges(screen);
  if (lastWidth != w || lastHeight != h || lastStep != step)
  {
    captureRgba.resize(size_t(outW) * outH);
    changed = screen;
    lastWidth = w;
    lastHeight = h;
    lastStep = step;
  }
  for (const auto& rc : changed)
  {
    const int x0 = (rc.x + step - 1) / step;
    const int y0 = (rc.y + step - 1) / step;
    const int x1 = std::min(outW, (rc.x + rc.w + step - 1) / step);
    const int y1 = std::min(outH, (rc.y + rc.h + step - 1) / step);
    for (int y = y0; y < y1; ++y)
    {
      const auto* srcRow = reinterpret_cast<const uint32_t*>(surface->getData(0, y * step));
      auto* dstRow = captureRgba.data() + size_t(y) * outW;
      for (int x = x0; x < x1; ++x)
        dstRow[x] = srcRow[x * step] | 0xff000000u;
    }
  }
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        Module.workshopFrame($0, $1, $2, $3);
      },
      captureRgba.data(), outW, outH, waitPresent ? 1 : 0);
}

// The bridge permits one operation at a time. The browser fills this
// slot before queueing the event and waits for the worker's response
// before submitting another. Avoid synchronous filesystem proxies.
static std::string workshopEdit;
extern "C" EMSCRIPTEN_KEEPALIVE char* reserveWorkshopEdit(unsigned size)
{
  if (!size || size > 24 * 1024 * 1024)
    return nullptr;
  workshopEdit.resize(size);
  return workshopEdit.data();
}

static void initialWorkshopZoom(UIContext* ctx)
{
  if (auto* editor = ctx->activeEditor())
  {
    auto* sprite = editor->sprite();
    if (sprite && sprite->width() <= 128 && sprite->height() <= 128)
    {
      editor->setZoom(render::Zoom(8, 1));
      editor->updateEditor();
      editor->setDefaultScroll();
    }
  }
}

static std::string replicaFile(int slot)
{
  return slot ? "/workshop-" + std::to_string(slot) + "-tab.aseprite" : "/tmp/project.aseprite";
}

// Only the host can mount numbered in-memory checkpoints. A slot never
// changes document identity, even when the native tab order changes.
// The replay slot never belongs to a live endpoint. Its native transactions
// reference objects in the temporary document and must be released first.
static constexpr int replaySlot = 512;
static std::unordered_map<int, DocumentEngine> replicas;

static void applyWorkshopEdit(UIContext* ctx, std::string edit)
{
  std::istringstream input(std::move(edit));
  if (input.peek() == 'S')
  {
    auto& replica = replicas.try_emplace(sharedSlot, *ctx).first->second;
    auto* editor = ctx->activeEditor();
    int frame = editor ? editor->frame() : -1;
    replica.structure(input, sharedProject, &frame);
    if (sharedProject && editor && frame >= 0 && editor->frame() != frame)
      editor->setFrame(frame);
    manager->invalidate();
  }
  else
  {
    auto* viewport = ctx->activeEditor() ? &ctx->activeEditor()->renderEngine() : nullptr;
    auto result = DocumentEngine(*ctx).paint(readPaintRequest(input), false, viewport);
    if (!sharedProject)
      if (auto* editor = ctx->activeEditor())
      {
        editor->setFrame(result.frame);
        if (editor->layer() != result.lastLayer)
          editor->setLayer(result.lastLayer);
      }
  }
}

static void workspaceCommand(UIContext* ctx, const std::string& command)
{
  try
  {
    if (ExpandCelCanvas::busy())
      throw std::runtime_error("Finish the active stroke first");
    // Preserve the precise screen-space offset from the viewport center.
    // An inactive view may have missed several host layout changes.
    static std::unordered_map<int, gfx::Point> offsets;
    auto offset = [](Editor* editor)
    { return editor->editorToScreen(gfx::Point(0, 0)) - View::getView(editor)->viewportBounds().center(); };
    if (auto* editor = ctx->activeEditor())
      offsets[sharedSlot] = offset(editor);
    if (command == "initial" || command == "minimal" || command == "full")
    {
      sharedViewer = command != "full";
      App::instance()->mainWindow()->setMode(sharedViewer ? MainWindow::ViewerMode : MainWindow::NormalMode);
    }
    else if (command.starts_with("replay:") || command.starts_with("select:"))
    {
      const bool replay = command.starts_with("replay:");
      const int slot = std::stoi(command.substr(7));
      if (slot < 0 || (replay ? (!sharedViewer || slot < replaySlot || slot > replaySlot + 1) : slot >= replaySlot))
        throw std::runtime_error("Invalid document slot");
      auto* previous = ctx->activeEditor();
      if (!previous)
        throw std::runtime_error("No editor for workspace switch");
      const auto zoom = previous->zoom();
      const auto frame = previous->frame();
      const int previousSlot = sharedSlot;
      auto* temporary = previousSlot >= replaySlot ? ctx->activeDocument() : nullptr;
      if (replay)
        offsets[slot] = offsets[sharedSlot];
      const auto name = replicaFile(slot);
      app::Document* found = nullptr;
      for (auto* doc : ctx->documents())
        if (doc->filename() == name)
          found = static_cast<app::Document*>(doc);
      if (replay && found)
        throw std::runtime_error("Close the previous replay first");
      if (found)
        ctx->setActiveDocument(found);
      else
      {
        Params params;
        params.set(param::kFilename, name.c_str());
        auto* open = CommandsModule::instance()->getCommandByName(CommandId::OpenFile);
        open->loadParams(params);
        open->execute(ctx);
        initialWorkshopZoom(ctx);
      }
      if (!ctx->activeDocument() || ctx->activeDocument()->filename() != name)
        throw std::runtime_error("Could not activate workspace document");
      sharedSlot = slot;
      if (replay)
      {
        auto* editor = ctx->activeEditor();
        editor->setZoom(zoom);
        editor->updateEditor();
        editor->setFrame(std::min(frame, editor->sprite()->totalFrames() - 1));
      }
      if (temporary)
      {
        DocumentDestroyer destroyer(ctx, temporary, 100);
        replicas.erase(previousSlot);
        destroyer.destroyDocument();
        offsets.erase(previousSlot);
      }
    }
    else if (command != "advance")
      throw std::runtime_error("Unknown workspace command");
    // Scrubbing skips intermediate presentations. A second temporary slot
    // keeps the camera on the timeline while rebuilding an earlier position.
    if (command == "advance" || command.starts_with("replay:"))
    {
      if (sharedSlot < replaySlot || !sharedViewer || !ctx->activeDocument() ||
          ctx->activeDocument()->filename() != replicaFile(sharedSlot))
        throw std::runtime_error("Expected a replay document");
      std::ifstream stream("/workshop-replay", std::ios::binary);
      if (!stream)
        throw std::runtime_error("Missing replay commands");
      std::string edit;
      while (std::getline(stream, edit, '\0'))
        applyWorkshopEdit(ctx, std::move(edit));
    }
    if (auto* editor = ctx->activeEditor())
    {
      App::instance()->mainWindow()->getPreviewEditor()->updateUsingEditor(editor);
      auto* view = View::getView(editor);
      if (sharedViewer)
      {
        editor->showMouseCursor(kScrollCursor);
        view->hideScrollBars();
      }
      else if (Preferences::instance().editor.showScrollbars())
        view->showScrollBars();
      if (auto it = offsets.find(sharedSlot); it != offsets.end())
        editor->setEditorScroll(view->viewScroll() + offset(editor) - it->second);
    }
    manager->invalidate();
    if (command != "initial")
      emitWorkshopResultAsync("{}");
  }
  catch (const std::exception& e)
  {
    emitWorkshopFailedAsync(e.what());
  }
}

// Enter through the normal UI event queue so paints share the editor's undo history.
static void handleWorkshopEdit(UIContext* ctx, bool capture)
{
  ScopedWorkshopWatchdogOp opScope(capture ? 1u : 2u);
  try
  {
    auto* document = ctx->activeDocument();
    if (!document || document->filename() != replicaFile(sharedSlot))
      throw std::runtime_error("Activate the project document in Besprited.");
    if (capture)
    {
      emitWorkshopFrameAsync(false);
      return;
    }
    // A busy brush defers standalone edits. Leave the bytes intact until
    // the transaction can begin so the bridge can requeue the same event.
    if (ExpandCelCanvas::busy())
      throw std::runtime_error("Document busy");
    applyWorkshopEdit(ctx, std::move(workshopEdit));
    if (sharedProject)
    {
      manager->flushRedraw();
      manager->flipDisplay();
      emitWorkshopResultAsync("{}");
      return;
    }
    bool didQueueSave = false;
    {
      ScopedWorkshopAsyncSave asyncSave;
      ctx->executeCommand(CommandsModule::instance()->getCommandByName(CommandId::SaveFile));
      didQueueSave = asyncSave.queued();
    }
    if (!didQueueSave || document->isModified())
      throw std::runtime_error("Could not save the edited document.");
    manager->flushRedraw();
    manager->dispatchMessages();
    emitWorkshopFrameAsync(true);
  }
  catch (const std::exception& e)
  {
    emitWorkshopFailedAsync(e.what());
  }
}

struct WorkshopUiThreadReadAccess
{
  app::Document* doc = nullptr;
  doc::Site site;
  bool holdsReadLock = false;

  explicit WorkshopUiThreadReadAccess(UIContext* ctx)
    : doc(ctx ? ctx->activeDocument() : nullptr)
    , site(ctx ? ctx->activeSite() : doc::Site())
  {
    if (!doc)
      throw std::runtime_error("Activate the project document in Besprited.");
    if (doc->lock(app::Document::ReadLock, 0))
    {
      holdsReadLock = true;
      return;
    }
    // Never sleep on the UI worker thread waiting for a lock held by an active
    // interactive brush stroke (DrawingState) on this exact thread.
    auto* editor = ctx->activeEditor();
    const bool uiThreadInDrawingStroke =
        (editor && editor->document() == doc && dynamic_cast<DrawingState*>(editor->getState().get()) != nullptr);
    if (!uiThreadInDrawingStroke)
      throw CannotReadDocumentException();
  }

  ~WorkshopUiThreadReadAccess()
  {
    if (holdsReadLock && doc)
      doc->unlock();
  }

  const doc::Sprite* sprite() const { return site.sprite(); }
  const doc::Layer* layer() const { return site.layer(); }
  doc::frame_t frame() const { return site.frame(); }
};

static void handleWorkshopLayers(UIContext* ctx)
{
  ScopedWorkshopWatchdogOp opScope(3u);
  try
  {
    auto* document = ctx->activeDocument();
    if (!document || document->filename() != replicaFile(sharedSlot))
      throw std::runtime_error("Activate the project document in Besprited.");

    std::string json;
    {
      const WorkshopUiThreadReadAccess reader(ctx);
      const auto* sprite = reader.sprite();
      if (!sprite)
        throw std::runtime_error("No active sprite.");
      const auto* activeLayer = reader.layer();
      const doc::frame_t activeFrame = reader.frame();
      json = DocumentEngine::layers(sprite, activeLayer, activeFrame);
    }

    emitWorkshopResultAsync(json);
  }
  catch (const std::exception& e)
  {
    emitWorkshopFailedAsync(e.what());
  }
}

static void handleWorkshopLayerProps(UIContext* ctx)
{
  ScopedWorkshopWatchdogOp opScope(5u);
  try
  {
    auto* document = ctx->activeDocument();
    if (!document || document->filename() != replicaFile(sharedSlot))
      throw std::runtime_error("Activate the project document in Besprited.");

    std::ifstream input("/tmp/workshop-layer-props");
    int layerIndex = -1, vis = -1, edit = -1, coll = -1, sel = 0, persist = 0;
    if (!(input >> layerIndex >> vis >> edit >> coll >> sel >> persist))
      throw std::runtime_error("Invalid layer property update.");
    if (input.peek() == '\r')
      input.get();
    if (input.peek() == '\n')
      input.get();
    std::string layerPath;
    std::getline(input, layerPath);
    if (!layerPath.empty() && layerPath.back() == '\r')
      layerPath.pop_back();

    std::string layerJson;
    {
      ContextWriter writer(ctx, 0);
      auto* sprite = writer.sprite();
      auto* layer = resolveWorkshopTargetLayer(sprite, writer.layer(), layerIndex, layerPath);
      if (!layer)
        throw std::runtime_error("Choose an existing layer or group.");

      if (vis == 0 || vis == 1)
        layer->setVisible(vis == 1);
      if (edit == 0 || edit == 1)
        layer->setEditable(edit == 1);
      if ((coll == 0 || coll == 1) && layer->isFolder())
      {
        const bool collapse = (coll == 1);
        layer->setCollapsed(collapse);
        if (collapse && writer.layer() && writer.layer() != layer &&
            writer.layer()->hasAncestor(static_cast<const doc::LayerFolder*>(layer)))
        {
          if (auto* editor = ctx->activeEditor())
            editor->setLayer(layer);
        }
      }
      if (sel == 1)
      {
        if (auto* editor = ctx->activeEditor())
          editor->setLayer(layer);
      }

      document->notifyGeneralUpdate();
      layerJson = "{\"layer\":" + serializeWorkshopLayerJson(sprite, layer, writer.frame()) + "}";
    }

    if (persist == 1)
    {
      ScopedWorkshopAsyncSave asyncSave;
      ctx->executeCommand(CommandsModule::instance()->getCommandByName(CommandId::SaveFile));
      if (!asyncSave.queued() || document->isModified())
        throw std::runtime_error("Could not save the edited document.");
    }
    manager->invalidate();
    manager->flushRedraw();
    manager->dispatchMessages();
    emitWorkshopSetDataAsync(layerJson);
    emitWorkshopFrameAsync(true);
  }
  catch (const std::exception& e)
  {
    emitWorkshopFailedAsync(e.what());
  }
}

static void handleWorkshopCommand(UIContext* ctx)
{
  ScopedWorkshopWatchdogOp opScope(6u);
  try
  {
    auto* document = ctx->activeDocument();
    if (!document || document->filename() != replicaFile(sharedSlot))
      throw std::runtime_error("Activate the project document in Besprited.");
    std::ifstream input("/tmp/workshop-command");
    std::string action;
    int steps = 1;
    if (!(input >> action >> steps) || steps < 1 || steps > 32)
      throw std::runtime_error("Invalid editor command.");
    const bool mutatesView = (action == "undo" || action == "redo");
    if (mutatesView && ExpandCelCanvas::busy())
      throw std::runtime_error("Finish the active stroke before undo or redo");
    if (mutatesView)
    {
      auto* cmd =
          CommandsModule::instance()->getCommandByName(action == "undo" ? CommandId::Undo : CommandId::Redo);
      for (int i = 0; i < steps; ++i)
        ctx->executeCommand(cmd);
    }
    else if (action != "save")
    {
      throw std::runtime_error("Unknown editor command.");
    }
    bool didQueueSave = false;
    {
      ScopedWorkshopAsyncSave asyncSave;
      ctx->executeCommand(CommandsModule::instance()->getCommandByName(CommandId::SaveFile));
      didQueueSave = asyncSave.queued();
    }
    if (!didQueueSave || (document->isModified() && !ExpandCelCanvas::busy()))
    {
      auto* editor = ctx->activeEditor();
      if (editor && editor->document() == document && dynamic_cast<DrawingState*>(editor->getState().get()) != nullptr)
      {
        throw std::runtime_error(
            "Cannot save while an interactive brush stroke is in progress; retry after pointer release.");
      }
      throw std::runtime_error("Could not save the edited document.");
    }
    if (mutatesView)
    {
      manager->invalidate();
      manager->flushRedraw();
      manager->dispatchMessages();
    }
    emitWorkshopFrameAsync(mutatesView);
  }
  catch (const std::exception& e)
  {
    emitWorkshopFailedAsync(e.what());
  }
}

static void handleWorkshopInspect(UIContext* ctx)
{
  ScopedWorkshopWatchdogOp opScope(4u);
  try
  {
    auto* document = ctx->activeDocument();
    if (!document || document->filename() != replicaFile(sharedSlot))
      throw std::runtime_error("Activate the project document in Besprited.");

    std::string responseJson;
    std::vector<uint8_t> binaryOut;
    {
      const WorkshopUiThreadReadAccess reader(ctx);
      std::ifstream input("/tmp/workshop-inspect");
      std::tie(responseJson, binaryOut) =
          DocumentEngine::inspect(reader.sprite(), reader.layer(), reader.frame(), input);
    }
    emitWorkshopBinaryResultAsync(std::move(responseJson), std::move(binaryOut));
  }
  catch (const std::exception& e)
  {
    emitWorkshopFailedAsync(e.what());
  }
}
#endif

// Manager event handler.
bool CustomizedGuiManager::onProcessMessage(Message* msg)
{
  switch (msg->type())
  {

  case kCloseDisplayMessage:
  {
    // Execute the "Exit" command.
    Command* command = CommandsModule::instance()->getCommandByName(CommandId::Exit);
    UIContext::instance()->executeCommand(command);
  }
  break;

  case kDropFilesMessage:
  {
    const DropFilesMessage::Files& files = static_cast<DropFilesMessage*>(msg)->files();

    // Open all files
    Command* cmd_open_file = CommandsModule::instance()->getCommandByName(CommandId::OpenFile);
    Command* cmd_install_script = CommandsModule::instance()->getCommandByName(CommandId::InstallScript);
    Params params;

    UIContext* ctx = UIContext::instance();

    for (const auto& fn : files)
    {
#ifdef __EMSCRIPTEN__
      constexpr std::string_view workspacePrefix = "besprited:workspace:";
      if (sharedProject && fn.starts_with(workspacePrefix))
      {
        workspaceCommand(ctx, fn.substr(workspacePrefix.size()));
        continue;
      }
      constexpr std::string_view tabsPrefix = "besprited:tabs:";
      if (sharedProject && fn.starts_with(tabsPrefix))
      {
        App::instance()->mainWindow()->getTabsBar()->setHostedTabs(fn.substr(tabsPrefix.size()));
        continue;
      }
      if (sharedProject && fn == "besprited:stroke-rejected")
      {
        // The tool loop dirties only its last segment on release. Earlier
        // preview pixels may still be visible in any view of this sprite.
        invalidate();
        continue;
      }
      if (fn == "/tmp/workshop-save-failed")
      {
        if (auto* document = ctx->activeDocument(); document && document->filename() == "/tmp/project.aseprite")
          document->impossibleToBackToSavedState();
        continue;
      }
      if (fn == "/tmp/workshop-paint" || fn == "/tmp/workshop-capture")
      {
        handleWorkshopEdit(ctx, fn == "/tmp/workshop-capture");
        continue;
      }
      if (fn == "/tmp/workshop-layers")
      {
        handleWorkshopLayers(ctx);
        continue;
      }
      if (fn == "/tmp/workshop-inspect")
      {
        handleWorkshopInspect(ctx);
        continue;
      }
      if (fn == "/tmp/workshop-layer-props")
      {
        handleWorkshopLayerProps(ctx);
        continue;
      }
      if (fn == "/tmp/workshop-command")
      {
        handleWorkshopCommand(ctx);
        continue;
      }
#endif
      // If the document is already open, select it.
      Document* doc = static_cast<Document*>(ctx->documents().getByFileName(fn));
      if (doc)
      {
        DocumentView* docView = ctx->getFirstDocumentView(doc);
        if (docView)
          ctx->setActiveView(docView);
        else
        {
          ASSERT(false); // Must be some DocumentView available
        }
        continue;
      }

      auto cmd = cmd_open_file;

      auto extension = base::string_to_lower(base::get_file_extension(fn));
      if (extension == "js")
      {
        cmd = cmd_install_script;
      }

      // Load the file
      params.set(param::kFilename, fn.c_str());
      ctx->executeCommand(cmd, params);
#ifdef __EMSCRIPTEN__
      if (sharedProject && fn == "/tmp/project.aseprite")
      {
        const auto* active = ctx->activeDocument();
        const bool opened = active && active->filename() == fn;
        if (opened)
          initialWorkshopZoom(ctx);
        MAIN_THREAD_ASYNC_EM_ASM({ Module.sharedProjectOpened($0); }, opened);
      }
#endif
    }
  }
  break;

  case kKeyDownMessage:
  {
#ifdef _DEBUG
    // Left Shift+Ctrl+Q generates a crash (useful to test the anticrash
    // feature)
    if (msg->ctrlPressed() && msg->shiftPressed() && static_cast<KeyMessage*>(msg)->scancode() == kKeyQ)
    {
      // cppcheck-suppress nullPointer ; deliberate crash to test recovery
      int* p = nullptr;
      *p = 0; // NOLINT(clang-analyzer-core.NullDereference)
    }
#endif

    // Call base impl to check if there is a foreground window as
    // top level that needs keys. (In this way we just do not
    // process keyboard shortcuts for menus and tools).
    if (Manager::onProcessMessage(msg))
      return true;

    for (const Key* key : *KeyboardShortcuts::instance())
    {
      if (key->isPressed(msg))
      {
        // Cancel menu-bar loops (to close any popup menu)
        App::instance()->mainWindow()->getMenuBar()->cancelMenuLoop();

        switch (key->type())
        {

        case KeyType::Tool:
        {
          tools::Tool* current_tool = App::instance()->activeTool();
          tools::Tool* select_this_tool = key->tool();
          tools::ToolBox* toolbox = App::instance()->toolBox();
          std::vector<tools::Tool*> possibles;

          // Collect all tools with the pressed keyboard-shortcut
          for (tools::Tool* tool : *toolbox)
          {
            Key* key = KeyboardShortcuts::instance()->tool(tool);
            if (key && key->isPressed(msg))
              possibles.push_back(tool);
          }

          if (possibles.size() >= 2)
          {
            bool done = false;

            for (size_t i = 0; i < possibles.size(); ++i)
            {
              if (possibles[i] != current_tool && ToolBar::instance()->isToolVisible(possibles[i]))
              {
                select_this_tool = possibles[i];
                done = true;
                break;
              }
            }

            if (!done)
            {
              for (size_t i = 0; i < possibles.size(); ++i)
              {
                // If one of the possibilities is the current tool
                if (possibles[i] == current_tool)
                {
                  // We select the next tool in the possibilities
                  select_this_tool = possibles[(i + 1) % possibles.size()];
                  break;
                }
              }
            }
          }

          ToolBar::instance()->selectTool(select_this_tool);
          return true;
        }

        case KeyType::Command:
        {
          Command* command = key->command();

          // Commands are executed only when the main window is
          // the current window running at foreground.
          for (auto childWidget : children())
          {
            Window* child = static_cast<Window*>(childWidget);

            // There are a foreground window executing?
            if (child->isForeground())
            {
              break;
            }
            // Is it the desktop and the top-window=
            else if (child->isDesktop() && child == App::instance()->mainWindow())
            {
              // OK, so we can execute the command represented
              // by the pressed-key in the message...
              UIContext::instance()->executeCommand(command, key->params());
              return true;
            }
          }
          break;
        }

        case KeyType::Quicktool:
        {
          // Do nothing, it is used in the editor through the
          // KeyboardShortcuts::getCurrentQuicktool() function.
          break;
        }
        }
        break;
      }
    }
    break;
  }

  case kTimerMessage:
    if (static_cast<TimerMessage*>(msg)->timer() == defered_invalid_timer)
    {
      invalidateDisplayRegion(defered_invalid_region);
      defered_invalid_region.clear();
      defered_invalid_timer->stop();
    }
    break;
  }

  return Manager::onProcessMessage(msg);
}

void CustomizedGuiManager::onNewDisplayConfiguration()
{
  Manager::onNewDisplayConfiguration();
  save_gui_config();
}

std::string CustomizedGuiManager::loadLayout(Widget* widget)
{
  if (widget->window() == nullptr)
    return "";

  std::string windowId = widget->window()->id();
  std::string widgetId = widget->id();

  return get_config_string(("layout:" + windowId).c_str(), widgetId.c_str(), "");
}

void CustomizedGuiManager::saveLayout(Widget* widget, const std::string& str)
{
  if (widget->window() == nullptr)
    return;

  // Headless runs must not persist window layouts to the config file.
  // (gui_mode, not App::instance()->isGui(): App is already gone when
  // a kCloseMessage is dispatched during the module exit.)
  if (!gui_mode)
    return;

  std::string windowId = widget->window()->id();
  std::string widgetId = widget->id();

  set_config_string(("layout:" + windowId).c_str(), widgetId.c_str(), str.c_str());
}

} // namespace app
