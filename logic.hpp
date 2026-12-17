// omarchy-hyprland-ambient: the decisions the plugin makes that need nothing
// of Hyprland, kept apart so tools/unit.cpp checks them without a compositor.
// Everything here is constexpr or inline and named OmarchyAmbient, like the
// rest of the plugin.
#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <charconv>
#include <drm_fourcc.h>
#include <optional>
#include <string_view>

using OmarchyAmbientClock = std::chrono::steady_clock;

// ---------------------------------------------------------------------------
// YUV dmabufs. Hyprland 0.57 imports every dmabuf as GL_TEXTURE_2D (the
// GL_TEXTURE_EXTERNAL_OES branch of CGLTexture is commented out), which a YUV
// EGLImage cannot be sampled through: it draws black or garbage. These are
// the formats that need the external target.
constexpr bool omarchyAmbientFormatYUV(uint32_t format) {
  switch (format & ~DRM_FORMAT_BIG_ENDIAN) {
  // two planes, chroma subsampled
  case DRM_FORMAT_NV12:
  case DRM_FORMAT_NV21:
  case DRM_FORMAT_NV16:
  case DRM_FORMAT_NV61:
  case DRM_FORMAT_NV24:
  case DRM_FORMAT_NV42:
  case DRM_FORMAT_P010:
  case DRM_FORMAT_P012:
  case DRM_FORMAT_P016:
  case DRM_FORMAT_P210:
#ifdef DRM_FORMAT_NV15
  case DRM_FORMAT_NV15:
#endif
#ifdef DRM_FORMAT_NV20
  case DRM_FORMAT_NV20:
  case DRM_FORMAT_NV30:
#endif
#ifdef DRM_FORMAT_P030
  case DRM_FORMAT_P030:
#endif
  // three planes
  case DRM_FORMAT_YUV410:
  case DRM_FORMAT_YVU410:
  case DRM_FORMAT_YUV411:
  case DRM_FORMAT_YVU411:
  case DRM_FORMAT_YUV420:
  case DRM_FORMAT_YVU420:
  case DRM_FORMAT_YUV422:
  case DRM_FORMAT_YVU422:
  case DRM_FORMAT_YUV444:
  case DRM_FORMAT_YVU444:
#ifdef DRM_FORMAT_Q410
  case DRM_FORMAT_Q410:
  case DRM_FORMAT_Q401:
#endif
#ifdef DRM_FORMAT_S010
  case DRM_FORMAT_S010:
  case DRM_FORMAT_S210:
  case DRM_FORMAT_S410:
#endif
#ifdef DRM_FORMAT_S012
  case DRM_FORMAT_S012:
  case DRM_FORMAT_S212:
  case DRM_FORMAT_S412:
#endif
#ifdef DRM_FORMAT_S016
  case DRM_FORMAT_S016:
  case DRM_FORMAT_S216:
  case DRM_FORMAT_S416:
#endif
  // packed
  case DRM_FORMAT_YUYV:
  case DRM_FORMAT_YVYU:
  case DRM_FORMAT_UYVY:
  case DRM_FORMAT_VYUY:
  case DRM_FORMAT_AYUV:
  case DRM_FORMAT_XYUV8888:
  case DRM_FORMAT_VUY888:
  case DRM_FORMAT_VUY101010:
  case DRM_FORMAT_Y210:
  case DRM_FORMAT_Y212:
  case DRM_FORMAT_Y216:
  case DRM_FORMAT_Y410:
  case DRM_FORMAT_Y412:
  case DRM_FORMAT_Y416:
  case DRM_FORMAT_XVYU2101010:
  case DRM_FORMAT_XVYU12_16161616:
  case DRM_FORMAT_XVYU16161616:
    return true;
  default:
    return false;
  }
}

// The matrix a YUV frame of this size was most likely encoded with: BT.709
// from 720p up (HD), BT.601 below (SD), the convention every player follows
// when the stream says nothing. The bit depth changes nothing: a 10-bit P010
// frame from a hardware decoder follows the same rule. Both are asked for by
// name: EGL_EXT_image_dma_buf_import leaves the matrix of an image imported
// without EGL_YUV_COLOR_SPACE_HINT_EXT to the driver, and NVIDIA, Mesa and
// AGX do not agree on it.
//
// A stream that says otherwise (BT.2020 HDR-less 4K, a full range camera or
// screen capture) cannot tell the compositor: Wayland's dmabuf protocol
// carries no matrix. `hyprctl ambient yuv <OUTPUT> <matrix> [range]` names
// it for an output's background by hand.
enum class eOmarchyAmbientYUVMatrix : uint8_t { BT601, BT709, BT2020 };
enum class eOmarchyAmbientYUVRange : uint8_t { NARROW, FULL };

constexpr eOmarchyAmbientYUVMatrix omarchyAmbientYUVMatrix(int width, int height) {
  return height >= 720 || width >= 1280 ? eOmarchyAmbientYUVMatrix::BT709 : eOmarchyAmbientYUVMatrix::BT601;
}

// EGL's names by value, so the attribute list of an import is built and
// checked here without EGL's headers. main.cpp asserts every one of them
// against <EGL/egl.h> and <EGL/eglext.h>.
inline constexpr int32_t OMARCHY_AMBIENT_EGL_NONE = 0x3038, OMARCHY_AMBIENT_EGL_TRUE = 1, OMARCHY_AMBIENT_EGL_HEIGHT = 0x3056, OMARCHY_AMBIENT_EGL_WIDTH = 0x3057,
                         OMARCHY_AMBIENT_EGL_IMAGE_PRESERVED = 0x30D2, OMARCHY_AMBIENT_EGL_LINUX_DRM_FOURCC = 0x3271, OMARCHY_AMBIENT_EGL_YUV_COLOR_SPACE_HINT = 0x327B,
                         OMARCHY_AMBIENT_EGL_SAMPLE_RANGE_HINT = 0x327C, OMARCHY_AMBIENT_EGL_ITU_REC601 = 0x327F, OMARCHY_AMBIENT_EGL_ITU_REC709 = 0x3280,
                         OMARCHY_AMBIENT_EGL_ITU_REC2020 = 0x3281, OMARCHY_AMBIENT_EGL_YUV_FULL_RANGE = 0x3282, OMARCHY_AMBIENT_EGL_YUV_NARROW_RANGE = 0x3283;
// Per plane: fd, offset, pitch, modifier low and high.
inline constexpr int32_t OMARCHY_AMBIENT_EGL_PLANE[4][5] = {
    {0x3272, 0x3273, 0x3274, 0x3443, 0x3444}, {0x3275, 0x3276, 0x3277, 0x3445, 0x3446}, {0x3278, 0x3279, 0x327A, 0x3447, 0x3448}, {0x3440, 0x3441, 0x3442, 0x3449, 0x344A}};

// What the import says of a frame's colours: its matrix, and narrow range
// (16-235, or 64-940 of 10 bits), which is what video decoders hand out.
struct SOmarchyAmbientYUVHint {
  int32_t colorSpace = 0, range = 0;
  constexpr bool operator==(const SOmarchyAmbientYUVHint &) const = default;
};

constexpr SOmarchyAmbientYUVHint omarchyAmbientYUVHint(eOmarchyAmbientYUVMatrix matrix, eOmarchyAmbientYUVRange range = eOmarchyAmbientYUVRange::NARROW) {
  return {matrix == eOmarchyAmbientYUVMatrix::BT2020  ? OMARCHY_AMBIENT_EGL_ITU_REC2020 :
          matrix == eOmarchyAmbientYUVMatrix::BT709 ? OMARCHY_AMBIENT_EGL_ITU_REC709 :
                                                      OMARCHY_AMBIENT_EGL_ITU_REC601,
          range == eOmarchyAmbientYUVRange::FULL ? OMARCHY_AMBIENT_EGL_YUV_FULL_RANGE : OMARCHY_AMBIENT_EGL_YUV_NARROW_RANGE};
}

// What `hyprctl ambient yuv` set for an output: either half may be left to
// the rule above (auto).
struct SOmarchyAmbientYUVOverride {
  std::optional<eOmarchyAmbientYUVMatrix> matrix;
  std::optional<eOmarchyAmbientYUVRange> range;
  constexpr bool operator==(const SOmarchyAmbientYUVOverride &) const = default;
  constexpr bool empty() const { return !matrix && !range; }
};

// The hint of a frame of this size on an output with this override: what was
// named by hand, the size's matrix and narrow range for the rest.
constexpr SOmarchyAmbientYUVHint omarchyAmbientYUVHintFor(int width, int height, const SOmarchyAmbientYUVOverride &over = {}) {
  return omarchyAmbientYUVHint(over.matrix.value_or(omarchyAmbientYUVMatrix(width, height)), over.range.value_or(eOmarchyAmbientYUVRange::NARROW));
}

constexpr eOmarchyAmbientYUVMatrix omarchyAmbientYUVHintMatrix(const SOmarchyAmbientYUVHint &hint) {
  return hint.colorSpace == OMARCHY_AMBIENT_EGL_ITU_REC2020 ? eOmarchyAmbientYUVMatrix::BT2020 :
         hint.colorSpace == OMARCHY_AMBIENT_EGL_ITU_REC709  ? eOmarchyAmbientYUVMatrix::BT709 :
                                                              eOmarchyAmbientYUVMatrix::BT601;
}

constexpr std::string_view omarchyAmbientYUVMatrixName(const std::optional<eOmarchyAmbientYUVMatrix> &matrix) {
  if (!matrix)
    return "auto";
  return *matrix == eOmarchyAmbientYUVMatrix::BT2020 ? "bt2020" : *matrix == eOmarchyAmbientYUVMatrix::BT709 ? "bt709" : "bt601";
}

constexpr std::string_view omarchyAmbientYUVRangeName(const std::optional<eOmarchyAmbientYUVRange> &range) {
  if (!range)
    return "auto";
  return *range == eOmarchyAmbientYUVRange::FULL ? "full" : "narrow";
}

// hyprctl ambient yuv [<OUTPUT> <matrix> [range]]. No argument lists what is
// set. <OUTPUT> is an output's name or * for every output without one of its
// own; <matrix> is bt601, bt709, bt2020 or auto; [range] is narrow, full or
// auto (auto when left out). `auto auto` forgets the output's override.
// Anything else is refused: a typo must not pass for auto.
struct SOmarchyAmbientYUVCommand {
  bool list = false;
  std::string_view output;
  SOmarchyAmbientYUVOverride over;
};

constexpr std::string_view OMARCHY_AMBIENT_YUV_PREFIX = "ambient yuv";

constexpr std::optional<SOmarchyAmbientYUVCommand> omarchyAmbientParseYUV(std::string_view command) {
  if (!command.starts_with(OMARCHY_AMBIENT_YUV_PREFIX))
    return std::nullopt;
  command.remove_prefix(OMARCHY_AMBIENT_YUV_PREFIX.size());
  if (!command.empty() && command.front() != ' ' && command.front() != '\t' && command.front() != '\n')
    return std::nullopt; // "ambient yuvx"
  std::array<std::string_view, 3> words;
  size_t count = 0;
  while (true) {
    while (!command.empty() && (command.front() == ' ' || command.front() == '\t' || command.front() == '\n'))
      command.remove_prefix(1);
    if (command.empty())
      break;
    if (count == words.size())
      return std::nullopt;
    const auto end = command.find_first_of(" \t\n");
    words[count++] = command.substr(0, end);
    command.remove_prefix(end == std::string_view::npos ? command.size() : end);
  }
  if (count == 0)
    return SOmarchyAmbientYUVCommand{.list = true, .output = {}, .over = {}};
  if (count < 2)
    return std::nullopt;
  SOmarchyAmbientYUVCommand out{.list = false, .output = words[0], .over = {}};
  if (words[1] == "bt601")
    out.over.matrix = eOmarchyAmbientYUVMatrix::BT601;
  else if (words[1] == "bt709")
    out.over.matrix = eOmarchyAmbientYUVMatrix::BT709;
  else if (words[1] == "bt2020")
    out.over.matrix = eOmarchyAmbientYUVMatrix::BT2020;
  else if (words[1] != "auto")
    return std::nullopt;
  if (count == 3) {
    if (words[2] == "narrow")
      out.over.range = eOmarchyAmbientYUVRange::NARROW;
    else if (words[2] == "full")
      out.over.range = eOmarchyAmbientYUVRange::FULL;
    else if (words[2] != "auto")
      return std::nullopt;
  }
  return out;
}

// A dmabuf as the import needs it, apart from Aquamarine's type.
struct SOmarchyAmbientDmabuf {
  int32_t width = 0, height = 0;
  uint32_t format = 0;
  int planes = 0;
  std::array<int, 4> fds{-1, -1, -1, -1};
  std::array<uint32_t, 4> offsets{}, strides{};
  uint64_t modifier = DRM_FORMAT_MOD_INVALID;
};

// 6 for the size and format, 10 a plane at most, 4 of hints, 2 and the end.
using OmarchyAmbientEGLAttribs = std::array<int32_t, 64>;

// The attribute list eglCreateImageKHR(EGL_LINUX_DMA_BUF_EXT) takes for a YUV
// dmabuf with its matrix and range named. Returns how many entries it wrote,
// EGL_NONE included, or 0 for a buffer that cannot be imported (no size, no
// plane or more than four, a missing fd). `modifiers` says whether the driver
// has EGL_EXT_image_dma_buf_import_modifiers; a buffer without a modifier
// names none either way. One plane (YUYV), two (NV12, 10-bit P010 with the
// same layout in 16-bit samples) and three (YUV420) all go the same way.
constexpr size_t omarchyAmbientYUVAttribs(const SOmarchyAmbientDmabuf &buffer, bool modifiers, const SOmarchyAmbientYUVHint &hint, OmarchyAmbientEGLAttribs &out) {
  if (buffer.width <= 0 || buffer.height <= 0 || buffer.planes <= 0 || buffer.planes > 4)
    return 0;
  for (int plane = 0; plane < buffer.planes; plane++) {
    if (buffer.fds[size_t(plane)] < 0)
      return 0;
  }
  const bool withModifier = modifiers && buffer.modifier != DRM_FORMAT_MOD_INVALID;
  size_t i = 0;
  out[i++] = OMARCHY_AMBIENT_EGL_WIDTH;
  out[i++] = buffer.width;
  out[i++] = OMARCHY_AMBIENT_EGL_HEIGHT;
  out[i++] = buffer.height;
  out[i++] = OMARCHY_AMBIENT_EGL_LINUX_DRM_FOURCC;
  out[i++] = int32_t(buffer.format);
  for (int plane = 0; plane < buffer.planes; plane++) {
    const auto &name = OMARCHY_AMBIENT_EGL_PLANE[plane];
    out[i++] = name[0];
    out[i++] = buffer.fds[size_t(plane)];
    out[i++] = name[1];
    out[i++] = int32_t(buffer.offsets[size_t(plane)]);
    out[i++] = name[2];
    out[i++] = int32_t(buffer.strides[size_t(plane)]);
    if (withModifier) {
      out[i++] = name[3];
      out[i++] = int32_t(uint32_t(buffer.modifier & 0xFFFFFFFF));
      out[i++] = name[4];
      out[i++] = int32_t(uint32_t(buffer.modifier >> 32));
    }
  }
  out[i++] = OMARCHY_AMBIENT_EGL_YUV_COLOR_SPACE_HINT;
  out[i++] = hint.colorSpace;
  out[i++] = OMARCHY_AMBIENT_EGL_SAMPLE_RANGE_HINT;
  out[i++] = hint.range;
  out[i++] = OMARCHY_AMBIENT_EGL_IMAGE_PRESERVED;
  out[i++] = OMARCHY_AMBIENT_EGL_TRUE;
  out[i++] = OMARCHY_AMBIENT_EGL_NONE;
  return i;
}

constexpr size_t omarchyAmbientYUVAttribs(const SOmarchyAmbientDmabuf &buffer, bool modifiers, eOmarchyAmbientYUVMatrix matrix, OmarchyAmbientEGLAttribs &out) {
  return omarchyAmbientYUVAttribs(buffer, modifiers, omarchyAmbientYUVHint(matrix), out);
}

// What the plugin knows of a texture the background just committed.
struct SOmarchyAmbientTextureFacts {
  uint32_t format = 0;
  bool external = false;     // already sampled through GL_TEXTURE_EXTERNAL_OES
  bool image = false;        // backed by an EGLImage (a dmabuf)
  bool failedBefore = false; // a rebind of this very texture failed once
};

// Is it a YUV dmabuf still bound to GL_TEXTURE_2D, which the plugin may move
// to the external target? Once per texture: a rebound one is external, a
// failed one is never tried again.
constexpr bool omarchyAmbientNeedsExternal(const SOmarchyAmbientTextureFacts &facts, bool capable) {
  return capable && facts.image && !facts.external && !facts.failedBefore && omarchyAmbientFormatYUV(facts.format);
}

// Is `token` one of the space separated words of `list` (a GL or EGL
// extension string)? GL_OES_EGL_image_external is a prefix of
// GL_OES_EGL_image_external_essl3, so a substring search would lie.
constexpr bool omarchyAmbientHasToken(std::string_view list, std::string_view token) {
  if (token.empty())
    return false;
  size_t at = 0;
  while ((at = list.find(token, at)) != std::string_view::npos) {
    const bool startOk = at == 0 || list[at - 1] == ' ';
    const size_t end = at + token.size();
    const bool endOk = end == list.size() || list[end] == ' ';
    if (startOk && endOk)
      return true;
    at = end;
  }
  return false;
}

// ---------------------------------------------------------------------------
// The scene gate. A look gathers the boxes of every window and layer; most
// looks find what the last one found, since a background commits every frame
// while nothing else moves. A look walks again only when one of these says
// the scene may have changed.
struct SOmarchyAmbientGateInput {
  bool enabled = true;           // plugin:ambient:scene_gate
  bool force = false;            // hyprctl ambient: always the truth, now
  bool valid = false;            // the cache holds a walked scene
  uint64_t generation = 0;       // bumped by Hyprland's window/layer/workspace/monitor/config/gesture events
  uint64_t walkedGeneration = 0; // the generation the cached scene was walked at
  bool keyChanged = false;       // output box, scale, mode or a setting the walk reads changed
  bool moving = false;           // a geometry animation in flight, or a window being dragged
  OmarchyAmbientClock::duration sinceWalk{};
  OmarchyAmbientClock::duration revalidate{}; // what no event announces is caught within this
  // A key or a mouse button went down since the cached scene was walked, and
  // how long a walk waits after the last one while that is so (see below).
  bool inputPending = false;
  OmarchyAmbientClock::duration inputWait{};
};

// The catch-all backs off. It starts at 100 ms; every revalidation that walks
// and finds the scene as the last walk left it doubles the wait, up to 2 s
// (100, 200, 400, 800, 1600, 2000), so a still desktop is walked every other
// second instead of ten times a second. Anything that says the scene may have
// changed puts it back to 100 ms at once: an event, a changed key, an
// animation or a drag, and a walk that found the scene changed. So what no
// event announces is seen no later than about as long as the desktop had been
// still before it, and never later than 2 s.
inline constexpr OmarchyAmbientClock::duration OMARCHY_AMBIENT_REVALIDATE_MIN = std::chrono::milliseconds(100);
inline constexpr OmarchyAmbientClock::duration OMARCHY_AMBIENT_REVALIDATE_MAX = std::chrono::milliseconds(2000);

constexpr OmarchyAmbientClock::duration omarchyAmbientRevalidateClamp(OmarchyAmbientClock::duration interval) {
  return std::clamp(interval, OMARCHY_AMBIENT_REVALIDATE_MIN, OMARCHY_AMBIENT_REVALIDATE_MAX);
}

// The wait after a walk, from the gate the walk was decided on (`revalidate`
// is the wait it ran under) and whether it found the scene changed. A walk
// taken before the wait was over with nothing announced (hyprctl ambient,
// scene_gate = false) and nothing changed proves no rest: the wait stays.
constexpr OmarchyAmbientClock::duration omarchyAmbientRevalidateNext(const SOmarchyAmbientGateInput &in, bool sceneChanged) {
  const bool announced = !in.valid || in.generation != in.walkedGeneration || in.keyChanged || in.moving;
  if (announced || sceneChanged)
    return OMARCHY_AMBIENT_REVALIDATE_MIN;
  const auto current = omarchyAmbientRevalidateClamp(in.revalidate);
  if (in.sinceWalk < current)
    return current;
  return omarchyAmbientRevalidateClamp(current * 2);
}

// Keys and mouse buttons. A key may run a bind and a button may start a drag,
// and what either does to the windows reaches the plugin through an event or
// an animation nearly every time. So input announces nothing by itself: it
// used to bump the generation, which walked the whole scene on the next
// frame after every key typed and put the catch-all back to 100 ms each
// time. Now input only asks for a revalidation soon: the first look at least
// `inputWait` after the last walk walks, and counts as a revalidation.
//
// The wait backs off like the catch-all: 100 ms at first, doubling with each
// such walk that finds the scene unchanged, up to 1 s, so typing a paragraph
// costs a walk a second instead of one a key. It is back to 100 ms when a
// walk finds a change, when anything is announced, after two seconds without
// input, and when a key goes down with Ctrl, Alt or Super held (a bind,
// most likely).
inline constexpr OmarchyAmbientClock::duration OMARCHY_AMBIENT_INPUT_WAIT_MIN = std::chrono::milliseconds(100);
inline constexpr OmarchyAmbientClock::duration OMARCHY_AMBIENT_INPUT_WAIT_MAX = std::chrono::milliseconds(1000);
inline constexpr OmarchyAmbientClock::duration OMARCHY_AMBIENT_INPUT_QUIET = std::chrono::milliseconds(2000);

constexpr OmarchyAmbientClock::duration omarchyAmbientInputWaitClamp(OmarchyAmbientClock::duration wait) {
  return std::clamp(wait, OMARCHY_AMBIENT_INPUT_WAIT_MIN, OMARCHY_AMBIENT_INPUT_WAIT_MAX);
}

// The wait a look runs under: the cached one, or the shortest again once the
// input stopped for OMARCHY_AMBIENT_INPUT_QUIET.
constexpr OmarchyAmbientClock::duration omarchyAmbientInputWait(OmarchyAmbientClock::duration cached, bool pending, OmarchyAmbientClock::duration sinceInput) {
  return !pending && sinceInput >= OMARCHY_AMBIENT_INPUT_QUIET ? OMARCHY_AMBIENT_INPUT_WAIT_MIN : omarchyAmbientInputWaitClamp(cached);
}

// The wait after a walk, like omarchyAmbientRevalidateNext.
constexpr OmarchyAmbientClock::duration omarchyAmbientInputWaitNext(const SOmarchyAmbientGateInput &in, bool sceneChanged) {
  const bool announced = !in.valid || in.generation != in.walkedGeneration || in.keyChanged || in.moving;
  if (announced || sceneChanged)
    return OMARCHY_AMBIENT_INPUT_WAIT_MIN;
  const auto current = omarchyAmbientInputWaitClamp(in.inputWait);
  if (!in.inputPending || in.sinceWalk < current)
    return current;
  return omarchyAmbientInputWaitClamp(current * 2);
}

// Is a key going down with these modifiers held likely a bind? Hyprland's
// modifier bits (HL_MODIFIER_*): shift 1, caps 2, ctrl 4, alt 8, super 64.
inline constexpr uint32_t OMARCHY_AMBIENT_MOD_CTRL = 1 << 2, OMARCHY_AMBIENT_MOD_ALT = 1 << 3, OMARCHY_AMBIENT_MOD_SUPER = 1 << 6;

constexpr bool omarchyAmbientKeyMayBind(uint32_t mods) {
  return (mods & (OMARCHY_AMBIENT_MOD_CTRL | OMARCHY_AMBIENT_MOD_ALT | OMARCHY_AMBIENT_MOD_SUPER)) != 0;
}

// Why a look walks: CHANGE when something says the scene may have changed (an
// event, a changed key, an animation, the gate off or a forced look),
// REVALIDATE when only the periodic catch-all for what no event announces is
// due (or the sooner one input asked for), NONE when the last walk is reused.
// hyprctl ambient caps counts every walk in scene_walks and the REVALIDATE
// ones again in scene_revalidated (those input asked for in scene_input_walks
// too).
enum class eOmarchyAmbientWalk : uint8_t { NONE, CHANGE, REVALIDATE };

constexpr eOmarchyAmbientWalk omarchyAmbientWalkReason(const SOmarchyAmbientGateInput &in) {
  if (!in.enabled || in.force || !in.valid || in.generation != in.walkedGeneration || in.keyChanged || in.moving)
    return eOmarchyAmbientWalk::CHANGE;
  const auto wait = in.inputPending ? std::min(in.revalidate, omarchyAmbientInputWaitClamp(in.inputWait)) : in.revalidate;
  return in.sinceWalk >= wait ? eOmarchyAmbientWalk::REVALIDATE : eOmarchyAmbientWalk::NONE;
}

// Was that revalidation the one input asked for, ahead of the catch-all's?
constexpr bool omarchyAmbientWalkForInput(const SOmarchyAmbientGateInput &in) {
  return omarchyAmbientWalkReason(in) == eOmarchyAmbientWalk::REVALIDATE && in.inputPending && in.sinceWalk < in.revalidate;
}

constexpr bool omarchyAmbientMustWalk(const SOmarchyAmbientGateInput &in) {
  return omarchyAmbientWalkReason(in) != eOmarchyAmbientWalk::NONE;
}

// ---------------------------------------------------------------------------
// The pointer and the output. A scene follows the pointer only while it is on
// its own output: with the pointer on another one the background is at rest
// (hyprctl -j ambient says "pointer_on_output":false, and Ambient's clients
// drop to their rest rate), and so is the blur behind its translucent
// surfaces, exactly as when the pointer is over a window.
constexpr bool omarchyAmbientBlurRest(bool cursorOverWindow, bool pointerOnOutput) { return cursorOverWindow || !pointerOnOutput; }

// The rate the blur behind translucent surfaces is recomputed at: blur_fps,
// or blur_fps_rest at rest when that is set and lower. 0: every frame.
constexpr int64_t omarchyAmbientBlurFps(int64_t fps, int64_t restFps, bool rest) {
  if (fps <= 0)
    return 0;
  return rest && restFps > 0 && restFps < fps ? restFps : fps;
}

// What ambient_rects last said of the pointer, and what a look finds now:
// is it the same, and if not, is the scene waking up (the pointer came to the
// output or left a window), which goes out at once?
struct SOmarchyAmbientPointerState {
  bool cursorOverWindow = false, pointerOnOutput = false;
  constexpr bool operator==(const SOmarchyAmbientPointerState &) const = default;
};

constexpr bool omarchyAmbientPointerWoke(const SOmarchyAmbientPointerState &sent, const SOmarchyAmbientPointerState &now) {
  return (sent.cursorOverWindow && !now.cursorOverWindow) || (!sent.pointerOnOutput && now.pointerOnOutput);
}

// May a pointer motion skip this output without a look at its windows? Yes
// while the pointer stays off it and was over no window of it.
constexpr bool omarchyAmbientPointerSkip(const SOmarchyAmbientPointerState &sent, bool onOutputNow) {
  return !onOutputNow && !sent.pointerOnOutput && !sent.cursorOverWindow;
}

// ---------------------------------------------------------------------------
// The size CLayerSurface::onCommit gives a layer from the surface it just
// committed. A commit that leaves the layer this size is no resize, and only
// then is its damage clipped. Hyprland 0.57's CWLSurfaceResource already
// puts a wp_viewport destination in the surface's size, so a background that
// draws fewer pixels than its output shows and scales them up (Ambient's SVG
// renderer under its pixel budget, a 1080p video on a 4K output) has the
// logical size here whatever its buffer's size and scale: a viewported
// buffer is clipped like any other.
struct SOmarchyAmbientSize {
  double w = 0, h = 0;
  constexpr bool operator==(const SOmarchyAmbientSize &) const = default;
};

constexpr SOmarchyAmbientSize omarchyAmbientCommitSize(const SOmarchyAmbientSize &surface, int bufferScale, double monitorScale, bool hasDestination,
                                                       const SOmarchyAmbientSize &destination) {
  return bufferScale == 1 && monitorScale != 1.0 && hasDestination ? destination : surface;
}

// The surface's size as CWLSurfaceResource computes it at commit: the
// destination of its viewport when it has one, else its source rectangle,
// else the buffer over its scale. Kept here to check the above against what
// Ambient's clients commit.
constexpr SOmarchyAmbientSize omarchyAmbientSurfaceSize(const SOmarchyAmbientSize &buffer, int bufferScale, bool hasDestination, const SOmarchyAmbientSize &destination,
                                                        bool hasSource = false, const SOmarchyAmbientSize &source = {}) {
  if (hasDestination)
    return destination;
  if (hasSource)
    return source;
  const double scale = bufferScale > 0 ? double(bufferScale) : 1.0;
  return {buffer.w / scale, buffer.h / scale};
}

constexpr bool omarchyAmbientCommitKeepsSize(const SOmarchyAmbientSize &commit, const SOmarchyAmbientSize &layer) {
  return layer.w > 0 && layer.h > 0 && commit == layer;
}

// The fast path of clip_damage: with no opaque window over the output, what
// no opaque window hides is the whole output, and a background inside its
// output keeps the damage it declared exactly as it is. Logical boxes.
struct SOmarchyAmbientBox {
  double x = 0, y = 0, w = 0, h = 0;
  constexpr bool operator==(const SOmarchyAmbientBox &) const = default;
};

constexpr bool omarchyAmbientPointInBox(double x, double y, const SOmarchyAmbientBox &box) {
  return x >= box.x && y >= box.y && x < box.x + box.w && y < box.y + box.h;
}

constexpr bool omarchyAmbientBoxInside(const SOmarchyAmbientBox &inner, const SOmarchyAmbientBox &outer) {
  return inner.w > 0 && inner.h > 0 && inner.x >= outer.x && inner.y >= outer.y && inner.x + inner.w <= outer.x + outer.w &&
         inner.y + inner.h <= outer.y + outer.h;
}

constexpr bool omarchyAmbientClipFast(bool occludersEmpty, bool holding, const SOmarchyAmbientBox &geometry, const SOmarchyAmbientBox &output) {
  return occludersEmpty && !holding && omarchyAmbientBoxInside(geometry, output);
}

// The other path cuts the commit's damage to what no opaque window hides of
// the background's box, less the glass while it is held. That region is the
// same for every commit until the look's regions change (its version), the
// background's box does, or the hold comes or goes: it is built once and kept
// under this key. A hold alternates with its releases several times a second,
// so each of the two has a slot of its own and neither evicts the other.
struct SOmarchyAmbientClipKey {
  uint64_t version = 0; // SOmarchyAmbientView::version
  SOmarchyAmbientBox geometry;
  bool holding = false;
  bool valid = false;
  constexpr bool operator==(const SOmarchyAmbientClipKey &) const = default;
};

constexpr SOmarchyAmbientClipKey omarchyAmbientClipKey(uint64_t version, const SOmarchyAmbientBox &geometry, bool holding) {
  return {.version = version, .geometry = geometry, .holding = holding, .valid = true};
}

constexpr size_t omarchyAmbientClipSlot(bool holding) { return holding ? 1 : 0; }

constexpr bool omarchyAmbientClipFresh(const SOmarchyAmbientClipKey &cached, const SOmarchyAmbientClipKey &wanted) {
  return cached.valid && wanted.valid && cached == wanted;
}

// ---------------------------------------------------------------------------
// Glass hold. A layer above the windows that Hyprland blurs live (no xray)
// redraws its blur wherever the background's damage reaches under it, every
// frame of the scene. With glass_hold_fps set, what such a layer blurs (not
// the halo Hyprland's blur grows around damage) is left out of the
// background's damage except glass_hold_fps times a second.
//
// Any shape counts: a bar from edge to edge, a dock in the middle of one, a
// full-output picker. Only the top and overlay layers do (a layer under the
// windows is no glass over them), and an xray layer reads the precomputed
// blur instead, which blur_fps already holds.
inline constexpr uint32_t OMARCHY_AMBIENT_LAYER_BOTTOM = 1; // zwlr_layer_shell_v1.layer
inline constexpr uint32_t OMARCHY_AMBIENT_LAYER_TOP = 2;

constexpr bool omarchyAmbientGlassLayer(uint32_t level, bool blurs, bool xray, const SOmarchyAmbientBox &box, const SOmarchyAmbientBox &output) {
  if (level < OMARCHY_AMBIENT_LAYER_TOP || !blurs || xray || box.w <= 0 || box.h <= 0)
    return false;
  return box.x < output.x + output.w && box.x + box.w > output.x && box.y < output.y + output.h && box.y + box.h > output.y;
}

// A background that just mapped fades in (Ambient's --from-still crossfade
// runs 250 to 300 ms): for a second after the map nothing is held, or the
// fade would step behind the glass at glass_hold_fps.
inline constexpr OmarchyAmbientClock::duration OMARCHY_AMBIENT_GLASS_MAP_GRACE = std::chrono::milliseconds(1000);

constexpr bool omarchyAmbientGlassGrace(OmarchyAmbientClock::time_point now, OmarchyAmbientClock::time_point mappedAt,
                                        OmarchyAmbientClock::duration grace = OMARCHY_AMBIENT_GLASS_MAP_GRACE) {
  return now - mappedAt < grace;
}

// The rate the hold runs at for one commit: none (0) with the setting off or
// within the grace of a map.
constexpr int omarchyAmbientGlassFps(int64_t setting, bool grace) {
  return setting <= 0 || grace ? 0 : int(std::min<int64_t>(setting, 240));
}

struct SOmarchyAmbientGlassClock {
  OmarchyAmbientClock::time_point last{}; // when the glass last got the background's damage
  OmarchyAmbientClock::time_point lastHeld{};
  bool owed = false;        // damage was held back since `last`
  uint64_t heldVersion = 0; // the look the commits held back were cut by
};

constexpr OmarchyAmbientClock::duration omarchyAmbientGlassInterval(int fps) {
  return fps <= 0 ? OmarchyAmbientClock::duration{} : std::chrono::duration_cast<OmarchyAmbientClock::duration>(std::chrono::duration<double>(1.0 / double(fps)));
}

// Does this commit release the hold (true: the glass gets this commit's
// damage) or keep it (false: the glass is left out)? 0 fps never holds.
//
// A release that ends a hold sets *catchUp: the commits held back damaged
// parts of the glass this commit may not touch (an SVG or web background
// damages only what changed), so the caller damages all of the glass, as the
// glass tick does, or those parts keep showing the frame the hold began on.
inline bool omarchyAmbientGlassRelease(SOmarchyAmbientGlassClock &clock, OmarchyAmbientClock::time_point now, int fps, bool *catchUp = nullptr) {
  if (catchUp)
    *catchUp = false;
  const auto release = [&] {
    if (catchUp)
      *catchUp = clock.owed;
    clock.last = now;
    clock.owed = false;
    return true;
  };
  if (fps <= 0)
    return release();
  if (now - clock.last >= omarchyAmbientGlassInterval(fps))
    return release();
  clock.owed = true;
  clock.lastHeld = now;
  return false;
}

// Did the glass sit elsewhere when the hold began? Then the held commits
// were cut by another shape than the one to catch up now, and the caller
// damages the whole output once instead of the glass.
constexpr bool omarchyAmbientGlassMoved(const SOmarchyAmbientGlassClock &clock, uint64_t version) { return clock.heldVersion != version; }

// The glass timer. While commits keep arriving, the first one after 1/fps
// releases the hold by itself, on the scene's own beat: a timer that damaged
// the glass in between would draw a frame of its own each time (measured on
// a 30 fps scene with glass_hold_fps = 10: gpu busy 41 % -> 56 %). So the
// timer only catches up for a scene that stopped committing: once no commit
// was held for `settle` (longer than the gap between two frames of a 24 fps
// video), and never before the hold is due.
inline constexpr OmarchyAmbientClock::duration OMARCHY_AMBIENT_GLASS_SETTLE = std::chrono::milliseconds(60);

inline OmarchyAmbientClock::time_point omarchyAmbientGlassDue(const SOmarchyAmbientGlassClock &clock, int fps,
                                                             OmarchyAmbientClock::duration settle = OMARCHY_AMBIENT_GLASS_SETTLE) {
  return std::max(clock.lastHeld + settle, clock.last + omarchyAmbientGlassInterval(fps));
}

// The timer fired. True: the hold is caught up now (the clock is reset, the
// caller damages the glass). False with *wait set: commits are still coming
// or the hold is not due, look again then. False with *wait empty: nothing
// is owed. A hold switched off (0 fps) while owed is caught up at once.
inline bool omarchyAmbientGlassCatchUp(SOmarchyAmbientGlassClock &clock, OmarchyAmbientClock::time_point now, int fps, std::optional<OmarchyAmbientClock::duration> *wait,
                                    OmarchyAmbientClock::duration settle = OMARCHY_AMBIENT_GLASS_SETTLE) {
  if (wait)
    wait->reset();
  if (!clock.owed)
    return false;
  if (fps > 0) {
    const auto due = omarchyAmbientGlassDue(clock, fps, settle);
    if (now < due) {
      if (wait)
        *wait = due - now;
      return false;
    }
  }
  clock.owed = false;
  clock.last = now;
  return true;
}

// ---------------------------------------------------------------------------
// Hyprland's blur reach, asked of Hyprland (expandBlurDamage) and kept until
// what it depends on changes: the output scale and decoration:blur's size and
// passes. Other blur materials have settings of their own, so the answer is
// asked again at least once in `maxAge` whatever happens.
struct SOmarchyAmbientBlurRadiusKey {
  double scale = 0;
  int64_t size = -1, passes = -1;
  constexpr bool operator==(const SOmarchyAmbientBlurRadiusKey &) const = default;
};

struct SOmarchyAmbientBlurRadiusCache {
  SOmarchyAmbientBlurRadiusKey key;
  int radius = 0;
  bool valid = false;
  OmarchyAmbientClock::time_point at{};
};

constexpr bool omarchyAmbientBlurRadiusFresh(const SOmarchyAmbientBlurRadiusCache &cache, const SOmarchyAmbientBlurRadiusKey &key,
                                             OmarchyAmbientClock::time_point now, OmarchyAmbientClock::duration maxAge) {
  return cache.valid && cache.key == key && now - cache.at < maxAge;
}

// ---------------------------------------------------------------------------
// YUV re-attach. NVIDIA's driver takes what a YUV EGLImage holds when it is
// attached to an external texture, so a background committing a buffer again
// needs the image attached again (one glEGLImageTargetTexture2DOES). Mesa's
// dmabuf-backed images are coherent through the kernel's dma_fence: the
// texture already samples the new frame and no GL call is needed.
// plugin:ambient:yuv_reattach: -1 auto (NVIDIA only), 0 never, 1 always.
constexpr bool omarchyAmbientVendorNvidia(std::string_view vendor) {
  return vendor.find("NVIDIA") != std::string_view::npos;
}

constexpr bool omarchyAmbientYUVReattach(int64_t setting, bool nvidia) {
  return setting < 0 ? nvidia : setting > 0;
}

// ---------------------------------------------------------------------------
// hyprctl keyword. Hyprland 0.57 is configured in Lua and answers `keyword`
// with "unknown request", so `hyprctl keyword plugin:ambient:<name> <value>`
// never reached the plugin's values. The plugin answers it for its own
// values: the request is split here, the value parsed and clamped by the
// caller. Anything but one name and one value is refused.
struct SOmarchyAmbientKeyword {
  std::string_view name;  // after "plugin:ambient:"
  std::string_view value;
};

constexpr std::string_view OMARCHY_AMBIENT_KEYWORD_PREFIX = "keyword plugin:ambient:";

constexpr std::optional<SOmarchyAmbientKeyword> omarchyAmbientParseKeyword(std::string_view command) {
  if (!command.starts_with(OMARCHY_AMBIENT_KEYWORD_PREFIX))
    return std::nullopt;
  command.remove_prefix(OMARCHY_AMBIENT_KEYWORD_PREFIX.size());
  const auto space = command.find(' ');
  if (space == 0 || space == std::string_view::npos)
    return std::nullopt;
  auto value = command.substr(space + 1);
  while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
    value.remove_prefix(1);
  while (!value.empty() && (value.back() == ' ' || value.back() == '\t' || value.back() == '\n'))
    value.remove_suffix(1);
  if (value.empty() || value.find(' ') != std::string_view::npos)
    return std::nullopt;
  return SOmarchyAmbientKeyword{.name = command.substr(0, space), .value = value};
}

// An integer value, clamped to [min, max]; true/false/on/off/yes/no too, so
// one parser serves the bool values.
inline std::optional<int64_t> omarchyAmbientParseKeywordInt(std::string_view value, int64_t min, int64_t max) {
  int64_t out = 0;
  if (value == "true" || value == "on" || value == "yes")
    out = 1;
  else if (value == "false" || value == "off" || value == "no")
    out = 0;
  else {
    const auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), out);
    if (ec != std::errc{} || end != value.data() + value.size())
      return std::nullopt;
  }
  return out < min ? min : out > max ? max : out;
}

// ---------------------------------------------------------------------------
// HDR colour management of YUV backgrounds. Hyprland 0.57 draws an external
// texture with ext.frag, which has no colour management: on an HDR or wide
// gamut output (any output whose frames go through Hyprland's CM shader) the
// video's sRGB values land unconverted and look washed out or oversaturated.
// There the plugin blits each new YUV frame 1:1 into an RGB texture of the
// background's own (RGB10_A2, else RGBA8) and hands Hyprland that texture,
// which it draws with its CM shader like any sRGB surface. Elsewhere the
// external texture is drawn as it is, with no copy.

// hyprctl ambient yuv_cm [auto|on|off]. auto: blit where Hyprland's CM shader
// runs; on: blit on every output; off: never.
enum class eOmarchyAmbientYUVCMMode : uint8_t { AUTO, ON, OFF };

constexpr std::string_view omarchyAmbientYUVCMModeName(eOmarchyAmbientYUVCMMode mode) {
  switch (mode) {
  case eOmarchyAmbientYUVCMMode::ON: return "on";
  case eOmarchyAmbientYUVCMMode::OFF: return "off";
  case eOmarchyAmbientYUVCMMode::AUTO: break;
  }
  return "auto";
}

constexpr std::optional<eOmarchyAmbientYUVCMMode> omarchyAmbientParseYUVCMMode(std::string_view word) {
  if (word == "auto")
    return eOmarchyAmbientYUVCMMode::AUTO;
  if (word == "on" || word == "1" || word == "true")
    return eOmarchyAmbientYUVCMMode::ON;
  if (word == "off" || word == "0" || word == "false")
    return eOmarchyAmbientYUVCMMode::OFF;
  return std::nullopt;
}

// "ambient yuv_cm" alone asks for the mode; one word sets it. It shares the
// "ambient yuv" prefix, so the yuv command hands it over (main.cpp).
struct SOmarchyAmbientYUVCMCommand {
  bool query = false;
  eOmarchyAmbientYUVCMMode mode = eOmarchyAmbientYUVCMMode::AUTO;
};

constexpr std::string_view OMARCHY_AMBIENT_YUV_CM_PREFIX = "ambient yuv_cm";

constexpr bool omarchyAmbientIsYUVCMCommand(std::string_view command) {
  if (!command.starts_with(OMARCHY_AMBIENT_YUV_CM_PREFIX))
    return false;
  command.remove_prefix(OMARCHY_AMBIENT_YUV_CM_PREFIX.size());
  return command.empty() || command.front() == ' ' || command.front() == '\t' || command.front() == '\n';
}

constexpr std::optional<SOmarchyAmbientYUVCMCommand> omarchyAmbientParseYUVCM(std::string_view command) {
  if (!omarchyAmbientIsYUVCMCommand(command))
    return std::nullopt;
  command.remove_prefix(OMARCHY_AMBIENT_YUV_CM_PREFIX.size());
  const auto blank = [](char c) { return c == ' ' || c == '\t' || c == '\n'; };
  while (!command.empty() && blank(command.front()))
    command.remove_prefix(1);
  while (!command.empty() && blank(command.back()))
    command.remove_suffix(1);
  if (command.empty())
    return SOmarchyAmbientYUVCMCommand{.query = true, .mode = eOmarchyAmbientYUVCMMode::AUTO};
  const auto mode = omarchyAmbientParseYUVCMMode(command);
  if (!mode)
    return std::nullopt; // a typo or a second word must not pass for auto
  return SOmarchyAmbientYUVCMCommand{.query = false, .mode = *mode};
}

// What the output a background is on says about colour management.
struct SOmarchyAmbientCMOutput {
  bool known = false;      // the layer has an output
  bool inHDR = false;      // CMonitor::inHDR()
  bool noShaderCM = true;  // CMonitor::doesNoShaderCM(): no CM shader runs for sRGB content
  bool cmEnabled = true;   // render:cm_enabled
};

// Whether the background's YUV frames go through the RGB copy. auto blits
// only where Hyprland's CM shader would convert an sRGB surface (HDR, or a
// wide gamut output), so plain SDR outputs keep the zero-copy path.
constexpr bool omarchyAmbientWantCMBlit(eOmarchyAmbientYUVCMMode mode, const SOmarchyAmbientCMOutput &out) {
  switch (mode) {
  case eOmarchyAmbientYUVCMMode::ON: return true;
  case eOmarchyAmbientYUVCMMode::OFF: return false;
  case eOmarchyAmbientYUVCMMode::AUTO: break;
  }
  return out.known && out.cmEnabled && (out.inHDR || !out.noShaderCM);
}

// The RGB copy's storage: 10 bits a channel where the driver renders to it,
// 8 bits else, none when neither makes a complete framebuffer.
enum class eOmarchyAmbientCMFormat : uint8_t { NONE, RGB10A2, RGBA8 };

constexpr eOmarchyAmbientCMFormat omarchyAmbientPickCMFormat(bool rgb10a2Complete, bool rgba8Complete) {
  return rgb10a2Complete ? eOmarchyAmbientCMFormat::RGB10A2 : rgba8Complete ? eOmarchyAmbientCMFormat::RGBA8 : eOmarchyAmbientCMFormat::NONE;
}

constexpr std::string_view omarchyAmbientCMFormatName(eOmarchyAmbientCMFormat format) {
  switch (format) {
  case eOmarchyAmbientCMFormat::RGB10A2: return "rgb10a2";
  case eOmarchyAmbientCMFormat::RGBA8: return "rgba8";
  case eOmarchyAmbientCMFormat::NONE: break;
  }
  return "none";
}

// The DRM format the copy's texture says it holds: GL_RGB10_A2 with
// GL_UNSIGNED_INT_2_10_10_10_REV is R in the low bits, XBGR2101010; GL_RGBA8
// is R first in memory, ABGR8888.
constexpr uint32_t omarchyAmbientCMDrmFormat(eOmarchyAmbientCMFormat format) {
  switch (format) {
  case eOmarchyAmbientCMFormat::RGB10A2: return DRM_FORMAT_XBGR2101010;
  case eOmarchyAmbientCMFormat::RGBA8: return DRM_FORMAT_ABGR8888;
  case eOmarchyAmbientCMFormat::NONE: break;
  }
  return DRM_FORMAT_INVALID;
}

// hdr_yuv_cm in caps: 1 or 0 once probed, unknown before.
constexpr std::string_view omarchyAmbientProbeText(std::optional<bool> probed) {
  return !probed ? "unknown" : *probed ? "1" : "0";
}

// What one look at a YUV background's frame does with the RGB copy.
enum class eOmarchyAmbientCMStep : uint8_t {
  RELEASE, // draw the external texture; give the copy back if there is one
  KEEP,    // the copy already shows this frame
  SKIP,    // hidden: no blit now, one owed once it shows (stale)
  BLIT,    // copy this frame and show the copy
};

struct SOmarchyAmbientCMFrame {
  bool want = false;          // omarchyAmbientWantCMBlit
  bool external = false;      // the frame's texture is on GL_TEXTURE_EXTERNAL_OES
  bool capable = false;       // the blit's shader and framebuffer work here
  bool failedSource = false;  // a blit of this very texture failed before
  bool showingCopy = false;   // the surface draws the copy now
  bool newBuffer = false;     // the commit brought a buffer
  bool hidden = false;        // the commit's clip left nothing of the background
  bool force = false;         // the hint or mode changed, or a stale copy now shows
};

constexpr eOmarchyAmbientCMStep omarchyAmbientCMStepFor(const SOmarchyAmbientCMFrame &f) {
  if (!f.want || !f.external || !f.capable || f.failedSource)
    return eOmarchyAmbientCMStep::RELEASE;
  if (f.showingCopy && !f.newBuffer && !f.force)
    return eOmarchyAmbientCMStep::KEEP;
  if (f.hidden && !f.force)
    return eOmarchyAmbientCMStep::SKIP;
  return eOmarchyAmbientCMStep::BLIT;
}

// Maps one buffer-space damage rectangle (after buffer transform) through an
// optional wp_viewport source crop into surface-local logical coordinates.
// Hyprland 0.57 CWLSurface::computeDamage intersects with viewport.source
// without subtracting viewport.source.pos(), dropping a left strip (src.x > 0,
// e.g. 16:9 video cover-cropped onto a 16:10 display) or top strip (src.y > 0).
inline std::optional<SOmarchyAmbientBox> omarchyAmbientMapBufferDamageRect(const SOmarchyAmbientBox &rect, const SOmarchyAmbientSize &bufSize,
                                                                           int bufferScale, bool hasSource,
                                                                           const SOmarchyAmbientBox &viewportSource,
                                                                           const SOmarchyAmbientSize &surfSize) {
  if (rect.w <= 0 || rect.h <= 0 || bufSize.w <= 0 || bufSize.h <= 0 || surfSize.w <= 0 || surfSize.h <= 0)
    return std::nullopt;
  const double scale = bufferScale > 0 ? double(bufferScale) : 1.0;
  const double sx = hasSource ? viewportSource.x * scale : 0.0;
  const double sy = hasSource ? viewportSource.y * scale : 0.0;
  const double sw = hasSource ? viewportSource.w * scale : bufSize.w;
  const double sh = hasSource ? viewportSource.h * scale : bufSize.h;
  if (sw <= 0 || sh <= 0)
    return std::nullopt;
  const double ix1 = std::max(rect.x, sx);
  const double iy1 = std::max(rect.y, sy);
  const double ix2 = std::min(rect.x + rect.w, sx + sw);
  const double iy2 = std::min(rect.y + rect.h, sy + sh);
  if (ix2 <= ix1 || iy2 <= iy1)
    return std::nullopt;
  const double lx1 = std::clamp(std::floor((ix1 - sx) * surfSize.w / sw), 0.0, surfSize.w);
  const double ly1 = std::clamp(std::floor((iy1 - sy) * surfSize.h / sh), 0.0, surfSize.h);
  const double lx2 = std::clamp(std::ceil((ix2 - sx) * surfSize.w / sw), 0.0, surfSize.w);
  const double ly2 = std::clamp(std::ceil((iy2 - sy) * surfSize.h / sh), 0.0, surfSize.h);
  if (lx2 <= lx1 || ly2 <= ly1)
    return std::nullopt;
  return SOmarchyAmbientBox{lx1, ly1, lx2 - lx1, ly2 - ly1};
}
