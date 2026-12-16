// omarchy-hyprland-ambient: the decisions the plugin makes that need nothing
// of Hyprland, kept apart so tools/unit.cpp checks them without a compositor.
// Everything here is constexpr or inline and named OmarchyAmbient, like the
// rest of the plugin.
#pragma once

#include <chrono>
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
// when the stream says nothing. EGL_EXT_image_dma_buf_import defaults to
// BT.601 narrow range, so only BT.709 needs the image imported again with
// EGL_YUV_COLOR_SPACE_HINT_EXT.
enum class eOmarchyAmbientYUVMatrix : uint8_t { BT601, BT709 };

constexpr eOmarchyAmbientYUVMatrix omarchyAmbientYUVMatrix(int width, int height) {
  return height >= 720 || width >= 1280 ? eOmarchyAmbientYUVMatrix::BT709 : eOmarchyAmbientYUVMatrix::BT601;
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
  uint64_t generation = 0;       // bumped by Hyprland's window/layer/workspace/monitor/config/input events
  uint64_t walkedGeneration = 0; // the generation the cached scene was walked at
  bool keyChanged = false;       // output box, scale, mode or a setting the walk reads changed
  bool moving = false;           // a geometry animation in flight, or a window being dragged
  OmarchyAmbientClock::duration sinceWalk{};
  OmarchyAmbientClock::duration revalidate{}; // what no event announces is caught within this
};

// Why a look walks: CHANGE when something says the scene may have changed (an
// event, a changed key, an animation, the gate off or a forced look),
// REVALIDATE when only the periodic catch-all for what no event announces is
// due, NONE when the last walk is reused. hyprctl ambient caps counts every
// walk in scene_walks and the REVALIDATE ones again in scene_revalidated.
enum class eOmarchyAmbientWalk : uint8_t { NONE, CHANGE, REVALIDATE };

constexpr eOmarchyAmbientWalk omarchyAmbientWalkReason(const SOmarchyAmbientGateInput &in) {
  if (!in.enabled || in.force || !in.valid || in.generation != in.walkedGeneration || in.keyChanged || in.moving)
    return eOmarchyAmbientWalk::CHANGE;
  return in.sinceWalk >= in.revalidate ? eOmarchyAmbientWalk::REVALIDATE : eOmarchyAmbientWalk::NONE;
}

constexpr bool omarchyAmbientMustWalk(const SOmarchyAmbientGateInput &in) {
  return omarchyAmbientWalkReason(in) != eOmarchyAmbientWalk::NONE;
}

// The fast path of clip_damage: with no opaque window over the output, what
// no opaque window hides is the whole output, and a background inside its
// output keeps the damage it declared exactly as it is. Logical boxes.
struct SOmarchyAmbientBox {
  double x = 0, y = 0, w = 0, h = 0;
};

constexpr bool omarchyAmbientBoxInside(const SOmarchyAmbientBox &inner, const SOmarchyAmbientBox &outer) {
  return inner.w > 0 && inner.h > 0 && inner.x >= outer.x && inner.y >= outer.y && inner.x + inner.w <= outer.x + outer.w &&
         inner.y + inner.h <= outer.y + outer.h;
}

constexpr bool omarchyAmbientClipFast(bool occludersEmpty, bool holding, const SOmarchyAmbientBox &geometry, const SOmarchyAmbientBox &output) {
  return occludersEmpty && !holding && omarchyAmbientBoxInside(geometry, output);
}

// ---------------------------------------------------------------------------
// Glass hold. A bar on the top layer that Hyprland blurs live (no xray)
// redraws its blur wherever the background's damage reaches under it, every
// frame of the scene. With glass_hold_fps set, the bar's own box (not the halo
// Hyprland's blur grows around damage) is left out of the background's damage
// except glass_hold_fps times a second.
//
// A layer is a bar when it runs edge to edge along one side of the output but
// does not cover all of it: a full-output layer is a launcher or a picker.
constexpr bool omarchyAmbientGlassBar(const SOmarchyAmbientBox &box, const SOmarchyAmbientBox &output) {
  if (box.w <= 0 || box.h <= 0)
    return false;
  const bool fullWidth = box.w >= output.w, fullHeight = box.h >= output.h;
  return (fullWidth || fullHeight) && !(fullWidth && fullHeight);
}

struct SOmarchyAmbientGlassClock {
  OmarchyAmbientClock::time_point last{}; // when the bar last got the background's damage
  OmarchyAmbientClock::time_point lastHeld{};
  bool owed = false; // damage was held back since `last`
};

// Does this commit release the hold (true: the bar gets this commit's damage)
// or keep it (false: the bar's box is left out)? 0 fps never holds.
//
// A release that ends a hold sets *catchUp: the commits held back damaged
// parts of the bar's box this commit may not touch (an SVG or web background
// damages only what changed), so the caller damages the whole box, as the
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
  const auto interval = std::chrono::duration_cast<OmarchyAmbientClock::duration>(std::chrono::duration<double>(1.0 / double(fps)));
  if (now - clock.last >= interval)
    return release();
  clock.owed = true;
  clock.lastHeld = now;
  return false;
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
