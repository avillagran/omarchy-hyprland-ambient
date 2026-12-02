// omarchy-hyprland-ambient: tells Omarchy Ambient whether anyone can see its
// live background on each output, and keeps Hyprland from redrawing the parts
// nobody can see.
//
// Ambient draws a live background on the bottom layer. From outside the
// compositor it only knows about fullscreen windows, the lock screen and
// outputs that are off, so a desktop tiled edge to edge keeps a scene running
// that nobody sees. Inside Hyprland the answer is exact: whatever is left of
// the output once the windows, panels and bars above the background are taken
// away. Ambient stops the scene (SIGSTOP) while too little of it shows; the
// last frame stays on screen, so a frozen sliver in the gaps looks the same.
//
// It answers on two channels:
//   hyprctl ambient [-j]   every output: visible, covered, off or locked, and
//                          the share of it where the background shows; the
//                          JSON adds the rectangles that show, the ones no
//                          opaque window hides, and whether the pointer is
//                          over a window
//   socket2 ambient>>OUT,STATE
//                          sent when that state changes on an output that
//                          has an Ambient background
//   socket2 ambient_rects>>OUT
//                          sent when the rectangles no opaque window hides, or
//                          the pointer being over a window, change there: at
//                          once when more of the background shows, after a
//                          short pause when less does
//
// Every commit of a bottom-layer surface makes Hyprland damage the whole
// surface and recompute the blur behind translucent windows, so a 120 Hz
// scene redraws the whole output and blurs it 120 times a second. For
// Ambient's own backgrounds the plugin brackets that commit: the damage is
// clipped to what no opaque window hides (clip_damage) and the blur is
// recomputed at most blur_fps times a second, and only when something
// translucent can show it. Hyprland's commit handling itself runs untouched.
//
// The work is a few rectangle subtractions, done before a frame is drawn on
// an output that has an Ambient background, on each commit of that
// background, and once a second for what draws no frame (an output turning
// off). Outputs without one cost nothing.

#define WLR_USE_UNSTABLE

#include <hyprland/src/plugins/PluginAPI.hpp>
#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/desktop/view/LayerSurface.hpp>
#include <hyprland/src/desktop/view/WLSurface.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/desktop/view/window/WindowEffectsController.hpp>
#include <hyprland/src/desktop/view/window/WindowPresentation.hpp>
#include <hyprland/src/desktop/state/WindowState.hpp>
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/ipc/s1/S1.hpp>
#include <hyprland/src/ipc/s2/S2.hpp>
#include <hyprland/src/layout/LayoutManager.hpp>
#include <hyprland/src/layout/supplementary/DragController.hpp>
#include <hyprland/src/layout/target/Target.hpp>
#include <hyprland/src/managers/SessionLockManager.hpp>
#include <hyprland/src/managers/eventLoop/EventLoopManager.hpp>
#include <hyprland/src/managers/eventLoop/EventLoopTimer.hpp>
#include <hyprland/src/managers/input/InputManager.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/protocols/LayerShell.hpp>
#include <hyprland/src/protocols/core/Compositor.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/state/MonitorState.hpp>
#include <hyprland/src/workspace/HLWorkspace.hpp>
#include <hyprland/src/config/values/types/BoolValue.hpp>
#include <hyprland/src/config/values/types/IntValue.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <string>
#include <unordered_map>
#include <vector>

// Hyprland's headers define inline globals, so the library cannot hide its
// symbols wholesale; everything of ours is named OmarchyAmbient instead.

APICALL EXPORT std::string PLUGIN_API_VERSION() { return HYPRLAND_API_VERSION; }

using OmarchyAmbientClock = std::chrono::steady_clock;

enum class eOmarchyAmbientState : uint8_t { VISIBLE, COVERED, OFF, LOCKED };

static const char *omarchyAmbientStateName(eOmarchyAmbientState state) {
  switch (state) {
  case eOmarchyAmbientState::VISIBLE: return "visible";
  case eOmarchyAmbientState::COVERED: return "covered";
  case eOmarchyAmbientState::OFF: return "off";
  case eOmarchyAmbientState::LOCKED: return "locked";
  }
  return "covered";
}

// What the plugin sees of one output. The regions are in global logical
// coordinates.
struct SOmarchyAmbientView {
  eOmarchyAmbientState state = eOmarchyAmbientState::COVERED;
  double visible = 0;   // percent of the output where the background shows
  CBox output;          // the output's logical box
  CRegion bare;         // where the background shows
  CRegion unoccluded;   // where no opaque window hides it
  bool cursorOverWindow = false;
};

// The last ambient_rects state sent for an output, and a pending one that
// only shrank and waits out the debounce.
struct SOmarchyAmbientRectsReport {
  CRegion unoccluded;
  bool cursorOverWindow = false;
  bool pending = false;
  OmarchyAmbientClock::time_point due;
};

// When the background last let the blur behind translucent surfaces be
// recomputed on an output, and whether a recompute was held back.
struct SOmarchyAmbientBlurState {
  OmarchyAmbientClock::time_point last;
  OmarchyAmbientClock::time_point lastCommit;
  bool owed = false;     // held back by blur_fps; recompute once commits stop
  bool unseen = false;   // held back because nothing translucent showed it
};

// The two listeners around Hyprland's handling of one Ambient layer commit.
struct SOmarchyAmbientLayerHook {
  PHLLSREF layer;
  WP<CLayerShellResource> resource;
  CHyprSignalListener before, after;
  bool primed = false; // the first commit after a map runs untouched
};

// The commit being bracketed, between the two listeners.
struct SOmarchyAmbientCommit {
  bool active = false;
  PHLLSREF layer;
  PHLMONITORREF monitor;
  bool blurWasDirty = false;
  bool clipped = false;
  CBox geometry;
  CRegion clip;              // global logical
  bool surfaceDamage = true; // the commit carried damage of its own
};

struct SOmarchyAmbientGlobal {
  HANDLE handle = nullptr;
  SP<Config::Values::CIntValue> minVisible;
  SP<Config::Values::CBoolValue> seeThrough;
  SP<Config::Values::CBoolValue> clipDamage;
  SP<Config::Values::CIntValue> blurFps;
  SP<Config::Values::CIntValue> occludeOpacity;
  SP<IPC::Socket1::SCommand> command;
  SP<CEventLoopTimer> timer;      // once a second while a background exists
  SP<CEventLoopTimer> rectsTimer; // ambient_rects debounce
  SP<CEventLoopTimer> blurTimer;  // blur owed after commits stop
  // The last state sent for each output that has an Ambient background.
  std::unordered_map<std::string, eOmarchyAmbientState> reported;
  std::unordered_map<std::string, SOmarchyAmbientRectsReport> rectsReported;
  std::unordered_map<std::string, SOmarchyAmbientBlurState> blur;
  std::vector<SOmarchyAmbientLayerHook> layerHooks;
  SOmarchyAmbientCommit commit;
  std::vector<CHyprSignalListener> listeners;
};

inline UP<SOmarchyAmbientGlobal> g_pOmarchyAmbient;

static constexpr auto OMARCHY_AMBIENT_RECHECK = std::chrono::seconds(1);
static constexpr auto OMARCHY_AMBIENT_RECTS_DEBOUNCE = std::chrono::milliseconds(50);
// A blur recompute held back by blur_fps is caught up once no commit came for
// this long: the scene paused or stopped on a frame the blur never saw.
static constexpr auto OMARCHY_AMBIENT_BLUR_SETTLE = std::chrono::milliseconds(25);
static constexpr uint32_t OMARCHY_AMBIENT_LAYER_BOTTOM = 1; // zwlr_layer_shell_v1.layer
static constexpr uint32_t OMARCHY_AMBIENT_LAYER_TOP = 2;
// What an opaque window gives up at each edge before it counts as hiding the
// background: rounded corners, borders, shadows and the first frame of a drag
// or a tilt show what is under them.
static constexpr double OMARCHY_AMBIENT_OCCLUDER_INSET = 12;

// Ambient names its surfaces omarchy-ambient-<source> and puts backgrounds on
// the bottom layer; its screensavers and the selector's previews sit above.
static bool omarchyAmbientNamespace(const std::string &name) {
  return name.starts_with("omarchy-ambient-") && !name.starts_with("omarchy-ambient-selector");
}

static bool omarchyAmbientBackground(const PHLLS &layer) {
  return layer && layer->mapped() && layer->m_layer <= OMARCHY_AMBIENT_LAYER_BOTTOM && omarchyAmbientNamespace(layer->m_namespace);
}

static bool omarchyAmbientWatched(const PHLMONITOR &monitor) {
  for (uint32_t level = 0; level <= OMARCHY_AMBIENT_LAYER_BOTTOM; level++) {
    for (const auto &ref : monitor->m_layerSurfaceLayers[level]) {
      if (omarchyAmbientBackground(ref.lock()))
        return true;
    }
  }
  return false;
}

static double omarchyAmbientArea(const CRegion &region) {
  double area = 0;
  for (const auto &rect : region.getRects())
    area += double(rect.x2 - rect.x1) * double(rect.y2 - rect.y1);
  return area;
}

static bool omarchyAmbientSameRegion(const CRegion &a, const CRegion &b) {
  const auto ra = a.getRects();
  const auto rb = b.getRects();
  return std::ranges::equal(ra, rb, [](const pixman_box32_t &x, const pixman_box32_t &y) {
    return x.x1 == y.x1 && x.y1 == y.y1 && x.x2 == y.x2 && x.y2 == y.y2;
  });
}

// The output a window shows on: the monitor whose active or special
// workspace holds it, if that workspace is showing.
static PHLMONITOR omarchyAmbientShowingOn(const PHLWINDOW &window) {
  if (!Desktop::View::validMapped(window) || window->isHidden() || !window->m_workspace)
    return nullptr;
  const auto home = window->m_workspace->m_monitor.lock();
  if (!home || (home->m_activeWorkspace != window->m_workspace && home->m_activeSpecialWorkspace != window->m_workspace))
    return nullptr;
  return home;
}

// Does the window's Wayland surface itself paint solid pixels across its
// interior (ignoring Hyprland's rounded corners, which our inset excludes,
// and Hyprland's window-level opacity rules)?
static bool omarchyAmbientSurfaceOpaque(const PHLWINDOW &window) {
  if (window->presentation().opaque())
    return true;
  const auto wl = window->wlSurface();
  const auto res = wl ? wl->resource() : nullptr;
  if (!res)
    return false;
  if (res->m_current.buffer && res->m_current.buffer->m_opaque)
    return true;
  const auto sz = res->m_current.size;
  if (sz.x > 0 && sz.y > 0 && !res->m_current.opaque.empty()) {
    CRegion full{CBox{0, 0, sz.x, sz.y}};
    full.subtract(res->m_current.opaque);
    if (full.empty())
      return true;
  }
  return false;
}

// Where a window certainly hides what is under it, or nothing. Only an
// opaque window that sits still counts, shrunk at each edge so its corners,
// border, shadow and the first frame of a move never uncover stale pixels.
static std::optional<CBox> omarchyAmbientOccluder(const PHLWINDOW &window) {
  using namespace Desktop::View;
  auto &presentation = window->presentation();
  const bool seeThrough = g_pOmarchyAmbient->seeThrough->value();
  const auto occludePct = std::clamp<Config::INTEGER>(g_pOmarchyAmbient->occludeOpacity->value(), 0, 100);
  // presentation.opaque() returns false whenever decoration:rounding > 0 (the
  // corners are transparent, which our inset below already excludes) or when a
  // window rule sets 96-98.5% opacity. Checking the surface's buffer/opaque
  // region keeps genuinely RGBA-transparent clients (e.g. transparent
  // terminals or EGL surfaces with alpha) live while letting solid rounded
  // windows occlude.
  if (!omarchyAmbientSurfaceOpaque(window))
    return std::nullopt;
  // Also require both current and target opacity to stay solid (do not cull a
  // window that is glassy or currently fading out).
  const float minAlpha = !seeThrough && occludePct < 100 ? float(occludePct) / 100.F - 0.0001F : 0.9999F;
  if (presentation.alphaTotal() < minAlpha || presentation.alphaTotalGoal() < minAlpha)
    return std::nullopt;
  if (presentation.animatingIn() || presentation.movingFromMonitor() || presentation.floatingOffset() != Vector2D{})
    return std::nullopt;
  // Wobbly windows, tilts and other plugin transforms draw outside the box.
  if (window->effects().hasActiveTransformers())
    return std::nullopt;
  // A workspace sliding or fading in draws its windows away from their boxes.
  const auto &workspace = window->m_workspace;
  if (workspace->m_renderOffset->isBeingAnimated() || workspace->m_renderOffset->value() != Vector2D{} || workspace->m_alpha->value() != 1.F)
    return std::nullopt;
  // The window under the pointer's drag moves before its box does.
  if (g_layoutManager) {
    if (const auto target = g_layoutManager->dragController()->target(); target && target->window() == window)
      return std::nullopt;
  }

  // Where it is now and where it is headed: only what both cover is hidden
  // for the whole of an animation.
  auto box = window->geometricBox(IGeometric::GEOMETRIC_CURRENT).intersection(window->geometricBox(IGeometric::GEOMETRIC_GOAL));
  const double inset = std::max<double>(presentation.rounding(), OMARCHY_AMBIENT_OCCLUDER_INSET);
  box = CBox{box.x + inset, box.y + inset, box.w - 2 * inset, box.h - 2 * inset};
  if (box.w <= 0 || box.h <= 0)
    return std::nullopt;
  return box;
}

// Is the pointer over a window that shows on the output, border included?
static bool omarchyAmbientCursorOverWindow(const PHLMONITOR &monitor, const Vector2D &pointer) {
  for (const auto &window : Desktop::windowState()->windows()) {
    if (omarchyAmbientShowingOn(window) != monitor)
      continue;
    auto box = window->geometricBox(Desktop::View::IGeometric::GEOMETRIC_CURRENT);
    box.expand(window->presentation().borderSize());
    if (box.containsPoint(pointer))
      return true;
  }
  return false;
}

static Vector2D omarchyAmbientPointer() {
  return g_pInputManager ? g_pInputManager->getMouseCoordsInternal() : Vector2D{-1e9, -1e9};
}

static SOmarchyAmbientView omarchyAmbientLook(const PHLMONITOR &monitor, std::optional<Vector2D> pointer = std::nullopt) {
  SOmarchyAmbientView view;
  view.output = monitor->logicalBox();

  if (g_pSessionLockManager && g_pSessionLockManager->isSessionLocked()) {
    view.state = eOmarchyAmbientState::LOCKED;
    return view;
  }
  const double outputArea = view.output.w * view.output.h;
  if (!monitor->m_enabled || !monitor->m_dpmsStatus || outputArea <= 0) {
    view.state = eOmarchyAmbientState::OFF;
    return view;
  }

  view.bare = CRegion{view.output};
  view.unoccluded = CRegion{view.output};
  const bool seeThrough = g_pOmarchyAmbient->seeThrough->value();

  for (const auto &window : Desktop::windowState()->windows()) {
    const auto home = omarchyAmbientShowingOn(window);
    if (!home)
      continue;

    // Windows on a workspace that is showing, where they are headed rather
    // than where an animation has them now, so a window sliding in counts at
    // once.
    if (!view.bare.empty() && !(seeThrough && !window->presentation().opaque())) {
      auto box = window->geometricBox(Desktop::View::IGeometric::GEOMETRIC_GOAL);
      box.expand(window->presentation().borderSize());
      view.bare.subtract(CRegion{box});
    }

    if (home != monitor)
      continue;

    if (const auto occluder = omarchyAmbientOccluder(window))
      view.unoccluded.subtract(CRegion{*occluder});
  }
  view.cursorOverWindow = omarchyAmbientCursorOverWindow(monitor, pointer.value_or(omarchyAmbientPointer()));

  // Bars and panels above the windows hide the background too. A layer that
  // spans the whole output is a launcher or a picker that dims what is under
  // it, not something that hides it. Neither counts as an opaque occluder:
  // a translucent bar keeps its blur live.
  for (uint32_t level = OMARCHY_AMBIENT_LAYER_TOP; level < monitor->m_layerSurfaceLayers.size() && !view.bare.empty(); level++) {
    for (const auto &ref : monitor->m_layerSurfaceLayers[level]) {
      const auto layer = ref.lock();
      if (!layer || !layer->mapped() || layer->m_namespace.starts_with("omarchy-ambient"))
        continue;
      if (layer->m_geometry.w >= view.output.w && layer->m_geometry.h >= view.output.h)
        continue;
      view.bare.subtract(CRegion{layer->m_geometry});
    }
  }

  view.bare.intersect(view.output);
  view.unoccluded.intersect(view.output);
  view.visible = omarchyAmbientArea(view.bare) * 100.0 / outputArea;
  const auto threshold = std::max<Config::INTEGER>(0, g_pOmarchyAmbient->minVisible->value());
  const bool shows = threshold == 0 ? view.visible > 0 : view.visible >= double(threshold);
  view.state = shows ? eOmarchyAmbientState::VISIBLE : eOmarchyAmbientState::COVERED;
  return view;
}

// Is there anything on the output that blurs what is under it? Only then is
// the blur behind it worth recomputing when the background changes. Windows
// already counted as solid occluders do not drive live blur.
static bool omarchyAmbientBlurSeen(const PHLMONITOR &monitor) {
  for (const auto &window : Desktop::windowState()->windows()) {
    if (omarchyAmbientShowingOn(window) == monitor && window->shouldBlur() && !omarchyAmbientOccluder(window))
      return true;
  }
  for (uint32_t level = 0; level < monitor->m_layerSurfaceLayers.size(); level++) {
    for (const auto &ref : monitor->m_layerSurfaceLayers[level]) {
      const auto layer = ref.lock();
      if (layer && layer->mapped() && !layer->m_namespace.starts_with("omarchy-ambient") && layer->shouldBlur())
        return true;
    }
  }
  return false;
}

static void omarchyAmbientArmIn(const SP<CEventLoopTimer> &timer, OmarchyAmbientClock::duration delay) {
  delay = std::max<OmarchyAmbientClock::duration>(delay, std::chrono::milliseconds(1));
  timer->updateTimeout(std::chrono::duration_cast<std::chrono::nanoseconds>(delay));
}

// ambient_rects: what no opaque window hides and whether the pointer is over
// a window. Growth goes out at once, so a client can repaint what was just
// uncovered on the next frame; shrinking waits out a short debounce, so an
// animation does not flood socket2.
static void omarchyAmbientReportRects(const PHLMONITOR &monitor, const SOmarchyAmbientView &view) {
  auto &g = *g_pOmarchyAmbient;
  const auto now = OmarchyAmbientClock::now();
  auto [it, fresh] = g.rectsReported.try_emplace(monitor->m_name);
  auto &sent = it->second;
  const bool same = !fresh && sent.cursorOverWindow == view.cursorOverWindow && omarchyAmbientSameRegion(sent.unoccluded, view.unoccluded);
  if (same) {
    sent.pending = false;
    return;
  }
  const bool grew = fresh || (sent.cursorOverWindow && !view.cursorOverWindow) || !view.unoccluded.copy().subtract(sent.unoccluded).empty();
  if (grew || (sent.pending && now >= sent.due)) {
    sent.unoccluded = view.unoccluded;
    sent.cursorOverWindow = view.cursorOverWindow;
    sent.pending = false;
    IPC::Socket2::sock()->postEvent({"ambient_rects", monitor->m_name});
    return;
  }
  if (!sent.pending) {
    sent.pending = true;
    sent.due = now + OMARCHY_AMBIENT_RECTS_DEBOUNCE;
    if (!g.rectsTimer->armed())
      omarchyAmbientArmIn(g.rectsTimer, OMARCHY_AMBIENT_RECTS_DEBOUNCE);
  }
}

static void omarchyAmbientReport(const PHLMONITOR &monitor, std::optional<Vector2D> pointer = std::nullopt) {
  if (!monitor || !g_pOmarchyAmbient)
    return;
  auto &g = *g_pOmarchyAmbient;
  if (!omarchyAmbientWatched(monitor)) {
    g.reported.erase(monitor->m_name);
    g.rectsReported.erase(monitor->m_name);
    return;
  }
  const auto view = omarchyAmbientLook(monitor, pointer);
  const auto it = g.reported.find(monitor->m_name);
  if (it == g.reported.end() || it->second != view.state) {
    g.reported[monitor->m_name] = view.state;
    IPC::Socket2::sock()->postEvent({"ambient", std::format("{},{}", monitor->m_name, omarchyAmbientStateName(view.state))});
  }
  omarchyAmbientReportRects(monitor, view);
}

static void omarchyAmbientReportAll() {
  for (const auto &monitor : State::monitorState()->monitors())
    omarchyAmbientReport(monitor);
}

static std::string omarchyAmbientJsonString(const std::string &text) {
  std::string out = "\"";
  for (const char c : text) {
    if (c == '"' || c == '\\')
      out += '\\';
    if (static_cast<unsigned char>(c) < 0x20)
      continue;
    out += c;
  }
  return out + "\"";
}

// [[x, y, w, h], ...] relative to the output's top left corner.
static std::string omarchyAmbientJsonRects(const CRegion &region, const CBox &output) {
  std::string out = "[";
  const long ox = std::lround(output.x), oy = std::lround(output.y);
  bool first = true;
  for (const auto &rect : region.getRects()) {
    out += std::format("{}[{},{},{},{}]", first ? "" : ",", rect.x1 - ox, rect.y1 - oy, rect.x2 - rect.x1, rect.y2 - rect.y1);
    first = false;
  }
  return out + "]";
}

static IPC::Socket1::SResponse omarchyAmbientCommand(const IPC::Socket1::SRequest &request) {
  std::string out;
  const bool json = request.format == IPC::Socket1::FORMAT_JSON;
  if (json)
    out += "[";
  bool first = true;
  for (const auto &monitor : State::monitorState()->monitors()) {
    const auto view = omarchyAmbientLook(monitor);
    const auto name = omarchyAmbientStateName(view.state);
    if (json) {
      out += std::format("{}{{\"name\":{},\"state\":\"{}\",\"visible\":{:.2f},\"ambient\":{},\"output_box\":[{},{},{},{}],\"visible_rects\":{},"
                         "\"opaque_visible_rects\":{},\"cursor_over_window\":{}}}",
                         first ? "" : ",", omarchyAmbientJsonString(monitor->m_name), name, view.visible, omarchyAmbientWatched(monitor),
                         std::lround(view.output.x), std::lround(view.output.y), std::lround(view.output.w), std::lround(view.output.h),
                         omarchyAmbientJsonRects(view.bare, view.output), omarchyAmbientJsonRects(view.unoccluded, view.output), view.cursorOverWindow);
    } else {
      out += std::format("{} {} {:.2f}\n", monitor->m_name, name, view.visible);
    }
    first = false;
  }
  if (json)
    out += "]";
  return {out};
}

// Before Hyprland handles a commit of an Ambient background. When the commit
// changes nothing about the layer itself, the damage Hyprland is about to add
// is clipped to what no opaque window hides: the commit's own damage is cut
// down to that, and the whole-surface damage CLayerSurface::onCommit adds
// for its geometry is skipped (onCommit sets the geometry's size again from
// the surface right after, so it ends where it started).
static void omarchyAmbientBeforeCommit(SOmarchyAmbientLayerHook &hook) {
  auto &g = *g_pOmarchyAmbient;
  g.commit = {};
  const auto layer = hook.layer.lock();
  if (!omarchyAmbientBackground(layer))
    return;
  if (!hook.primed) {
    hook.primed = true;
    return;
  }
  const auto resource = layer->m_layerSurface.lock();
  const auto surface = resource ? resource->m_surface.lock() : nullptr;
  const auto monitor = layer->m_monitor.lock();
  // A commit that changes the layer's size, anchor, margin, layer or
  // keyboard mode is Hyprland's alone.
  if (!resource || !surface || !monitor || resource->m_current.committed != 0)
    return;

  g.commit.active = true;
  g.commit.layer = layer;
  g.commit.monitor = monitor;
  g.commit.blurWasDirty = monitor->m_blurFBDirty;

  if (!g.clipDamage->value())
    return;
  // The size onCommit will give the layer; anything else is a resize.
  const auto &current = surface->m_current;
  const Vector2D size = current.scale == 1 && monitor->m_scale != 1.F && current.viewport.hasDestination ? current.viewport.destination : current.size;
  if (size != layer->m_geometry.size() || layer->m_geometry.w <= 0 || layer->m_geometry.h <= 0)
    return;
  const auto wlSurface = layer->wlSurface();
  if (!wlSurface || wlSurface->resource() != surface)
    return;

  const auto view = omarchyAmbientLook(monitor);
  // An output that is off draws nothing; it gets Hyprland's damage as usual,
  // ready for when it comes back on.
  if (view.state == eOmarchyAmbientState::OFF)
    return;
  g.commit.clip = view.unoccluded.copy().intersect(CRegion{layer->m_geometry});
  g.commit.geometry = layer->m_geometry;
  g.commit.clipped = true;

  // A dmabuf keeps its damage until Hyprland takes it, so it is taken here
  // and put back clipped. An SHM buffer was uploaded already, and its damage
  // is left alone.
  if (surface->m_current.buffer && !surface->m_current.buffer->isSynchronous()) {
    CRegion damage = wlSurface->computeDamage(wlSurface->getSurfaceBoxGlobal());
    g.commit.surfaceDamage = !damage.empty();
    damage.intersect(g.commit.clip.copy().translate(-layer->m_geometry.pos()));
    surface->m_current.damage = damage;
    surface->m_current.bufferDamage.clear();
  } else {
    g.commit.surfaceDamage = !surface->m_current.damage.empty() || !surface->m_current.bufferDamage.empty();
  }

  layer->m_geometry.w = 0;
  layer->m_geometry.h = 0;
}

// How long a background waits between two blur recomputes; none for 0.
static std::optional<OmarchyAmbientClock::duration> omarchyAmbientBlurInterval() {
  const auto fps = g_pOmarchyAmbient->blurFps->value();
  if (fps <= 0)
    return std::nullopt;
  return std::chrono::duration_cast<OmarchyAmbientClock::duration>(std::chrono::duration<double>(1.0 / double(fps)));
}

// The background recomputes the blur behind translucent surfaces at most
// blur_fps times a second, and not at all while nothing translucent shows it.
static void omarchyAmbientThrottleBlur(const PHLMONITOR &monitor, bool wasDirty) {
  auto &g = *g_pOmarchyAmbient;
  const auto interval = omarchyAmbientBlurInterval();
  if (!interval || wasDirty || !monitor->m_blurFBDirty)
    return;
  const auto now = OmarchyAmbientClock::now();
  auto &blur = g.blur[monitor->m_name];
  blur.lastCommit = now;
  if (!omarchyAmbientBlurSeen(monitor)) {
    monitor->m_blurFBDirty = false;
    blur.unseen = true;
    return;
  }
  if (now - blur.last < *interval) {
    monitor->m_blurFBDirty = false;
    blur.owed = true;
    if (!g.blurTimer->armed())
      omarchyAmbientArmIn(g.blurTimer, blur.last + *interval - now + OMARCHY_AMBIENT_BLUR_SETTLE);
    return;
  }
  blur.last = now;
  blur.owed = false;
}

// After Hyprland handled the commit.
static void omarchyAmbientAfterCommit(SOmarchyAmbientLayerHook &hook) {
  auto &g = *g_pOmarchyAmbient;
  const auto commit = std::move(g.commit);
  g.commit = {};
  const auto layer = hook.layer.lock();
  if (!commit.active || !layer || commit.layer != layer)
    return;

  if (commit.clipped) {
    // onCommit set the size again from the surface; if it ever stops doing
    // so, the layer keeps the geometry it had.
    if (layer->m_geometry.w <= 0 && layer->m_geometry.h <= 0)
      layer->m_geometry = commit.geometry;
    // A new buffer that came with no damage: Hyprland would have damaged the
    // whole surface for it.
    const auto resource = layer->m_layerSurface.lock();
    const auto surface = resource ? resource->m_surface.lock() : nullptr;
    if (!commit.surfaceDamage && surface && surface->m_current.updated.bits.buffer && !commit.clip.empty())
      g_pHyprRenderer->damageRegion(commit.clip);
  }

  if (const auto monitor = commit.monitor.lock())
    omarchyAmbientThrottleBlur(monitor, commit.blurWasDirty);
}

static void omarchyAmbientBlurTick(SP<CEventLoopTimer> self, void *) {
  auto &g = *g_pOmarchyAmbient;
  const auto now = OmarchyAmbientClock::now();
  const auto interval = omarchyAmbientBlurInterval();
  std::optional<OmarchyAmbientClock::duration> next;
  for (const auto &monitor : State::monitorState()->monitors()) {
    const auto it = g.blur.find(monitor->m_name);
    if (it == g.blur.end() || !it->second.owed)
      continue;
    auto &blur = it->second;
    // Commits still coming will recompute it themselves once it is due; the
    // timer looks again just after that.
    if (interval && now - blur.lastCommit < OMARCHY_AMBIENT_BLUR_SETTLE) {
      const auto wait = std::max<OmarchyAmbientClock::duration>(OMARCHY_AMBIENT_BLUR_SETTLE - (now - blur.lastCommit),
                                                                blur.last + *interval + OMARCHY_AMBIENT_BLUR_SETTLE - now);
      next = next ? std::min(*next, wait) : wait;
      continue;
    }
    blur.owed = false;
    blur.last = now;
    if (!monitor->m_blurFBDirty) {
      monitor->m_blurFBDirty = true;
      g_pHyprRenderer->damageMonitor(monitor);
    }
  }
  if (next)
    omarchyAmbientArmIn(self, *next);
}

// Something translucent showed up where the blur was held back for having
// nobody to show it to.
static void omarchyAmbientBlurCatchUp(const PHLMONITOR &monitor) {
  const auto it = g_pOmarchyAmbient->blur.find(monitor->m_name);
  if (it == g_pOmarchyAmbient->blur.end() || !it->second.unseen || !omarchyAmbientBlurSeen(monitor))
    return;
  it->second.unseen = false;
  it->second.last = OmarchyAmbientClock::now();
  monitor->m_blurFBDirty = true;
}

// Hyprutils signals call their listeners in the order they were added, and
// CLayerSurface adds its commit listener when the layer is created. Moving
// ours to the front makes it run right before onCommit.
struct SOmarchyAmbientSignalAccess : Hyprutils::Signal::CSignalBase {
  static bool runFirst(CSignalBase &signal, const CHyprSignalListener &listener) {
    auto &all = signal.*(&SOmarchyAmbientSignalAccess::m_vListeners);
    const auto it = std::ranges::find_if(all, [&](const auto &ref) { return !ref.expired() && ref.lock() == listener; });
    if (it == all.end())
      return false;
    std::rotate(all.begin(), it, it + 1);
    return true;
  }
};

static void omarchyAmbientHookLayer(const PHLLS &layer) {
  auto &g = *g_pOmarchyAmbient;
  std::erase_if(g.layerHooks, [](const auto &hook) { return hook.layer.expired() || hook.resource.expired(); });
  if (!layer || !omarchyAmbientNamespace(layer->m_namespace))
    return;
  const auto resource = layer->m_layerSurface.lock();
  if (!resource)
    return;
  for (auto &hook : g.layerHooks) {
    if (hook.layer == layer && hook.resource == resource) {
      hook.primed = false;
      return;
    }
  }

  auto &hook = g.layerHooks.emplace_back();
  hook.layer = layer;
  hook.resource = resource;
  // The vector may move its elements; the listeners find their hook by layer.
  const auto find = [ref = PHLLSREF{layer}]() -> SOmarchyAmbientLayerHook * {
    if (!g_pOmarchyAmbient)
      return nullptr;
    for (auto &hook : g_pOmarchyAmbient->layerHooks) {
      if (hook.layer == ref)
        return &hook;
    }
    return nullptr;
  };
  hook.before = resource->m_events.commit.listen([find] {
    if (const auto hook = find())
      omarchyAmbientBeforeCommit(*hook);
  });
  hook.after = resource->m_events.commit.listen([find] {
    if (const auto hook = find())
      omarchyAmbientAfterCommit(*hook);
  });
  if (!SOmarchyAmbientSignalAccess::runFirst(resource->m_events.commit, hook.before)) {
    // Without the first place there is no telling the commit apart; the
    // background then commits the way Hyprland does it.
    hook.before.reset();
    hook.after.reset();
  }
}

static void omarchyAmbientHookAll() {
  for (const auto &monitor : State::monitorState()->monitors()) {
    for (const auto &level : monitor->m_layerSurfaceLayers) {
      for (const auto &ref : level)
        omarchyAmbientHookLayer(ref.lock());
    }
  }
}

static void omarchyAmbientTick(SP<CEventLoopTimer> self, void *) {
  omarchyAmbientReportAll();
  if (!g_pOmarchyAmbient->reported.empty())
    self->updateTimeout(OMARCHY_AMBIENT_RECHECK);
}

static void omarchyAmbientRectsTick(SP<CEventLoopTimer> self, void *) {
  auto &g = *g_pOmarchyAmbient;
  const auto now = OmarchyAmbientClock::now();
  std::optional<OmarchyAmbientClock::duration> next;
  for (const auto &monitor : State::monitorState()->monitors()) {
    const auto it = g.rectsReported.find(monitor->m_name);
    if (it == g.rectsReported.end() || !it->second.pending)
      continue;
    if (now < it->second.due) {
      const auto wait = it->second.due - now;
      next = next ? std::min(*next, wait) : wait;
      continue;
    }
    omarchyAmbientReport(monitor);
  }
  if (next)
    omarchyAmbientArmIn(self, *next);
}

// The timer runs only while some output has an Ambient background.
static void omarchyAmbientArm() {
  if (!g_pOmarchyAmbient->timer->armed())
    g_pOmarchyAmbient->timer->updateTimeout(OMARCHY_AMBIENT_RECHECK);
}

static void omarchyAmbientLayerChanged(const PHLLS &layer, bool opened) {
  if (!layer || !layer->m_namespace.starts_with("omarchy-ambient-"))
    return;
  if (opened)
    omarchyAmbientHookLayer(layer);
  omarchyAmbientReportAll();
  if (!g_pOmarchyAmbient->reported.empty())
    omarchyAmbientArm();
}

static void omarchyAmbientRemoveTimer(SP<CEventLoopTimer> &timer) {
  if (!timer)
    return;
  timer->cancel();
  g_pEventLoopManager->removeTimer(timer);
  timer.reset();
}

APICALL EXPORT PLUGIN_DESCRIPTION_INFO PLUGIN_INIT(HANDLE handle) {
  const std::string HASH = __hyprland_api_get_hash();
  const std::string CLIENT_HASH = __hyprland_api_get_client_hash();
  if (HASH != CLIENT_HASH) {
    HyprlandAPI::addNotification(handle, "[ambient] Built for another Hyprland; rebuild omarchy-hyprland-ambient", CHyprColor{1.0, 0.2, 0.2, 1.0}, 5000);
    throw std::runtime_error("[ambient] Version mismatch");
  }

  g_pOmarchyAmbient = makeUnique<SOmarchyAmbientGlobal>();
  auto &g = *g_pOmarchyAmbient;
  g.handle = handle;

  g.minVisible = makeShared<Config::Values::CIntValue>("plugin:ambient:min_visible", "Percent of an output the background must show on to keep running", 5,
                                                       Config::Values::SIntValueOptions{.min = 0, .max = 100});
  g.seeThrough = makeShared<Config::Values::CBoolValue>("plugin:ambient:see_through", "Translucent windows leave the background showing", false);
  g.clipDamage = makeShared<Config::Values::CBoolValue>("plugin:ambient:clip_damage", "Redraw an Ambient background only where no opaque window hides it", true);
  g.blurFps = makeShared<Config::Values::CIntValue>("plugin:ambient:blur_fps", "Times a second an Ambient background may recompute the blur behind translucent surfaces (0: every frame)", 15,
                                                    Config::Values::SIntValueOptions{.min = 0, .max = 240});
  g.occludeOpacity = makeShared<Config::Values::CIntValue>("plugin:ambient:occlude_opacity", "Minimum window opacity percent that hides the background behind it (100: strictly opaque surfaces only)", 95,
                                                           Config::Values::SIntValueOptions{.min = 0, .max = 100});
  HyprlandAPI::addConfigValueV2(handle, g.minVisible);
  HyprlandAPI::addConfigValueV2(handle, g.seeThrough);
  HyprlandAPI::addConfigValueV2(handle, g.clipDamage);
  HyprlandAPI::addConfigValueV2(handle, g.blurFps);
  HyprlandAPI::addConfigValueV2(handle, g.occludeOpacity);

  g.command = HyprlandAPI::registerHyprCtlCommand(handle, IPC::Socket1::SCommand{.name = "ambient", .match = IPC::Socket1::COMMAND_MATCH_EXACT, .handler = omarchyAmbientCommand});

  g.timer = makeShared<CEventLoopTimer>(std::nullopt, omarchyAmbientTick, nullptr);
  g.rectsTimer = makeShared<CEventLoopTimer>(std::nullopt, omarchyAmbientRectsTick, nullptr);
  g.blurTimer = makeShared<CEventLoopTimer>(std::nullopt, omarchyAmbientBlurTick, nullptr);
  g_pEventLoopManager->addTimer(g.timer);
  g_pEventLoopManager->addTimer(g.rectsTimer);
  g_pEventLoopManager->addTimer(g.blurTimer);

  auto &events = Event::bus()->m_events;
  // Before each frame of an output with an Ambient background: anything that
  // moves on screen draws a frame there first.
  g.listeners.push_back(events.render.pre.listen([](PHLMONITOR monitor) {
    if (!monitor)
      return;
    omarchyAmbientReport(monitor);
    omarchyAmbientBlurCatchUp(monitor);
  }));
  // A hardware cursor moves without drawing a frame. Only the pointer
  // entering or leaving a window is looked into, and not again while a
  // change waits out its debounce.
  g.listeners.push_back(events.input.mouse.move.listen([](Vector2D pointer, Event::SCallbackInfo &) {
    auto &g = *g_pOmarchyAmbient;
    if (g.rectsReported.empty())
      return;
    for (const auto &monitor : State::monitorState()->monitors()) {
      const auto it = g.rectsReported.find(monitor->m_name);
      if (it != g.rectsReported.end() && !it->second.pending && omarchyAmbientCursorOverWindow(monitor, pointer) != it->second.cursorOverWindow)
        omarchyAmbientReport(monitor, pointer);
    }
  }));
  g.listeners.push_back(events.layer.opened.listen([](PHLLS layer) { omarchyAmbientLayerChanged(layer, true); }));
  g.listeners.push_back(events.layer.closed.listen([](PHLLS layer) { omarchyAmbientLayerChanged(layer, false); }));
  g.listeners.push_back(events.monitor.removed.listen([](PHLMONITOR monitor) {
    if (!monitor)
      return;
    g_pOmarchyAmbient->reported.erase(monitor->m_name);
    g_pOmarchyAmbient->rectsReported.erase(monitor->m_name);
    g_pOmarchyAmbient->blur.erase(monitor->m_name);
  }));
  g.listeners.push_back(events.config.reloaded.listen([] { omarchyAmbientReportAll(); }));

  omarchyAmbientHookAll();
  omarchyAmbientReportAll();
  if (!g.reported.empty())
    omarchyAmbientArm();

  return {"ambient", "Tells Omarchy Ambient where its live background can be seen", "Omarchy Ambient", "0.1.0"};
}

APICALL EXPORT void PLUGIN_EXIT() {
  if (!g_pOmarchyAmbient)
    return;
  auto &g = *g_pOmarchyAmbient;
  g.listeners.clear();
  g.layerHooks.clear();
  omarchyAmbientRemoveTimer(g.timer);
  omarchyAmbientRemoveTimer(g.rectsTimer);
  omarchyAmbientRemoveTimer(g.blurTimer);
  if (g.command)
    HyprlandAPI::unregisterHyprCtlCommand(g.handle, g.command);
  g_pOmarchyAmbient.reset();
}
