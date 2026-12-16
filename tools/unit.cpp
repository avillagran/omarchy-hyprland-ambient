// Unit checks of the plugin's decisions that need no compositor (logic.hpp).
// tools/verify.sh builds and runs it before starting Hyprland; it prints one
// ok/FAIL line per check, like verify.sh, and exits 1 on any failure.
//
//   g++ -std=c++23 -I. $(pkg-config --cflags libdrm) tools/unit.cpp -o unit
#include "logic.hpp"

#include <cstdio>
#include <functional>
#include <string>
#include <vector>

static int failures = 0;

static void check(const char *what, bool ok) {
  std::printf("%s unit: %s\n", ok ? "ok  " : "FAIL", what);
  if (!ok)
    failures++;
}

using namespace std::chrono_literals;

int main() {
  // YUV formats: what the external target is for, and what it is not.
  check("NV12 is YUV", omarchyAmbientFormatYUV(DRM_FORMAT_NV12));
  check("P010 is YUV", omarchyAmbientFormatYUV(DRM_FORMAT_P010));
  check("YUYV is YUV", omarchyAmbientFormatYUV(DRM_FORMAT_YUYV));
  check("YUV420 (three planes) is YUV", omarchyAmbientFormatYUV(DRM_FORMAT_YUV420));
  check("NV12 big endian bit still YUV", omarchyAmbientFormatYUV(DRM_FORMAT_NV12 | DRM_FORMAT_BIG_ENDIAN));
  check("XRGB8888 is not", !omarchyAmbientFormatYUV(DRM_FORMAT_XRGB8888));
  check("ARGB8888 is not", !omarchyAmbientFormatYUV(DRM_FORMAT_ARGB8888));
  check("ABGR2101010 is not", !omarchyAmbientFormatYUV(DRM_FORMAT_ABGR2101010));
  check("format 0 is not", !omarchyAmbientFormatYUV(0));

  // BT.709 from 720p up, BT.601 below.
  check("1920x1080 is BT.709", omarchyAmbientYUVMatrix(1920, 1080) == eOmarchyAmbientYUVMatrix::BT709);
  check("1280x720 is BT.709", omarchyAmbientYUVMatrix(1280, 720) == eOmarchyAmbientYUVMatrix::BT709);
  check("3840x2160 is BT.709", omarchyAmbientYUVMatrix(3840, 2160) == eOmarchyAmbientYUVMatrix::BT709);
  check("1280x544 (scope 720p) is BT.709", omarchyAmbientYUVMatrix(1280, 544) == eOmarchyAmbientYUVMatrix::BT709);
  check("720x576 is BT.601", omarchyAmbientYUVMatrix(720, 576) == eOmarchyAmbientYUVMatrix::BT601);
  check("640x480 is BT.601", omarchyAmbientYUVMatrix(640, 480) == eOmarchyAmbientYUVMatrix::BT601);

  // Both matrices are named in the import, narrow range: SD is no longer left
  // to the driver's default.
  check("HD is hinted EGL_ITU_REC709_EXT, narrow range",
        omarchyAmbientYUVHint(eOmarchyAmbientYUVMatrix::BT709) == SOmarchyAmbientYUVHint{OMARCHY_AMBIENT_EGL_ITU_REC709, OMARCHY_AMBIENT_EGL_YUV_NARROW_RANGE});
  check("SD is hinted EGL_ITU_REC601_EXT, narrow range",
        omarchyAmbientYUVHint(eOmarchyAmbientYUVMatrix::BT601) == SOmarchyAmbientYUVHint{OMARCHY_AMBIENT_EGL_ITU_REC601, OMARCHY_AMBIENT_EGL_YUV_NARROW_RANGE});
  check("EGL's values: REC601 0x327F, REC709 0x3280, narrow 0x3283",
        OMARCHY_AMBIENT_EGL_ITU_REC601 == 0x327F && OMARCHY_AMBIENT_EGL_ITU_REC709 == 0x3280 && OMARCHY_AMBIENT_EGL_YUV_NARROW_RANGE == 0x3283);
  {
    // The attribute list of the import, entry by entry.
    const uint64_t modifier = 0x0100000000000002ULL; // I915_FORMAT_MOD_Y_TILED
    const SOmarchyAmbientDmabuf nv12hd{.width = 1920,
                                       .height = 1080,
                                       .format = DRM_FORMAT_NV12,
                                       .planes = 2,
                                       .fds = {7, 7, -1, -1},
                                       .offsets = {0, 2088960, 0, 0},
                                       .strides = {1920, 1920, 0, 0},
                                       .modifier = modifier};
    OmarchyAmbientEGLAttribs attribs{};
    const auto count = omarchyAmbientYUVAttribs(nv12hd, true, omarchyAmbientYUVMatrix(nv12hd.width, nv12hd.height), attribs);
    const std::vector<int32_t> expected = {0x3057, 1920,    0x3056, 1080,       0x3271, int32_t(DRM_FORMAT_NV12),
                                           0x3272, 7,       0x3273, 0,          0x3274, 1920,   0x3443, 2,      0x3444, 0x01000000,
                                           0x3275, 7,       0x3276, 2088960,    0x3277, 1920,   0x3445, 2,      0x3446, 0x01000000,
                                           0x327B, 0x3280,  0x327C, 0x3283,     0x30D2, 1,      0x3038};
    check("NV12 1080p with a modifier: the whole list, BT.709 narrow, EGL_NONE last",
          count == expected.size() && std::equal(expected.begin(), expected.end(), attribs.begin()));

    auto sd = nv12hd;
    sd.width = 720;
    sd.height = 480;
    const auto sdCount = omarchyAmbientYUVAttribs(sd, true, omarchyAmbientYUVMatrix(sd.width, sd.height), attribs);
    check("NV12 480p names BT.601 narrow instead of leaving it to the driver",
          sdCount == expected.size() && attribs[sdCount - 7] == 0x327B && attribs[sdCount - 6] == 0x327F && attribs[sdCount - 5] == 0x327C && attribs[sdCount - 4] == 0x3283);

    // P010 (10 bits in 16-bit samples, as Apple Silicon's v4l2-request
    // decoder hands out): two planes like NV12, twice the bytes a row.
    const SOmarchyAmbientDmabuf p010{.width = 1920,
                                     .height = 1080,
                                     .format = DRM_FORMAT_P010,
                                     .planes = 2,
                                     .fds = {9, 10, -1, -1},
                                     .offsets = {0, 0, 0, 0},
                                     .strides = {3840, 3840, 0, 0},
                                     .modifier = DRM_FORMAT_MOD_INVALID};
    check("P010 needs the external target like NV12",
          omarchyAmbientNeedsExternal({.format = DRM_FORMAT_P010, .external = false, .image = true, .failedBefore = false}, true));
    const auto p010Count = omarchyAmbientYUVAttribs(p010, true, omarchyAmbientYUVMatrix(p010.width, p010.height), attribs);
    const std::vector<int32_t> p010Expected = {0x3057, 1920, 0x3056, 1080, 0x3271, int32_t(DRM_FORMAT_P010), 0x3272, 9,      0x3273, 0,    0x3274, 3840, 0x3275,
                                               10,     0x3276, 0,    0x3277, 3840, 0x327B, 0x3280,                   0x327C, 0x3283, 0x30D2, 1,    0x3038};
    check("P010 1080p without a modifier: both planes, no modifier entries, BT.709 narrow",
          p010Count == p010Expected.size() && std::equal(p010Expected.begin(), p010Expected.end(), attribs.begin()));
    auto p010Mod = p010;
    p010Mod.modifier = 0; // DRM_FORMAT_MOD_LINEAR is a modifier too
    check("P010 with the linear modifier names it on both planes (33 entries)", omarchyAmbientYUVAttribs(p010Mod, true, eOmarchyAmbientYUVMatrix::BT709, attribs) == 33 &&
                                                                                  attribs[12] == 0x3443 && attribs[13] == 0 && attribs[22] == 0x3445);
    check("a driver without the modifiers extension gets none (25 entries)", omarchyAmbientYUVAttribs(p010Mod, false, eOmarchyAmbientYUVMatrix::BT709, attribs) == 25);
    auto p010Sd = p010;
    p010Sd.width = 720;
    p010Sd.height = 576;
    const auto p010SdCount = omarchyAmbientYUVAttribs(p010Sd, true, omarchyAmbientYUVMatrix(p010Sd.width, p010Sd.height), attribs);
    check("P010 576p is BT.601 narrow", p010SdCount == 25 && attribs[p010SdCount - 6] == 0x327F && attribs[p010SdCount - 4] == 0x3283);

    auto yuv420 = nv12hd;
    yuv420.format = DRM_FORMAT_YUV420;
    yuv420.planes = 3;
    yuv420.fds = {4, 5, 6, -1};
    const auto threeCount = omarchyAmbientYUVAttribs(yuv420, true, eOmarchyAmbientYUVMatrix::BT709, attribs);
    check("three planes (YUV420) name the third plane's fd", threeCount == 43 && attribs[26] == 0x3278 && attribs[27] == 6);
    auto four = yuv420;
    four.planes = 4;
    four.fds = {4, 5, 6, 7};
    check("four planes with modifiers fit the list (53 of 64)", omarchyAmbientYUVAttribs(four, true, eOmarchyAmbientYUVMatrix::BT709, attribs) == 53 && attribs[52] == 0x3038 &&
                                                                    attribs[36] == 0x3440);
    auto bad = nv12hd;
    bad.fds[1] = -1;
    check("a plane without an fd is not imported", omarchyAmbientYUVAttribs(bad, true, eOmarchyAmbientYUVMatrix::BT709, attribs) == 0);
    bad = nv12hd;
    bad.planes = 0;
    check("no plane is not imported", omarchyAmbientYUVAttribs(bad, true, eOmarchyAmbientYUVMatrix::BT709, attribs) == 0);
    bad.planes = 5;
    check("five planes are not imported", omarchyAmbientYUVAttribs(bad, true, eOmarchyAmbientYUVMatrix::BT709, attribs) == 0);
    bad = nv12hd;
    bad.height = 0;
    check("an empty buffer is not imported", omarchyAmbientYUVAttribs(bad, true, eOmarchyAmbientYUVMatrix::BT709, attribs) == 0);
  }

  // The rebind decision: once per texture, only for YUV dmabufs, only when
  // the renderer can sample external textures.
  const SOmarchyAmbientTextureFacts nv12{.format = DRM_FORMAT_NV12, .external = false, .image = true, .failedBefore = false};
  check("a GL_TEXTURE_2D NV12 dmabuf is rebound", omarchyAmbientNeedsExternal(nv12, true));
  check("not without external support", !omarchyAmbientNeedsExternal(nv12, false));
  auto done = nv12;
  done.external = true;
  check("not twice (already external)", !omarchyAmbientNeedsExternal(done, true));
  auto failed = nv12;
  failed.failedBefore = true;
  check("not after it failed once", !omarchyAmbientNeedsExternal(failed, true));
  auto shm = nv12;
  shm.image = false;
  check("not without an EGLImage (SHM)", !omarchyAmbientNeedsExternal(shm, true));
  auto rgb = nv12;
  rgb.format = DRM_FORMAT_XRGB8888;
  check("not an RGB dmabuf", !omarchyAmbientNeedsExternal(rgb, true));

  // Extension strings are matched word by word.
  constexpr std::string_view exts = "GL_EXT_foo GL_OES_EGL_image_external GL_OES_EGL_image GL_EXT_bar";
  check("an extension listed is found", omarchyAmbientHasToken(exts, "GL_OES_EGL_image_external"));
  check("a longer name is not found by its prefix", !omarchyAmbientHasToken(exts, "GL_OES_EGL_image_external_essl3"));
  check("a prefix of a listed name is not found", !omarchyAmbientHasToken("GL_OES_EGL_image_external_essl3", "GL_OES_EGL_image_external"));
  check("first word", omarchyAmbientHasToken(exts, "GL_EXT_foo"));
  check("last word", omarchyAmbientHasToken(exts, "GL_EXT_bar"));
  check("empty token never", !omarchyAmbientHasToken(exts, ""));
  check("found past a false start", omarchyAmbientHasToken("GL_OES_EGL_image_external_essl3 GL_OES_EGL_image_external", "GL_OES_EGL_image_external"));

  // The scene gate.
  const SOmarchyAmbientGateInput still{.enabled = true,
                                       .force = false,
                                       .valid = true,
                                       .generation = 7,
                                       .walkedGeneration = 7,
                                       .keyChanged = false,
                                       .moving = false,
                                       .sinceWalk = 10ms,
                                       .revalidate = 100ms};
  check("a still desktop reuses the last walk", !omarchyAmbientMustWalk(still));
  auto in = still;
  in.generation = 8;
  check("an event walks again", omarchyAmbientMustWalk(in));
  in = still;
  in.keyChanged = true;
  check("a changed output or setting walks again", omarchyAmbientMustWalk(in));
  in = still;
  in.moving = true;
  check("an animation or drag in flight walks every look", omarchyAmbientMustWalk(in));
  in = still;
  in.sinceWalk = 100ms;
  check("100 ms after the last walk it walks again", omarchyAmbientMustWalk(in));
  in = still;
  in.force = true;
  check("hyprctl ambient always walks", omarchyAmbientMustWalk(in));
  in = still;
  in.valid = false;
  check("no cached walk, a walk", omarchyAmbientMustWalk(in));
  in = still;
  in.enabled = false;
  check("scene_gate = false walks every look", omarchyAmbientMustWalk(in));
  // scene_revalidated: walks only the 100 ms catch-all asked for.
  check("a still desktop's reason is none", omarchyAmbientWalkReason(still) == eOmarchyAmbientWalk::NONE);
  in = still;
  in.sinceWalk = 100ms;
  check("100 ms on a still desktop is a revalidation", omarchyAmbientWalkReason(in) == eOmarchyAmbientWalk::REVALIDATE);
  in.generation = 8;
  check("an event past 100 ms is a change, not a revalidation", omarchyAmbientWalkReason(in) == eOmarchyAmbientWalk::CHANGE);
  in = still;
  in.sinceWalk = 150ms;
  in.moving = true;
  check("an animation past 100 ms is a change", omarchyAmbientWalkReason(in) == eOmarchyAmbientWalk::CHANGE);
  in = still;
  in.keyChanged = true;
  check("a changed key is a change", omarchyAmbientWalkReason(in) == eOmarchyAmbientWalk::CHANGE);
  in = still;
  in.force = true;
  check("hyprctl ambient's forced walk is a change", omarchyAmbientWalkReason(in) == eOmarchyAmbientWalk::CHANGE);
  in = still;
  in.enabled = false;
  in.sinceWalk = 500ms;
  check("scene_gate = false is never counted as revalidation", omarchyAmbientWalkReason(in) == eOmarchyAmbientWalk::CHANGE);
  // The catch-all backs off: 100 ms, doubling with every revalidation that
  // finds the scene unchanged, up to 2 s.
  {
    auto rest = still;
    std::vector<int64_t> waits;
    auto wait = OMARCHY_AMBIENT_REVALIDATE_MIN;
    for (int walk = 0; walk < 7; walk++) {
      rest.revalidate = wait;
      rest.sinceWalk = wait;
      wait = omarchyAmbientRevalidateNext(rest, false);
      waits.push_back(std::chrono::duration_cast<std::chrono::milliseconds>(wait).count());
    }
    check("unchanged revalidations wait 200, 400, 800, 1600, 2000, 2000, 2000 ms", waits == std::vector<int64_t>{200, 400, 800, 1600, 2000, 2000, 2000});

    rest.revalidate = 2000ms;
    rest.sinceWalk = 2000ms;
    check("a revalidation that finds the scene changed goes back to 100 ms", omarchyAmbientRevalidateNext(rest, true) == 100ms);
    auto bumped = rest;
    bumped.generation = 8;
    bumped.sinceWalk = 5ms;
    check("an event goes back to 100 ms, even with the scene unchanged", omarchyAmbientRevalidateNext(bumped, false) == 100ms);
    auto keyed = rest;
    keyed.keyChanged = true;
    check("a changed key goes back to 100 ms", omarchyAmbientRevalidateNext(keyed, false) == 100ms);
    auto animated = rest;
    animated.moving = true;
    check("an animation or drag goes back to 100 ms", omarchyAmbientRevalidateNext(animated, false) == 100ms);
    auto empty = rest;
    empty.valid = false;
    check("a cache made invalid (config reload) starts at 100 ms", omarchyAmbientRevalidateNext(empty, true) == 100ms);
    auto forced = rest;
    forced.force = true;
    forced.revalidate = 800ms;
    forced.sinceWalk = 50ms;
    check("hyprctl ambient before the wait is over, nothing changed: the wait stays", omarchyAmbientRevalidateNext(forced, false) == 800ms);
    check("hyprctl ambient that finds a change goes back to 100 ms", omarchyAmbientRevalidateNext(forced, true) == 100ms);
    forced.sinceWalk = 800ms;
    check("a forced walk once the wait is over counts as a revalidation", omarchyAmbientRevalidateNext(forced, false) == 1600ms);
    auto odd = rest;
    odd.revalidate = 0ms;
    odd.sinceWalk = 100ms;
    check("a wait below 100 ms is taken as 100 ms", omarchyAmbientRevalidateNext(odd, false) == 200ms);
    odd.revalidate = 1min;
    odd.sinceWalk = 1min;
    check("a wait past 2 s is taken as 2 s", omarchyAmbientRevalidateNext(odd, false) == 2000ms);
  }
  {
    // A minute at 60 looks a second, the way omarchyAmbientLook runs the
    // gate. `events` says at which look the generation moves; `silent` at
    // which look something moves with no event. Returns walks, revalidations
    // and how long the silent change went unseen.
    struct Run {
      int walks = 0, revalidated = 0;
      OmarchyAmbientClock::duration unseen{-1};
    };
    const auto minute = [&](const std::vector<int> &events, int silent) {
      Run run;
      SOmarchyAmbientGateInput gate = still;
      auto walkedAt = OmarchyAmbientClock::time_point{};
      auto wait = OMARCHY_AMBIENT_REVALIDATE_MIN;
      bool pending = false;
      OmarchyAmbientClock::time_point silentAt{};
      for (int look = 0; look < 60 * 60; look++) {
        const auto now = OmarchyAmbientClock::time_point{} + look * 16667us;
        for (const int event : events)
          gate.generation += event == look;
        if (look == silent) {
          pending = true;
          silentAt = now;
        }
        gate.sinceWalk = now - walkedAt;
        gate.revalidate = wait;
        const auto reason = omarchyAmbientWalkReason(gate);
        if (reason == eOmarchyAmbientWalk::NONE)
          continue;
        run.walks++;
        run.revalidated += reason == eOmarchyAmbientWalk::REVALIDATE;
        wait = omarchyAmbientRevalidateNext(gate, pending);
        if (pending) {
          run.unseen = now - silentAt;
          pending = false;
        }
        gate.walkedGeneration = gate.generation;
        walkedAt = now;
      }
      return run;
    };
    const auto quiet = minute({}, -1);
    check("a still minute: every walk is a revalidation", quiet.walks > 0 && quiet.walks == quiet.revalidated);
    check("a still minute: about 33 walks, not the 600 of a fixed 100 ms", quiet.walks >= 30 && quiet.walks <= 36);
    check("a still minute: at least 94 % fewer walks", quiet.walks * 100 <= 600 * 6);
    const auto late = minute({}, 45 * 60);
    check("after a long rest, what no event announces is seen within 2 s", late.unseen >= 0ms && late.unseen <= 2000ms + 17ms);
    const auto soon = minute({30 * 60}, 30 * 60 + 9); // 150 ms after an event
    check("150 ms after an event, it is seen within another 150 ms", soon.unseen >= 0ms && soon.unseen <= 150ms + 17ms);
    const auto busy = minute({600, 1200, 1800, 2400, 3000}, -1);
    // An event every 10 s: its own walk, then 8 revalidations before the next.
    check("each event walks at once and the backoff starts over (5 events in a minute: about 53 walks)",
          busy.walks - busy.revalidated == 5 && busy.walks > quiet.walks && busy.walks >= 50 && busy.walks <= 56);
  }

  // The clip fast path.
  const SOmarchyAmbientBox output{0, 0, 1280, 720};
  check("a full-output background on a bare desktop takes the fast path", omarchyAmbientClipFast(true, false, {0, 0, 1280, 720}, output));
  check("not with an opaque window over it", !omarchyAmbientClipFast(false, false, {0, 0, 1280, 720}, output));
  check("not while the glass hold cuts the damage", !omarchyAmbientClipFast(true, true, {0, 0, 1280, 720}, output));
  check("not for a background past its output", !omarchyAmbientClipFast(true, false, {-10, 0, 1290, 720}, output));
  check("not for an empty background", !omarchyAmbientClipFast(true, false, {0, 0, 0, 0}, output));
  check("a second output's background inside it", omarchyAmbientClipFast(true, false, {1280, 0, 1920, 1080}, {1280, 0, 1920, 1080}));

  // The clip of the other path is built once per look version, background
  // box and hold, and kept.
  {
    const SOmarchyAmbientBox geometry{0, 0, 1280, 720};
    const auto key = omarchyAmbientClipKey(41, geometry, false);
    check("the same look, box and hold reuse the clip", omarchyAmbientClipFresh(key, omarchyAmbientClipKey(41, geometry, false)));
    check("a newer look builds it again", !omarchyAmbientClipFresh(key, omarchyAmbientClipKey(42, geometry, false)));
    check("a resized background builds it again", !omarchyAmbientClipFresh(key, omarchyAmbientClipKey(41, {0, 0, 1280, 800}, false)));
    check("a moved background builds it again", !omarchyAmbientClipFresh(key, omarchyAmbientClipKey(41, {1280, 0, 1280, 720}, false)));
    check("the held clip is another one", !omarchyAmbientClipFresh(key, omarchyAmbientClipKey(41, geometry, true)));
    check("an empty slot builds", !omarchyAmbientClipFresh(SOmarchyAmbientClipKey{}, key) && !omarchyAmbientClipFresh(SOmarchyAmbientClipKey{}, SOmarchyAmbientClipKey{}));
    check("held and released clips have a slot each", omarchyAmbientClipSlot(false) != omarchyAmbientClipSlot(true) && omarchyAmbientClipSlot(true) < 2);

    // Ten seconds of a 60 fps video under a window, glass_hold_fps = 10: the
    // hold comes and goes 10 times a second, the scene changes twice.
    std::array<SOmarchyAmbientClipKey, 2> slots{};
    SOmarchyAmbientGlassClock clock;
    uint64_t version = 7;
    int built = 0, commits = 0;
    for (int frame = 0; frame < 600; frame++) {
      if (frame == 200 || frame == 400)
        version++;
      const bool holding = !omarchyAmbientGlassRelease(clock, OmarchyAmbientClock::time_point{} + 10s + frame * 16667us, 10);
      const auto wanted = omarchyAmbientClipKey(version, geometry, holding);
      auto &slot = slots[omarchyAmbientClipSlot(holding)];
      if (!omarchyAmbientClipFresh(slot, wanted)) {
        slot = wanted;
        built++;
      }
      commits++;
    }
    check("600 commits over 3 scenes with the hold coming and going build 6 clips", commits == 600 && built == 6);
  }

  // Glass: whatever a layer above the windows blurs live, any shape.
  check("a full-width bar on the top layer is glass", omarchyAmbientGlassLayer(OMARCHY_AMBIENT_LAYER_TOP, true, false, {0, 0, 1280, 30}, output));
  check("a full-height side bar is glass", omarchyAmbientGlassLayer(OMARCHY_AMBIENT_LAYER_TOP, true, false, {0, 0, 48, 720}, output));
  check("a floating dock is glass too", omarchyAmbientGlassLayer(OMARCHY_AMBIENT_LAYER_TOP, true, false, {400, 680, 480, 40}, output));
  check("so is a full-output picker (omarchy-image-selector)", omarchyAmbientGlassLayer(OMARCHY_AMBIENT_LAYER_TOP, true, false, {0, 0, 1280, 720}, output));
  check("and a layer on the overlay layer", omarchyAmbientGlassLayer(3, true, false, {100, 100, 300, 200}, output));
  check("a layer that blurs nothing is not", !omarchyAmbientGlassLayer(OMARCHY_AMBIENT_LAYER_TOP, false, false, {0, 0, 1280, 30}, output));
  check("an xray layer reads the precomputed blur: not glass", !omarchyAmbientGlassLayer(OMARCHY_AMBIENT_LAYER_TOP, true, true, {0, 0, 1280, 30}, output));
  check("a blurred layer under the windows is not", !omarchyAmbientGlassLayer(OMARCHY_AMBIENT_LAYER_BOTTOM, true, false, {0, 0, 1280, 30}, output) &&
                                                         !omarchyAmbientGlassLayer(0, true, false, {0, 0, 1280, 30}, output));
  check("an empty layer is not", !omarchyAmbientGlassLayer(OMARCHY_AMBIENT_LAYER_TOP, true, false, {0, 0, 1280, 0}, output));
  check("a layer on another output is not", !omarchyAmbientGlassLayer(OMARCHY_AMBIENT_LAYER_TOP, true, false, {1280, 0, 1920, 30}, output));
  check("a layer reaching in from the next output is", omarchyAmbientGlassLayer(OMARCHY_AMBIENT_LAYER_TOP, true, false, {1200, 0, 1920, 30}, output));

  // The grace after a background maps: nothing is held for a second.
  {
    const auto mapped = OmarchyAmbientClock::time_point{} + 10s;
    check("right after the map is within the grace", omarchyAmbientGlassGrace(mapped, mapped));
    check("999 ms after the map still is", omarchyAmbientGlassGrace(mapped + 999ms, mapped));
    check("1000 ms after it is not", !omarchyAmbientGlassGrace(mapped + 1000ms, mapped));
    check("a background mapped long ago is not", !omarchyAmbientGlassGrace(mapped + 1h, mapped));
    check("within the grace the hold runs at 0 fps", omarchyAmbientGlassFps(10, true) == 0);
    check("past it, at glass_hold_fps", omarchyAmbientGlassFps(10, false) == 10);
    check("glass_hold_fps = 0 stays off", omarchyAmbientGlassFps(0, false) == 0 && omarchyAmbientGlassFps(-3, false) == 0);
    check("the rate is capped at 240", omarchyAmbientGlassFps(100000, false) == 240);

    // A 300 ms crossfade at 60 fps right after the map, glass_hold_fps = 10:
    // every frame of it reaches the glass. A second later the hold is back.
    SOmarchyAmbientGlassClock clock;
    omarchyAmbientGlassRelease(clock, mapped - 20ms, 10); // the old background's last release
    int fadeHeld = 0, laterHeld = 0;
    for (int frame = 0; frame < 120; frame++) {
      const auto now = mapped + frame * 16667us;
      const bool held = !omarchyAmbientGlassRelease(clock, now, omarchyAmbientGlassFps(10, omarchyAmbientGlassGrace(now, mapped)));
      if (frame < 18)
        fadeHeld += held;
      else if (frame >= 60)
        laterHeld += held;
    }
    check("no frame of a crossfade is held after a map", fadeHeld == 0);
    check("a second after the map the hold is back (5 of 6 frames)", laterHeld >= 45 && laterHeld <= 52);
  }

  // The glass timer never damages on its own while commits keep arriving.
  {
    struct Run {
      int released = 0, held = 0, wakeups = 0, catchUps = 0;
      bool owedAtStop = false, armedAtEnd = false;
    };
    // A scene committing every `period` until `stop`, watched for `length`;
    // the timer goes first when both fall in the same millisecond.
    const auto scene = [](OmarchyAmbientClock::duration period, int fps, OmarchyAmbientClock::duration stop, OmarchyAmbientClock::duration length) {
      Run run;
      SOmarchyAmbientGlassClock clock;
      const auto t0 = OmarchyAmbientClock::time_point{} + 10s;
      std::optional<OmarchyAmbientClock::time_point> timer;
      auto nextCommit = t0;
      for (auto now = t0; now < t0 + length; now += 1ms) {
        if (timer && now >= *timer) {
          timer.reset();
          run.wakeups++;
          std::optional<OmarchyAmbientClock::duration> wait;
          if (omarchyAmbientGlassCatchUp(clock, now, fps, &wait))
            run.catchUps++;
          else if (wait)
            timer = now + *wait;
        }
        if (now >= nextCommit && now < t0 + stop) {
          nextCommit += period;
          if (omarchyAmbientGlassRelease(clock, now, fps))
            run.released++;
          else {
            run.held++;
            if (!timer)
              timer = omarchyAmbientGlassDue(clock, fps);
          }
        }
        if (now < t0 + stop)
          run.owedAtStop = clock.owed;
      }
      run.armedAtEnd = timer.has_value();
      return run;
    };
    for (const auto &[name, period] : {std::pair{"60 fps", 16667us}, std::pair{"30 fps", 33333us}, std::pair{"24 fps", 41667us}}) {
      const auto run = scene(period, 10, 3s, 3s);
      const std::string what = std::string(name) + " scene, glass_hold_fps = 10: ";
      check((what + "the timer never damages the glass").c_str(), run.catchUps == 0);
      check((what + "commits release the hold themselves, 7 to 10 times a second").c_str(), run.released >= 21 && run.released <= 31 && run.held > run.released);
      check((what + "at most two idle wakeups a release").c_str(), run.wakeups <= 2 * run.released + 2);
    }
    const auto five = scene(33333us, 5, 3s, 3s);
    check("30 fps scene, glass_hold_fps = 5: no timer damage either", five.catchUps == 0 && five.released >= 13 && five.released <= 16);
    const auto stopped = scene(33333us, 10, 950ms, 3s);
    check("a scene that stops on a held frame gets one catch-up", stopped.owedAtStop && stopped.catchUps == 1);
    check("and the timer rests after it", !stopped.armedAtEnd && stopped.wakeups <= 2 * stopped.released + 3);

    // The timer's own decision.
    const auto t0 = OmarchyAmbientClock::time_point{} + 10s;
    SOmarchyAmbientGlassClock clock;
    std::optional<OmarchyAmbientClock::duration> wait = 1ms;
    check("nothing owed: no catch-up, no wait", !omarchyAmbientGlassCatchUp(clock, t0, 10, &wait) && !wait);
    omarchyAmbientGlassRelease(clock, t0, 10);
    omarchyAmbientGlassRelease(clock, t0 + 33ms, 10);
    check("held 33 ms after a release: due once the hold is (100 ms), not 60 ms after the commit", omarchyAmbientGlassDue(clock, 10) == t0 + 100ms);
    check("too early: it waits for the rest", !omarchyAmbientGlassCatchUp(clock, t0 + 60ms, 10, &wait) && wait && *wait == 40ms && clock.owed);
    omarchyAmbientGlassRelease(clock, t0 + 66ms, 10);
    check("a commit held 34 ms before the hold is due pushes it to 60 ms after that commit", omarchyAmbientGlassDue(clock, 10) == t0 + 126ms);
    check("commits still coming when the hold is due: no damage, look again", !omarchyAmbientGlassCatchUp(clock, t0 + 100ms, 10, &wait) && wait && *wait == 26ms);
    check("no commit for 60 ms and the hold due: catch up", omarchyAmbientGlassCatchUp(clock, t0 + 126ms, 10, &wait) && !wait && !clock.owed && clock.last == t0 + 126ms);
    omarchyAmbientGlassRelease(clock, t0 + 140ms, 10);
    check("glass_hold_fps set to 0 while owed catches up at once", clock.owed && omarchyAmbientGlassCatchUp(clock, t0 + 141ms, 0, &wait) && !clock.owed);
    omarchyAmbientGlassRelease(clock, t0 + 300ms, 10);
    omarchyAmbientGlassRelease(clock, t0 + 310ms, 10);
    check("no wait pointer is fine", !omarchyAmbientGlassCatchUp(clock, t0 + 320ms, 10, nullptr) && omarchyAmbientGlassCatchUp(clock, t0 + 400ms, 10, nullptr));

    // Glass over all the scene changes (a full-output picker): a held commit
    // draws no frame, so the scene commits again only after the timer's
    // catch-up drew one. The glass then runs at glass_hold_fps.
    const auto stalled = [](int fps) {
      SOmarchyAmbientGlassClock stall;
      const auto start = OmarchyAmbientClock::time_point{} + 10s;
      std::optional<OmarchyAmbientClock::time_point> timer, commit = start;
      int catchUps = 0;
      for (auto now = start; now < start + 3s; now += 1ms) {
        if (timer && now >= *timer) {
          timer.reset();
          std::optional<OmarchyAmbientClock::duration> again;
          if (omarchyAmbientGlassCatchUp(stall, now, fps, &again)) {
            catchUps++;
            commit = now + 16ms; // the frame it drew calls the scene back
          } else if (again)
            timer = now + *again;
        }
        if (commit && now >= *commit) {
          commit.reset();
          if (omarchyAmbientGlassRelease(stall, now, fps))
            commit = now + 16ms;
          else if (!timer)
            timer = omarchyAmbientGlassDue(stall, fps);
        }
      }
      return catchUps;
    };
    const int stalled10 = stalled(10), stalled30 = stalled(30);
    check("glass over the whole scene at glass_hold_fps = 10: about 10 frames a second", stalled10 >= 27 && stalled10 <= 31);
    check("at 30 it settles near 13 (60 ms settle), and never stalls", stalled30 >= 34 && stalled30 <= 42);

    // A hold that began under another shape of the glass.
    SOmarchyAmbientGlassClock shaped;
    shaped.heldVersion = 12;
    check("the glass where the hold began: only the glass is damaged", !omarchyAmbientGlassMoved(shaped, 12));
    check("the glass moved since: the whole output is", omarchyAmbientGlassMoved(shaped, 13));
  }

  // Glass hold timing: at 4 fps, one release every 250 ms, the rest held.
  {
    SOmarchyAmbientGlassClock clock;
    const auto t0 = OmarchyAmbientClock::time_point{} + 10s;
    int released = 0, held = 0;
    for (int frame = 0; frame < 60; frame++) { // one second at 60 Hz
      if (omarchyAmbientGlassRelease(clock, t0 + frame * 16667us, 4))
        released++;
      else
        held++;
    }
    check("glass_hold_fps = 4 releases 4 of 60 frames", released == 4 && held == 56);
    check("a hold leaves the clock owed", clock.owed);
    check("0 fps never holds", omarchyAmbientGlassRelease(clock, t0, 0));
    SOmarchyAmbientGlassClock fresh;
    check("the first commit releases", omarchyAmbientGlassRelease(fresh, t0, 10) && !fresh.owed);
    check("the next one within 100 ms holds", !omarchyAmbientGlassRelease(fresh, t0 + 50ms, 10) && fresh.owed);
    check("and the one 100 ms later releases", omarchyAmbientGlassRelease(fresh, t0 + 100ms, 10) && !fresh.owed);

    // A release after a hold damages the whole glass box (catch-up); one
    // with nothing held does not.
    SOmarchyAmbientGlassClock owed;
    bool catchUp = true;
    check("a first release owes no catch-up", omarchyAmbientGlassRelease(owed, t0, 5, &catchUp) && !catchUp);
    check("a held commit sets owed", !omarchyAmbientGlassRelease(owed, t0 + 50ms, 5, &catchUp) && !catchUp && owed.owed);
    check("a second held commit stays owed", !omarchyAmbientGlassRelease(owed, t0 + 100ms, 5, &catchUp) && owed.owed);
    check("the release after a hold catches up the glass", omarchyAmbientGlassRelease(owed, t0 + 200ms, 5, &catchUp) && catchUp && !owed.owed);
    check("the next release with nothing held does not", omarchyAmbientGlassRelease(owed, t0 + 400ms, 5, &catchUp) && !catchUp);
    check("glass_hold_fps = 5 holds a commit 100 ms after a release", !omarchyAmbientGlassRelease(owed, t0 + 500ms, 5, &catchUp) && owed.owed);
    check("glass_hold_fps set to 0 while owed releases and catches up", omarchyAmbientGlassRelease(owed, t0 + 510ms, 0, &catchUp) && catchUp && !owed.owed);
    check("then 0 fps releases with no catch-up", omarchyAmbientGlassRelease(owed, t0 + 520ms, 0, &catchUp) && !catchUp);
    check("no catch-up pointer is fine", omarchyAmbientGlassRelease(owed, t0 + 530ms, 0));
  }

  // The blur radius cache.
  {
    const auto t0 = OmarchyAmbientClock::time_point{} + 10s;
    SOmarchyAmbientBlurRadiusCache cache{.key = {.scale = 1.0, .size = 8, .passes = 1}, .radius = 34, .valid = true, .at = t0};
    check("the same scale, size and passes reuse the radius", omarchyAmbientBlurRadiusFresh(cache, {1.0, 8, 1}, t0 + 500ms, 1s));
    check("more passes ask again", !omarchyAmbientBlurRadiusFresh(cache, {1.0, 8, 3}, t0 + 1ms, 1s));
    check("a larger size asks again", !omarchyAmbientBlurRadiusFresh(cache, {1.0, 40, 1}, t0 + 1ms, 1s));
    check("another scale asks again", !omarchyAmbientBlurRadiusFresh(cache, {2.0, 8, 1}, t0 + 1ms, 1s));
    check("a second later it asks again", !omarchyAmbientBlurRadiusFresh(cache, {1.0, 8, 1}, t0 + 1s, 1s));
    cache.valid = false;
    check("an empty cache asks", !omarchyAmbientBlurRadiusFresh(cache, {1.0, 8, 1}, t0, 1s));
  }

  // yuv_reattach: -1 auto (NVIDIA only), 0 never, 1 always.
  check("the NVIDIA proprietary vendor is NVIDIA", omarchyAmbientVendorNvidia("NVIDIA Corporation"));
  check("Mesa (i965/iHD/radeonsi) is not", !omarchyAmbientVendorNvidia("Intel") && !omarchyAmbientVendorNvidia("Mesa") &&
                                               !omarchyAmbientVendorNvidia("AMD"));
  check("nouveau (Mesa) is not", !omarchyAmbientVendorNvidia("nouveau"));
  check("an empty vendor is not", !omarchyAmbientVendorNvidia(""));
  check("auto re-attaches on NVIDIA", omarchyAmbientYUVReattach(-1, true));
  check("auto makes no GL call on Mesa", !omarchyAmbientYUVReattach(-1, false));
  check("0 never re-attaches, not even on NVIDIA", !omarchyAmbientYUVReattach(0, true) && !omarchyAmbientYUVReattach(0, false));
  check("1 always re-attaches, Mesa too", omarchyAmbientYUVReattach(1, true) && omarchyAmbientYUVReattach(1, false));

  // hyprctl keyword plugin:ambient:<name> <value>.
  {
    const auto kw = omarchyAmbientParseKeyword("keyword plugin:ambient:glass_hold_fps 5");
    check("keyword glass_hold_fps 5 parses", kw && kw->name == "glass_hold_fps" && kw->value == "5");
    const auto padded = omarchyAmbientParseKeyword("keyword plugin:ambient:blur_fps   30 \n");
    check("padding around the value is dropped", padded && padded->name == "blur_fps" && padded->value == "30");
    check("no value is refused", !omarchyAmbientParseKeyword("keyword plugin:ambient:glass_hold_fps"));
    check("no name is refused", !omarchyAmbientParseKeyword("keyword plugin:ambient: 5"));
    check("two values are refused", !omarchyAmbientParseKeyword("keyword plugin:ambient:glass_hold_fps 5 6"));
    check("another plugin's value is not ours", !omarchyAmbientParseKeyword("keyword plugin:other:glass_hold_fps 5"));
    check("a core keyword is not ours", !omarchyAmbientParseKeyword("keyword general:gaps_in 5"));
    check("5 is 5", omarchyAmbientParseKeywordInt("5", 0, 240) == 5);
    check("past max is clamped", omarchyAmbientParseKeywordInt("1000", 0, 240) == 240);
    check("below min is clamped", omarchyAmbientParseKeywordInt("-7", -1, 1) == -1);
    check("-1 is auto for yuv_reattach", omarchyAmbientParseKeywordInt("-1", -1, 1) == -1);
    check("true is 1, off is 0", omarchyAmbientParseKeywordInt("true", 0, 1) == 1 && omarchyAmbientParseKeywordInt("off", 0, 1) == 0);
    check("garbage is refused", !omarchyAmbientParseKeywordInt("5fps", 0, 240) && !omarchyAmbientParseKeywordInt("", 0, 240));
  }

  if (failures)
    std::printf("%d unit checks failed\n", failures);
  return failures ? 1 : 0;
}
