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
//   hyprctl ambient caps [-j]
//                          what this build can do, one key=value a line, and
//                          what it did so far: nv12_ext=1 when a YUV dmabuf
//                          committed by a background is drawn through
//                          GL_TEXTURE_EXTERNAL_OES (see below), the scene
//                          gate's and the clip's counters, glass_hold_fps,
//                          yuv_reattach, and the HDR copy's: hdr_yuv_cm
//                          (1, 0 or unknown before the probe), yuv_cm,
//                          yuv_cm_format (rgb10a2, rgba8 or none),
//                          yuv_cm_blits, yuv_cm_failed
//   hyprctl ambient yuv_cm [auto|on|off]
//                          whether YUV frames are copied to RGB for
//                          Hyprland's colour management (see below); no
//                          word prints the mode
//   hyprctl keyword plugin:ambient:<name> <value>
//                          sets one of the plugin's values until the next
//                          config reload (Hyprland 0.57 itself answers
//                          keyword with "unknown request")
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
// The work is a look at the windows and bars, taken before a frame is drawn
// on an output that has an Ambient background, on each commit of that
// background, and once a second for what draws no frame (an output turning
// off). A look walks the windows again only when Hyprland said something
// moved (a window, layer, workspace, monitor, config or input event, a
// geometry animation in flight, a drag), when the output or a setting the
// walk reads changed, or for what no event announces, 100 ms after the last
// walk and then at twice the wait each time the scene is found unchanged, up
// to 2 s (scene_gate); otherwise it reuses the last walk. The rectangle
// work behind a walk runs only when a window, bar or setting moved. Outputs
// without a background cost nothing.
//
// YUV backgrounds. Hyprland 0.57 imports every dmabuf as GL_TEXTURE_2D, so a
// background that hands it NV12 (or P010, YUYV, ...) frames straight from a
// hardware video decoder draws black. For the backgrounds it knows, the
// plugin moves such a texture to GL_TEXTURE_EXTERNAL_OES once per buffer,
// right after Hyprland took the commit and before anything draws it, and
// imports the frame again with its matrix named, narrow range: BT.709 from
// 720p up, BT.601 below (8-bit NV12 and 10-bit P010 alike); a buffer
// committed again gets its image attached again. Hyprland draws an
// external texture with its own ext.frag shader. Hyprland does not advertise
// YUV formats, so a client creates such buffers with create_immed. Nothing of
// it is x86 specific: it runs on signal listeners and member access, the same
// on aarch64 (Asahi) as on x86_64.
//
// ext.frag has no colour management, so on an HDR or wide gamut output a YUV
// background would skip Hyprland's CM shader. There (yuv_cm auto, the
// default: wherever Hyprland's CM shader runs for sRGB content) each new
// frame is blitted 1:1 into an RGB10_A2 texture of the surface's own and the
// surface draws that instead, converted by Hyprland like any sRGB surface.
// SDR outputs keep drawing the external texture with no copy.
//
// glass_hold_fps (off by default) leaves what a layer above the windows blurs
// live (a bar, a dock, a full-output picker) out of the background's damage
// except that many times a second, so Hyprland redraws that blur at that rate
// instead of the scene's. Nothing is held for a second after a background
// maps, so its fade in never steps.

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
#include <hyprland/src/helpers/math/Math.hpp>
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
#include <hyprland/src/render/OpenGL.hpp>
#include <hyprland/src/render/Shader.hpp>
#include <hyprland/src/render/ShaderLoader.hpp>
#include <hyprland/src/render/gl/GLTexture.hpp>
#include <hyprland/src/protocols/types/Buffer.hpp>
#include <hyprland/src/animation/AnimationManager.hpp>
#include <hyprland/src/config/shared/animation/AnimationTree.hpp>

#include "logic.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <limits>
#include <cmath>
#include <map>
#include <format>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

// Hyprland's headers define inline globals, so the library cannot hide its
// symbols wholesale; everything of ours is named OmarchyAmbient instead.

APICALL EXPORT std::string PLUGIN_API_VERSION() { return HYPRLAND_API_VERSION; }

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
  CRegion glass;        // what layers above the windows blur live (glass_hold_fps)
  bool occluded = false; // some opaque window hides part of the output
  bool cursorOverWindow = false;
  bool pointerOnOutput = false; // the pointer is on this output, not another one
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
  std::vector<CBox> glass;     // what layers above the windows blur live
};

// What a walk read besides the windows and bars. Any of it changing makes
// the next look walk again, gate or not.
struct SOmarchyAmbientGateKey {
  eOmarchyAmbientState mode = eOmarchyAmbientState::COVERED;
  double x = 0, y = 0, w = 0, h = 0, scale = 0;
  int64_t seeThrough = -1, occludeOpacity = -1, xray = -1, newOptimizations = -1, blurEnabled = -1, blurSize = -1, blurPasses = -1;
  bool operator==(const SOmarchyAmbientGateKey &) const = default;
};

// What no opaque window hides of a background's box, less the glass while it
// is held: what a commit's damage is cut to. Global logical, and the same
// moved to the background's own corner, where the commit's damage is.
struct SOmarchyAmbientClip {
  CRegion global, local;
};

struct SOmarchyAmbientClipSlot {
  SOmarchyAmbientClipKey key;
  // Shared with the commit being bracketed, which outlives a rebuild and the
  // look's cache itself (an output going away between its two listeners).
  std::shared_ptr<const SOmarchyAmbientClip> clip;
};

struct SOmarchyAmbientLookCache {
  SOmarchyAmbientScene scene; // what view was made from
  SOmarchyAmbientScene next;  // scratch for the next look
  SOmarchyAmbientView view;
  std::vector<CBox> windowBoxes; // current boxes (with border) for O(1)/fast mouse.move checks
  std::optional<CBox> lastHitWindow;
  bool valid = false;
  // The scene gate: when the cached scene was walked, and what it read.
  uint64_t walkedGeneration = 0;
  OmarchyAmbientClock::time_point walkedAt{};
  // How long the next walk waits for what no event announces: 100 ms after a
  // change, doubling with each walk that finds the scene unchanged.
  OmarchyAmbientClock::duration revalidate = OMARCHY_AMBIENT_REVALIDATE_MIN;
  // And how long one waits after the last while keys or buttons go down.
  OmarchyAmbientClock::duration inputWait = OMARCHY_AMBIENT_INPUT_WAIT_MIN;
  SOmarchyAmbientGateKey key;
  SOmarchyAmbientBlurRadiusCache blurRadius;
  // The clip of the commits on this output, with and without the glass hold.
  std::array<SOmarchyAmbientClipSlot, 2> clips;
};

// The last ambient_rects state sent for an output, and a pending one that
// only shrank and waits out the debounce.
struct SOmarchyAmbientRectsReport {
  CRegion unoccluded;
  uint64_t version = 0;
  bool cursorOverWindow = false;
  bool pointerOnOutput = false;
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

// A background's RGB copy of its YUV frames, for outputs where Hyprland's
// colour management shader runs (hyprctl ambient yuv_cm, logic.hpp). One per
// surface, not per buffer: a decoder's pool of buffers shares it. The texture
// is Hyprland's own CGLTexture (never a subclass), so whoever drops the last
// reference destroys it with Hyprland's code; the framebuffer is the
// plugin's. Released when the layer unmaps or goes away and on unload, with
// the surface handed back its buffer's texture first.
struct SOmarchyAmbientCMCopy {
  SP<Render::GL::CGLTexture> tex;
  GLuint fbo = 0;
  eOmarchyAmbientCMFormat format = eOmarchyAmbientCMFormat::NONE;
  WP<Render::ITexture> failed; // the source a blit failed on, never tried again
  bool stale = false;          // a frame was skipped while hidden: blit once it shows
};

// The two listeners around Hyprland's handling of one Ambient layer commit.
struct SOmarchyAmbientLayerHook {
  PHLLSREF layer;
  WP<CLayerShellResource> resource;
  CHyprSignalListener before, after;
  bool primed = false; // the first commit after a map runs untouched
  OmarchyAmbientClock::time_point mappedAt{}; // glass_hold_fps holds nothing for a second after
  SOmarchyAmbientCMCopy cm;
};

// A commit of any other layer that may move it, reshape it or change what it
// blurs bumps the scene generation.
struct SOmarchyAmbientLayerWatch {
  PHLLSREF layer;
  WP<CLayerShellResource> resource;
  CHyprSignalListener commit;
};

// A window's size changing is a signal of the window's own.
struct SOmarchyAmbientWindowWatch {
  PHLWINDOWREF window;
  CHyprSignalListener resize;
};

// So are an output's power state and mode.
struct SOmarchyAmbientMonitorWatch {
  PHLMONITORREF monitor;
  CHyprSignalListener dpms, mode;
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
  // What the commit's damage is cut to, global logical: the background's box
  // on the fast path (ownClip), else the look's cached clip (cut), shared and
  // never copied.
  CRegion ownClip;
  std::shared_ptr<const SOmarchyAmbientClip> cut;
  const CRegion &clip() const { return cut ? cut->global : ownClip; }
  bool surfaceDamage = true; // the commit carried damage of its own
  CRegion damage;            // dmabuf: the damage it declared, global logical
  CRegion kept;              // dmabuf: what of it the clip kept, global logical
  bool keptIsDamage = false; // dmabuf, clip fast path: the clip kept all of it, kept is left empty
  // The look the commit was clipped by: its version and the pointer, never
  // its regions. The blur throttle reads the reach from the look's cache, by
  // output, and only when this version is not the one it last saw.
  bool reachKnown = false;
  uint64_t reachVersion = 0;
  bool blurRest = false; // the pointer is over a window or on another output
};

// Whether GL_TEXTURE_EXTERNAL_OES works here, asked once a renderer exists.
enum class eOmarchyAmbientProbe : uint8_t { UNKNOWN, YES, NO };

// What the plugin did, for hyprctl ambient caps and the tests.
struct SOmarchyAmbientStats {
  uint64_t sceneWalks = 0, sceneCached = 0, sceneRechecked = 0, sceneRevalidated = 0, sceneInputWalks = 0, inputEvents = 0;
  uint64_t clipFast = 0, clipOccluded = 0, clipRebuilt = 0;
  uint64_t glassHeld = 0, glassReleased = 0;
  uint64_t yuvRebound = 0, yuvBt709 = 0, yuvBt601 = 0, yuvBt2020 = 0, yuvFullRange = 0, yuvFailed = 0, yuvRefreshed = 0, yuvRehinted = 0;
  uint64_t yuvCmBlits = 0, yuvCmFailed = 0, yuvCmSkipped = 0;
};

// The hint an external texture's image was imported with, and the override
// epoch it was last checked at.
struct SOmarchyAmbientYUVTexture {
  WP<Render::ITexture> texture;
  SOmarchyAmbientYUVHint hint;
  bool hinted = false; // false: Hyprland's own image, the driver's matrix
  uint64_t epoch = 0;
};

struct SOmarchyAmbientGlobal {
  HANDLE handle = nullptr;
  SP<Config::Values::CIntValue> minVisible;
  SP<Config::Values::CBoolValue> seeThrough;
  SP<Config::Values::CBoolValue> clipDamage;
  SP<Config::Values::CIntValue> blurFps;
  SP<Config::Values::CIntValue> blurFpsRest;
  SP<Config::Values::CIntValue> occludeOpacity;
  SP<Config::Values::CIntValue> glassHoldFps;
  SP<Config::Values::CBoolValue> sceneGate;
  SP<Config::Values::CIntValue> yuvReattach;
  // Hyprland's own: which surfaces read the precomputed blur, and how far it
  // reaches.
  CConfigValue<Config::INTEGER> blurXray{"decoration:blur:xray"};
  CConfigValue<Config::INTEGER> blurNewOptimizations{"decoration:blur:new_optimizations"};
  CConfigValue<Config::INTEGER> blurEnabled{"decoration:blur:enabled"};
  CConfigValue<Config::INTEGER> blurSize{"decoration:blur:size"};
  CConfigValue<Config::INTEGER> blurPasses{"decoration:blur:passes"};
  SP<IPC::Socket1::SCommand> command;
  SP<IPC::Socket1::SCommand> capsCommand;
  SP<IPC::Socket1::SCommand> keywordCommand;
  SP<IPC::Socket1::SCommand> yuvCommand;
  SP<CEventLoopTimer> timer;      // once a second while a background exists
  SP<CEventLoopTimer> rectsTimer; // ambient_rects debounce
  SP<CEventLoopTimer> blurTimer;  // blur owed after commits stop
  SP<CEventLoopTimer> glassTimer; // glass hold owed after commits stop
  // The last state sent for each output that has an Ambient background.
  std::unordered_map<std::string, eOmarchyAmbientState> reported;
  std::unordered_map<std::string, SOmarchyAmbientRectsReport> rectsReported;
  std::unordered_map<std::string, SOmarchyAmbientBlurState> blur;
  std::unordered_map<std::string, SOmarchyAmbientLookCache> looks;
  std::unordered_map<std::string, SOmarchyAmbientGlassClock> glass;
  uint64_t lookVersion = 0;
  // Bumped by every Hyprland event after which a window, bar or workspace may
  // sit elsewhere; a look whose cache was walked at another value walks again.
  uint64_t sceneGeneration = 1;
  // When a key or a mouse button last went down: a revalidation soon, not a
  // walk at once (logic.hpp).
  OmarchyAmbientClock::time_point inputAt{};
  // Animations that move no box and change no opacity (border colours and
  // angles, shadow and glow, dimming, zoom): in flight, they keep no look
  // walking. Refreshed with the config.
  std::vector<SP<Hyprutils::Animation::SAnimationPropertyConfig>> cosmeticAnimations;
  std::vector<SOmarchyAmbientLayerHook> layerHooks;
  std::vector<SOmarchyAmbientLayerWatch> layerWatches;
  std::vector<SOmarchyAmbientWindowWatch> windowWatches;
  std::vector<SOmarchyAmbientMonitorWatch> monitorWatches;
  SOmarchyAmbientCommit commit;
  std::vector<CHyprSignalListener> listeners;
  eOmarchyAmbientProbe external = eOmarchyAmbientProbe::UNKNOWN;
  std::string externalReason = "unprobed";
  // GL_VENDOR names NVIDIA: YUV images are attached again on each commit
  // (yuv_reattach = -1). Read with the external probe.
  bool glNvidia = false;
  std::vector<WP<Render::ITexture>> yuvFailed; // textures a rebind failed on, never tried again
  // hyprctl ambient yuv: by output name, "*" for the rest. The epoch counts
  // its changes; 0 until the first, and nothing is looked up per commit then.
  std::map<std::string, SOmarchyAmbientYUVOverride, std::less<>> yuvOverrides;
  uint64_t yuvEpoch = 0;
  std::vector<SOmarchyAmbientYUVTexture> yuvTextures;
  // hyprctl ambient yuv_cm: the RGB copy for colour managed outputs. The
  // shader, the empty vertex array and the copy's storage are asked for once,
  // the first time a YUV frame meets such an output or caps asks.
  eOmarchyAmbientYUVCMMode yuvCmMode = eOmarchyAmbientYUVCMMode::AUTO;
  eOmarchyAmbientProbe cmProbe = eOmarchyAmbientProbe::UNKNOWN;
  std::string cmReason = "unprobed";
  eOmarchyAmbientCMFormat cmFormat = eOmarchyAmbientCMFormat::NONE;
  GLuint cmProgram = 0, cmVao = 0;
  // render:cm_enabled, bound by the type Hyprland keeps it as (made only
  // then: an unbound CConfigValue sits in Hyprland's registry unnamed).
  bool cmEnabledBound = false;
  UP<CConfigValue<Config::BOOL>> cmEnabledBool;
  UP<CConfigValue<Config::INTEGER>> cmEnabledInt;
  SOmarchyAmbientStats stats;
};

inline UP<SOmarchyAmbientGlobal> g_pOmarchyAmbient;

static constexpr auto OMARCHY_AMBIENT_RECHECK = std::chrono::seconds(1);
static constexpr auto OMARCHY_AMBIENT_RECTS_DEBOUNCE = std::chrono::milliseconds(50);
// A blur recompute held back by blur_fps is caught up once no commit came for
// this long: the scene paused or stopped on a frame the blur never saw.
static constexpr auto OMARCHY_AMBIENT_BLUR_SETTLE = std::chrono::milliseconds(25);
// The scene gate: what no Hyprland event announces (a window moved by an IPC
// dispatch with animations off, a client making its window translucent) is
// seen by the next revalidating walk, OMARCHY_AMBIENT_REVALIDATE_MIN to _MAX
// after the last one (logic.hpp).
// Hyprland's blur reach is asked again at least this often, for blur
// materials whose settings are not part of its key.
static constexpr auto OMARCHY_AMBIENT_BLUR_RADIUS_MAX_AGE = std::chrono::seconds(1);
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

// What a layer above the windows blurs live: the region it asked for through
// ext-background-effect, which is all Hyprland blurs of it then, or its whole
// box under a blur layer rule. Never the halo Hyprland grows around damage.
static void omarchyAmbientAddGlass(const PHLLS &layer, const CBox &box, SOmarchyAmbientScene &scene) {
  const auto wl = layer->wlSurface();
  if (!wl || !wl->m_hasBackgroundEffect || wl->m_blurRegion.empty()) {
    scene.glass.push_back(box);
    return;
  }
  for (const auto &rect : omarchyAmbientRects(wl->m_blurRegion)) {
    const CBox part = CBox{box.x + rect.x1, box.y + rect.y1, double(rect.x2 - rect.x1), double(rect.y2 - rect.y1)}.intersection(box);
    if (part.w > 0 && part.h > 0 && part.overlaps(scene.output))
      scene.glass.push_back(part);
  }
}

static bool omarchyAmbientSameBox(const CBox &a, const CBox &b) { return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h; }

static bool omarchyAmbientSameBoxes(const std::vector<CBox> &a, const std::vector<CBox> &b) { return std::ranges::equal(a, b, omarchyAmbientSameBox); }

static bool omarchyAmbientSameScene(const SOmarchyAmbientScene &a, const SOmarchyAmbientScene &b) {
  return a.mode == b.mode && a.scale == b.scale && a.blurRadius == b.blurRadius && omarchyAmbientSameBox(a.output, b.output) &&
         omarchyAmbientSameBoxes(a.cuts, b.cuts) && omarchyAmbientSameBoxes(a.occluders, b.occluders) && omarchyAmbientSameBoxes(a.blurs, b.blurs) &&
         omarchyAmbientSameBoxes(a.glass, b.glass);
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
// config, and the reach has to follow it on the very next look: size and
// passes are part of the answer's key (and of the scene gate's), and the
// answer is asked again at least once a second for the settings of other
// blur materials. Otherwise the last answer stands, with no region built.
static int omarchyAmbientBlurRadius(SOmarchyAmbientBlurRadiusCache &cache, double scale, OmarchyAmbientClock::time_point now) {
  if (!g_pHyprRenderer)
    return 0;
  auto &g = *g_pOmarchyAmbient;
  const SOmarchyAmbientBlurRadiusKey key{.scale = scale, .size = g.blurSize.good() ? *g.blurSize : -1, .passes = g.blurPasses.good() ? *g.blurPasses : -1};
  if (omarchyAmbientBlurRadiusFresh(cache, key, now, OMARCHY_AMBIENT_BLUR_RADIUS_MAX_AGE))
    return cache.radius;
  CRegion probe{CBox{0, 0, 1, 1}};
  g_pHyprRenderer->expandBlurDamage(probe, float(2.0 / scale));
  const auto *grown = pixman_region32_extents(probe.pixman());
  cache = {.key = key, .radius = grown->x2 - grown->x1, .valid = true, .at = now};
  return cache.radius;
}

static SOmarchyAmbientBox omarchyAmbientBoxOf(const CBox &box) { return {box.x, box.y, box.w, box.h}; }

static void omarchyAmbientSceneDirty() {
  if (g_pOmarchyAmbient)
    g_pOmarchyAmbient->sceneGeneration++;
}

// Animations that leave every box and opacity where it is.
static void omarchyAmbientRefreshCosmetic() {
  auto &g = *g_pOmarchyAmbient;
  g.cosmeticAnimations.clear();
  const auto &tree = Config::animationTree();
  if (!tree)
    return;
  for (const char *name : {"border", "borderangle", "shadowangle", "glowangle", "fadeShadow", "fadeGlow", "fadeDim", "zoomFactor"}) {
    if (!tree->nodeExists(name))
      continue;
    if (auto config = tree->getAnimationPropertyConfig(name))
      g.cosmeticAnimations.push_back(std::move(config));
  }
}

// Is anything on screen moving without telling? A window being dragged moves
// with the pointer, and an animation in flight moves a window, a layer or a
// workspace, or fades one, a frame at a time. Cosmetic animations (a border
// angle looping forever) do not count.
static bool omarchyAmbientMoving() {
  if (g_layoutManager && g_layoutManager->dragController()->target())
    return true;
  const auto &manager = Animation::mgr();
  if (!manager)
    return false;
  const auto &cosmetic = g_pOmarchyAmbient->cosmeticAnimations;
  for (const auto &weak : manager->m_vActiveAnimatedVariables) {
    // Hyprland owns its animated variables through unique pointers
    // (PHLANIMVAR), whose weak pointers cannot be locked: read, never kept.
    if (!weak.valid())
      continue;
    const auto *variable = weak.get();
    const auto config = variable->getConfig();
    if (!config.valid() || std::ranges::none_of(cosmetic, [&](const auto &c) { return c.get() == config.get(); }))
      return true;
  }
  return false;
}

static SOmarchyAmbientGateKey omarchyAmbientGateKey(eOmarchyAmbientState mode, const CBox &output, double scale) {
  auto &g = *g_pOmarchyAmbient;
  const auto read = [](CConfigValue<Config::INTEGER> &value) -> int64_t { return value.good() ? int64_t(*value) : -1; };
  return {.mode = mode,
          .x = output.x,
          .y = output.y,
          .w = output.w,
          .h = output.h,
          .scale = scale,
          .seeThrough = g.seeThrough->value(),
          .occludeOpacity = g.occludeOpacity->value(),
          .xray = read(g.blurXray),
          .newOptimizations = read(g.blurNewOptimizations),
          .blurEnabled = read(g.blurEnabled),
          .blurSize = read(g.blurSize),
          .blurPasses = read(g.blurPasses)};
}

// What the plugin sees of the output now. The boxes are gathered by a walk
// over the windows and bars when the scene gate says the scene may have
// changed (or the caller forces it), and the last walk's are reused
// otherwise; the regions are rebuilt from them only when they differ from the
// last walk's. The pointer is checked against the cached window boxes on
// every look. The view lives until the output goes away and changes with the
// next look at the same output.
static const SOmarchyAmbientView &omarchyAmbientLook(const PHLMONITOR &monitor, std::optional<Vector2D> pointer = std::nullopt, bool force = false) {
  auto &g = *g_pOmarchyAmbient;
  auto &cache = g.looks[monitor->m_name];
  const CBox output = monitor->logicalBox();
  const double scale = monitor->m_scale > 0 ? monitor->m_scale : 1.0;
  const double outputArea = output.w * output.h;
  eOmarchyAmbientState mode;
  if (g_pSessionLockManager && g_pSessionLockManager->isSessionLocked())
    mode = eOmarchyAmbientState::LOCKED;
  else if (!monitor->m_enabled || !monitor->m_dpmsStatus || outputArea <= 0)
    mode = eOmarchyAmbientState::OFF;
  else
    mode = eOmarchyAmbientState::COVERED;
  const bool live = mode == eOmarchyAmbientState::COVERED;
  const auto at = pointer.value_or(omarchyAmbientPointer());
  const auto now = OmarchyAmbientClock::now();
  const auto key = omarchyAmbientGateKey(mode, output, scale);
  auto &view = cache.view;

  // The state and the pointer, from whichever scene the view was made of.
  const auto finish = [&](bool cursorOverWindow) -> const SOmarchyAmbientView & {
    if (live) {
      const auto threshold = std::max<Config::INTEGER>(0, g.minVisible->value());
      const bool shows = threshold == 0 ? view.visible > 0 : view.visible >= double(threshold);
      view.state = shows ? eOmarchyAmbientState::VISIBLE : eOmarchyAmbientState::COVERED;
    } else {
      view.state = mode;
    }
    view.cursorOverWindow = live && cursorOverWindow;
    view.pointerOnOutput = live && omarchyAmbientPointInBox(at.x, at.y, omarchyAmbientBoxOf(output));
    return view;
  };

  SOmarchyAmbientGateInput gate{.enabled = g.sceneGate->value(),
                                .force = force,
                                .valid = cache.valid,
                                .generation = g.sceneGeneration,
                                .walkedGeneration = cache.walkedGeneration,
                                .keyChanged = !(cache.key == key),
                                .moving = false,
                                .sinceWalk = now - cache.walkedAt,
                                .revalidate = cache.revalidate,
                                .inputPending = cache.valid && cache.walkedAt < g.inputAt,
                                .inputWait = cache.inputWait};
  gate.inputWait = cache.inputWait = omarchyAmbientInputWait(cache.inputWait, gate.inputPending, now - g.inputAt);
  // The animations are looked into only when no change already asks for a
  // walk; a revalidation looks too, so a walk an animation asks for is never
  // counted as one.
  auto reason = omarchyAmbientWalkReason(gate);
  if (reason != eOmarchyAmbientWalk::CHANGE) {
    gate.moving = omarchyAmbientMoving();
    reason = omarchyAmbientWalkReason(gate);
  }
  if (reason == eOmarchyAmbientWalk::NONE) {
    g.stats.sceneCached++;
    bool cursorOverWindow = false;
    if (live) {
      if (cache.lastHitWindow && cache.lastHitWindow->containsPoint(at))
        cursorOverWindow = true;
      else {
        cache.lastHitWindow.reset();
        for (const auto &box : cache.windowBoxes) {
          if (box.containsPoint(at)) {
            cursorOverWindow = true;
            cache.lastHitWindow = box;
            break;
          }
        }
      }
    }
    return finish(cursorOverWindow);
  }
  g.stats.sceneWalks++;
  if (reason == eOmarchyAmbientWalk::REVALIDATE)
    g.stats.sceneRevalidated++;
  if (omarchyAmbientWalkForInput(gate))
    g.stats.sceneInputWalks++;
  cache.walkedGeneration = g.sceneGeneration;
  cache.walkedAt = now;
  cache.key = key;

  auto &scene = cache.next;
  scene.output = output;
  scene.scale = scale;
  scene.mode = mode;
  scene.cuts.clear();
  scene.occluders.clear();
  scene.blurs.clear();
  scene.glass.clear();
  cache.windowBoxes.clear();
  cache.lastHitWindow.reset();

  const bool seeThrough = g.seeThrough->value();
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
      const bool blurs = layer->shouldBlur();
      const bool xray = blurs && omarchyAmbientReadsBlur(layer);
      if (xray)
        scene.blurs.push_back(box);
      // A layer above the windows that Hyprland blurs live, every frame, from
      // what is under it: what glass_hold_fps holds still, whatever its shape.
      else if (omarchyAmbientGlassLayer(level, blurs, xray, omarchyAmbientBoxOf(box), omarchyAmbientBoxOf(scene.output)))
        omarchyAmbientAddGlass(layer, box, scene);
    }
  }

  // Asked only while something reads the blur; decoration:blur:enabled
  // going off leaves nothing that does.
  scene.blurRadius = scene.blurs.empty() ? 0 : omarchyAmbientBlurRadius(cache.blurRadius, scene.scale, now);

  const bool changed = !cache.valid || !omarchyAmbientSameScene(cache.scene, scene);
  // A walk that found nothing new waits twice as long for the next one.
  cache.revalidate = omarchyAmbientRevalidateNext(gate, changed);
  cache.inputWait = omarchyAmbientInputWaitNext(gate, changed);
  if (changed) {
    std::swap(cache.scene, cache.next);
    const auto &walked = cache.scene;
    view.output = walked.output;
    view.bare.clear();
    view.unoccluded.clear();
    view.blur.clear();
    view.glass.clear();
    view.visible = 0;
    view.occluded = live && !walked.occluders.empty();
    if (live) {
      view.bare = CRegion{walked.output};
      for (const auto &box : walked.cuts) {
        if (view.bare.empty())
          break;
        view.bare.subtract(CRegion{box});
      }
      view.unoccluded = CRegion{walked.output};
      for (const auto &box : walked.occluders)
        view.unoccluded.subtract(CRegion{box});
      view.bare.intersect(walked.output);
      view.unoccluded.intersect(walked.output);
      view.visible = omarchyAmbientArea(view.bare) * 100.0 / outputArea;
      for (const auto &box : walked.glass)
        view.glass.add(box);
      view.glass.intersect(walked.output);
    }
    for (const auto &box : walked.blurs)
      view.blur.add(box);
    view.blur.intersect(walked.output);
    view.blurReach = omarchyAmbientBlurReach(walked.scale, view.blur);
    view.version = ++g.lookVersion;
    cache.valid = true;
  }

  return finish(cursorOverWindow);
}

static void omarchyAmbientArmIn(const SP<CEventLoopTimer> &timer, OmarchyAmbientClock::duration delay) {
  delay = std::max<OmarchyAmbientClock::duration>(delay, std::chrono::milliseconds(1));
  timer->updateTimeout(std::chrono::duration_cast<std::chrono::nanoseconds>(delay));
}

// ambient_rects: what no opaque window hides, whether the pointer is over a
// window and whether it is on this output at all. Growth goes out at once (so
// does the pointer coming to the output or leaving a window), so a client can
// repaint what was just uncovered on the next frame; shrinking waits out a
// short debounce, so an animation does not flood socket2.
static void omarchyAmbientReportRects(const PHLMONITOR &monitor, const SOmarchyAmbientView &view) {
  auto &g = *g_pOmarchyAmbient;
  const auto now = OmarchyAmbientClock::now();
  auto [it, fresh] = g.rectsReported.try_emplace(monitor->m_name);
  auto &sent = it->second;
  const SOmarchyAmbientPointerState before{sent.cursorOverWindow, sent.pointerOnOutput}, after{view.cursorOverWindow, view.pointerOnOutput};
  const bool same = !fresh && before == after && (sent.version == view.version || omarchyAmbientSameRegion(sent.unoccluded, view.unoccluded));
  if (same) {
    sent.version = view.version;
    sent.pending = false;
    return;
  }
  const bool grew = fresh || omarchyAmbientPointerWoke(before, after) || !view.unoccluded.copy().subtract(sent.unoccluded).empty();
  if (grew || (sent.pending && now >= sent.due)) {
    sent.unoccluded = view.unoccluded;
    sent.version = view.version;
    sent.cursorOverWindow = view.cursorOverWindow;
    sent.pointerOnOutput = view.pointerOnOutput;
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
    if (g.reported.empty() && g.rectsReported.empty() && g.blur.empty() && g.looks.empty() && g.glass.empty())
      return nullptr;
    const bool had = g.reported.erase(monitor->m_name) > 0;
    const bool hadRects = g.rectsReported.erase(monitor->m_name) > 0;
    const bool hadBlur = g.blur.erase(monitor->m_name) > 0;
    const bool hadLook = g.looks.erase(monitor->m_name) > 0;
    const bool hadGlass = g.glass.erase(monitor->m_name) > 0;
    if (had || hadRects || hadBlur || hadLook || hadGlass) {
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
    // A query is always answered from a fresh walk, whatever the gate says.
    const auto &view = omarchyAmbientLook(monitor, std::nullopt, true);
    const auto name = omarchyAmbientStateName(view.state);
    if (json) {
      out += std::format("{}{{\"name\":{},\"state\":\"{}\",\"visible\":{:.2f},\"ambient\":{},\"output_box\":[{},{},{},{}],\"visible_rects\":{},"
                         "\"opaque_visible_rects\":{},\"cursor_over_window\":{},\"pointer_on_output\":{}}}",
                         first ? "" : ",", omarchyAmbientJsonString(monitor->m_name), name, view.visible, omarchyAmbientWatched(monitor),
                         std::lround(view.output.x), std::lround(view.output.y), std::lround(view.output.w), std::lround(view.output.h),
                         omarchyAmbientJsonRects(view.bare, view.output), omarchyAmbientJsonRects(view.unoccluded, view.output), view.cursorOverWindow,
                         view.pointerOnOutput);
    } else {
      out += std::format("{} {} {:.2f}\n", monitor->m_name, name, view.visible);
    }
    first = false;
  }
  if (json)
    out += "]";
  return {out};
}

// ---------------------------------------------------------------------------
// YUV backgrounds through GL_TEXTURE_EXTERNAL_OES.
//
// CGLTexture keeps its EGLImage and GL target private, and Hyprland offers no
// setter. An explicit template instantiation may name private members (the
// access check does not apply there), which hands the plugin pointers to
// exactly these three members and nothing else. A layout change in Hyprland
// fails to compile here instead of misbehaving.
template <typename Tag, typename Tag::type Member> struct SOmarchyAmbientExpose {
  friend typename Tag::type omarchyAmbientMember(Tag) { return Member; }
};
struct SOmarchyAmbientTexImage {
  using type = void *Render::GL::CGLTexture::*;
  friend type omarchyAmbientMember(SOmarchyAmbientTexImage);
};
struct SOmarchyAmbientTexTarget {
  using type = GLenum Render::GL::CGLTexture::*;
  friend type omarchyAmbientMember(SOmarchyAmbientTexTarget);
};
// CGLTexture's cache of glTexParameteri values: wrap s/t, mag/min filter and
// the four swizzles.
struct SOmarchyAmbientTexParams {
  using type = std::array<std::optional<GLint>, 8> Render::GL::CGLTexture::*;
  friend type omarchyAmbientMember(SOmarchyAmbientTexParams);
};
template struct SOmarchyAmbientExpose<SOmarchyAmbientTexImage, &Render::GL::CGLTexture::m_eglImage>;
template struct SOmarchyAmbientExpose<SOmarchyAmbientTexTarget, &Render::GL::CGLTexture::m_target>;
template struct SOmarchyAmbientExpose<SOmarchyAmbientTexParams, &Render::GL::CGLTexture::m_cachedStates>;

// Can this renderer sample an EGLImage through GL_TEXTURE_EXTERNAL_OES, and
// does Hyprland's ext.frag (the shader it draws TEXTURE_EXTERNAL with)
// compile here? Asked once, the first time it matters, once the renderer has
// its shaders. The variant asked for is the one Hyprland draws with.
static bool omarchyAmbientExternalCapable() {
  auto &g = *g_pOmarchyAmbient;
  if (g.external != eOmarchyAmbientProbe::UNKNOWN)
    return g.external == eOmarchyAmbientProbe::YES;
  const auto &gl = Render::GL::g_pHyprOpenGL;
  if (!gl || !gl->m_shadersInitialized || !gl->m_shaders) {
    g.externalReason = "no-renderer";
    return false;
  }
  const auto no = [&](const char *reason) {
    g.external = eOmarchyAmbientProbe::NO;
    g.externalReason = reason;
    return false;
  };
  if (!gl->m_proc.glEGLImageTargetTexture2DOES || !gl->m_proc.eglCreateImageKHR || !gl->m_proc.eglDestroyImageKHR)
    return no("no-egl-image");
  gl->makeEGLCurrent();
  const auto *vendor = reinterpret_cast<const char *>(glGetString(GL_VENDOR));
  g.glNvidia = vendor && omarchyAmbientVendorNvidia(vendor);
  const auto *extensions = reinterpret_cast<const char *>(glGetString(GL_EXTENSIONS));
  if (!extensions || !omarchyAmbientHasToken(extensions, "GL_OES_EGL_image_external_essl3"))
    return no("no-essl3");
  const auto shader = gl->getShaderVariant(Render::SH_FRAG_EXT, Render::SH_FEAT_ROUNDING | Render::SH_FEAT_DISCARD | Render::SH_FEAT_TINT);
  if (!shader || !shader->program())
    return no("ext-shader");
  g.external = eOmarchyAmbientProbe::YES;
  g.externalReason = "ok";
  return true;
}

// logic.hpp builds the import's attribute list from EGL's names by value;
// every one of them is checked here against EGL's own headers.
static_assert(sizeof(EGLint) == sizeof(int32_t));
static_assert(OMARCHY_AMBIENT_EGL_NONE == EGL_NONE && OMARCHY_AMBIENT_EGL_TRUE == EGL_TRUE && OMARCHY_AMBIENT_EGL_WIDTH == EGL_WIDTH && OMARCHY_AMBIENT_EGL_HEIGHT == EGL_HEIGHT);
static_assert(OMARCHY_AMBIENT_EGL_IMAGE_PRESERVED == EGL_IMAGE_PRESERVED_KHR && OMARCHY_AMBIENT_EGL_LINUX_DRM_FOURCC == EGL_LINUX_DRM_FOURCC_EXT);
static_assert(OMARCHY_AMBIENT_EGL_YUV_COLOR_SPACE_HINT == EGL_YUV_COLOR_SPACE_HINT_EXT && OMARCHY_AMBIENT_EGL_SAMPLE_RANGE_HINT == EGL_SAMPLE_RANGE_HINT_EXT);
static_assert(OMARCHY_AMBIENT_EGL_ITU_REC601 == EGL_ITU_REC601_EXT && OMARCHY_AMBIENT_EGL_ITU_REC709 == EGL_ITU_REC709_EXT && OMARCHY_AMBIENT_EGL_YUV_NARROW_RANGE == EGL_YUV_NARROW_RANGE_EXT);
static_assert(OMARCHY_AMBIENT_EGL_ITU_REC2020 == EGL_ITU_REC2020_EXT && OMARCHY_AMBIENT_EGL_YUV_FULL_RANGE == EGL_YUV_FULL_RANGE_EXT);
static_assert(OMARCHY_AMBIENT_MOD_CTRL == static_cast<uint32_t>(Input::HL_MODIFIER_CTRL) && OMARCHY_AMBIENT_MOD_ALT == static_cast<uint32_t>(Input::HL_MODIFIER_ALT) &&
              OMARCHY_AMBIENT_MOD_SUPER == static_cast<uint32_t>(Input::HL_MODIFIER_META));
static_assert(OMARCHY_AMBIENT_EGL_PLANE[0][0] == EGL_DMA_BUF_PLANE0_FD_EXT && OMARCHY_AMBIENT_EGL_PLANE[0][1] == EGL_DMA_BUF_PLANE0_OFFSET_EXT &&
              OMARCHY_AMBIENT_EGL_PLANE[0][2] == EGL_DMA_BUF_PLANE0_PITCH_EXT && OMARCHY_AMBIENT_EGL_PLANE[0][3] == EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT &&
              OMARCHY_AMBIENT_EGL_PLANE[0][4] == EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT);
static_assert(OMARCHY_AMBIENT_EGL_PLANE[1][0] == EGL_DMA_BUF_PLANE1_FD_EXT && OMARCHY_AMBIENT_EGL_PLANE[1][1] == EGL_DMA_BUF_PLANE1_OFFSET_EXT &&
              OMARCHY_AMBIENT_EGL_PLANE[1][2] == EGL_DMA_BUF_PLANE1_PITCH_EXT && OMARCHY_AMBIENT_EGL_PLANE[1][3] == EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT &&
              OMARCHY_AMBIENT_EGL_PLANE[1][4] == EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT);
static_assert(OMARCHY_AMBIENT_EGL_PLANE[2][0] == EGL_DMA_BUF_PLANE2_FD_EXT && OMARCHY_AMBIENT_EGL_PLANE[2][1] == EGL_DMA_BUF_PLANE2_OFFSET_EXT &&
              OMARCHY_AMBIENT_EGL_PLANE[2][2] == EGL_DMA_BUF_PLANE2_PITCH_EXT && OMARCHY_AMBIENT_EGL_PLANE[2][3] == EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT &&
              OMARCHY_AMBIENT_EGL_PLANE[2][4] == EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT);
static_assert(OMARCHY_AMBIENT_EGL_PLANE[3][0] == EGL_DMA_BUF_PLANE3_FD_EXT && OMARCHY_AMBIENT_EGL_PLANE[3][1] == EGL_DMA_BUF_PLANE3_OFFSET_EXT &&
              OMARCHY_AMBIENT_EGL_PLANE[3][2] == EGL_DMA_BUF_PLANE3_PITCH_EXT && OMARCHY_AMBIENT_EGL_PLANE[3][3] == EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT &&
              OMARCHY_AMBIENT_EGL_PLANE[3][4] == EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT);

// The same dmabuf imported again with its matrix and range named (BT.709 or
// BT.601 by its size, narrow range, or what hyprctl ambient yuv set for the
// output; see omarchyAmbientYUVHintFor); none when the driver says no, and
// the image Hyprland made stands. Any YUV layout goes through it: NV12,
// 10-bit P010 (two planes of 16-bit samples), three-plane YUV420.
static void *omarchyAmbientImportYUV(const Aquamarine::SDMABUFAttrs &attrs, const SOmarchyAmbientYUVHint &hint) {
  const auto &gl = Render::GL::g_pHyprOpenGL;
  if (!gl->m_exts.EXT_image_dma_buf_import)
    return nullptr;
  const SOmarchyAmbientDmabuf buffer{.width = int32_t(attrs.size.x),
                                     .height = int32_t(attrs.size.y),
                                     .format = attrs.format,
                                     .planes = attrs.planes,
                                     .fds = attrs.fds,
                                     .offsets = attrs.offsets,
                                     .strides = attrs.strides,
                                     .modifier = attrs.modifier};
  OmarchyAmbientEGLAttribs attribs{};
  if (!omarchyAmbientYUVAttribs(buffer, gl->m_exts.EXT_image_dma_buf_import_modifiers, hint, attribs))
    return nullptr;
  const auto image = gl->m_proc.eglCreateImageKHR(gl->m_eglDisplay, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attribs.data());
  return image == EGL_NO_IMAGE_KHR ? nullptr : image;
}

// A new GL texture name bound to the image through the external target, or 0.
// OpenGL never lets a name once bound to GL_TEXTURE_2D move to another
// target, so the texture gets a new name; the old one stays untouched until
// the new one works.
static GLuint omarchyAmbientBindExternal(void *image) {
  // Errors left by others would read as ours.
  for (int i = 0; i < 16 && glGetError() != GL_NO_ERROR; i++)
    ;
  GLuint id = 0;
  glGenTextures(1, &id);
  if (!id)
    return 0;
  glBindTexture(GL_TEXTURE_EXTERNAL_OES, id);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  Render::GL::g_pHyprOpenGL->m_proc.glEGLImageTargetTexture2DOES(GL_TEXTURE_EXTERNAL_OES, image);
  const GLenum error = glGetError();
  glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
  if (error != GL_NO_ERROR) {
    glDeleteTextures(1, &id);
    return 0;
  }
  return id;
}

// A buffer of a decoder's pool comes back with a new frame in it. Some
// drivers (NVIDIA's) take what a YUV EGLImage holds when it is attached to an
// external texture, not when it is sampled, so the texture would keep showing
// the frame the buffer held at its first commit. Each time a background
// commits such a buffer again, the image is attached to the texture again: no
// import, no new name, one GL call. Only the plugin makes external textures in
// Hyprland 0.57, so every one met here is one it rebound. Mesa's dmabuf images
// are coherent through the kernel's dma_fence, so by default (yuv_reattach =
// -1) only NVIDIA gets here and Mesa makes no GL call per commit.
static void omarchyAmbientRefreshYUV(const SP<CWLSurfaceResource> &surface, const SP<Render::ITexture> &tex) {
  if (!surface->m_current.updated.bits.buffer || !tex->isDMA() || !Render::GL::g_pHyprOpenGL)
    return;
  auto *glTex = static_cast<Render::GL::CGLTexture *>(tex.get());
  void *image = glTex->*omarchyAmbientMember(SOmarchyAmbientTexImage{});
  if (!image || glTex->*omarchyAmbientMember(SOmarchyAmbientTexTarget{}) != GL_TEXTURE_EXTERNAL_OES || !tex->m_texID)
    return;
  const auto &gl = Render::GL::g_pHyprOpenGL;
  gl->makeEGLCurrent();
  glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex->m_texID);
  gl->m_proc.glEGLImageTargetTexture2DOES(GL_TEXTURE_EXTERNAL_OES, image);
  glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
  g_pOmarchyAmbient->stats.yuvRefreshed++;
}

// What hyprctl ambient yuv set for an output: its own, else "*", else none.
static SOmarchyAmbientYUVOverride omarchyAmbientYUVOverrideFor(const PHLLS &layer) {
  const auto &overrides = g_pOmarchyAmbient->yuvOverrides;
  if (overrides.empty())
    return {};
  const auto monitor = layer->m_monitor.lock();
  if (monitor) {
    if (const auto it = overrides.find(monitor->m_name); it != overrides.end())
      return it->second;
  }
  const auto it = overrides.find(std::string_view{"*"});
  return it == overrides.end() ? SOmarchyAmbientYUVOverride{} : it->second;
}

static void omarchyAmbientCountYUVHint(const SOmarchyAmbientYUVHint &hint) {
  auto &stats = g_pOmarchyAmbient->stats;
  switch (omarchyAmbientYUVHintMatrix(hint)) {
  case eOmarchyAmbientYUVMatrix::BT2020: stats.yuvBt2020++; break;
  case eOmarchyAmbientYUVMatrix::BT709: stats.yuvBt709++; break;
  case eOmarchyAmbientYUVMatrix::BT601: stats.yuvBt601++; break;
  }
  if (hint.range == OMARCHY_AMBIENT_EGL_YUV_FULL_RANGE)
    stats.yuvFullRange++;
}

static SOmarchyAmbientYUVTexture &omarchyAmbientYUVRecord(const SP<Render::ITexture> &tex) {
  auto &records = g_pOmarchyAmbient->yuvTextures;
  std::erase_if(records, [](const auto &record) { return record.texture.expired(); });
  for (auto &record : records) {
    if (record.texture.lock() == tex)
      return record;
  }
  auto &record = records.emplace_back();
  record.texture = tex;
  return record;
}

// hyprctl ambient yuv changed what an output's frames are read as. A texture
// already on the external target keeps its GL name: its buffer is imported
// again with the new hint and attached to that name, and the image it had is
// destroyed once the new one is attached. Checked once per texture and
// epoch; a failed import leaves the texture as it was.
static void omarchyAmbientRehintYUV(const PHLLS &layer, const SP<CWLSurfaceResource> &surface, const SP<Render::ITexture> &tex) {
  auto &g = *g_pOmarchyAmbient;
  auto &record = omarchyAmbientYUVRecord(tex);
  if (record.epoch == g.yuvEpoch)
    return;
  record.epoch = g.yuvEpoch;
  const auto wanted = omarchyAmbientYUVHintFor(int(tex->m_size.x), int(tex->m_size.y), omarchyAmbientYUVOverrideFor(layer));
  if (record.hinted && record.hint == wanted)
    return;
  const auto &gl = Render::GL::g_pHyprOpenGL;
  const auto &buffer = surface->m_current.buffer;
  if (!gl || !buffer || buffer->m_texture != tex || !tex->m_texID)
    return;
  auto *glTex = static_cast<Render::GL::CGLTexture *>(tex.get());
  auto &image = glTex->*omarchyAmbientMember(SOmarchyAmbientTexImage{});
  if (!image || glTex->*omarchyAmbientMember(SOmarchyAmbientTexTarget{}) != GL_TEXTURE_EXTERNAL_OES)
    return;
  const auto attrs = buffer->dmabuf();
  if (!attrs.success || attrs.format != tex->m_drmFormat)
    return;
  gl->makeEGLCurrent();
  void *hinted = omarchyAmbientImportYUV(attrs, wanted);
  if (!hinted)
    return;
  for (int i = 0; i < 16 && glGetError() != GL_NO_ERROR; i++)
    ;
  glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex->m_texID);
  gl->m_proc.glEGLImageTargetTexture2DOES(GL_TEXTURE_EXTERNAL_OES, hinted);
  const GLenum error = glGetError();
  if (error != GL_NO_ERROR) {
    // Back to the image it had; the new one never showed.
    gl->m_proc.glEGLImageTargetTexture2DOES(GL_TEXTURE_EXTERNAL_OES, image);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
    gl->m_proc.eglDestroyImageKHR(gl->m_eglDisplay, hinted);
    return;
  }
  glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
  gl->m_proc.eglDestroyImageKHR(gl->m_eglDisplay, image);
  image = hinted;
  record.hint = wanted;
  record.hinted = true;
  g.stats.yuvRehinted++;
  omarchyAmbientCountYUVHint(wanted);
}

// ---------------------------------------------------------------------------
// The RGB copy of a YUV background for colour managed outputs (logic.hpp).
//
// ext.frag, the shader Hyprland draws an external texture with, has no colour
// management. Where Hyprland's CM shader runs (an HDR or wide gamut output),
// each new YUV frame is drawn 1:1 into an RGB texture of the background's own
// with a shader of the plugin's (the driver's YUV->RGB through
// samplerExternalOES, alpha 1), and the surface's current texture becomes
// that copy: an opaque RGBX texture with no image description, which
// Hyprland takes for sRGB and converts with SH_FEAT_CM like any other
// surface. The buffer keeps its own external texture; every look at a frame
// starts from the buffer's texture, never the surface's, which may be the
// copy. The blit touches no GL state of Hyprland's that it does not put back.

static constexpr const char *OMARCHY_AMBIENT_CM_VERT = R"(#version 300 es
out vec2 v_uv;
void main() {
  // One triangle over the whole target: (-1,-1), (3,-1), (-1,3).
  vec2 p = vec2(float((gl_VertexID & 1) << 2) - 1.0, float((gl_VertexID & 2) << 1) - 1.0);
  v_uv = p * 0.5 + 0.5;
  gl_Position = vec4(p, 0.0, 1.0);
}
)";

static constexpr const char *OMARCHY_AMBIENT_CM_FRAG = R"(#version 300 es
#extension GL_OES_EGL_image_external_essl3 : require
precision highp float;
uniform samplerExternalOES u_tex;
in vec2 v_uv;
layout(location = 0) out vec4 o_color;
void main() {
  o_color = vec4(texture(u_tex, v_uv).rgb, 1.0);
}
)";

// Everything of the context's state the blit or the copy's allocation
// changes, read before and put back after.
struct SOmarchyAmbientGLState {
  GLint drawFb = 0, readFb = 0, program = 0, activeTexture = GL_TEXTURE0, external0 = 0, texture2D0 = 0, vao = 0, sampler0 = 0;
  std::array<GLint, 4> viewport{};
  std::array<GLboolean, 4> colorMask{GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE};
  GLboolean scissor = GL_FALSE, blend = GL_FALSE, stencil = GL_FALSE, depth = GL_FALSE, cull = GL_FALSE;

  void save() {
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &drawFb);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &readFb);
    glGetIntegerv(GL_VIEWPORT, viewport.data());
    glGetIntegerv(GL_CURRENT_PROGRAM, &program);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &activeTexture);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_EXTERNAL_OES, &external0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture2D0);
    glGetIntegerv(GL_SAMPLER_BINDING, &sampler0);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
    glGetBooleanv(GL_COLOR_WRITEMASK, colorMask.data());
    scissor = glIsEnabled(GL_SCISSOR_TEST);
    blend = glIsEnabled(GL_BLEND);
    stencil = glIsEnabled(GL_STENCIL_TEST);
    depth = glIsEnabled(GL_DEPTH_TEST);
    cull = glIsEnabled(GL_CULL_FACE);
  }

  void restore() const {
    const auto enable = [](GLenum cap, GLboolean on) { on ? glEnable(cap) : glDisable(cap); };
    enable(GL_SCISSOR_TEST, scissor);
    enable(GL_BLEND, blend);
    enable(GL_STENCIL_TEST, stencil);
    enable(GL_DEPTH_TEST, depth);
    enable(GL_CULL_FACE, cull);
    glColorMask(colorMask[0], colorMask[1], colorMask[2], colorMask[3]);
    glBindVertexArray(GLuint(vao));
    glActiveTexture(GL_TEXTURE0);
    glBindSampler(0, GLuint(sampler0));
    glBindTexture(GL_TEXTURE_2D, GLuint(texture2D0));
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, GLuint(external0));
    glActiveTexture(GLenum(activeTexture));
    glUseProgram(GLuint(program));
    glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, GLuint(drawFb));
    glBindFramebuffer(GL_READ_FRAMEBUFFER, GLuint(readFb));
  }
};

static GLuint omarchyAmbientCMCompile(GLenum type, const char *source) {
  const GLuint shader = glCreateShader(type);
  if (!shader)
    return 0;
  glShaderSource(shader, 1, &source, nullptr);
  glCompileShader(shader);
  GLint ok = GL_FALSE;
  glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
  if (ok != GL_TRUE) {
    glDeleteShader(shader);
    return 0;
  }
  return shader;
}

// Storage for a copy of this size in this format, bound to a framebuffer of
// its own and checked complete. The caller saved the GL state.
static bool omarchyAmbientCMStorage(GLuint texture, GLuint fbo, eOmarchyAmbientCMFormat format, GLsizei width, GLsizei height) {
  glBindTexture(GL_TEXTURE_2D, texture);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  if (format == eOmarchyAmbientCMFormat::RGB10A2)
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB10_A2, width, height, 0, GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV, nullptr);
  else
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo);
  glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
  return glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
}

// Does the copy work here: the external target (omarchyAmbientExternalCapable),
// the blit's shader, and a framebuffer of RGB10_A2 or else RGBA8? Asked once,
// the first time it matters, like the external probe. Leaves the program and
// the empty vertex array the blit draws with.
static bool omarchyAmbientCMCapable() {
  auto &g = *g_pOmarchyAmbient;
  if (g.cmProbe != eOmarchyAmbientProbe::UNKNOWN)
    return g.cmProbe == eOmarchyAmbientProbe::YES;
  if (!omarchyAmbientExternalCapable()) {
    // Unknown until the external probe itself has an answer.
    if (g.external == eOmarchyAmbientProbe::NO) {
      g.cmProbe = eOmarchyAmbientProbe::NO;
      g.cmReason = "no-external";
    }
    return false;
  }
  const auto &gl = Render::GL::g_pHyprOpenGL;
  gl->makeEGLCurrent();
  const auto no = [&](const char *reason) {
    g.cmProbe = eOmarchyAmbientProbe::NO;
    g.cmReason = reason;
    return false;
  };
  SOmarchyAmbientGLState saved;
  saved.save();
  const GLuint vert = omarchyAmbientCMCompile(GL_VERTEX_SHADER, OMARCHY_AMBIENT_CM_VERT);
  const GLuint frag = omarchyAmbientCMCompile(GL_FRAGMENT_SHADER, OMARCHY_AMBIENT_CM_FRAG);
  GLuint program = 0;
  if (vert && frag) {
    program = glCreateProgram();
    glAttachShader(program, vert);
    glAttachShader(program, frag);
    glLinkProgram(program);
    GLint linked = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (linked != GL_TRUE) {
      glDeleteProgram(program);
      program = 0;
    }
  }
  if (vert)
    glDeleteShader(vert);
  if (frag)
    glDeleteShader(frag);
  if (!program) {
    saved.restore();
    return no("shader");
  }
  glUseProgram(program);
  glUniform1i(glGetUniformLocation(program, "u_tex"), 0);

  // The storage: a small framebuffer of each format, RGB10_A2 first.
  GLuint texture = 0, fbo = 0;
  glGenTextures(1, &texture);
  glGenFramebuffers(1, &fbo);
  const bool rgb10 = texture && fbo && omarchyAmbientCMStorage(texture, fbo, eOmarchyAmbientCMFormat::RGB10A2, 16, 16);
  const bool rgba8 = !rgb10 && texture && fbo && omarchyAmbientCMStorage(texture, fbo, eOmarchyAmbientCMFormat::RGBA8, 16, 16);
  GLuint vao = 0;
  glGenVertexArrays(1, &vao);
  saved.restore();
  if (fbo)
    glDeleteFramebuffers(1, &fbo);
  if (texture)
    glDeleteTextures(1, &texture);
  const auto format = omarchyAmbientPickCMFormat(rgb10, rgba8);
  if (format == eOmarchyAmbientCMFormat::NONE || !vao) {
    glDeleteProgram(program);
    if (vao)
      glDeleteVertexArrays(1, &vao);
    return no(vao ? "framebuffer" : "vertex-array");
  }
  g.cmProgram = program;
  g.cmVao = vao;
  g.cmFormat = format;
  g.cmProbe = eOmarchyAmbientProbe::YES;
  g.cmReason = "ok";
  return true;
}

// render:cm_enabled, read the way Hyprland stores it; on (its default) when
// it cannot be read.
static bool omarchyAmbientCMEnabled() {
  auto &g = *g_pOmarchyAmbient;
  if (!g.cmEnabledBound) {
    g.cmEnabledBound = true;
    const std::string name = "render:cm_enabled";
    const auto type = local__configValueTypeIdx(name);
    if (type == std::type_index(typeid(Config::BOOL)))
      g.cmEnabledBool = makeUnique<CConfigValue<Config::BOOL>>(name);
    else if (type == std::type_index(typeid(Config::INTEGER)))
      g.cmEnabledInt = makeUnique<CConfigValue<Config::INTEGER>>(name);
  }
  if (g.cmEnabledBool && g.cmEnabledBool->good())
    return **g.cmEnabledBool;
  if (g.cmEnabledInt && g.cmEnabledInt->good())
    return **g.cmEnabledInt != 0;
  return true;
}

static SOmarchyAmbientLayerHook *omarchyAmbientHookOf(const PHLLS &layer) {
  for (auto &hook : g_pOmarchyAmbient->layerHooks) {
    if (hook.layer == layer)
      return &hook;
  }
  return nullptr;
}

static bool omarchyAmbientAnyCMCopy() {
  return std::ranges::any_of(g_pOmarchyAmbient->layerHooks, [](const auto &hook) { return hook.cm.tex != nullptr; });
}

// The copy given back: the surface draws its buffer's own texture again if
// it drew the copy, and the texture and framebuffer go. Safe to call with
// no copy, and with the surface gone.
static void omarchyAmbientCMRelease(SOmarchyAmbientLayerHook &hook) {
  auto &cm = hook.cm;
  cm.stale = false;
  if (!cm.tex && !cm.fbo)
    return;
  const auto resource = hook.resource.lock();
  const auto surface = resource ? resource->m_surface.lock() : nullptr;
  if (surface && cm.tex && surface->m_current.texture == cm.tex) {
    const auto &buffer = surface->m_current.buffer;
    surface->m_current.texture = buffer ? buffer->m_texture : nullptr;
  }
  if (Render::GL::g_pHyprOpenGL)
    Render::GL::g_pHyprOpenGL->makeEGLCurrent();
  if (cm.fbo)
    glDeleteFramebuffers(1, &cm.fbo);
  cm.fbo = 0;
  cm.format = eOmarchyAmbientCMFormat::NONE;
  // ~CGLTexture deletes the name, unless the surface still holds it (then
  // Hyprland drops it with its own code later).
  cm.tex.reset();
}

// The copy sized for the frame, in the probed format: a CGLTexture of
// Hyprland's own make, storage and framebuffer of the plugin's. False when
// the framebuffer is not complete; the copy is then gone.
static bool omarchyAmbientCMAllocate(SOmarchyAmbientLayerHook &hook, const SP<Render::ITexture> &src) {
  auto &g = *g_pOmarchyAmbient;
  auto &cm = hook.cm;
  if (cm.tex && cm.fbo && cm.format == g.cmFormat && cm.tex->m_size == src->m_size)
    return true;
  omarchyAmbientCMRelease(hook);
  const auto drmFormat = omarchyAmbientCMDrmFormat(g.cmFormat);
  auto tex = makeShared<Render::GL::CGLTexture>(true);
  tex->allocate(src->m_size, drmFormat); // glGenTextures and a bind, no storage
  if (!tex->m_texID)
    return false;
  GLuint fbo = 0;
  glGenFramebuffers(1, &fbo);
  if (!fbo || !omarchyAmbientCMStorage(tex->m_texID, fbo, g.cmFormat, GLsizei(src->m_size.x), GLsizei(src->m_size.y))) {
    if (fbo)
      glDeleteFramebuffers(1, &fbo);
    return false;
  }
  tex->m_size = src->m_size;
  tex->m_drmFormat = drmFormat;
  tex->m_type = Render::TEXTURE_RGBX;
  tex->m_opaque = true;
  // No image description: sRGB, which Hyprland's CM shader takes to the
  // output's own.
  cm.tex = std::move(tex);
  cm.fbo = fbo;
  cm.format = g.cmFormat;
  return true;
}

// One frame of the external texture drawn into the copy, 1:1.
static bool omarchyAmbientCMBlit(SOmarchyAmbientLayerHook &hook, const SP<Render::ITexture> &src) {
  auto &g = *g_pOmarchyAmbient;
  if (src->m_size.x < 1 || src->m_size.y < 1 || !src->m_texID)
    return false;
  Render::GL::g_pHyprOpenGL->makeEGLCurrent();
  SOmarchyAmbientGLState saved;
  saved.save();
  const bool ok = omarchyAmbientCMAllocate(hook, src);
  if (ok) {
    auto &cm = hook.cm;
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, cm.fbo);
    glViewport(0, 0, GLsizei(src->m_size.x), GLsizei(src->m_size.y));
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glUseProgram(g.cmProgram);
    glActiveTexture(GL_TEXTURE0);
    glBindSampler(0, 0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, src->m_texID);
    glBindVertexArray(g.cmVao);
    // Every pixel is written: what the copy held before need not be kept.
    const GLenum attachment = GL_COLOR_ATTACHMENT0;
    glInvalidateFramebuffer(GL_DRAW_FRAMEBUFFER, 1, &attachment);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    cm.tex->m_transform = src->m_transform;
  }
  saved.restore();
  if (ok)
    glFlush();
  return ok;
}

// What the background's frame is drawn through on its output: the external
// texture as it is (SDR, the zero-copy path) or the RGB copy (colour
// managed outputs). `hidden`: the commit's clip left nothing of the
// background, so no blit is made now; one is owed (stale) and made before
// the output's next frame that shows it. `force`: blit even though the copy
// already shows this buffer (the hint or the mode changed, a stale copy).
static void omarchyAmbientCMFrame(const PHLLS &layer, const SP<CWLSurfaceResource> &surface, const SP<Render::ITexture> &tex, bool hidden, bool force) {
  auto &g = *g_pOmarchyAmbient;
  auto *hook = omarchyAmbientHookOf(layer);
  if (!hook)
    return;
  auto &cm = hook->cm;
  const auto monitor = layer->m_monitor.lock();
  SOmarchyAmbientCMOutput output;
  // The mode decides first: off and on need nothing of the output.
  if (g.yuvCmMode == eOmarchyAmbientYUVCMMode::AUTO && monitor)
    output = {.known = true, .inHDR = monitor->inHDR(), .noShaderCM = monitor->doesNoShaderCM(), .cmEnabled = omarchyAmbientCMEnabled()};
  const bool want = omarchyAmbientWantCMBlit(g.yuvCmMode, output);
  const bool external = tex->m_type == Render::TEXTURE_EXTERNAL;
  const SOmarchyAmbientCMFrame frame{.want = want,
                                     .external = external,
                                     .capable = want && external && omarchyAmbientCMCapable(),
                                     .failedSource = !cm.failed.expired() && cm.failed.lock() == tex,
                                     .showingCopy = cm.tex && surface->m_current.texture == cm.tex,
                                     .newBuffer = surface->m_current.updated.bits.buffer,
                                     .hidden = hidden,
                                     .force = force || cm.stale};
  switch (omarchyAmbientCMStepFor(frame)) {
  case eOmarchyAmbientCMStep::RELEASE: omarchyAmbientCMRelease(*hook); return;
  case eOmarchyAmbientCMStep::KEEP: return;
  case eOmarchyAmbientCMStep::SKIP:
    cm.stale = true;
    g.stats.yuvCmSkipped++;
    return;
  case eOmarchyAmbientCMStep::BLIT: break;
  }
  if (!omarchyAmbientCMBlit(*hook, tex)) {
    cm.failed = tex;
    g.stats.yuvCmFailed++;
    omarchyAmbientCMRelease(*hook);
    return;
  }
  cm.stale = false;
  surface->m_current.texture = cm.tex;
  g.stats.yuvCmBlits++;
}

// The background's current texture, if it is a YUV dmabuf Hyprland bound to
// GL_TEXTURE_2D, moves to GL_TEXTURE_EXTERNAL_OES. Runs right after Hyprland
// took a commit (the texture is the one of the buffer just committed, and
// nothing drew it yet) and when a background is first hooked. A texture
// belongs to its wl_buffer, so a client cycling through a few buffers costs
// one rebind each, ever.
//
// The EGLImage: CGLTexture owns m_eglImage outright (CHyprGLRenderer creates
// it and hands it over, ~CGLTexture destroys it, nothing else keeps it). An
// image imported again with its matrix named (BT.709 for HD, BT.601 for SD,
// both narrow range) replaces it only once the new texture name is bound to
// it; the old image is destroyed right then, once, and ~CGLTexture destroys
// the new one. When the import or the bind fails the texture keeps Hyprland's
// image and the driver's own matrix, and when nothing binds, it stays as it
// was.
//
// The frame is the buffer's texture, never the surface's: on a colour managed
// output the surface draws the RGB copy (omarchyAmbientCMFrame), which is
// decided last, once the buffer's texture is external.
static void omarchyAmbientExternalYUV(const PHLLS &layer, const SP<CWLSurfaceResource> &surface, const SP<Render::ITexture> &tex) {
  auto &g = *g_pOmarchyAmbient;
  if (tex->m_type == Render::TEXTURE_EXTERNAL) {
    if (g.yuvEpoch != 0)
      omarchyAmbientRehintYUV(layer, surface, tex);
    if (omarchyAmbientYUVReattach(g.yuvReattach->value(), g.glNvidia))
      omarchyAmbientRefreshYUV(surface, tex);
    return;
  }
  std::erase_if(g.yuvFailed, [](const auto &weak) { return weak.expired(); });
  const bool failedBefore = std::ranges::any_of(g.yuvFailed, [&](const auto &weak) { return weak.lock() == tex; });
  // Hyprland 0.57 has one renderer, GL: a dmabuf texture is a CGLTexture.
  if (!omarchyAmbientNeedsExternal({.format = tex->m_drmFormat, .external = false, .image = tex->isDMA(), .failedBefore = failedBefore},
                                   omarchyAmbientExternalCapable()))
    return;
  auto *glTex = static_cast<Render::GL::CGLTexture *>(tex.get());
  auto &image = glTex->*omarchyAmbientMember(SOmarchyAmbientTexImage{});
  if (!image)
    return;
  const auto &gl = Render::GL::g_pHyprOpenGL;
  gl->makeEGLCurrent();

  void *hinted = nullptr;
  const auto &buffer = surface->m_current.buffer;
  const auto hint = omarchyAmbientYUVHintFor(int(tex->m_size.x), int(tex->m_size.y), omarchyAmbientYUVOverrideFor(layer));
  if (buffer && buffer->m_texture == tex) {
    const auto attrs = buffer->dmabuf();
    if (attrs.success && attrs.format == tex->m_drmFormat)
      hinted = omarchyAmbientImportYUV(attrs, hint);
  }
  GLuint id = hinted ? omarchyAmbientBindExternal(hinted) : 0;
  if (!id && hinted) {
    gl->m_proc.eglDestroyImageKHR(gl->m_eglDisplay, hinted);
    hinted = nullptr;
  }
  if (!id)
    id = omarchyAmbientBindExternal(image);
  if (!id) {
    g.yuvFailed.push_back(tex);
    g.stats.yuvFailed++;
    return;
  }

  glDeleteTextures(1, &tex->m_texID);
  tex->m_texID = id;
  glTex->*omarchyAmbientMember(SOmarchyAmbientTexTarget{}) = GL_TEXTURE_EXTERNAL_OES;
  // The cached parameters were the old name's; the next setTexParameter sets
  // them on the new one.
  (glTex->*omarchyAmbientMember(SOmarchyAmbientTexParams{})).fill(std::nullopt);
  tex->m_type = Render::TEXTURE_EXTERNAL;
  tex->m_opaque = true;
  if (hinted) {
    gl->m_proc.eglDestroyImageKHR(gl->m_eglDisplay, image);
    image = hinted;
    omarchyAmbientCountYUVHint(hint);
  }
  auto &record = omarchyAmbientYUVRecord(tex);
  record.hint = hint;
  record.hinted = hinted != nullptr;
  record.epoch = g.yuvEpoch;
  g.stats.yuvRebound++;
}

// Runs right after Hyprland took a commit of a background, when it is first
// hooked, and when hyprctl ambient yuv or yuv_cm changed something (force).
// `hidden`: the commit's clip left nothing of the background showing.
static void omarchyAmbientUnlockYUV(const PHLLS &layer, bool hidden = false, bool force = false) {
  if (!omarchyAmbientBackground(layer))
    return;
  const auto resource = layer->m_layerSurface.lock();
  const auto surface = resource ? resource->m_surface.lock() : nullptr;
  if (!surface)
    return;
  const auto &buffer = surface->m_current.buffer;
  const auto tex = buffer ? buffer->m_texture : nullptr;
  // Cheap tests first: every frame of an RGB background ends at one of them.
  if (!tex || !omarchyAmbientFormatYUV(tex->m_drmFormat)) {
    // Gone from YUV (an RGB buffer, or none): any copy is given back.
    if (omarchyAmbientAnyCMCopy()) {
      if (auto *hook = omarchyAmbientHookOf(layer))
        omarchyAmbientCMRelease(*hook);
    }
    return;
  }
  omarchyAmbientExternalYUV(layer, surface, tex);
  omarchyAmbientCMFrame(layer, surface, tex, hidden, force);
}

// name=matrix/range, ... as hyprctl ambient yuv and caps print them.
static std::string omarchyAmbientYUVOverridesText() {
  std::string out;
  for (const auto &[name, over] : g_pOmarchyAmbient->yuvOverrides)
    out += std::format("{}{}={}/{}", out.empty() ? "" : ",", name, omarchyAmbientYUVMatrixName(over.matrix), omarchyAmbientYUVRangeName(over.range));
  return out.empty() ? "none" : out;
}

// Every background on screen read again at once (hyprctl ambient yuv or
// yuv_cm changed): its frame is imported or copied again and its output
// redrawn.
static void omarchyAmbientRedoYUV() {
  for (const auto &hook : g_pOmarchyAmbient->layerHooks) {
    const auto layer = hook.layer.lock();
    if (!layer || !layer->mapped())
      continue;
    omarchyAmbientUnlockYUV(layer, false, true);
    if (const auto monitor = layer->m_monitor.lock())
      g_pHyprRenderer->damageMonitor(monitor);
  }
}

// hyprctl ambient yuv [<OUTPUT> <matrix> [range]]: the matrix and range the
// YUV frames of an output's background are read with, when the size's rule
// is wrong for the stream (logic.hpp). Lasts until the plugin is unloaded.
// It reaches the textures already showing at once: each is imported again on
// its background's next commit, and the ones on screen right here.
static IPC::Socket1::SResponse omarchyAmbientYUVCMCommand(const IPC::Socket1::SRequest &request);

static IPC::Socket1::SResponse omarchyAmbientYUVCommand(const IPC::Socket1::SRequest &request) {
  auto &g = *g_pOmarchyAmbient;
  // "ambient yuv_cm" shares this prefix; Hyprland hands it here.
  if (omarchyAmbientIsYUVCMCommand(request.command))
    return omarchyAmbientYUVCMCommand(request);
  const auto command = omarchyAmbientParseYUV(request.command);
  if (!command)
    return {"usage: hyprctl ambient yuv [<OUTPUT|*> <bt601|bt709|bt2020|auto> [narrow|full|auto]]"};
  if (command->list)
    return {omarchyAmbientYUVOverridesText()};
  if (command->output != "*" && std::ranges::none_of(State::monitorState()->monitors(), [&](const auto &m) { return m && m->m_name == command->output; }) &&
      !command->over.empty())
    return {std::format("ambient yuv: no such output: {}", command->output)};
  const auto it = g.yuvOverrides.find(command->output);
  const SOmarchyAmbientYUVOverride before = it == g.yuvOverrides.end() ? SOmarchyAmbientYUVOverride{} : it->second;
  if (before == command->over)
    return {"ok"};
  if (command->over.empty())
    g.yuvOverrides.erase(it);
  else
    g.yuvOverrides.insert_or_assign(std::string(command->output), command->over);
  g.yuvEpoch++;
  omarchyAmbientRedoYUV();
  return {"ok"};
}

// hyprctl ambient yuv_cm [auto|on|off]: whether a YUV background's frames are
// copied to RGB for Hyprland's colour management (logic.hpp). No word prints
// the mode. Lasts until the plugin is unloaded; the backgrounds on screen
// change at once.
static IPC::Socket1::SResponse omarchyAmbientYUVCMCommand(const IPC::Socket1::SRequest &request) {
  auto &g = *g_pOmarchyAmbient;
  const auto command = omarchyAmbientParseYUVCM(request.command);
  if (!command)
    return {"usage: hyprctl ambient yuv_cm [auto|on|off]"};
  if (command->query)
    return {std::string(omarchyAmbientYUVCMModeName(g.yuvCmMode))};
  if (command->mode == g.yuvCmMode)
    return {"ok"};
  g.yuvCmMode = command->mode;
  omarchyAmbientRedoYUV();
  return {"ok"};
}

// hyprctl ambient caps [-j]: what this build can do and what it did.
static IPC::Socket1::SResponse omarchyAmbientCapsCommand(const IPC::Socket1::SRequest &request) {
  auto &g = *g_pOmarchyAmbient;
  const bool external = omarchyAmbientExternalCapable();
  omarchyAmbientCMCapable();
  const std::optional<bool> cmProbe =
      g.cmProbe == eOmarchyAmbientProbe::UNKNOWN ? std::nullopt : std::optional<bool>(g.cmProbe == eOmarchyAmbientProbe::YES);
#if defined(__x86_64__)
  const std::string arch = "x86_64";
#elif defined(__aarch64__)
  const std::string arch = "aarch64";
#else
  const std::string arch = "other";
#endif
  // The longest wait any output's revalidation backed off to; 0 with no look.
  uint64_t revalidateMs = 0;
  for (const auto &[_, cache] : g.looks)
    revalidateMs = std::max<uint64_t>(revalidateMs, uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(cache.revalidate).count()));
  // And the longest wait between two walks while keys or buttons go down.
  uint64_t inputWaitMs = 0;
  for (const auto &[_, cache] : g.looks)
    inputWaitMs = std::max<uint64_t>(inputWaitMs, uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(cache.inputWait).count()));
  using Field = std::pair<std::string, std::variant<uint64_t, std::string>>;
  const std::vector<Field> fields = {
      {"nv12_ext", uint64_t(external)},
      {"p010_ext", uint64_t(external)},
      {"nv12_ext_reason", g.externalReason},
      // Hyprland advertises no YUV format, and create checks the advertised
      // table; create_immed does not.
      {"yuv_import", std::string("create_immed")},
      {"yuv_rebound", g.stats.yuvRebound},
      {"yuv_bt709", g.stats.yuvBt709},
      {"yuv_bt601", g.stats.yuvBt601},
      {"yuv_bt2020", g.stats.yuvBt2020},
      {"yuv_full_range", g.stats.yuvFullRange},
      {"yuv_rehinted", g.stats.yuvRehinted},
      {"yuv_overrides", omarchyAmbientYUVOverridesText()},
      {"yuv_failed", g.stats.yuvFailed},
      {"yuv_refreshed", g.stats.yuvRefreshed},
      {"yuv_reattach", uint64_t(omarchyAmbientYUVReattach(g.yuvReattach->value(), g.glNvidia))},
      {"hdr_yuv_cm", std::string(omarchyAmbientProbeText(cmProbe))},
      {"hdr_yuv_cm_reason", g.cmReason},
      {"yuv_cm", std::string(omarchyAmbientYUVCMModeName(g.yuvCmMode))},
      {"yuv_cm_format", std::string(omarchyAmbientCMFormatName(g.cmFormat))},
      {"yuv_cm_active", uint64_t(std::ranges::count_if(g.layerHooks, [](const auto &hook) { return hook.cm.tex != nullptr; }))},
      {"yuv_cm_blits", g.stats.yuvCmBlits},
      {"yuv_cm_skipped", g.stats.yuvCmSkipped},
      {"yuv_cm_failed", g.stats.yuvCmFailed},
      {"scene_gate", uint64_t(g.sceneGate->value())},
      {"scene_generation", g.sceneGeneration},
      {"scene_walks", g.stats.sceneWalks},
      {"scene_cached", g.stats.sceneCached},
      {"scene_rechecked", g.stats.sceneRechecked},
      {"scene_revalidated", g.stats.sceneRevalidated},
      {"scene_revalidate_ms", revalidateMs},
      {"scene_input_events", g.stats.inputEvents},
      {"scene_input_walks", g.stats.sceneInputWalks},
      {"scene_input_wait_ms", inputWaitMs},
      {"clip_fast", g.stats.clipFast},
      {"clip_occluded", g.stats.clipOccluded},
      {"clip_rebuilt", g.stats.clipRebuilt},
      {"glass_hold_fps", uint64_t(std::max<Config::INTEGER>(0, g.glassHoldFps->value()))},
      {"glass_held", g.stats.glassHeld},
      {"glass_released", g.stats.glassReleased},
      {"arch", arch},
  };
  const bool json = request.format == IPC::Socket1::FORMAT_JSON;
  std::string out = json ? "{" : "";
  bool first = true;
  for (const auto &[name, value] : fields) {
    const auto text = std::holds_alternative<uint64_t>(value) ? std::to_string(std::get<uint64_t>(value)) : std::get<std::string>(value);
    if (json)
      out += std::format("{}\"{}\":{}", first ? "" : ",", name, std::holds_alternative<uint64_t>(value) ? text : omarchyAmbientJsonString(text));
    else
      out += std::format("{}={}\n", name, text);
    first = false;
  }
  if (json)
    out += "}";
  return {out};
}

// hyprctl keyword plugin:ambient:<name> <value>. Hyprland 0.57 is configured
// in Lua and has no keyword request of its own, so the plugin answers it for
// its values: the value is clamped like the config would, written where
// Hyprland keeps it (every value() reads it from there, at once), and lasts
// until the next config reload, like keyword did. hyprctl eval with
// hl.config({ plugin = { ambient = { ... } } }) works as well.
static IPC::Socket1::SResponse omarchyAmbientKeywordCommand(const IPC::Socket1::SRequest &request) {
  auto &g = *g_pOmarchyAmbient;
  const auto keyword = omarchyAmbientParseKeyword(request.command);
  if (!keyword)
    return {"usage: hyprctl keyword plugin:ambient:<name> <value>"};
  const std::string name = "plugin:ambient:" + std::string(keyword->name);
  const auto set = [&](int64_t min, int64_t max, const auto &write) -> IPC::Socket1::SResponse {
    const auto value = omarchyAmbientParseKeywordInt(keyword->value, min, max);
    if (!value)
      return {std::format("{}: not a value: {}", name, keyword->value)};
    write(*value);
    // Settings the walk reads (occlude_opacity, see_through, ...) take effect
    // at the next look, not the next event.
    g.sceneGeneration++;
    return {"ok"};
  };
  const auto intValue = [&](const SP<Config::Values::CIntValue> &v) {
    return set(v->m_min.value_or(std::numeric_limits<int64_t>::min()), v->m_max.value_or(std::numeric_limits<int64_t>::max()), [&](int64_t value) {
      CConfigValue<Config::INTEGER> store{name};
      *store.ptr() = value;
    });
  };
  const auto boolValue = [&] {
    return set(0, 1, [&](int64_t value) {
      CConfigValue<Config::BOOL> store{name};
      *store.ptr() = value != 0;
    });
  };
  for (const auto *v : {&g.minVisible, &g.blurFps, &g.blurFpsRest, &g.occludeOpacity, &g.glassHoldFps, &g.yuvReattach})
    if (name == (*v)->name())
      return intValue(*v);
  for (const auto *v : {&g.seeThrough, &g.clipDamage, &g.sceneGate})
    if (name == (*v)->name())
      return boolValue();
  return {std::format("{}: no such option", name)};
}

// How long a background waits between two blur recomputes; none for 0.
// At rest (the pointer over a window, or on another output: the scene is not
// following it either way), blur_fps_rest (default 3) further caps
// full-output blur recomputes to save GPU power while working in apps.
static std::optional<OmarchyAmbientClock::duration> omarchyAmbientBlurInterval(bool rest = false) {
  const auto fps = omarchyAmbientBlurFps(g_pOmarchyAmbient->blurFps->value(), g_pOmarchyAmbient->blurFpsRest->value(), rest);
  if (fps <= 0)
    return std::nullopt;
  return std::chrono::duration_cast<OmarchyAmbientClock::duration>(std::chrono::duration<double>(1.0 / double(fps)));
}

// What a commit's damage is cut to on this output: built when the look's
// regions, the background's box or the hold changed, and handed out as it is
// otherwise. A video commits 24 to 240 times a second over a scene that
// changes a few times a minute.
static const std::shared_ptr<const SOmarchyAmbientClip> &omarchyAmbientClipFor(SOmarchyAmbientLookCache &cache, const SOmarchyAmbientView &view, const CBox &geometry,
                                                                               bool holding) {
  auto &slot = cache.clips[omarchyAmbientClipSlot(holding)];
  const auto key = omarchyAmbientClipKey(view.version, omarchyAmbientBoxOf(geometry), holding);
  if (!slot.clip || !omarchyAmbientClipFresh(slot.key, key)) {
    auto clip = std::make_shared<SOmarchyAmbientClip>();
    clip->global = view.unoccluded.copy().intersect(CRegion{geometry});
    if (holding)
      clip->global.subtract(view.glass);
    clip->local = clip->global.copy().translate(-geometry.pos());
    slot.clip = std::move(clip);
    slot.key = key;
    g_pOmarchyAmbient->stats.clipRebuilt++;
  }
  return slot.clip;
}

// Did a background map on this output within the last second? Its fade in
// (and the one fading out under it) is not held.
static bool omarchyAmbientGlassGraceOn(const PHLMONITOR &monitor, OmarchyAmbientClock::time_point now) {
  for (const auto &hook : g_pOmarchyAmbient->layerHooks) {
    if (!omarchyAmbientGlassGrace(now, hook.mappedAt))
      continue;
    const auto layer = hook.layer.lock();
    if (layer && layer->m_monitor.lock() == monitor)
      return true;
  }
  return false;
}

// The glass gets what was held back: all of it, or the whole output when the
// glass sat elsewhere while the hold ran.
static void omarchyAmbientDamageGlass(const SOmarchyAmbientView &view, const SOmarchyAmbientGlassClock &clock) {
  if (omarchyAmbientGlassMoved(clock, view.version))
    g_pHyprRenderer->damageBox(view.output);
  else if (!view.glass.empty())
    g_pHyprRenderer->damageRegion(view.glass);
}

// Computes surface-local logical damage for a dmabuf commit without going
// through Hyprland 0.57 CWLSurface::computeDamage, which forgets to subtract
// viewport.source.pos() when wp_viewport.set_source crops the buffer.
// Consumes m_current.damage and m_current.bufferDamage.
static CRegion omarchyAmbientComputeDmabufDamage(const SP<CWLSurfaceResource> &surface, const CBox &geometry) {
  auto &current = surface->m_current;
  if (!current.texture)
    return {};
  const auto bufSize = current.bufferSize;
  if (bufSize.x <= 0 || bufSize.y <= 0 || geometry.w <= 0 || geometry.h <= 0)
    return {};
  CRegion bufDamage = current.accumulateBufferDamage();
  if (bufDamage.empty())
    return {};
  bufDamage.transform(Math::wlTransformToHyprutils(current.transform), bufSize.x, bufSize.y);
  const SOmarchyAmbientSize tBuf =
      current.transform % 2 == 1 ? SOmarchyAmbientSize{bufSize.y, bufSize.x} : SOmarchyAmbientSize{bufSize.x, bufSize.y};
  const SOmarchyAmbientSize surfSize{geometry.w, geometry.h};
  const SOmarchyAmbientBox vpSrc = current.viewport.hasSource ? omarchyAmbientBoxOf(current.viewport.source) : SOmarchyAmbientBox{};
  CRegion out;
  for (const auto &r : omarchyAmbientRects(bufDamage)) {
    const SOmarchyAmbientBox br{double(r.x1), double(r.y1), double(r.x2 - r.x1), double(r.y2 - r.y1)};
    if (const auto mapped = omarchyAmbientMapBufferDamageRect(br, tBuf, current.scale, current.viewport.hasSource, vpSrc, surfSize))
      out.add(CBox{mapped->x, mapped->y, mapped->w, mapped->h});
  }
  return out;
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
  // A commit that changes the layer's size, anchor, margin or layer may change
  // what the next look finds (one of these names moving to another layer).
  if (const auto own = hook.resource.lock(); own && own->m_current.committed != 0)
    omarchyAmbientSceneDirty();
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
  // A viewported buffer (fewer pixels than the output shows, scaled up) has
  // its destination in both, so it is clipped like any other (logic.hpp).
  const auto size = omarchyAmbientCommitSize({current.size.x, current.size.y}, current.scale, monitor->m_scale, current.viewport.hasDestination,
                                             {current.viewport.destination.x, current.viewport.destination.y});
  if (!omarchyAmbientCommitKeepsSize(size, {layer->m_geometry.w, layer->m_geometry.h}))
    return;
  const auto wlSurface = layer->wlSurface();
  if (!wlSurface || wlSurface->resource() != surface)
    return;

  const uint64_t walksBefore = g.stats.sceneWalks;
  const auto &view = omarchyAmbientLook(monitor);
  // A walk taken for this very commit needs no second one (see below).
  const bool walkedNow = g.stats.sceneWalks != walksBefore;
  // Two words for the blur throttle, so it takes no second look after
  // onCommit and copies no region of this one.
  g.commit.reachVersion = view.version;
  g.commit.blurRest = omarchyAmbientBlurRest(view.cursorOverWindow, view.pointerOnOutput);
  g.commit.reachKnown = true;
  // An output that is off draws nothing; it gets Hyprland's damage as usual,
  // ready for when it comes back on.
  if (view.state == eOmarchyAmbientState::OFF)
    return;
  const CBox geometry = layer->m_geometry;
  const auto pos = geometry.pos();
  const bool dmabuf = surface->m_current.buffer && !surface->m_current.buffer->isSynchronous();
  const bool live = view.state == eOmarchyAmbientState::VISIBLE || view.state == eOmarchyAmbientState::COVERED;

  // Glass hold: what a layer above the windows blurs live is left out of this
  // commit's damage unless the hold is due to let go. Only a dmabuf's damage
  // can be cut. A commit that comes once the hold is due lets go by itself;
  // the timer only catches up for a scene that stopped committing.
  bool holding = false;
  if (const auto setting = g.glassHoldFps->value(); setting > 0 && dmabuf && live && !view.glass.empty()) {
    auto &clock = g.glass[monitor->m_name];
    const auto now = OmarchyAmbientClock::now();
    const int fps = omarchyAmbientGlassFps(setting, omarchyAmbientGlassGraceOn(monitor, now));
    // The look a hold beginning with this commit is cut by.
    if (!clock.owed)
      clock.heldVersion = view.version;
    bool catchUp = false;
    if (omarchyAmbientGlassRelease(clock, now, fps, &catchUp)) {
      g.stats.glassReleased++;
      // Held commits damaged parts of the glass this one may not touch.
      if (catchUp)
        omarchyAmbientDamageGlass(view, clock);
    } else {
      holding = true;
      g.stats.glassHeld++;
      if (!g.glassTimer->armed())
        omarchyAmbientArmIn(g.glassTimer, omarchyAmbientGlassDue(clock, fps) - now);
    }
  }

  // The fast path: no opaque window anywhere on the output and a background
  // inside it keep every bit of the commit's damage. No region is cut. The
  // other path cuts it to the look's cached clip, built once per scene.
  const bool fast = live && omarchyAmbientClipFast(!view.occluded, holding, omarchyAmbientBoxOf(geometry), omarchyAmbientBoxOf(view.output));
  // The look's cache, where the view lives too; only the other path asks.
  SOmarchyAmbientLookCache *lookCache = nullptr;
  if (fast) {
    g.commit.ownClip = CRegion{geometry};
    g.stats.clipFast++;
  } else {
    lookCache = &g.looks[monitor->m_name];
    g.commit.cut = omarchyAmbientClipFor(*lookCache, view, geometry, holding);
    g.stats.clipOccluded++;
  }
  g.commit.geometry = geometry;
  g.commit.clipped = true;

  // A dmabuf keeps its damage until Hyprland takes it, so it is consumed here,
  // mapped accurately through wp_viewport.source, clipped, and emitted in
  // omarchyAmbientAfterCommit (leaving m_current damage empty so Hyprland's
  // onCommit->damageSurface does not run its buggy un-translated viewport
  // source crop). An SHM buffer was uploaded already, and its damage is left
  // alone.
  if (dmabuf) {
    CRegion damage = omarchyAmbientComputeDmabufDamage(surface, geometry);
    g.commit.surfaceDamage = !damage.empty();
    g.commit.damage = damage.copy().translate(pos);
    if (fast) {
      g.commit.keptIsDamage = true;
    } else {
      CRegion kept = damage.copy().intersect(g.commit.cut->local);
      // The look may have reused a walk from before a window moved without
      // an event (an IPC dispatch with animations off). Damage cut to nothing
      // draws no frame, so the scene gets no frame callback and commits
      // nothing more: a stale clip would stall it for good. Such a commit is
      // clipped again by a fresh walk. A scene that really is hidden gets no
      // frames and commits no more, so this costs a walk or two.
      //
      // Not when the hold alone cut it (glass over all the commit changed):
      // without the hold the same look keeps some of it, and the glass timer
      // draws the frame the scene waits for.
      if (kept.empty() && !damage.empty() && !walkedNow &&
          !(holding && !damage.copy().intersect(omarchyAmbientClipFor(*lookCache, view, geometry, false)->local).empty())) {
        const auto &fresh = omarchyAmbientLook(monitor, std::nullopt, true);
        g.stats.sceneRechecked++;
        g.commit.reachVersion = fresh.version;
        g.commit.blurRest = omarchyAmbientBlurRest(fresh.cursorOverWindow, fresh.pointerOnOutput);
        g.commit.cut = omarchyAmbientClipFor(*lookCache, fresh, geometry, holding);
        kept = damage.copy().intersect(g.commit.cut->local);
      }
      damage = std::move(kept);
      g.commit.kept = damage.copy().translate(pos);
    }
    surface->m_current.damage.clear();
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
    commit.blurRest = omarchyAmbientBlurRest(view->cursorOverWindow, view->pointerOnOutput);
  }
  const auto interval = omarchyAmbientBlurInterval(commit.blurRest);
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
      changed = std::move(commit.damage);
      effective = commit.keptIsDamage ? changed.copy() : std::move(commit.kept);
      if (!commit.surfaceDamage && newBuffer) {
        effective.add(commit.clip());
        changed.add(commit.geometry);
      }
    } else if (commit.surfaceDamage || newBuffer) {
      effective = commit.clip();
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
  // Whatever became of the commit, the buffer it brought is drawn right. A
  // commit whose clip kept nothing of the background (every bit of it under
  // opaque windows) makes no RGB copy; the copy is owed until it shows.
  const bool hidden = commit.active && commit.clipped && layer && commit.layer == layer && commit.clip().empty();
  omarchyAmbientUnlockYUV(layer, hidden);
  if (!commit.active || !layer || commit.layer != layer)
    return;

  if (commit.clipped) {
    // onCommit set the size again from the surface; if it ever stops doing
    // so, the layer keeps the geometry it had.
    if (layer->m_geometry.w <= 0 && layer->m_geometry.h <= 0)
      layer->m_geometry = commit.geometry;
    // Emit the viewport-accurate clipped dmabuf damage here (before commit's
    // regions are moved into omarchyAmbientThrottleBlur), or the clip when a
    // new buffer arrived with no damage at all.
    const auto resource = layer->m_layerSurface.lock();
    const auto surface = resource ? resource->m_surface.lock() : nullptr;
    if (!commit.synchronous && commit.surfaceDamage) {
      const CRegion &emit = commit.keptIsDamage ? commit.damage : commit.kept;
      if (!emit.empty())
        g_pHyprRenderer->damageRegion(emit);
    } else if (!commit.surfaceDamage && surface && surface->m_current.updated.bits.buffer && !commit.clip().empty()) {
      g_pHyprRenderer->damageRegion(commit.clip());
    }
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
    const bool rest =
        lit != g.looks.end() && lit->second.valid && omarchyAmbientBlurRest(lit->second.view.cursorOverWindow, lit->second.view.pointerOnOutput);
    const auto interval = omarchyAmbientBlurInterval(rest);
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

// Glass hold owed: the scene stopped (paused, SIGSTOPped, or left without a
// frame callback by a hold that cut all of its damage) on a frame whose
// damage the glass never got. Once no commit was held for a moment and the
// hold is due, the glass is damaged, so what is behind it catches up with
// the last frame. Commits still coming let go of the hold themselves when it
// is due, and the timer damages nothing: it looks again later.
static void omarchyAmbientGlassTick(SP<CEventLoopTimer> self, void *) {
  auto &g = *g_pOmarchyAmbient;
  const auto now = OmarchyAmbientClock::now();
  const auto setting = g.glassHoldFps->value();
  std::optional<OmarchyAmbientClock::duration> next;
  for (const auto &monitor : State::monitorState()->monitors()) {
    const auto it = g.glass.find(monitor->m_name);
    if (it == g.glass.end() || !it->second.owed)
      continue;
    auto &clock = it->second;
    std::optional<OmarchyAmbientClock::duration> wait;
    if (!omarchyAmbientGlassCatchUp(clock, now, omarchyAmbientGlassFps(setting, false), &wait)) {
      if (wait)
        next = next ? std::min(*next, *wait) : *wait;
      continue;
    }
    const auto lit = g.looks.find(monitor->m_name);
    if (lit != g.looks.end() && lit->second.valid) {
      g.stats.glassReleased++;
      omarchyAmbientDamageGlass(lit->second.view, clock);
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
  const auto interval = omarchyAmbientBlurInterval(omarchyAmbientBlurRest(view.cursorOverWindow, view.pointerOnOutput));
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

// Before a frame of an output: a background whose RGB copy was skipped while
// nothing of it showed gets its blit once some of it shows again (a window
// moved away from a scene that stopped committing). One look at the hooks;
// nothing when no copy is owed.
static void omarchyAmbientCMCatchUp(const PHLMONITOR &monitor) {
  auto &g = *g_pOmarchyAmbient;
  if (std::ranges::none_of(g.layerHooks, [](const auto &hook) { return hook.cm.stale; }))
    return;
  const auto it = g.looks.find(monitor->m_name);
  if (it == g.looks.end() || !it->second.valid)
    return;
  const auto &view = it->second.view;
  if (view.state != eOmarchyAmbientState::VISIBLE && view.state != eOmarchyAmbientState::COVERED)
    return;
  for (auto &hook : g.layerHooks) {
    if (!hook.cm.stale)
      continue;
    const auto layer = hook.layer.lock();
    if (!layer || layer->m_monitor.lock() != monitor || view.unoccluded.copy().intersect(CRegion{layer->m_geometry}).empty())
      continue;
    // Releases or blits this hook's copy; the hook list itself stays put.
    omarchyAmbientUnlockYUV(layer, false, true);
  }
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

// The hooks of layers that are gone, with their RGB copies.
static void omarchyAmbientDropGoneHooks() {
  auto &g = *g_pOmarchyAmbient;
  std::erase_if(g.layerHooks, [](auto &hook) {
    if (!hook.layer.expired() && !hook.resource.expired())
      return false;
    omarchyAmbientCMRelease(hook);
    return true;
  });
}

static void omarchyAmbientHookLayer(const PHLLS &layer) {
  auto &g = *g_pOmarchyAmbient;
  omarchyAmbientDropGoneHooks();
  if (!layer || !omarchyAmbientNamespace(layer->m_namespace))
    return;
  const auto resource = layer->m_layerSurface.lock();
  if (!resource)
    return;
  for (auto &hook : g.layerHooks) {
    if (hook.layer == layer && hook.resource == resource) {
      hook.primed = false;
      hook.mappedAt = OmarchyAmbientClock::now();
      omarchyAmbientUnlockYUV(layer);
      return;
    }
  }

  auto &hook = g.layerHooks.emplace_back();
  hook.layer = layer;
  hook.resource = resource;
  hook.mappedAt = OmarchyAmbientClock::now();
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
  // A buffer committed before the hook existed is drawn right too.
  omarchyAmbientUnlockYUV(layer);
}

// The scene gate's own signals, for what Hyprland's event bus does not say.
//
// Any other layer: a commit that changes its size, anchor, margin or layer
// (Hyprland arranges the output's layers again), its input region (what of an
// overlay counts as covering the background), what it asked to have blurred,
// or the size of its buffer moves or reshapes what a look finds. A bar that
// only repaints costs these few tests, and one that sets the same input
// region again with every frame is not taken for a change. The backgrounds
// have their own hook.
static void omarchyAmbientWatchLayer(const PHLLS &layer) {
  auto &g = *g_pOmarchyAmbient;
  std::erase_if(g.layerWatches, [](const auto &watch) { return watch.layer.expired() || watch.resource.expired(); });
  if (!layer || omarchyAmbientNamespace(layer->m_namespace))
    return;
  const auto resource = layer->m_layerSurface.lock();
  if (!resource)
    return;
  for (const auto &watch : g.layerWatches) {
    if (watch.layer == layer && watch.resource == resource)
      return;
  }
  auto &watch = g.layerWatches.emplace_back();
  watch.layer = layer;
  watch.resource = resource;
  CRegion input;
  bool inputInfinite = true;
  if (const auto surface = resource->m_surface.lock()) {
    input = surface->m_current.input;
    inputInfinite = surface->m_current.inputIsInfinite;
  }
  // Ours runs after CLayerSurface::onCommit, which was listening first: the
  // geometry is the one the commit left.
  watch.commit = resource->m_events.commit.listen(
      [ref = PHLLSREF{layer}, weak = WP<CLayerShellResource>{resource}, last = CBox{layer->m_geometry}, input = std::move(input), inputInfinite]() mutable {
        const auto layer = ref.lock();
        const auto resource = weak.lock();
        if (!layer || !resource)
          return;
        bool dirty = resource->m_current.committed != 0;
        if (const auto surface = resource->m_surface.lock()) {
          const auto &current = surface->m_current;
          dirty = dirty || current.updated.bits.backgroundEffect;
          if (current.updated.bits.input && (current.inputIsInfinite != inputInfinite || !omarchyAmbientSameRegion(current.input, input))) {
            input = current.input;
            inputInfinite = current.inputIsInfinite;
            dirty = true;
          }
        }
        if (!omarchyAmbientSameBox(last, layer->m_geometry)) {
          last = layer->m_geometry;
          dirty = true;
        }
        if (dirty)
          omarchyAmbientSceneDirty();
      });
}

// A window: its size changing, animated or not (CWindow::m_events.resize,
// sent from the size's own update). A resize by an IPC dispatch with
// animations off is announced this way. Hyprland 0.57 has no such signal for
// a window's position: a move alone is left to the revalidating walk.
static void omarchyAmbientWatchWindow(const PHLWINDOW &window) {
  auto &g = *g_pOmarchyAmbient;
  std::erase_if(g.windowWatches, [](const auto &watch) { return watch.window.expired(); });
  if (!window)
    return;
  for (const auto &watch : g.windowWatches) {
    if (watch.window == window)
      return;
  }
  auto &watch = g.windowWatches.emplace_back();
  watch.window = window;
  watch.resize = window->m_events.resize.listen([] { omarchyAmbientSceneDirty(); });
}

// An output: its power state and its mode. Turning off draws no frame to
// take a look before, so the liveness check runs right after instead of
// within its second, armed or not.
static void omarchyAmbientWatchMonitor(const PHLMONITOR &monitor) {
  auto &g = *g_pOmarchyAmbient;
  std::erase_if(g.monitorWatches, [](const auto &watch) { return watch.monitor.expired(); });
  if (!monitor)
    return;
  for (const auto &watch : g.monitorWatches) {
    if (watch.monitor == monitor)
      return;
  }
  const auto changed = [] {
    if (!g_pOmarchyAmbient)
      return;
    auto &g = *g_pOmarchyAmbient;
    g.sceneGeneration++;
    if (g.timer && !g.reported.empty())
      omarchyAmbientArmIn(g.timer, std::chrono::milliseconds(1));
  };
  auto &watch = g.monitorWatches.emplace_back();
  watch.monitor = monitor;
  watch.dpms = monitor->m_events.dpmsChanged.listen(changed);
  watch.mode = monitor->m_events.modeChanged.listen(changed);
}

static void omarchyAmbientHookAll() {
  for (const auto &monitor : State::monitorState()->allMonitors())
    omarchyAmbientWatchMonitor(monitor);
  for (const auto &monitor : State::monitorState()->monitors()) {
    for (const auto &level : monitor->m_layerSurfaceLayers) {
      for (const auto &ref : level) {
        omarchyAmbientHookLayer(ref.lock());
        omarchyAmbientWatchLayer(ref.lock());
      }
    }
  }
  for (const auto &window : Desktop::windowState()->windows())
    omarchyAmbientWatchWindow(window);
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
  // Any layer mapping or unmapping may move a bar.
  omarchyAmbientSceneDirty();
  // Opened: its later commits are watched. Closed: the watches of layers
  // that are gone are dropped.
  omarchyAmbientWatchLayer(opened ? layer : nullptr);
  if (!layer || !(omarchyAmbientOwn(layer->m_namespace) || omarchyAmbientNamespace(layer->m_namespace)))
    return;
  if (opened)
    omarchyAmbientHookLayer(layer);
  else if (auto *hook = omarchyAmbientHookOf(layer))
    omarchyAmbientCMRelease(*hook); // made again from the next frame if it maps again
  if (!opened)
    omarchyAmbientDropGoneHooks();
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
  g.glassHoldFps = makeShared<Config::Values::CIntValue>(
      "plugin:ambient:glass_hold_fps", "Times a second what a layer above the windows blurs live gets an Ambient background's damage (0: every frame, off)", 0,
      Config::Values::SIntValueOptions{.min = 0, .max = 240});
  g.sceneGate = makeShared<Config::Values::CBoolValue>(
      "plugin:ambient:scene_gate", "Reuse the last walk over windows and bars until Hyprland reports a change (walking again 100 ms after one, then ever less often, at least every 2 s)", true);
  g.yuvReattach = makeShared<Config::Values::CIntValue>(
      "plugin:ambient:yuv_reattach", "Attach a YUV background's image to its texture again on each commit (-1: NVIDIA only, 0: never, 1: always)", -1,
      Config::Values::SIntValueOptions{.min = -1, .max = 1});
  HyprlandAPI::addConfigValueV2(handle, g.minVisible);
  HyprlandAPI::addConfigValueV2(handle, g.seeThrough);
  HyprlandAPI::addConfigValueV2(handle, g.clipDamage);
  HyprlandAPI::addConfigValueV2(handle, g.blurFps);
  HyprlandAPI::addConfigValueV2(handle, g.blurFpsRest);
  HyprlandAPI::addConfigValueV2(handle, g.occludeOpacity);
  HyprlandAPI::addConfigValueV2(handle, g.glassHoldFps);
  HyprlandAPI::addConfigValueV2(handle, g.sceneGate);
  HyprlandAPI::addConfigValueV2(handle, g.yuvReattach);

  g.command = HyprlandAPI::registerHyprCtlCommand(handle, IPC::Socket1::SCommand{.name = "ambient", .match = IPC::Socket1::COMMAND_MATCH_EXACT, .handler = omarchyAmbientCommand});
  // An exact command of its own: hyprctl ambient keeps its OUTPUT STATE PCT
  // lines untouched.
  g.capsCommand =
      HyprlandAPI::registerHyprCtlCommand(handle, IPC::Socket1::SCommand{.name = "ambient caps", .match = IPC::Socket1::COMMAND_MATCH_EXACT, .handler = omarchyAmbientCapsCommand});
  g.keywordCommand = HyprlandAPI::registerHyprCtlCommand(
      handle, IPC::Socket1::SCommand{.name = std::string(OMARCHY_AMBIENT_KEYWORD_PREFIX), .match = IPC::Socket1::COMMAND_MATCH_PREFIX, .handler = omarchyAmbientKeywordCommand});
  // A prefix of its own as well: "ambient" and "ambient caps" match exactly.
  g.yuvCommand = HyprlandAPI::registerHyprCtlCommand(
      handle, IPC::Socket1::SCommand{.name = std::string(OMARCHY_AMBIENT_YUV_PREFIX), .match = IPC::Socket1::COMMAND_MATCH_PREFIX, .handler = omarchyAmbientYUVCommand});

  g.timer = makeShared<CEventLoopTimer>(std::nullopt, omarchyAmbientTick, nullptr);
  g.rectsTimer = makeShared<CEventLoopTimer>(std::nullopt, omarchyAmbientRectsTick, nullptr);
  g.blurTimer = makeShared<CEventLoopTimer>(std::nullopt, omarchyAmbientBlurTick, nullptr);
  g.glassTimer = makeShared<CEventLoopTimer>(std::nullopt, omarchyAmbientGlassTick, nullptr);
  g_pEventLoopManager->addTimer(g.timer);
  g_pEventLoopManager->addTimer(g.rectsTimer);
  g_pEventLoopManager->addTimer(g.blurTimer);
  g_pEventLoopManager->addTimer(g.glassTimer);
  omarchyAmbientRefreshCosmetic();

  auto &events = Event::bus()->m_events;
  // Before each frame of an output with an Ambient background: anything that
  // moves on screen draws a frame there first.
  g.listeners.push_back(events.render.pre.listen([](PHLMONITOR monitor) {
    if (!monitor)
      return;
    if (const auto view = omarchyAmbientReport(monitor))
      omarchyAmbientBlurCatchUp(monitor, *view);
    omarchyAmbientCMCatchUp(monitor);
  }));
  // A hardware cursor moves without drawing a frame. Only the pointer
  // entering or leaving a window or the output is looked into, and not again
  // while a change waits out its debounce.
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
      // Fast reject monitors the pointer is not on, when it was neither on
      // them nor over a window there.
      const SOmarchyAmbientPointerState sent{it->second.cursorOverWindow, it->second.pointerOnOutput};
      const bool on = omarchyAmbientPointInBox(pointer.x, pointer.y, omarchyAmbientBoxOf(monitor->logicalBox()));
      if (omarchyAmbientPointerSkip(sent, on))
        continue;
      if (on != sent.pointerOnOutput || omarchyAmbientCursorOverWindow(monitor, pointer) != sent.cursorOverWindow)
        omarchyAmbientReport(monitor, pointer);
    }
  }));
  g.listeners.push_back(events.layer.opened.listen([](PHLLS layer) { omarchyAmbientLayerChanged(layer, true); }));
  g.listeners.push_back(events.layer.closed.listen([](PHLLS layer) { omarchyAmbientLayerChanged(layer, false); }));
  // The scene gate: everything after which a window, bar or workspace may sit
  // elsewhere, show or hide, or hide the background differently. A drag in
  // flight and animations are caught by omarchyAmbientMoving on every look.
  const auto dirty = [] { omarchyAmbientSceneDirty(); };
  auto &w = events.window;
  for (auto *signal : {&w.open, &w.openLate, &w.close, &w.fullscreen, &w.floating, &w.pin, &w.updateRules})
    g.listeners.push_back(signal->listen(dirty));
  // A window's own resize signal says what no event of the bus does.
  g.listeners.push_back(w.open.listen([](PHLWINDOW window) { omarchyAmbientWatchWindow(window); }));
  g.listeners.push_back(w.destroy.listen(dirty));
  g.listeners.push_back(w.minimize.listen(dirty));
  g.listeners.push_back(w.updateState.listen(dirty));
  g.listeners.push_back(w.moveToWorkspace.listen(dirty));
  g.listeners.push_back(events.layer.updateRules.listen(dirty));
  auto &ws = events.workspace;
  g.listeners.push_back(ws.active.listen(dirty));
  g.listeners.push_back(ws.specialActive.listen(dirty));
  g.listeners.push_back(ws.moveToMonitor.listen(dirty));
  g.listeners.push_back(ws.createdLate.listen(dirty));
  g.listeners.push_back(ws.removed.listen(dirty));
  auto &mon = events.monitor;
  for (auto *signal : {&mon.newMon, &mon.destroyMon, &mon.added, &mon.removed})
    g.listeners.push_back(signal->listen(dirty));
  // An output's power state and mode are signals of the output itself.
  for (auto *signal : {&mon.newMon, &mon.added})
    g.listeners.push_back(signal->listen([](PHLMONITOR monitor) { omarchyAmbientWatchMonitor(monitor); }));
  g.listeners.push_back(mon.layoutChanged.listen(dirty));
  g.listeners.push_back(events.config.props_refreshed.listen(dirty));
  // Keys and buttons announce nothing: they ask for a revalidation soon
  // (logic.hpp), so typing walks no scene a key and resets no backoff.
  const auto input = [](bool mayBind) {
    auto &g = *g_pOmarchyAmbient;
    g.inputAt = OmarchyAmbientClock::now();
    g.stats.inputEvents++;
    if (!mayBind)
      return;
    for (auto &[_, cache] : g.looks)
      cache.inputWait = OMARCHY_AMBIENT_INPUT_WAIT_MIN;
  };
  g.listeners.push_back(events.input.mouse.button.listen([input](IPointer::SButtonEvent, Event::SCallbackInfo &) { input(false); }));
  g.listeners.push_back(events.input.keyboard.key.listen([input](IKeyboard::SKeyEvent event, Event::SCallbackInfo &) {
    if (event.state != WL_KEYBOARD_KEY_STATE_PRESSED)
      return;
    input(g_pInputManager && omarchyAmbientKeyMayBind(static_cast<uint32_t>(g_pInputManager->getModsFromAllKBs())));
  }));
  g.listeners.push_back(events.gesture.swipe.begin.listen(dirty));
  g.listeners.push_back(events.gesture.swipe.end.listen(dirty));
  g.listeners.push_back(events.monitor.removed.listen([](PHLMONITOR monitor) {
    if (!monitor)
      return;
    g_pOmarchyAmbient->reported.erase(monitor->m_name);
    g_pOmarchyAmbient->rectsReported.erase(monitor->m_name);
    g_pOmarchyAmbient->blur.erase(monitor->m_name);
    g_pOmarchyAmbient->looks.erase(monitor->m_name);
    g_pOmarchyAmbient->glass.erase(monitor->m_name);
    omarchyAmbientSyncTimer();
    omarchyAmbientCancelBlurTimerIfIdle();
  }));
  g.listeners.push_back(events.config.reloaded.listen([] {
    omarchyAmbientRefreshCosmetic();
    omarchyAmbientSceneDirty();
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
  // Every surface draws its buffer's own texture again before the copies,
  // the blit's program and its vertex array go.
  for (auto &hook : g.layerHooks)
    omarchyAmbientCMRelease(hook);
  if ((g.cmProgram || g.cmVao) && Render::GL::g_pHyprOpenGL) {
    Render::GL::g_pHyprOpenGL->makeEGLCurrent();
    if (g.cmProgram)
      glDeleteProgram(g.cmProgram);
    if (g.cmVao)
      glDeleteVertexArrays(1, &g.cmVao);
  }
  g.cmProgram = 0;
  g.cmVao = 0;
  g.layerHooks.clear();
  g.layerWatches.clear();
  g.windowWatches.clear();
  g.monitorWatches.clear();
  omarchyAmbientRemoveTimer(g.timer);
  omarchyAmbientRemoveTimer(g.rectsTimer);
  omarchyAmbientRemoveTimer(g.blurTimer);
  omarchyAmbientRemoveTimer(g.glassTimer);
  if (g.command)
    HyprlandAPI::unregisterHyprCtlCommand(g.handle, g.command);
  if (g.capsCommand)
    HyprlandAPI::unregisterHyprCtlCommand(g.handle, g.capsCommand);
  if (g.keywordCommand)
    HyprlandAPI::unregisterHyprCtlCommand(g.handle, g.keywordCommand);
  if (g.yuvCommand)
    HyprlandAPI::unregisterHyprCtlCommand(g.handle, g.yuvCommand);
  g_pOmarchyAmbient.reset();
}
