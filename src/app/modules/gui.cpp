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
#include "app/transaction.h"
#include "app/ui/editor/drawing_state.h"
#include "app/ui/timeline.h"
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

  static std::vector<uint32_t> captureRing[4];
  static size_t ringSlot = 0;
  auto& captureRgba = captureRing[ringSlot];
  ringSlot = (ringSlot + 1) & 3;

  captureRgba.resize(size_t(outW) * size_t(outH));
  const ptrdiff_t strideBytes = surface->getData(0, 1) - surface->getData(0, 0);
  const uint8_t* srcBase = surface->getData(0, 0);
  if (step == 1)
  {
    for (int y = 0; y < outH; ++y)
    {
      const auto* srcRow = reinterpret_cast<const uint32_t*>(srcBase + ptrdiff_t(y) * strideBytes);
      uint32_t* dstRow = captureRgba.data() + size_t(y) * size_t(outW);
      for (int x = 0; x < outW; ++x)
        dstRow[x] = srcRow[x] | 0xFF000000u;
    }
  }
  else
  {
    for (int y = 0; y < outH; ++y)
    {
      const auto* srcRow = reinterpret_cast<const uint32_t*>(srcBase + ptrdiff_t(y * step) * strideBytes);
      uint32_t* dstRow = captureRgba.data() + size_t(y) * size_t(outW);
      for (int x = 0; x < outW; ++x)
        dstRow[x] = srcRow[x * step] | 0xFF000000u;
    }
  }
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        Module.workshopFrame($0, $1, $2, $3);
      },
      captureRgba.data(), outW, outH, waitPresent ? 1 : 0);
}

static std::string escapeWorkshopJsonString(const std::string& s)
{
  std::string out;
  out.reserve(s.size() + 4);
  for (unsigned char ch : s)
  {
    switch (ch)
    {
    case '"':
      out += "\\\"";
      break;
    case '\\':
      out += "\\\\";
      break;
    case '\b':
      out += "\\b";
      break;
    case '\f':
      out += "\\f";
      break;
    case '\n':
      out += "\\n";
      break;
    case '\r':
      out += "\\r";
      break;
    case '\t':
      out += "\\t";
      break;
    default:
      if (ch < 0x20)
      {
        char buf[8];
        std::snprintf(buf, sizeof(buf), "\\u%04x", int(ch));
        out += buf;
      }
      else
      {
        out.push_back(char(ch));
      }
      break;
    }
  }
  return out;
}

static std::string serializeWorkshopLayerJson(const doc::Sprite* sprite, const doc::Layer* layer, doc::frame_t frame)
{
  const int idx = int(sprite->layerToIndex(layer));
  const auto* parent = layer->parent();
  const bool hasGroupParent = (parent && parent != sprite->folder());
  const int parentIdx = hasGroupParent ? int(sprite->layerToIndex(parent)) : -1;
  const std::string parentPath = hasGroupParent ? parent->fullPath() : std::string();
  const bool isGroup = layer->isFolder();
  const int opacity = isGroup ? static_cast<const doc::LayerFolder*>(layer)->opacity()
                              : (layer->isImage() ? static_cast<const doc::LayerImage*>(layer)->opacity() : 255);
  const doc::BlendMode bm = isGroup
                                ? static_cast<const doc::LayerFolder*>(layer)->blendMode()
                                : (layer->isImage() ? static_cast<const doc::LayerImage*>(layer)->blendMode()
                                                    : doc::BlendMode::NORMAL);
  const int childCount = isGroup ? int(static_cast<const doc::LayerFolder*>(layer)->getLayersCount()) : 0;
  const bool hasCel = layer->isImage() ? (layer->cel(frame) != nullptr) : false;

  std::ostringstream os;
  os << "{"
     << "\"index\":" << idx << ","
     << "\"name\":\"" << escapeWorkshopJsonString(layer->name()) << "\","
     << "\"path\":\"" << escapeWorkshopJsonString(layer->fullPath()) << "\","
     << "\"kind\":\"" << (isGroup ? "group" : "image") << "\","
     << "\"depth\":" << layer->ancestorDepth() << ","
     << "\"parentIndex\":" << parentIdx << ","
     << "\"parentPath\":\"" << escapeWorkshopJsonString(parentPath) << "\","
     << "\"visible\":" << (layer->isVisible() ? "true" : "false") << ","
     << "\"effectiveVisible\":" << (layer->isVisibleHierarchy() ? "true" : "false") << ","
     << "\"editable\":" << (layer->isEditable() ? "true" : "false") << ","
     << "\"effectiveEditable\":" << (layer->isEditableHierarchy() ? "true" : "false") << ","
     << "\"collapsed\":" << ((isGroup && layer->isCollapsed()) ? "true" : "false") << ","
     << "\"background\":" << (layer->isBackground() ? "true" : "false") << ","
     << "\"childCount\":" << childCount << ","
     << "\"opacity\":" << opacity << ","
     << "\"blendMode\":\"" << escapeWorkshopJsonString(doc::blend_mode_to_string(bm)) << "\","
     << "\"hasCel\":" << (hasCel ? "true" : "false")
     << "}";
  return os.str();
}

static doc::Layer* resolveWorkshopTargetLayer(doc::Sprite* sprite, doc::Layer* activeLayer, int layerIndex,
                                              const std::string& layerPath)
{
  if (!layerPath.empty())
  {
    doc::Layer* byPath = sprite->findLayerByPath(layerPath);
    if (!byPath)
      throw std::runtime_error("Layer or group not found: " + layerPath);
    return byPath;
  }
  if (layerIndex >= 0)
  {
    doc::Layer* byIndex = sprite->indexToLayer(doc::LayerIndex(layerIndex));
    if (!byIndex)
      throw std::runtime_error("Layer index out of range.");
    return byIndex;
  }
  return activeLayer;
}

// Enter through the normal UI event queue so paints share the editor's undo history.
static void handleWorkshopEdit(UIContext* ctx, bool capture)
{
  ScopedWorkshopWatchdogOp opScope(capture ? 1u : 2u);
  try
  {
    auto* document = ctx->activeDocument();
    if (!document || document->filename() != "/tmp/project.aseprite")
      throw std::runtime_error("Activate the project document in Besprited.");
    if (capture)
    {
      emitWorkshopFrameAsync(false);
      return;
    }
    std::ifstream input("/tmp/workshop-paint");
    struct Pixel { int x, y; doc::color_t color; };
    struct PaintBatchSpec
    {
      int layerIndex = -1;
      std::string layerPath;
      std::vector<Pixel> pixels;
    };

    int frame = -1;
    std::vector<PaintBatchSpec> batches;
    std::string firstToken;
    if (!(input >> firstToken))
      throw std::runtime_error("Invalid pixel batch.");

    auto consumeLineBreak = [&input]()
    {
      if (input.peek() == '\r')
        input.get();
      if (input.peek() == '\n')
        input.get();
    };

    if (firstToken == "V2")
    {
      int batchCount = 0;
      if (!(input >> frame >> batchCount) || batchCount < 1 || batchCount > 64)
        throw std::runtime_error("Invalid V2 paint transaction header.");
      int totalPixels = 0;
      batches.reserve(batchCount);
      for (int b = 0; b < batchCount; ++b)
      {
        PaintBatchSpec spec;
        int count = 0;
        if (!(input >> spec.layerIndex >> count) || count < 1 || count > 16384)
          throw std::runtime_error("Invalid pixel batch count.");
        totalPixels += count;
        if (totalPixels > 32768)
          throw std::runtime_error("Total pixels in transaction exceeds 32768.");
        consumeLineBreak();
        std::getline(input, spec.layerPath);
        if (!spec.layerPath.empty() && spec.layerPath.back() == '\r')
          spec.layerPath.pop_back();
        spec.pixels.resize(count);
        for (int i = 0; i < count; ++i)
        {
          if (!(input >> spec.pixels[i].x >> spec.pixels[i].y >> spec.pixels[i].color))
            throw std::runtime_error("Malformed pixel entry.");
        }
        batches.push_back(std::move(spec));
      }
    }
    else
    {
      frame = std::stoi(firstToken);
      PaintBatchSpec spec;
      int count = 0;
      if (!(input >> spec.layerIndex >> count) || count < 1 || count > 4096)
        throw std::runtime_error("Invalid pixel batch.");
      consumeLineBreak();
      std::getline(input, spec.layerPath);
      if (!spec.layerPath.empty() && spec.layerPath.back() == '\r')
        spec.layerPath.pop_back();
      spec.pixels.resize(count);
      for (int i = 0; i < count; ++i)
      {
        if (!(input >> spec.pixels[i].x >> spec.pixels[i].y >> spec.pixels[i].color))
          throw std::runtime_error("Malformed pixel entry.");
      }
      batches.push_back(std::move(spec));
    }

    {
      ContextWriter writer(ctx, 0);
      auto* sprite = writer.sprite();
      if (frame < 0)
        frame = writer.frame();
      if (frame >= sprite->totalFrames())
        throw std::runtime_error("Choose an existing frame.");
      if (sprite->pixelFormat() != doc::IMAGE_RGB)
        throw std::runtime_error("RGBA painting requires an RGB sprite.");

      struct ResolvedBatch
      {
        doc::Layer* layer = nullptr;
        gfx::Region region;
        const std::vector<Pixel>* pixels = nullptr;
      };
      std::vector<ResolvedBatch> resolved;
      resolved.reserve(batches.size());
      gfx::Region totalRegion;

      for (const auto& b : batches)
      {
        auto* layer = resolveWorkshopTargetLayer(sprite, writer.layer(), b.layerIndex, b.layerPath);
        if (!layer)
          throw std::runtime_error("Choose a visible, unlocked image layer.");
        if (layer->isFolder())
          throw std::runtime_error("Cannot paint directly onto layer group '" + layer->fullPath() +
                                   "'; choose a child image layer.");
        if (!layer->isImage() || !layer->isVisibleHierarchy() || !layer->isEditableHierarchy())
          throw std::runtime_error("Choose a visible, unlocked image layer (check parent group visibility/lock).");

        gfx::Region reg;
        for (const auto& p : b.pixels)
        {
          if (p.x < 0 || p.y < 0 || p.x >= sprite->width() || p.y >= sprite->height())
            throw std::runtime_error("A pixel is outside the sprite.");
          reg |= gfx::Region(gfx::Rect(p.x, p.y, 1, 1));
        }
        totalRegion |= reg;
        resolved.push_back(ResolvedBatch{layer, std::move(reg), &b.pixels});
      }

      Transaction tx(ctx, "Workshop pixel edit");
      for (const auto& rb : resolved)
      {
        auto site = *writer.site();
        site.layer(rb.layer);
        site.frame(frame);
        ExpandCelCanvas cel(site, rb.layer, filters::TiledMode::NONE, tx, ExpandCelCanvas::NeedsSource);
        cel.validateDestCanvas(rb.region);
        for (const auto& p : *rb.pixels)
          put_pixel(cel.getDestCanvas(), p.x - cel.getCel()->x(), p.y - cel.getCel()->y(), p.color);
        cel.commit();
      }
      tx.commit();
      document->notifySpritePixelsModified(sprite, totalRegion, frame);
      if (auto* editor = ctx->activeEditor())
      {
        editor->setFrame(frame);
        if (!resolved.empty())
          editor->setLayer(resolved.back().layer);
      }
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
    if (!document || document->filename() != "/tmp/project.aseprite")
      throw std::runtime_error("Activate the project document in Besprited.");

    std::string json;
    {
      const WorkshopUiThreadReadAccess reader(ctx);
      const auto* sprite = reader.sprite();
      if (!sprite)
        throw std::runtime_error("No active sprite.");
      const auto* activeLayer = reader.layer();
      const doc::frame_t activeFrame = reader.frame();
      const int activeLayerIdx = activeLayer ? int(sprite->layerToIndex(activeLayer)) : -1;
      const std::string activeLayerPath = activeLayer ? activeLayer->fullPath() : std::string();

      std::vector<doc::Layer*> layers;
      sprite->getLayersList(layers);

      std::ostringstream os;
      os << "{"
         << "\"width\":" << sprite->width() << ","
         << "\"height\":" << sprite->height() << ","
         << "\"totalFrames\":" << int(sprite->totalFrames()) << ","
         << "\"activeFrame\":" << int(activeFrame) << ","
         << "\"activeLayerIndex\":" << activeLayerIdx << ","
         << "\"activeLayerPath\":\"" << escapeWorkshopJsonString(activeLayerPath) << "\","
         << "\"layerCount\":" << layers.size() << ","
         << "\"layers\":[";
      for (size_t i = 0; i < layers.size(); ++i)
      {
        if (i > 0)
          os << ",";
        os << serializeWorkshopLayerJson(sprite, layers[i], activeFrame);
      }
      os << "]}";
      json = os.str();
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
    if (!document || document->filename() != "/tmp/project.aseprite")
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
    if (!document || document->filename() != "/tmp/project.aseprite")
      throw std::runtime_error("Activate the project document in Besprited.");
    std::ifstream input("/tmp/workshop-command");
    std::string action;
    int steps = 1;
    if (!(input >> action >> steps) || steps < 1 || steps > 32)
      throw std::runtime_error("Invalid editor command.");
    const bool mutatesView = (action == "undo" || action == "redo");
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
    if (!didQueueSave || document->isModified())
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

namespace
{

struct WorkshopVisibilityTable
{
  std::unordered_map<const doc::Layer*, bool> localVis;

  bool isVisible(const doc::Sprite* sprite, const doc::Layer* layer) const
  {
    for (const doc::Layer* cur = layer; cur && cur != sprite->folder(); cur = cur->parent())
    {
      auto it = localVis.find(cur);
      const bool v = (it != localVis.end()) ? it->second : cur->isVisible();
      if (!v)
        return false;
    }
    return true;
  }
};

const doc::Layer* findConstWorkshopLayer(const doc::Sprite* sprite, JSON::Value& selector)
{
  if (selector.isNumber())
  {
    return sprite->indexToLayer(doc::LayerIndex(static_cast<int>(selector)));
  }
  if (selector.isString())
  {
    return sprite->findLayerByPath(selector.string());
  }
  return nullptr;
}

WorkshopVisibilityTable buildWorkshopVisibilityTable(const doc::Sprite* sprite, JSON::Object& query)
{
  WorkshopVisibilityTable table;
  std::vector<doc::Layer*> all;
  sprite->getLayersList(all);

  const bool hasOnly = query.contains("onlyLayers") && query["onlyLayers"].isArray() && !query["onlyLayers"].array().empty();
  for (const doc::Layer* l : all)
    table.localVis[l] = hasOnly ? false : l->isVisible();

  auto enableAncestors = [&](const doc::Layer* l)
  {
    for (const doc::LayerFolder* p = l->parent(); p && p != sprite->folder(); p = p->parent())
      table.localVis[p] = true;
  };

  auto enableFolderSubtreeRespectingChildren = [&](const doc::LayerFolder* folder)
  {
    table.localVis[folder] = true;
    enableAncestors(folder);
    for (const doc::Layer* cand : all)
    {
      if (!cand->hasAncestor(folder))
        continue;
      bool ok = cand->isVisible();
      for (const doc::LayerFolder* p = cand->parent(); ok && p && p != folder; p = p->parent())
        ok = p->isVisible();
      if (ok)
      {
        table.localVis[cand] = true;
        for (const doc::LayerFolder* p = cand->parent(); p && p != folder; p = p->parent())
          table.localVis[p] = true;
      }
    }
  };

  if (hasOnly)
  {
    for (auto& sel : query["onlyLayers"].array())
    {
      const doc::Layer* target = findConstWorkshopLayer(sprite, sel);
      if (!target)
        throw std::runtime_error("Layer not found in onlyLayers: " + sel.toString());
      if (target->isFolder())
        enableFolderSubtreeRespectingChildren(static_cast<const doc::LayerFolder*>(target));
      else
      {
        table.localVis[target] = true;
        enableAncestors(target);
      }
    }
  }

  if (query.contains("includeLayers") && query["includeLayers"].isArray())
  {
    for (auto& sel : query["includeLayers"].array())
    {
      const doc::Layer* target = findConstWorkshopLayer(sprite, sel);
      if (!target)
        throw std::runtime_error("Layer not found in includeLayers: " + sel.toString());
      if (target->isFolder())
        enableFolderSubtreeRespectingChildren(static_cast<const doc::LayerFolder*>(target));
      else
      {
        table.localVis[target] = true;
        enableAncestors(target);
      }
    }
  }

  if (query.contains("excludeLayers") && query["excludeLayers"].isArray())
  {
    for (auto& sel : query["excludeLayers"].array())
    {
      const doc::Layer* target = findConstWorkshopLayer(sprite, sel);
      if (target)
        table.localVis[target] = false;
    }
  }

  return table;
}

doc::color_t sampleImageAsRgba(const doc::Palette* pal, const std::vector<doc::color_t>* palEntries,
                               const doc::Image* img, int celX, int celY, int spriteX, int spriteY)
{
  if (!img)
    return 0;
  const int lx = spriteX - celX;
  const int ly = spriteY - celY;
  if (lx < 0 || ly < 0 || lx >= img->width() || ly >= img->height())
    return 0;
  const doc::color_t raw = doc::get_pixel(img, lx, ly);
  switch (img->pixelFormat())
  {
  case doc::IMAGE_RGB:
    return raw;
  case doc::IMAGE_GRAYSCALE:
  {
    const int v = doc::graya_getv(raw);
    return doc::rgba(v, v, v, doc::graya_geta(raw));
  }
  case doc::IMAGE_INDEXED:
    if (raw == img->maskColor())
      return 0;
    if (palEntries && size_t(raw) < palEntries->size())
      return (*palEntries)[size_t(raw)];
    return (pal && int(raw) >= 0 && int(raw) < pal->size()) ? pal->getEntry(int(raw)) : 0;
  default:
    return 0;
  }
}

doc::color_t sampleCelAsRgba(const doc::Sprite* /*sprite*/, const doc::Palette* pal, const doc::Cel* cel, int spriteX,
                             int spriteY)
{
  if (!cel || !cel->image())
    return 0;
  return sampleImageAsRgba(pal, nullptr, cel->image(), cel->x(), cel->y(), spriteX, spriteY);
}

using LayerPatchMap = std::unordered_map<const doc::Layer*, std::unordered_map<uint64_t, doc::color_t>>;
using LayerRecolorMap = std::unordered_map<const doc::Layer*, doc::color_t>;

inline uint64_t packCoordKey(int x, int y)
{
  return (uint64_t(uint32_t(y)) << 32) | uint64_t(uint32_t(x));
}

void compositeFilteredNode(const doc::Sprite* sprite, const doc::Layer* node, doc::frame_t frame,
                           const gfx::Rect& crop, const WorkshopVisibilityTable& vis, const LayerPatchMap& patches,
                           const LayerRecolorMap& recolors, bool skipBackground, doc::Image* dstRgba)
{
  auto visIt = vis.localVis.find(node);
  const bool selfVis = (node == sprite->folder()) ? true : ((visIt != vis.localVis.end()) ? visIt->second : node->isVisible());
  if (!selfVis)
    return;

  if (node->isFolder())
  {
    const auto* folder = static_cast<const doc::LayerFolder*>(node);
    const bool groupComp =
        (node != sprite->folder() && sprite->hasGroupOpacityFlag() &&
         (folder->opacity() < 255 || folder->blendMode() != doc::BlendMode::NORMAL));
    if (groupComp)
    {
      std::unique_ptr<doc::Image> sub(doc::Image::create(doc::IMAGE_RGB, crop.w, crop.h));
      sub->clear(0);
      for (auto it = folder->getLayerBegin(), end = folder->getLayerEnd(); it != end; ++it)
      {
        compositeFilteredNode(sprite, *it, frame, crop, vis, patches, recolors, skipBackground, sub.get());
      }
      render::composite_image(dstRgba, sub.get(), sprite->palette(frame), 0, 0, folder->opacity(), folder->blendMode());
      return;
    }
    for (auto it = folder->getLayerBegin(), end = folder->getLayerEnd(); it != end; ++it)
    {
      compositeFilteredNode(sprite, *it, frame, crop, vis, patches, recolors, skipBackground, dstRgba);
    }
    return;
  }

  if (!node->isImage())
    return;
  if (skipBackground && node->isBackground())
    return;

  const auto* imgLayer = static_cast<const doc::LayerImage*>(node);
  const auto cel = node->cel(frame);
  const auto patchIt = patches.find(node);
  const auto recolorIt = recolors.find(node);
  if (!cel && patchIt == patches.end())
    return;

  const doc::Palette* pal = sprite->palette(frame);
  if (patchIt == patches.end() && recolorIt == recolors.end() && cel && cel->image() &&
      cel->image()->pixelFormat() == doc::IMAGE_RGB)
  {
    int t;
    const int opacity = imgLayer->isBackground() ? 255 : MUL_UN8(cel->opacity(), imgLayer->opacity(), t);
    const doc::BlendMode bm = imgLayer->isBackground() ? doc::BlendMode::NORMAL : imgLayer->blendMode();
    render::composite_image(dstRgba, cel->image(), pal, cel->x() - crop.x, cel->y() - crop.y, opacity, bm);
    return;
  }

  std::unique_ptr<doc::Image> slice(doc::Image::create(doc::IMAGE_RGB, crop.w, crop.h));
  slice->clear(0);
  const bool hasRecolor = (recolorIt != recolors.end());
  const doc::color_t recolor = hasRecolor ? recolorIt->second : 0;

  for (int dy = 0; dy < crop.h; ++dy)
  {
    const int sy = crop.y + dy;
    auto* row = reinterpret_cast<uint32_t*>(slice->getPixelAddress(0, dy));
    for (int dx = 0; dx < crop.w; ++dx)
    {
      const int sx = crop.x + dx;
      doc::color_t px = cel ? sampleCelAsRgba(sprite, pal, cel.get(), sx, sy) : 0;
      if (patchIt != patches.end())
      {
        auto p = patchIt->second.find(packCoordKey(sx, sy));
        if (p != patchIt->second.end())
          px = p->second;
      }
      if (hasRecolor && doc::rgba_geta(px) > 0)
        px = recolor;
      row[dx] = px;
    }
  }

  int t;
  const int celOp = cel ? cel->opacity() : 255;
  const int opacity = hasRecolor ? 255 : (imgLayer->isBackground() ? 255 : MUL_UN8(celOp, imgLayer->opacity(), t));
  const doc::BlendMode bm =
      hasRecolor ? doc::BlendMode::NORMAL : (imgLayer->isBackground() ? doc::BlendMode::NORMAL : imgLayer->blendMode());
  render::composite_image(dstRgba, slice.get(), pal, 0, 0, opacity, bm);
}

void writeImageToRgbaBytes(const doc::Image* img, std::vector<uint8_t>& out, size_t dstOffset = 0)
{
  const int w = img->width();
  const int h = img->height();
  if (out.size() < dstOffset + size_t(w) * size_t(h) * 4)
    out.resize(dstOffset + size_t(w) * size_t(h) * 4);
  uint8_t* dst = out.data() + dstOffset;
  for (int y = 0; y < h; ++y)
  {
    const auto* srcRow = reinterpret_cast<const uint32_t*>(img->getPixelAddress(0, y));
    for (int x = 0; x < w; ++x)
    {
      const uint32_t c = srcRow[x];
      dst[0] = doc::rgba_getr(c);
      dst[1] = doc::rgba_getg(c);
      dst[2] = doc::rgba_getb(c);
      dst[3] = doc::rgba_geta(c);
      dst += 4;
    }
  }
}

void appendPaletteJson(std::ostringstream& os, const doc::Palette* pal)
{
  os << "[";
  if (pal)
  {
    for (int i = 0; i < pal->size(); ++i)
    {
      if (i > 0)
        os << ",";
      const doc::color_t c = pal->getEntry(i);
      os << "[" << int(doc::rgba_getr(c)) << "," << int(doc::rgba_getg(c)) << "," << int(doc::rgba_getb(c)) << ","
         << int(doc::rgba_geta(c)) << "]";
    }
  }
  os << "]";
}

struct WorkshopLayerSnapshot
{
  std::string path;
  int celX = 0;
  int celY = 0;
  int opacity = 255;
  doc::ImageRef image;
};

struct WorkshopDocumentSnapshot
{
  int width = 0;
  int height = 0;
  doc::frame_t frame = 0;
  std::vector<doc::color_t> paletteEntries;
  doc::ImageRef composite;
  std::unordered_map<std::string, WorkshopLayerSnapshot> layersByPath;
};

static std::unordered_map<std::string, WorkshopDocumentSnapshot> g_workshopSnapshots;

} // namespace

static void handleWorkshopInspect(UIContext* ctx)
{
  ScopedWorkshopWatchdogOp opScope(4u);
  try
  {
    auto* document = ctx->activeDocument();
    if (!document || document->filename() != "/tmp/project.aseprite")
      throw std::runtime_error("Activate the project document in Besprited.");

    JSON::Value rootVal = JSON::parse(std::ifstream("/tmp/workshop-inspect"));
    if (!rootVal.isObject())
      throw std::runtime_error("Expected JSON object in /tmp/workshop-inspect.");
    JSON::Object& q = rootVal.object();
    const std::string mode = q.contains("mode") && q["mode"].isString() ? q["mode"].string() : "composite";

    std::string responseJson;
    std::vector<uint8_t> binaryOut;

    {
      const WorkshopUiThreadReadAccess reader(ctx);
      const auto* sprite = reader.sprite();
      if (!sprite)
        throw std::runtime_error("No active sprite.");

      const int sprW = sprite->width();
      const int sprH = sprite->height();
      doc::frame_t frame = reader.frame();
      if (q.contains("frame") && q["frame"].isNumber())
      {
        const int f = static_cast<int>(q["frame"]);
        if (f < 0 || f >= sprite->totalFrames())
          throw std::runtime_error("Frame index out of range.");
        frame = doc::frame_t(f);
      }
      const doc::Palette* pal = sprite->palette(frame);

      auto parseClampedRect = [&](JSON::Object& obj) -> gfx::Rect
      {
        const int rx = obj.contains("x") && obj["x"].isNumber() ? static_cast<int>(obj["x"]) : 0;
        const int ry = obj.contains("y") && obj["y"].isNumber() ? static_cast<int>(obj["y"]) : 0;
        const int rw = obj.contains("width") && obj["width"].isNumber() ? static_cast<int>(obj["width"]) : sprW - rx;
        const int rh = obj.contains("height") && obj["height"].isNumber() ? static_cast<int>(obj["height"]) : sprH - ry;
        const gfx::Rect clamped = gfx::Rect(rx, ry, rw, rh).createIntersection(gfx::Rect(0, 0, sprW, sprH));
        if (clamped.isEmpty())
          throw std::runtime_error("Crop rectangle is empty or outside sprite bounds.");
        return clamped;
      };

      if (mode == "composite")
      {
        const gfx::Rect crop = parseClampedRect(q);
        const WorkshopVisibilityTable vis = buildWorkshopVisibilityTable(sprite, q);
        const bool skipBackground =
            (q.contains("skipBackground") && q["skipBackground"].isBoolean() && bool(q["skipBackground"]));

        LayerRecolorMap recolors;
        if (q.contains("recolorLayers") && q["recolorLayers"].isArray())
        {
          for (auto& item : q["recolorLayers"].array())
          {
            if (!item.isObject())
              continue;
            auto& robj = item.object();
            if (!robj.contains("layer") || !robj.contains("rgba") || !robj["rgba"].isArray() ||
                robj["rgba"].array().size() != 4)
              continue;
            const doc::Layer* target = findConstWorkshopLayer(sprite, robj["layer"]);
            if (!target)
              continue;
            auto& c = robj["rgba"].array();
            const doc::color_t col =
                doc::rgba(static_cast<int>(c[0]), static_cast<int>(c[1]), static_cast<int>(c[2]), static_cast<int>(c[3]));
            if (target->isFolder())
            {
              std::vector<doc::Layer*> all;
              sprite->getLayersList(all);
              for (const doc::Layer* cand : all)
                if (cand->isImage() && cand->hasAncestor(static_cast<const doc::LayerFolder*>(target)))
                  recolors[cand] = col;
            }
            else
            {
              recolors[target] = col;
            }
          }
        }

        LayerPatchMap patches;
        if (q.contains("patchBatches") && q["patchBatches"].isArray())
        {
          for (auto& bval : q["patchBatches"].array())
          {
            if (!bval.isObject())
              continue;
            auto& bobj = bval.object();
            const doc::Layer* target = bobj.contains("layer") ? findConstWorkshopLayer(sprite, bobj["layer"]) : reader.layer();
            if (!target || !target->isImage())
              throw std::runtime_error("Preview patch target must be an existing image layer.");
            if (!bobj.contains("pixels") || !bobj["pixels"].isArray())
              continue;
            auto& pmap = patches[target];
            for (auto& pval : bobj["pixels"].array())
            {
              if (!pval.isObject())
                continue;
              auto& pobj = pval.object();
              const int px = static_cast<int>(pobj["x"]);
              const int py = static_cast<int>(pobj["y"]);
              auto& c = pobj["rgba"].array();
              if (c.size() != 4)
                continue;
              pmap[packCoordKey(px, py)] =
                  doc::rgba(static_cast<int>(c[0]), static_cast<int>(c[1]), static_cast<int>(c[2]), static_cast<int>(c[3]));
            }
          }
        }

        std::unique_ptr<doc::Image> outImg(doc::Image::create(doc::IMAGE_RGB, crop.w, crop.h));
        doc::color_t initColor = 0;
        if (q.contains("bgRgba") && q["bgRgba"].isArray() && q["bgRgba"].array().size() == 4)
        {
          auto& c = q["bgRgba"].array();
          initColor =
              doc::rgba(static_cast<int>(c[0]), static_cast<int>(c[1]), static_cast<int>(c[2]), static_cast<int>(c[3]));
        }
        outImg->clear(initColor);
        compositeFilteredNode(sprite, sprite->folder(), frame, crop, vis, patches, recolors, skipBackground,
                              outImg.get());
        writeImageToRgbaBytes(outImg.get(), binaryOut);

        std::ostringstream os;
        os << "{"
           << "\"spriteWidth\":" << sprW << ","
           << "\"spriteHeight\":" << sprH << ","
           << "\"frame\":" << int(frame) << ","
           << "\"rect\":{\"x\":" << crop.x << ",\"y\":" << crop.y << ",\"width\":" << crop.w
           << ",\"height\":" << crop.h << "},"
           << "\"palette\":";
        appendPaletteJson(os, pal);
        os << "}";
        responseJson = os.str();
      }
      else if (mode == "probe-points")
      {
        const WorkshopVisibilityTable vis = buildWorkshopVisibilityTable(sprite, q);
        if (!q.contains("points") || !q["points"].isArray())
          throw std::runtime_error("probe-points requires points array.");
        auto& pts = q["points"].array();
        if (pts.size() > 1024)
          throw std::runtime_error("probe-points supports up to 1024 points per call.");

        std::unordered_map<uint32_t, int> palLookup;
        if (pal)
        {
          for (int i = pal->size() - 1; i >= 0; --i)
            palLookup[pal->getEntry(i)] = i;
        }

        std::vector<doc::Layer*> layers;
        sprite->getLayersList(layers);
        const LayerPatchMap emptyPatches;
        const LayerRecolorMap emptyRecolors;

        std::ostringstream os;
        os << "{"
           << "\"spriteWidth\":" << sprW << ","
           << "\"spriteHeight\":" << sprH << ","
           << "\"frame\":" << int(frame) << ","
           << "\"palette\":";
        appendPaletteJson(os, pal);
        os << ",\"points\":[";

        for (size_t pi = 0; pi < pts.size(); ++pi)
        {
          if (pi > 0)
            os << ",";
          int px = -1, py = -1;
          if (pts[pi].isArray() && pts[pi].array().size() >= 2)
          {
            px = static_cast<int>(pts[pi].array()[0]);
            py = static_cast<int>(pts[pi].array()[1]);
          }
          else if (pts[pi].isObject())
          {
            px = static_cast<int>(pts[pi].object()["x"]);
            py = static_cast<int>(pts[pi].object()["y"]);
          }
          if (px < 0 || py < 0 || px >= sprW || py >= sprH)
            throw std::runtime_error("Probe point outside sprite bounds.");

          std::unique_ptr<doc::Image> onePx(doc::Image::create(doc::IMAGE_RGB, 1, 1));
          onePx->clear(0);
          compositeFilteredNode(sprite, sprite->folder(), frame, gfx::Rect(px, py, 1, 1), vis, emptyPatches,
                                emptyRecolors, false, onePx.get());
          const doc::color_t comp = doc::get_pixel(onePx.get(), 0, 0);
          const auto compPalIt = palLookup.find(comp);
          const int compPalIdx = (doc::rgba_geta(comp) == 0) ? -1 : (compPalIt != palLookup.end() ? compPalIt->second : -2);

          os << "{\"x\":" << px << ",\"y\":" << py << ",\"compositeRgba\":[" << int(doc::rgba_getr(comp)) << ","
             << int(doc::rgba_getg(comp)) << "," << int(doc::rgba_getb(comp)) << "," << int(doc::rgba_geta(comp))
             << "],\"paletteIndex\":" << compPalIdx << ",\"contributions\":[";

          bool firstHit = true;
          for (size_t li = 0; li < layers.size(); ++li)
          {
            const doc::Layer* l = layers[li];
            if (!l->isImage())
              continue;
            const auto cel = l->cel(frame);
            if (!cel)
              continue;
            const doc::color_t raw = sampleCelAsRgba(sprite, pal, cel.get(), px, py);
            if (doc::rgba_geta(raw) == 0)
              continue;
            if (!firstHit)
              os << ",";
            firstHit = false;
            const auto* il = static_cast<const doc::LayerImage*>(l);
            const auto pit = palLookup.find(raw);
            const int pidx = (pit != palLookup.end()) ? pit->second : -2;
            os << "{"
               << "\"index\":" << li << ","
               << "\"name\":\"" << escapeWorkshopJsonString(l->name()) << "\","
               << "\"path\":\"" << escapeWorkshopJsonString(l->fullPath()) << "\","
               << "\"visible\":" << (l->isVisible() ? "true" : "false") << ","
               << "\"effectiveVisible\":" << (vis.isVisible(sprite, l) ? "true" : "false") << ","
               << "\"rgba\":[" << int(doc::rgba_getr(raw)) << "," << int(doc::rgba_getg(raw)) << ","
               << int(doc::rgba_getb(raw)) << "," << int(doc::rgba_geta(raw)) << "],"
               << "\"paletteIndex\":" << pidx << ","
               << "\"celOpacity\":" << cel->opacity() << ","
               << "\"layerOpacity\":" << il->opacity() << ","
               << "\"blendMode\":\"" << escapeWorkshopJsonString(doc::blend_mode_to_string(il->blendMode())) << "\""
               << "}";
          }
          os << "]}";
        }
        os << "]}";
        responseJson = os.str();
      }
      else if (mode == "layer-raw")
      {
        if (!q.contains("target"))
          throw std::runtime_error("layer-raw requires target layer selector.");
        const doc::Layer* target = findConstWorkshopLayer(sprite, q["target"]);
        if (!target)
          throw std::runtime_error("Target layer or group not found: " + q["target"].toString());

        const gfx::Rect crop = parseClampedRect(q);
        std::vector<const doc::Layer*> targets;
        if (target->isFolder())
        {
          std::vector<doc::Layer*> all;
          sprite->getLayersList(all);
          const auto* folder = static_cast<const doc::LayerFolder*>(target);
          for (const doc::Layer* cand : all)
            if (cand->isImage() && cand->hasAncestor(folder))
              targets.push_back(cand);
        }
        else if (target->isImage())
        {
          targets.push_back(target);
        }

        std::unique_ptr<doc::Image> rawImg(doc::Image::create(doc::IMAGE_RGB, crop.w, crop.h));
        rawImg->clear(0);
        int opaqueCount = 0;
        int minX = sprW, minY = sprH, maxX = -1, maxY = -1;

        for (const doc::Layer* l : targets)
        {
          const auto cel = l->cel(frame);
          if (!cel || !cel->image())
            continue;
          for (int dy = 0; dy < crop.h; ++dy)
          {
            const int sy = crop.y + dy;
            auto* dstRow = reinterpret_cast<uint32_t*>(rawImg->getPixelAddress(0, dy));
            for (int dx = 0; dx < crop.w; ++dx)
            {
              const int sx = crop.x + dx;
              const doc::color_t px = sampleCelAsRgba(sprite, pal, cel.get(), sx, sy);
              if (doc::rgba_geta(px) > 0)
              {
                if (doc::rgba_geta(dstRow[dx]) == 0)
                  ++opaqueCount;
                dstRow[dx] = (targets.size() == 1) ? px : doc::rgba_blender_normal(dstRow[dx], px, 255);
                if (sx < minX) minX = sx;
                if (sy < minY) minY = sy;
                if (sx > maxX) maxX = sx;
                if (sy > maxY) maxY = sy;
              }
            }
          }
        }

        writeImageToRgbaBytes(rawImg.get(), binaryOut);
        std::ostringstream os;
        os << "{"
           << "\"spriteWidth\":" << sprW << ","
           << "\"spriteHeight\":" << sprH << ","
           << "\"frame\":" << int(frame) << ","
           << "\"layerPath\":\"" << escapeWorkshopJsonString(target->fullPath()) << "\","
           << "\"visible\":" << (target->isVisible() ? "true" : "false") << ","
           << "\"effectiveVisible\":" << (target->isVisibleHierarchy() ? "true" : "false") << ","
           << "\"rect\":{\"x\":" << crop.x << ",\"y\":" << crop.y << ",\"width\":" << crop.w
           << ",\"height\":" << crop.h << "},"
           << "\"opaqueCount\":" << opaqueCount << ","
           << "\"opaqueBounds\":";
        if (maxX >= minX)
        {
          os << "{\"x\":" << minX << ",\"y\":" << minY << ",\"width\":" << (maxX - minX + 1)
             << ",\"height\":" << (maxY - minY + 1) << "}";
        }
        else
        {
          os << "null";
        }
        os << ",\"palette\":";
        appendPaletteJson(os, pal);
        os << "}";
        responseJson = os.str();
      }
      else if (mode == "validate-groups")
      {
        std::vector<std::string> groupNames = {"Interior outlines", "Exterior outlines"};
        if (q.contains("outlineGroups") && q["outlineGroups"].isArray() && !q["outlineGroups"].array().empty())
        {
          groupNames.clear();
          for (auto& g : q["outlineGroups"].array())
            if (g.isString())
              groupNames.push_back(g.string());
        }

        const bool checkForbiddenIndex0OnFirstGroup =
            !(q.contains("checkInteriorForbiddenIndex0") && q["checkInteriorForbiddenIndex0"].isBoolean() &&
              !bool(q["checkInteriorForbiddenIndex0"]));
        const doc::color_t palColor0 = (pal && pal->size() > 0) ? pal->getEntry(0) : 0;

        std::unordered_set<uint32_t> paletteSet;
        if (pal)
        {
          for (int i = 0; i < pal->size(); ++i)
            paletteSet.insert(pal->getEntry(i));
        }

        // Check outline groups mutual exclusivity and collect ownership map
        const size_t totalPx = size_t(sprW) * size_t(sprH);
        std::vector<int32_t> ownerByPixel(totalPx, -1);
        std::vector<const doc::Layer*> outlineLayers;
        struct GroupStat
        {
          std::string name;
          bool found = false;
          bool visible = false;
          int layerCount = 0;
          int opaquePixels = 0;
        };
        std::vector<GroupStat> groupStats;

        struct OverlapSample { int x, y; std::string layerA, layerB; };
        std::vector<OverlapSample> overlapSamples;
        int overlapCount = 0;

        struct ForbiddenSample { int x, y; std::string layerPath; };
        std::vector<ForbiddenSample> forbiddenSamples;
        int forbiddenCount = 0;

        std::unordered_set<const doc::Layer*> excludedFromBacking;
        for (size_t gi = 0; gi < groupNames.size(); ++gi)
        {
          GroupStat gs;
          gs.name = groupNames[gi];
          const doc::Layer* gLayer = sprite->findLayerByPath(gs.name);
          if (gLayer && gLayer->isFolder())
          {
            gs.found = true;
            gs.visible = gLayer->isVisibleHierarchy();
            excludedFromBacking.insert(gLayer);
            const auto* folder = static_cast<const doc::LayerFolder*>(gLayer);
            std::vector<doc::Layer*> all;
            sprite->getLayersList(all);
            for (const doc::Layer* child : all)
            {
              if (!child->isImage() || !child->hasAncestor(folder))
                continue;
              ++gs.layerCount;
              excludedFromBacking.insert(child);
              if (!child->isVisible())
                continue;
              const int32_t ownerId = int32_t(outlineLayers.size());
              outlineLayers.push_back(child);
              const auto cel = child->cel(frame);
              if (!cel || !cel->image())
                continue;
              const doc::Image* img = cel->image();
              for (int cy = 0; cy < img->height(); ++cy)
              {
                const int sy = cel->y() + cy;
                if (sy < 0 || sy >= sprH)
                  continue;
                for (int cx = 0; cx < img->width(); ++cx)
                {
                  const int sx = cel->x() + cx;
                  if (sx < 0 || sx >= sprW)
                    continue;
                  const doc::color_t px = sampleCelAsRgba(sprite, pal, cel.get(), sx, sy);
                  if (doc::rgba_geta(px) == 0)
                    continue;
                  ++gs.opaquePixels;
                  const size_t k = size_t(sy) * size_t(sprW) + size_t(sx);
                  if (ownerByPixel[k] >= 0)
                  {
                    ++overlapCount;
                    if (overlapSamples.size() < 32)
                    {
                      overlapSamples.push_back(
                          OverlapSample{sx, sy, outlineLayers[ownerByPixel[k]]->fullPath(), child->fullPath()});
                    }
                  }
                  else
                  {
                    ownerByPixel[k] = ownerId;
                  }
                  if (gi == 0 && checkForbiddenIndex0OnFirstGroup && pal && pal->size() > 0 && px == palColor0)
                  {
                    ++forbiddenCount;
                    if (forbiddenSamples.size() < 32)
                      forbiddenSamples.push_back(ForbiddenSample{sx, sy, child->fullPath()});
                  }
                }
              }
            }
          }
          groupStats.push_back(std::move(gs));
        }

        // Exclude background/paper layers when checking backing flats
        WorkshopVisibilityTable backingVis;
        std::vector<doc::Layer*> allLayers;
        sprite->getLayersList(allLayers);
        for (const doc::Layer* l : allLayers)
          backingVis.localVis[l] = (excludedFromBacking.count(l) == 0) ? l->isVisible() : false;

        if (q.contains("backgroundLayers") && q["backgroundLayers"].isArray())
        {
          for (auto& sel : q["backgroundLayers"].array())
          {
            const doc::Layer* bg = findConstWorkshopLayer(sprite, sel);
            if (bg)
              backingVis.localVis[bg] = false;
          }
        }
        else
        {
          // Default: exclude "Paper" or bottom-most root layer so backing flats must cover outlines on their own.
          if (const doc::Layer* paper = sprite->findLayerByPath("Paper"))
            backingVis.localVis[paper] = false;
          else if (const doc::Layer* firstRoot = sprite->folder()->getFirstLayer())
            backingVis.localVis[firstRoot] = false;
        }

        std::unique_ptr<doc::Image> backingImg(doc::Image::create(doc::IMAGE_RGB, sprW, sprH));
        backingImg->clear(0);
        const LayerPatchMap emptyPatches;
        const LayerRecolorMap emptyRecolors;
        compositeFilteredNode(sprite, sprite->folder(), frame, gfx::Rect(0, 0, sprW, sprH), backingVis, emptyPatches,
                              emptyRecolors, false, backingImg.get());

        struct UncoveredSample { int x, y; std::string layerPath; int backingAlpha; };
        std::vector<UncoveredSample> uncoveredSamples;
        int uncoveredCount = 0;
        for (int y = 0; y < sprH; ++y)
        {
          const auto* bRow = reinterpret_cast<const uint32_t*>(backingImg->getPixelAddress(0, y));
          for (int x = 0; x < sprW; ++x)
          {
            const int32_t owner = ownerByPixel[size_t(y) * size_t(sprW) + size_t(x)];
            if (owner < 0)
              continue;
            const int ba = doc::rgba_geta(bRow[x]);
            if (ba < 255)
            {
              ++uncoveredCount;
              if (uncoveredSamples.size() < 32)
                uncoveredSamples.push_back(UncoveredSample{x, y, outlineLayers[owner]->fullPath(), ba});
            }
          }
        }

        // Check exact palette membership across visible image layers
        struct OffPaletteSample { int x, y; std::string layerPath; doc::color_t color; };
        std::vector<OffPaletteSample> offPalSamples;
        int offPaletteCount = 0;
        if (!paletteSet.empty())
        {
          for (const doc::Layer* l : allLayers)
          {
            if (!l->isImage() || !l->isVisibleHierarchy())
              continue;
            const auto cel = l->cel(frame);
            if (!cel || !cel->image())
              continue;
            const doc::Image* img = cel->image();
            for (int cy = 0; cy < img->height(); ++cy)
            {
              const int sy = cel->y() + cy;
              if (sy < 0 || sy >= sprH)
                continue;
              for (int cx = 0; cx < img->width(); ++cx)
              {
                const int sx = cel->x() + cx;
                if (sx < 0 || sx >= sprW)
                  continue;
                const doc::color_t px = sampleCelAsRgba(sprite, pal, cel.get(), sx, sy);
                if (doc::rgba_geta(px) == 0)
                  continue;
                if (paletteSet.find(px) == paletteSet.end())
                {
                  ++offPaletteCount;
                  if (offPalSamples.size() < 32)
                    offPalSamples.push_back(OffPaletteSample{sx, sy, l->fullPath(), px});
                }
              }
            }
          }
        }

        std::ostringstream os;
        os << "{"
           << "\"spriteWidth\":" << sprW << ","
           << "\"spriteHeight\":" << sprH << ","
           << "\"paletteSize\":" << (pal ? pal->size() : 0) << ","
           << "\"offPalettePixelCount\":" << offPaletteCount << ","
           << "\"outlineOverlapCount\":" << overlapCount << ","
           << "\"interiorForbiddenColor0Count\":" << forbiddenCount << ","
           << "\"uncoveredOutlinePixelCount\":" << uncoveredCount << ","
           << "\"valid\":"
           << ((offPaletteCount == 0 && overlapCount == 0 && forbiddenCount == 0 && uncoveredCount == 0) ? "true"
                                                                                                         : "false")
           << ",\"groups\":[";
        for (size_t i = 0; i < groupStats.size(); ++i)
        {
          if (i > 0) os << ",";
          const auto& gs = groupStats[i];
          os << "{\"name\":\"" << escapeWorkshopJsonString(gs.name) << "\","
             << "\"found\":" << (gs.found ? "true" : "false") << ","
             << "\"visible\":" << (gs.visible ? "true" : "false") << ","
             << "\"layerCount\":" << gs.layerCount << ","
             << "\"opaquePixels\":" << gs.opaquePixels << "}";
        }
        os << "],\"overlapSamples\":[";
        for (size_t i = 0; i < overlapSamples.size(); ++i)
        {
          if (i > 0) os << ",";
          os << "{\"x\":" << overlapSamples[i].x << ",\"y\":" << overlapSamples[i].y << ",\"layerA\":\""
             << escapeWorkshopJsonString(overlapSamples[i].layerA) << "\",\"layerB\":\""
             << escapeWorkshopJsonString(overlapSamples[i].layerB) << "\"}";
        }
        os << "],\"forbiddenSamples\":[";
        for (size_t i = 0; i < forbiddenSamples.size(); ++i)
        {
          if (i > 0) os << ",";
          os << "{\"x\":" << forbiddenSamples[i].x << ",\"y\":" << forbiddenSamples[i].y << ",\"layerPath\":\""
             << escapeWorkshopJsonString(forbiddenSamples[i].layerPath) << "\"}";
        }
        os << "],\"uncoveredSamples\":[";
        for (size_t i = 0; i < uncoveredSamples.size(); ++i)
        {
          if (i > 0) os << ",";
          os << "{\"x\":" << uncoveredSamples[i].x << ",\"y\":" << uncoveredSamples[i].y << ",\"layerPath\":\""
             << escapeWorkshopJsonString(uncoveredSamples[i].layerPath) << "\",\"backingAlpha\":"
             << uncoveredSamples[i].backingAlpha << "}";
        }
        os << "],\"offPaletteSamples\":[";
        for (size_t i = 0; i < offPalSamples.size(); ++i)
        {
          if (i > 0) os << ",";
          const doc::color_t c = offPalSamples[i].color;
          os << "{\"x\":" << offPalSamples[i].x << ",\"y\":" << offPalSamples[i].y << ",\"layerPath\":\""
             << escapeWorkshopJsonString(offPalSamples[i].layerPath) << "\",\"rgba\":[" << int(doc::rgba_getr(c)) << ","
             << int(doc::rgba_getg(c)) << "," << int(doc::rgba_getb(c)) << "," << int(doc::rgba_geta(c)) << "]}";
        }
        os << "]}";
        responseJson = os.str();
      }
      else if (mode == "snapshot-save")
      {
        const std::string snapName =
            (q.contains("name") && q["name"].isString() && !q["name"].string().empty()) ? q["name"].string() : "default";
        if (g_workshopSnapshots.size() >= 8 && g_workshopSnapshots.find(snapName) == g_workshopSnapshots.end())
          g_workshopSnapshots.erase(g_workshopSnapshots.begin());

        WorkshopDocumentSnapshot snap;
        snap.width = sprW;
        snap.height = sprH;
        snap.frame = frame;
        if (pal)
        {
          snap.paletteEntries.resize(size_t(pal->size()));
          for (int pi = 0; pi < pal->size(); ++pi)
            snap.paletteEntries[size_t(pi)] = pal->getEntry(pi);
        }
        snap.composite.reset(doc::Image::create(doc::IMAGE_RGB, sprW, sprH));
        snap.composite->clear(0);
        const WorkshopVisibilityTable vis = buildWorkshopVisibilityTable(sprite, q);
        const LayerPatchMap emptyPatches;
        const LayerRecolorMap emptyRecolors;
        compositeFilteredNode(sprite, sprite->folder(), frame, gfx::Rect(0, 0, sprW, sprH), vis, emptyPatches,
                              emptyRecolors, false, snap.composite.get());

        std::vector<doc::Layer*> all;
        sprite->getLayersList(all);
        for (const doc::Layer* l : all)
        {
          if (!l->isImage())
            continue;
          WorkshopLayerSnapshot ls;
          ls.path = l->fullPath();
          if (const auto cel = l->cel(frame); cel && cel->image())
          {
            ls.celX = cel->x();
            ls.celY = cel->y();
            ls.opacity = cel->opacity();
            ls.image.reset(doc::Image::createCopy(cel->image()));
          }
          snap.layersByPath[ls.path] = std::move(ls);
        }
        const size_t layerSnapCount = snap.layersByPath.size();
        g_workshopSnapshots[snapName] = std::move(snap);

        std::ostringstream os;
        os << "{\"saved\":true,\"name\":\"" << escapeWorkshopJsonString(snapName) << "\",\"width\":" << sprW
           << ",\"height\":" << sprH << ",\"frame\":" << int(frame) << ",\"layerCount\":" << layerSnapCount << "}";
        responseJson = os.str();
      }
      else if (mode == "snapshot-compare")
      {
        const std::string snapName =
            (q.contains("name") && q["name"].isString() && !q["name"].string().empty()) ? q["name"].string() : "default";
        auto sit = g_workshopSnapshots.find(snapName);
        if (sit == g_workshopSnapshots.end())
          throw std::runtime_error("Snapshot not found: " + snapName + " (save a snapshot first).");
        const WorkshopDocumentSnapshot& baseSnap = sit->second;
        if (baseSnap.width != sprW || baseSnap.height != sprH)
          throw std::runtime_error("Sprite dimensions changed since snapshot '" + snapName + "'.");

        std::unique_ptr<doc::Image> nowComp(doc::Image::create(doc::IMAGE_RGB, sprW, sprH));
        nowComp->clear(0);
        const WorkshopVisibilityTable vis = buildWorkshopVisibilityTable(sprite, q);
        const LayerPatchMap emptyPatches;
        const LayerRecolorMap emptyRecolors;
        compositeFilteredNode(sprite, sprite->folder(), frame, gfx::Rect(0, 0, sprW, sprH), vis, emptyPatches,
                              emptyRecolors, false, nowComp.get());

        int changedCompPixels = 0;
        int minX = sprW, minY = sprH, maxX = -1, maxY = -1;
        for (int y = 0; y < sprH; ++y)
        {
          const auto* rowA = reinterpret_cast<const uint32_t*>(baseSnap.composite->getPixelAddress(0, y));
          const auto* rowB = reinterpret_cast<const uint32_t*>(nowComp->getPixelAddress(0, y));
          for (int x = 0; x < sprW; ++x)
          {
            if (rowA[x] != rowB[x])
            {
              ++changedCompPixels;
              if (x < minX) minX = x;
              if (y < minY) minY = y;
              if (x > maxX) maxX = x;
              if (y > maxY) maxY = y;
            }
          }
        }

        struct LayerDiffInfo
        {
          int index = -1;
          std::string path;
          int changedPixels = 0;
          gfx::Rect bounds;
        };
        std::vector<LayerDiffInfo> layerDiffs;
        std::vector<doc::Layer*> all;
        sprite->getLayersList(all);
        for (size_t li = 0; li < all.size(); ++li)
        {
          const doc::Layer* l = all[li];
          if (!l->isImage())
            continue;
          const std::string path = l->fullPath();
          const auto bit = baseSnap.layersByPath.find(path);
          const WorkshopLayerSnapshot* oldLs = (bit != baseSnap.layersByPath.end()) ? &bit->second : nullptr;
          const auto nowCel = l->cel(frame);

          int lChanged = 0;
          int lx0 = sprW, ly0 = sprH, lx1 = -1, ly1 = -1;
          for (int y = 0; y < sprH; ++y)
          {
            for (int x = 0; x < sprW; ++x)
            {
              const doc::color_t oldPx =
                  (oldLs && oldLs->image)
                      ? sampleImageAsRgba(pal, &baseSnap.paletteEntries, oldLs->image.get(), oldLs->celX, oldLs->celY,
                                          x, y)
                      : 0;
              const doc::color_t newPx = nowCel ? sampleCelAsRgba(sprite, pal, nowCel.get(), x, y) : 0;
              if (oldPx != newPx)
              {
                ++lChanged;
                if (x < lx0) lx0 = x;
                if (y < ly0) ly0 = y;
                if (x > lx1) lx1 = x;
                if (y > ly1) ly1 = y;
              }
            }
          }
          if (lChanged > 0)
          {
            layerDiffs.push_back(
                LayerDiffInfo{int(li), path, lChanged, gfx::Rect(lx0, ly0, lx1 - lx0 + 1, ly1 - ly0 + 1)});
          }
        }

        const int pad = q.contains("padding") && q["padding"].isNumber() ? std::max(0, static_cast<int>(q["padding"])) : 12;
        gfx::Rect sheetRect;
        if (q.contains("x") && q["x"].isNumber() && q.contains("width") && q["width"].isNumber())
        {
          sheetRect = parseClampedRect(q);
        }
        else if (maxX >= minX)
        {
          sheetRect = gfx::Rect(minX - pad, minY - pad, (maxX - minX + 1) + pad * 2, (maxY - minY + 1) + pad * 2)
                          .createIntersection(gfx::Rect(0, 0, sprW, sprH));
        }

        if (!sheetRect.isEmpty())
        {
          std::unique_ptr<doc::Image> beforeCrop(doc::Image::create(doc::IMAGE_RGB, sheetRect.w, sheetRect.h));
          std::unique_ptr<doc::Image> afterCrop(doc::Image::create(doc::IMAGE_RGB, sheetRect.w, sheetRect.h));
          for (int dy = 0; dy < sheetRect.h; ++dy)
          {
            const auto* rA = reinterpret_cast<const uint32_t*>(baseSnap.composite->getPixelAddress(sheetRect.x, sheetRect.y + dy));
            const auto* rB = reinterpret_cast<const uint32_t*>(nowComp->getPixelAddress(sheetRect.x, sheetRect.y + dy));
            std::memcpy(beforeCrop->getPixelAddress(0, dy), rA, size_t(sheetRect.w) * 4);
            std::memcpy(afterCrop->getPixelAddress(0, dy), rB, size_t(sheetRect.w) * 4);
          }
          const size_t oneBytes = size_t(sheetRect.w) * size_t(sheetRect.h) * 4;
          binaryOut.resize(oneBytes * 2);
          writeImageToRgbaBytes(beforeCrop.get(), binaryOut, 0);
          writeImageToRgbaBytes(afterCrop.get(), binaryOut, oneBytes);
        }

        std::ostringstream os;
        os << "{"
           << "\"name\":\"" << escapeWorkshopJsonString(snapName) << "\","
           << "\"spriteWidth\":" << sprW << ","
           << "\"spriteHeight\":" << sprH << ","
           << "\"changedCompositePixels\":" << changedCompPixels << ","
           << "\"changedCompositeBounds\":";
        if (maxX >= minX)
        {
          os << "{\"x\":" << minX << ",\"y\":" << minY << ",\"width\":" << (maxX - minX + 1)
             << ",\"height\":" << (maxY - minY + 1) << "}";
        }
        else
        {
          os << "null";
        }
        os << ",\"cropRect\":";
        if (!sheetRect.isEmpty())
        {
          os << "{\"x\":" << sheetRect.x << ",\"y\":" << sheetRect.y << ",\"width\":" << sheetRect.w
             << ",\"height\":" << sheetRect.h << "}";
        }
        else
        {
          os << "null";
        }
        os << ",\"perLayerChanges\":[";
        for (size_t i = 0; i < layerDiffs.size(); ++i)
        {
          if (i > 0) os << ",";
          const auto& ld = layerDiffs[i];
          os << "{\"index\":" << ld.index << ",\"layerPath\":\"" << escapeWorkshopJsonString(ld.path)
             << "\",\"changedPixels\":" << ld.changedPixels << ",\"bounds\":{\"x\":" << ld.bounds.x
             << ",\"y\":" << ld.bounds.y << ",\"width\":" << ld.bounds.w << ",\"height\":" << ld.bounds.h << "}}";
        }
        os << "]}";
        responseJson = os.str();
      }
      else
      {
        throw std::runtime_error("Unknown inspect-document mode: " + mode);
      }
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
