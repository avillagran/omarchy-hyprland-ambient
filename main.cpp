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
// the backgrounds it knows by name (Ambient's omarchy-ambient and
// omarchy-ambient-<source>, and OWE's owe-background, on the background or
// bottom layer only) the plugin brackets that commit: the damage is
// clipped to what no opaque window hides (clip_damage) and the blur is
// recomputed at most blur_fps times a second, and only when what the frame
// changed lands where a surface reads the precomputed blur. Hyprland's commit
// handling itself runs untouched.
//
// The work is a walk over the windows, done before a frame is drawn on an
// output that has an Ambient background, on each commit of that background,
// and once a second for what draws no frame (an output turning off). The
// rectangle work behind it runs only when a window, bar or setting moved.
// Outputs without one cost nothing.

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
#include <hyprland/src/config/ConfigValue.hpp>
#include <hyprland/src/config/values/types/BoolValue.hpp>
#include <hyprland/src/config/values/types/IntValue.hpp>
#include <hyprland/src/desktop/rule/layerRule/LayerRuleApplicator.hpp>
#include <hyprland/src/desktop/rule/windowRule/WindowRuleApplicator.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <string_view>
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
  CRegion blur;         // where a surface reads Hyprland's precomputed blur
  CRegion blurReach;    // blur grown by twice Hyprland's blur radius
  bool cursorOverWindow = false;
  uint64_t version = 0; // changes whenever the regions do
};

// The boxes a view is made of. The same scene always gives the same regions,
// so a look redoes the rectangle work only when the scene changed: a commit
// and the frame right after it share it, and so does a still desktop.
struct SOmarchyAmbientScene {
  eOmarchyAmbientState mode = eOmarchyAmbientState::COVERED; // LOCKED, OFF, or COVERED for live
  CBox output;
  double scale = 1.0;
  int blurRadius = 0;          // how far Hyprland's blur carries a change, 0 with nothing reading it
  std::vector<CBox> cuts;      // windows and bars over the background
  std::vector<CBox> occluders; // opaque windows
  std::vector<CBox> blurs;     // surfaces that read the precomputed blur
};

struct SOmarchyAmbientLookCache {
  SOmarchyAmbientScene scene; // what view was made from
  SOmarchyAmbientScene next;  // scratch for the next look
  SOmarchyAmbientView view;
  std::vector<CBox> windowBoxes; // current boxes (with border) for O(1)/fast mouse.move checks
  std::optional<CBox> lastHitWindow;
  bool valid = false;
};

// The last ambient_rects state sent for an output, and a pending one that
// only shrank and waits out the debounce.
struct SOmarchyAmbientRectsReport {
  CRegion unoccluded;
  uint64_t version = 0;
  bool cursorOverWindow = false;
  bool pending = false;
  OmarchyAmbientClock::time_point due;
};

// When the background last let the blur behind translucent surfaces be
// recomputed on an output, and what it changed since that the blur has not
// seen. Regions are global logical.
struct SOmarchyAmbientBlurState {
  OmarchyAmbientClock::time_point last;
  OmarchyAmbientClock::time_point lastCommit; // last commit that reached the blur
  bool owed = false; // held back by blur_fps; recompute once commits stop
  CRegion stale;     // changed where nothing read the blur, or under blur_fps
  CRegion reach;     // where a change showed in the blur, at the last look
  uint64_t reachVersion = 0;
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
  bool synchronous = false; // an SHM buffer, its damage left alone
  CBox geometry;
  CRegion clip;              // global logical
  bool surfaceDamage = true; // the commit carried damage of its own
  CRegion damage;            // dmabuf: the damage it declared, global logical
  CRegion kept;              // dmabuf: what of it the clip kept, global logical
  // The look the commit was clipped by: its version and the pointer, never
  // its regions. The blur throttle reads the reach from the look's cache, by
  // output, and only when this version is not the one it last saw.
  bool reachKnown = false;
  uint64_t reachVersion = 0;
  bool cursorOverWindow = false;
};

struct SOmarchyAmbientGlobal {
  HANDLE handle = nullptr;
  SP<Config::Values::CIntValue> minVisible;
  SP<Config::Values::CBoolValue> seeThrough;
  SP<Config::Values::CBoolValue> clipDamage;
  SP<Config::Values::CIntValue> blurFps;
  SP<Config::Values::CIntValue> blurFpsRest;
  SP<Config::Values::CIntValue> occludeOpacity;
  // Hyprland's own: which surfaces read the precomputed blur.
  CConfigValue<Config::INTEGER> blurXray{"decoration:blur:xray"};
  CConfigValue<Config::INTEGER> blurNewOptimizations{"decoration:blur:new_optimizations"};
  SP<IPC::Socket1::SCommand> command;
  SP<CEventLoopTimer> timer;      // once a second while a background exists
  SP<CEventLoopTimer> rectsTimer; // ambient_rects debounce
  SP<CEventLoopTimer> blurTimer;  // blur owed after commits stop
  // The last state sent for each output that has an Ambient background.
  std::unordered_map<std::string, eOmarchyAmbientState> reported;
  std::unordered_map<std::string, SOmarchyAmbientRectsReport> rectsReported;
  std::unordered_map<std::string, SOmarchyAmbientBlurState> blur;
  std::unordered_map<std::string, SOmarchyAmbientLookCache> looks;
  uint64_t lookVersion = 0;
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

// OWE's renderer (owe-render) names its video background, and nothing else.
static constexpr std::string_view OMARCHY_AMBIENT_OWE_NAMESPACE = "owe-background";

// Any surface of Ambient's, on whatever layer: omarchy-ambient-<source>, or
// the bare omarchy-ambient of a scene started without a source name.
static bool omarchyAmbientOwn(const std::string &name) {
  return name == "omarchy-ambient" || name.starts_with("omarchy-ambient-");
}

// The names a background goes by: Ambient's own, the selector's previews
// aside, and OWE's. The name alone makes no background; the layer does, since
// Ambient's screensavers and previews carry the same names above the windows.
static bool omarchyAmbientNamespace(const std::string &name) {
  if (name == OMARCHY_AMBIENT_OWE_NAMESPACE)
    return true;
  return omarchyAmbientOwn(name) && !name.starts_with("omarchy-ambient-selector");
}

// A background sits under the windows, on the background layer (OWE) or the
// bottom one (Ambient); the top and overlay layers never count.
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

// A region's rectangles where pixman keeps them. CRegion::getRects() copies
// them into a vector, one heap allocation a call, and the look asks for every
// window and bar on every frame.
static std::span<const pixman_box32_t> omarchyAmbientRects(const CRegion &region) {
  int count = 0;
  const auto *rects = pixman_region32_rectangles(region.pixman(), &count);
  return {rects, rects && count > 0 ? size_t(count) : 0};
}

static double omarchyAmbientArea(const CRegion &region) {
  double area = 0;
  for (const auto &rect : omarchyAmbientRects(region))
    area += double(rect.x2 - rect.x1) * double(rect.y2 - rect.y1);
  return area;
}

static bool omarchyAmbientSameRegion(const CRegion &a, const CRegion &b) { return pixman_region32_equal(a.pixman(), b.pixman()); }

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
  const auto &current = res->m_current;
  if (current.buffer && current.buffer->m_opaque)
    return true;
  // Its opaque region covering the whole surface, however many rectangles it
  // is made of: asked of pixman in place, with no region built for the answer.
  const pixman_box32_t whole{0, 0, int32_t(current.size.x), int32_t(current.size.y)};
  if (whole.x2 <= 0 || whole.y2 <= 0)
    return false;
  return pixman_region32_contains_rectangle(current.opaque.pixman(), &whole) == PIXMAN_REGION_IN;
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
// Uses cached window boxes from the last look (with a 1-box last-hit fast path)
// so 1000 Hz pointer motion never walks every Hyprland window.
static bool omarchyAmbientCursorOverWindow(const PHLMONITOR &monitor, const Vector2D &pointer) {
  auto &g = *g_pOmarchyAmbient;
  if (const auto it = g.looks.find(monitor->m_name); it != g.looks.end() && it->second.valid) {
    auto &cache = it->second;
    if (cache.lastHitWindow && cache.lastHitWindow->containsPoint(pointer))
      return true;
    for (const auto &box : cache.windowBoxes) {
      if (box.containsPoint(pointer)) {
        cache.lastHitWindow = box;
        return true;
      }
    }
    cache.lastHitWindow.reset();
    return false;
  }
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

// Does the window read Hyprland's precomputed blur (new_optimizations, xray)?
// The same test as IHyprRenderer::shouldUseNewBlurOptimizations. Anything
// else that blurs does it live, each frame, from what is under it, and
// Hyprland already redraws that blur wherever the background's damage lands.
// When unsure, it counts as reading it.
static bool omarchyAmbientReadsBlur(const PHLWINDOW &window) {
  auto &g = *g_pOmarchyAmbient;
  auto &xray = window->m_ruleApplicator->xray();
  if (xray.hasValue() && !xray.valueOrDefault())
    return false;
  if (xray.valueOrDefault() || !g.blurXray.good() || *g.blurXray || !g.blurNewOptimizations.good())
    return true;
  return *g.blurNewOptimizations && !window->isFloating() && !window->onSpecialWorkspace();
}

// A layer reads it only with an xray layer rule.
static bool omarchyAmbientReadsBlur(const PHLLS &layer) { return layer->m_ruleApplicator->xray().valueOrDefault(); }

// Where a window reads the precomputed blur: its box where it is now and where
// it is headed, border included, or anywhere on the output while something
// draws it away from its box.
static void omarchyAmbientAddBlur(const PHLWINDOW &window, SOmarchyAmbientScene &scene) {
  using namespace Desktop::View;
  auto &presentation = window->presentation();
  const auto &workspace = window->m_workspace;
  if (window->effects().hasActiveTransformers() || presentation.movingFromMonitor() || presentation.floatingOffset() != Vector2D{} ||
      workspace->m_renderOffset->isBeingAnimated() || workspace->m_renderOffset->value() != Vector2D{}) {
    scene.blurs.push_back(scene.output);
    return;
  }
  const double border = presentation.borderSize();
  for (const auto which : {IGeometric::GEOMETRIC_CURRENT, IGeometric::GEOMETRIC_GOAL}) {
    auto box = window->geometricBox(which);
    box.expand(border);
    scene.blurs.push_back(box);
  }
}

static bool omarchyAmbientSameBox(const CBox &a, const CBox &b) { return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h; }

static bool omarchyAmbientSameBoxes(const std::vector<CBox> &a, const std::vector<CBox> &b) { return std::ranges::equal(a, b, omarchyAmbientSameBox); }

static bool omarchyAmbientSameScene(const SOmarchyAmbientScene &a, const SOmarchyAmbientScene &b) {
  return a.mode == b.mode && a.scale == b.scale && a.blurRadius == b.blurRadius && omarchyAmbientSameBox(a.output, b.output) &&
         omarchyAmbientSameBoxes(a.cuts, b.cuts) && omarchyAmbientSameBoxes(a.occluders, b.occluders) && omarchyAmbientSameBoxes(a.blurs, b.blurs);
}

// Where a change of the background shows in the precomputed blur: where it
// is read, grown by twice the blur's own reach, as Hyprland grows live blur.
// The reach is in pixels; the regions are logical.
static CRegion omarchyAmbientBlurReach(double scale, const CRegion &blur) {
  CRegion reach = blur.copy();
  if (reach.empty() || !g_pHyprRenderer)
    return reach;
  g_pHyprRenderer->expandBlurDamage(reach, float(2.0 / scale));
  reach.expand(2);
  return reach;
}

// How far that growth goes on an output of this scale, in logical pixels:
// Hyprland's own answer for one pixel, so decoration:blur:size and passes and
// whatever else its blur adds on top all count. It is part of the scene.
// hyprctl keyword decoration:blur:passes 3 moves no box and reloads no
// config, and the reach has to follow it on the very next look.
static int omarchyAmbientBlurRadius(double scale) {
  if (!g_pHyprRenderer)
    return 0;
  CRegion probe{CBox{0, 0, 1, 1}};
  g_pHyprRenderer->expandBlurDamage(probe, float(2.0 / scale));
  const auto *grown = pixman_region32_extents(probe.pixman());
  return grown->x2 - grown->x1;
}

// What the plugin sees of the output now. The boxes are gathered fresh on
// every look; the regions are rebuilt from them only when they differ from
// the last look's. The view lives until the output goes away and changes with
// the next look at the same output.
static const SOmarchyAmbientView &omarchyAmbientLook(const PHLMONITOR &monitor, std::optional<Vector2D> pointer = std::nullopt) {
  auto &g = *g_pOmarchyAmbient;
  auto &cache = g.looks[monitor->m_name];
  auto &scene = cache.next;
  scene.output = monitor->logicalBox();
  scene.scale = monitor->m_scale > 0 ? monitor->m_scale : 1.0;
  scene.cuts.clear();
  scene.occluders.clear();
  scene.blurs.clear();
  cache.windowBoxes.clear();
  cache.lastHitWindow.reset();
  const double outputArea = scene.output.w * scene.output.h;
  if (g_pSessionLockManager && g_pSessionLockManager->isSessionLocked())
    scene.mode = eOmarchyAmbientState::LOCKED;
  else if (!monitor->m_enabled || !monitor->m_dpmsStatus || outputArea <= 0)
    scene.mode = eOmarchyAmbientState::OFF;
  else
    scene.mode = eOmarchyAmbientState::COVERED;
  // scene may become the scratch below; what this look needs of it is kept.
  const auto mode = scene.mode;
  const bool live = mode == eOmarchyAmbientState::COVERED;

  const bool seeThrough = g.seeThrough->value();
  const auto at = pointer.value_or(omarchyAmbientPointer());
  bool cursorOverWindow = false;
  for (const auto &window : Desktop::windowState()->windows()) {
    const auto home = omarchyAmbientShowingOn(window);
    if (!home)
      continue;

    // Windows on a workspace that is showing, where they are headed rather
    // than where an animation has them now, so a window sliding in counts at
    // once.
    // Only boxes on the output go into the scene, so a window moving on
    // another output leaves this one's regions as they are.
    if (!(seeThrough && !window->presentation().opaque())) {
      auto box = window->geometricBox(Desktop::View::IGeometric::GEOMETRIC_GOAL);
      box.expand(window->presentation().borderSize());
      if (box.overlaps(scene.output))
        scene.cuts.push_back(box);
    }

    if (home != monitor)
      continue;

    {
      auto box = window->geometricBox(Desktop::View::IGeometric::GEOMETRIC_CURRENT);
      box.expand(window->presentation().borderSize());
      cache.windowBoxes.push_back(box);
      if (!cursorOverWindow && box.containsPoint(at)) {
        cursorOverWindow = true;
        cache.lastHitWindow = box;
      }
    }
    // Windows counted as solid occluders hide the blur too.
    if (const auto occluder = omarchyAmbientOccluder(window))
      scene.occluders.push_back(*occluder);
    else if (window->shouldBlur() && omarchyAmbientReadsBlur(window))
      omarchyAmbientAddBlur(window, scene);
  }

  // Bars and panels above the windows hide the background too. A layer that
  // spans the whole output is a launcher or a picker that dims what is under
  // it, not something that hides it. Hidden or offscreen layers (such as a
  // hidden dock) and click-through regions with an empty input mask (such as
  // an idle notification overlay) do not hide it either. Neither counts as an
  // opaque occluder: a translucent bar keeps its blur live.
  for (uint32_t level = 0; level < monitor->m_layerSurfaceLayers.size(); level++) {
    for (const auto &ref : monitor->m_layerSurfaceLayers[level]) {
      const auto layer = ref.lock();
      // Ambient's surfaces on any layer, and a background by any of its names
      // (OWE's too), hide or blur nothing of the background.
      if (!layer || !layer->mapped() || !layer->alphaNonZero() || omarchyAmbientOwn(layer->m_namespace) || omarchyAmbientBackground(layer))
        continue;
      const auto box = layer->geometricBox(Desktop::View::IGeometric::GEOMETRIC_CURRENT);
      if (box.w <= 0 || box.h <= 0 || !box.overlaps(scene.output))
        continue;
      if (level >= OMARCHY_AMBIENT_LAYER_TOP && (box.w < scene.output.w || box.h < scene.output.h)) {
        const auto wl = layer->wlSurface();
        const auto res = wl ? wl->resource() : nullptr;
        if (res && !res->m_current.inputIsInfinite) {
          for (const auto &rect : omarchyAmbientRects(res->m_current.input)) {
            const CBox part = CBox{box.x + rect.x1, box.y + rect.y1, double(rect.x2 - rect.x1), double(rect.y2 - rect.y1)}.intersection(box);
            if (part.w > 0 && part.h > 0 && part.overlaps(scene.output))
              scene.cuts.push_back(part);
          }
        } else {
          scene.cuts.push_back(box);
        }
      }
      if (layer->shouldBlur() && omarchyAmbientReadsBlur(layer))
        scene.blurs.push_back(box);
    }
  }

  // Asked only while something reads the blur; decoration:blur:enabled
  // going off leaves nothing that does.
  scene.blurRadius = scene.blurs.empty() ? 0 : omarchyAmbientBlurRadius(scene.scale);

  auto &view = cache.view;
  if (!cache.valid || !omarchyAmbientSameScene(cache.scene, scene)) {
    std::swap(cache.scene, cache.next);
    const auto &now = cache.scene;
    view.output = now.output;
    view.bare.clear();
    view.unoccluded.clear();
    view.blur.clear();
    view.visible = 0;
    if (live) {
      view.bare = CRegion{now.output};
      for (const auto &box : now.cuts) {
        if (view.bare.empty())
          break;
        view.bare.subtract(CRegion{box});
      }
      view.unoccluded = CRegion{now.output};
      for (const auto &box : now.occluders)
        view.unoccluded.subtract(CRegion{box});
      view.bare.intersect(now.output);
      view.unoccluded.intersect(now.output);
      view.visible = omarchyAmbientArea(view.bare) * 100.0 / outputArea;
    }
    for (const auto &box : now.blurs)
      view.blur.add(box);
    view.blur.intersect(now.output);
    view.blurReach = omarchyAmbientBlurReach(now.scale, view.blur);
    view.version = ++g.lookVersion;
    cache.valid = true;
  }

  if (live) {
    const auto threshold = std::max<Config::INTEGER>(0, g.minVisible->value());
    const bool shows = threshold == 0 ? view.visible > 0 : view.visible >= double(threshold);
    view.state = shows ? eOmarchyAmbientState::VISIBLE : eOmarchyAmbientState::COVERED;
  } else {
    view.state = mode;
  }
  view.cursorOverWindow = live && cursorOverWindow;
  return view;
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
  const bool same = !fresh && sent.cursorOverWindow == view.cursorOverWindow &&
                    (sent.version == view.version || omarchyAmbientSameRegion(sent.unoccluded, view.unoccluded));
  if (same) {
    sent.version = view.version;
    sent.pending = false;
    return;
  }
  const bool grew = fresh || (sent.cursorOverWindow && !view.cursorOverWindow) || !view.unoccluded.copy().subtract(sent.unoccluded).empty();
  if (grew || (sent.pending && now >= sent.due)) {
    sent.unoccluded = view.unoccluded;
    sent.version = view.version;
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

// True while at least one watched output is visible and therefore needs the
// 1 s fallback timer to detect DPMS-off / lock without a frame. When every
// watched output is covered, off, or locked, the timer is disarmed (0 wakeups).
static bool omarchyAmbientNeedsTimer() {
  for (const auto &[_, state] : g_pOmarchyAmbient->reported) {
    if (state == eOmarchyAmbientState::VISIBLE)
      return true;
  }
  return false;
}

static void omarchyAmbientSyncTimer() {
  auto &g = *g_pOmarchyAmbient;
  if (!g.timer)
    return;
  if (omarchyAmbientNeedsTimer()) {
    if (!g.timer->armed())
      g.timer->updateTimeout(OMARCHY_AMBIENT_RECHECK);
  } else if (g.timer->armed()) {
    g.timer->updateTimeout(std::nullopt);
  }
}

static void omarchyAmbientCancelBlurTimerIfIdle() {
  auto &g = *g_pOmarchyAmbient;
  if (!g.blurTimer || !g.blurTimer->armed())
    return;
  for (const auto &[_, blur] : g.blur) {
    if (blur.owed)
      return;
  }
  g.blurTimer->updateTimeout(std::nullopt);
}

// Sends what changed on an output that has an Ambient background, and hands
// back the look it took; none for an output without one.
static const SOmarchyAmbientView *omarchyAmbientReport(const PHLMONITOR &monitor, std::optional<Vector2D> pointer = std::nullopt) {
  if (!monitor || !g_pOmarchyAmbient)
    return nullptr;
  auto &g = *g_pOmarchyAmbient;
  if (!omarchyAmbientWatched(monitor)) {
    // With Ambient not running nothing is kept for any output, and a frame
    // costs the walk over its two lowest layers above and these four tests.
    if (g.reported.empty() && g.rectsReported.empty() && g.blur.empty() && g.looks.empty())
      return nullptr;
    const bool had = g.reported.erase(monitor->m_name) > 0;
    const bool hadRects = g.rectsReported.erase(monitor->m_name) > 0;
    const bool hadBlur = g.blur.erase(monitor->m_name) > 0;
    const bool hadLook = g.looks.erase(monitor->m_name) > 0;
    if (had || hadRects || hadBlur || hadLook) {
      omarchyAmbientSyncTimer();
      omarchyAmbientCancelBlurTimerIfIdle();
    }
    return nullptr;
  }
  const auto &view = omarchyAmbientLook(monitor, pointer);
  const auto it = g.reported.find(monitor->m_name);
  if (it == g.reported.end() || it->second != view.state) {
    g.reported[monitor->m_name] = view.state;
    IPC::Socket2::sock()->postEvent({"ambient", std::format("{},{}", monitor->m_name, omarchyAmbientStateName(view.state))});
    omarchyAmbientSyncTimer();
  }
  omarchyAmbientReportRects(monitor, view);
  return &view;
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
  for (const auto &rect : omarchyAmbientRects(region)) {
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
    const auto &view = omarchyAmbientLook(monitor);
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

// How long a background waits between two blur recomputes; none for 0.
// When the pointer is over a window, blur_fps_rest (default 3) further caps
// full-output blur recomputes to save GPU power while working in apps.
static std::optional<OmarchyAmbientClock::duration> omarchyAmbientBlurInterval(bool cursorOverWindow = false) {
  auto fps = g_pOmarchyAmbient->blurFps->value();
  if (fps <= 0)
    return std::nullopt;
  if (cursorOverWindow) {
    const auto rest = g_pOmarchyAmbient->blurFpsRest->value();
    if (rest > 0 && rest < fps)
      fps = rest;
  }
  return std::chrono::duration_cast<OmarchyAmbientClock::duration>(std::chrono::duration<double>(1.0 / double(fps)));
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

  const auto &view = omarchyAmbientLook(monitor);
  // Two words for the blur throttle, so it takes no second look after
  // onCommit and copies no region of this one.
  g.commit.reachVersion = view.version;
  g.commit.cursorOverWindow = view.cursorOverWindow;
  g.commit.reachKnown = true;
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
    g.commit.damage = damage.copy().translate(layer->m_geometry.pos());
    damage.intersect(g.commit.clip.copy().translate(-layer->m_geometry.pos()));
    g.commit.kept = damage.copy().translate(layer->m_geometry.pos());
    surface->m_current.damage = damage;
    surface->m_current.bufferDamage.clear();
  } else {
    g.commit.synchronous = true;
    g.commit.surfaceDamage = !surface->m_current.damage.empty() || !surface->m_current.bufferDamage.empty();
  }

  layer->m_geometry.w = 0;
  layer->m_geometry.h = 0;
}

// The background recomputes the blur behind translucent surfaces at most
// blur_fps times a second, and only when what the commit changed lands where
// a surface reads that blur. A change that lands elsewhere, or only under
// opaque windows, leaves the blur where it is read right, and is kept as
// stale until a recompute or something reading the blur moves onto it.
static void omarchyAmbientThrottleBlur(const PHLMONITOR &monitor, const PHLLS &layer, SOmarchyAmbientCommit &commit) {
  auto &g = *g_pOmarchyAmbient;
  // blur_fps = 0 leaves every recompute to Hyprland; no look is taken for it.
  if (commit.blurWasDirty || !monitor->m_blurFBDirty || g.blurFps->value() <= 0)
    return;
  // A commit that was not clipped took no look; this is its one.
  const SOmarchyAmbientView *view = nullptr;
  if (!commit.reachKnown) {
    view = &omarchyAmbientLook(monitor);
    commit.reachVersion = view->version;
    commit.cursorOverWindow = view->cursorOverWindow;
  }
  const auto interval = omarchyAmbientBlurInterval(commit.cursorOverWindow);
  if (!interval)
    return;
  const auto now = OmarchyAmbientClock::now();
  auto &blur = g.blur[monitor->m_name];

  // What the commit damaged (effective) and what it changed in the
  // background, hidden parts included (changed). Both global logical.
  CRegion effective, changed;
  if (commit.clipped) {
    const auto resource = layer->m_layerSurface.lock();
    const auto surface = resource ? resource->m_surface.lock() : nullptr;
    const bool newBuffer = surface && surface->m_current.updated.bits.buffer;
    if (!commit.synchronous) {
      effective = std::move(commit.kept);
      changed = std::move(commit.damage);
      if (!commit.surfaceDamage && newBuffer) {
        effective.add(commit.clip);
        changed.add(commit.geometry);
      }
    } else if (commit.surfaceDamage || newBuffer) {
      effective = commit.clip;
      changed = CRegion{commit.geometry};
    }
  } else {
    effective = CRegion{layer->m_geometry};
    changed = CRegion{layer->m_geometry};
  }
  if (changed.empty() && effective.empty()) {
    monitor->m_blurFBDirty = false;
    return;
  }

  // The reach is the blur state's own copy while the look is the one it last
  // saw, which is every commit of a still desktop. A newer look is read from
  // the cache, and what its reach grew onto is checked the way
  // omarchyAmbientBlurCatchUp checks it before a frame: taking the new
  // version here keeps that frame from noticing, so a part that changed
  // unseen and is read now would wait for a commit to land in the reach.
  bool movedOntoStale = false;
  if (blur.reachVersion != commit.reachVersion) {
    if (!view) {
      const auto it = g.looks.find(monitor->m_name);
      view = it != g.looks.end() && it->second.valid ? &it->second.view : &omarchyAmbientLook(monitor);
    }
    movedOntoStale = !blur.stale.empty() && !view->blurReach.copy().subtract(blur.reach).intersect(blur.stale).empty();
    blur.reach = view->blurReach;
    blur.reachVersion = view->version;
  }
  if (!movedOntoStale && effective.intersect(blur.reach).empty()) {
    monitor->m_blurFBDirty = false;
    blur.stale.add(changed);
    return;
  }

  blur.lastCommit = now;
  if (now - blur.last < *interval) {
    monitor->m_blurFBDirty = false;
    blur.stale.add(changed);
    blur.owed = true;
    if (!g.blurTimer->armed())
      omarchyAmbientArmIn(g.blurTimer, blur.last + *interval - now + OMARCHY_AMBIENT_BLUR_SETTLE);
    return;
  }
  blur.last = now;
  blur.owed = false;
  blur.stale.clear();
  omarchyAmbientCancelBlurTimerIfIdle();
}

// After Hyprland handled the commit.
static void omarchyAmbientAfterCommit(SOmarchyAmbientLayerHook &hook) {
  auto &g = *g_pOmarchyAmbient;
  auto commit = std::move(g.commit);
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
    omarchyAmbientThrottleBlur(monitor, layer, commit);
}

static void omarchyAmbientBlurTick(SP<CEventLoopTimer> self, void *) {
  auto &g = *g_pOmarchyAmbient;
  const auto now = OmarchyAmbientClock::now();
  std::optional<OmarchyAmbientClock::duration> next;
  for (const auto &monitor : State::monitorState()->monitors()) {
    const auto it = g.blur.find(monitor->m_name);
    if (it == g.blur.end() || !it->second.owed)
      continue;
    auto &blur = it->second;
    const auto lit = g.looks.find(monitor->m_name);
    const bool overWin = lit != g.looks.end() && lit->second.valid && lit->second.view.cursorOverWindow;
    const auto interval = omarchyAmbientBlurInterval(overWin);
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
    blur.stale.clear();
    if (!monitor->m_blurFBDirty) {
      monitor->m_blurFBDirty = true;
      g_pHyprRenderer->damageMonitor(monitor);
    }
  }
  if (next)
    omarchyAmbientArmIn(self, *next);
}

// Before a frame: something that reads the precomputed blur moved, grew or
// showed up where the background changed without the blur seeing it. It gets
// the blur recomputed: at once when nothing read the blur before, otherwise
// within blur_fps, like any other change.
static void omarchyAmbientBlurCatchUp(const PHLMONITOR &monitor, const SOmarchyAmbientView &view) {
  auto &g = *g_pOmarchyAmbient;
  const auto it = g.blur.find(monitor->m_name);
  if (it == g.blur.end() || it->second.stale.empty())
    return;
  auto &blur = it->second;
  // The next recompute, whenever it comes, sees every change made so far.
  if (monitor->m_blurFBDirty) {
    blur.stale.clear();
    return;
  }
  if (view.version == blur.reachVersion)
    return;
  const auto &reach = view.blurReach;
  const bool unseen = blur.reach.empty();
  const bool moved = !reach.copy().subtract(blur.reach).intersect(blur.stale).empty();
  blur.reach = reach;
  blur.reachVersion = view.version;
  if (!moved)
    return;
  const auto now = OmarchyAmbientClock::now();
  const auto interval = omarchyAmbientBlurInterval(view.cursorOverWindow);
  if (unseen || !interval || now - blur.last >= *interval) {
    blur.stale.clear();
    blur.owed = false;
    blur.last = now;
    omarchyAmbientCancelBlurTimerIfIdle();
    // Hyprland's own check before this frame ran already; the frame redraws
    // the whole output so the recompute has all of it to blur.
    monitor->m_blurFBDirty = true;
    g_pHyprRenderer->damageMonitor(monitor);
    return;
  }
  blur.owed = true;
  if (!g.blurTimer->armed())
    omarchyAmbientArmIn(g.blurTimer, blur.last + *interval - now + OMARCHY_AMBIENT_BLUR_SETTLE);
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
  if (omarchyAmbientNeedsTimer())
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

static void omarchyAmbientLayerChanged(const PHLLS &layer, bool opened) {
  if (!layer || !(omarchyAmbientOwn(layer->m_namespace) || omarchyAmbientNamespace(layer->m_namespace)))
    return;
  if (opened)
    omarchyAmbientHookLayer(layer);
  omarchyAmbientReportAll();
  omarchyAmbientSyncTimer();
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
  g.blurFpsRest = makeShared<Config::Values::CIntValue>(
      "plugin:ambient:blur_fps_rest", "Blur recompute cap while the pointer is over a window (0: follow blur_fps)", 3,
      Config::Values::SIntValueOptions{.min = 0, .max = 240});
  g.occludeOpacity = makeShared<Config::Values::CIntValue>("plugin:ambient:occlude_opacity", "Minimum window opacity percent that hides the background behind it (100: strictly opaque surfaces only)", 95,
                                                           Config::Values::SIntValueOptions{.min = 0, .max = 100});
  HyprlandAPI::addConfigValueV2(handle, g.minVisible);
  HyprlandAPI::addConfigValueV2(handle, g.seeThrough);
  HyprlandAPI::addConfigValueV2(handle, g.clipDamage);
  HyprlandAPI::addConfigValueV2(handle, g.blurFps);
  HyprlandAPI::addConfigValueV2(handle, g.blurFpsRest);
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
    if (const auto view = omarchyAmbientReport(monitor))
      omarchyAmbientBlurCatchUp(monitor, *view);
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
      if (it == g.rectsReported.end() || it->second.pending)
        continue;
      if (const auto rep = g.reported.find(monitor->m_name);
          rep != g.reported.end() && (rep->second == eOmarchyAmbientState::OFF || rep->second == eOmarchyAmbientState::LOCKED))
        continue;
      // Fast reject monitors the pointer is not on when it wasn't over a window there.
      if (!it->second.cursorOverWindow && !monitor->logicalBox().containsPoint(pointer))
        continue;
      if (omarchyAmbientCursorOverWindow(monitor, pointer) != it->second.cursorOverWindow)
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
    g_pOmarchyAmbient->looks.erase(monitor->m_name);
    omarchyAmbientSyncTimer();
    omarchyAmbientCancelBlurTimerIfIdle();
  }));
  g.listeners.push_back(events.config.reloaded.listen([] {
    for (auto &[_, cache] : g_pOmarchyAmbient->looks)
      cache.valid = false;
    omarchyAmbientReportAll();
  }));

  omarchyAmbientHookAll();
  omarchyAmbientReportAll();
  omarchyAmbientSyncTimer();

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
