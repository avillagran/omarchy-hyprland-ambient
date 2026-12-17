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
                                       .revalidate = 100ms,
                                       .inputPending = false,
                                       .inputWait = 100ms};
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

  // ---- Tanda 14 ----
  // The pointer on another output: the scene is at rest there.
  {
    const SOmarchyAmbientBox left{0, 0, 1920, 1080}, right{1920, 0, 2560, 1440};
    check("a pointer inside the output's box is on it", omarchyAmbientPointInBox(100, 100, left) && omarchyAmbientPointInBox(0, 0, left));
    check("the box ends before its far edges, where the next output starts",
          !omarchyAmbientPointInBox(1920, 100, left) && omarchyAmbientPointInBox(1920, 100, right) && !omarchyAmbientPointInBox(100, 1080, left));
    check("a pointer nowhere (no input manager) is on no output", !omarchyAmbientPointInBox(-1e9, -1e9, left) && !omarchyAmbientPointInBox(-1e9, -1e9, right));
    check("the blur rests with the pointer over a window", omarchyAmbientBlurRest(true, true));
    check("the blur rests with the pointer on another output", omarchyAmbientBlurRest(false, false));
    check("the blur follows blur_fps with the pointer on the bare background", !omarchyAmbientBlurRest(false, true));
    check("pointer on another output: blur_fps_rest 3 instead of blur_fps 15",
          omarchyAmbientBlurFps(15, 3, omarchyAmbientBlurRest(false, false)) == 3 && omarchyAmbientBlurFps(15, 3, omarchyAmbientBlurRest(false, true)) == 15);
    check("blur_fps_rest 0 follows blur_fps, and never raises it", omarchyAmbientBlurFps(15, 0, true) == 15 && omarchyAmbientBlurFps(15, 30, true) == 15);
    check("blur_fps 0 is every frame, rest or not", omarchyAmbientBlurFps(0, 3, true) == 0 && omarchyAmbientBlurFps(-1, 3, false) == 0);

    const SOmarchyAmbientPointerState bare{false, true}, overWindow{true, true}, away{false, false};
    check("the pointer coming to the output wakes the scene at once", omarchyAmbientPointerWoke(away, bare));
    check("so does the pointer leaving a window", omarchyAmbientPointerWoke(overWindow, bare));
    check("the pointer leaving the output waits out the debounce", !omarchyAmbientPointerWoke(bare, away) && !(bare == away));
    check("the pointer entering a window waits it out too", !omarchyAmbientPointerWoke(bare, overWindow));
    check("coming from another output straight onto a window still reports the output", omarchyAmbientPointerWoke(away, overWindow));
    check("nothing changed, nothing woke", !omarchyAmbientPointerWoke(bare, bare) && !omarchyAmbientPointerWoke(away, away));
    check("a motion on another output is skipped for an output the pointer was not on", omarchyAmbientPointerSkip(away, false));
    check("the motion that leaves the output is looked into", !omarchyAmbientPointerSkip(bare, false) && !omarchyAmbientPointerSkip(overWindow, false));
    check("the motion that arrives is looked into", !omarchyAmbientPointerSkip(away, true));
    check("a stale 'over a window' of an output the pointer left is cleared", !omarchyAmbientPointerSkip(SOmarchyAmbientPointerState{true, false}, false));
  }

  // hyprctl ambient yuv <OUTPUT> <matrix> [range].
  {
    check("EGL's values: REC2020 0x3281, full range 0x3282", OMARCHY_AMBIENT_EGL_ITU_REC2020 == 0x3281 && OMARCHY_AMBIENT_EGL_YUV_FULL_RANGE == 0x3282);
    check("BT.2020 is hinted EGL_ITU_REC2020_EXT, narrow range unless said",
          omarchyAmbientYUVHint(eOmarchyAmbientYUVMatrix::BT2020) == SOmarchyAmbientYUVHint{OMARCHY_AMBIENT_EGL_ITU_REC2020, OMARCHY_AMBIENT_EGL_YUV_NARROW_RANGE});
    check("full range is hinted EGL_YUV_FULL_RANGE_EXT",
          omarchyAmbientYUVHint(eOmarchyAmbientYUVMatrix::BT601, eOmarchyAmbientYUVRange::FULL) ==
              SOmarchyAmbientYUVHint{OMARCHY_AMBIENT_EGL_ITU_REC601, OMARCHY_AMBIENT_EGL_YUV_FULL_RANGE});
    check("no override: the height heuristic, narrow range",
          omarchyAmbientYUVHintFor(1920, 1080) == omarchyAmbientYUVHint(eOmarchyAmbientYUVMatrix::BT709) &&
              omarchyAmbientYUVHintFor(720, 576) == omarchyAmbientYUVHint(eOmarchyAmbientYUVMatrix::BT601) &&
              omarchyAmbientYUVHintFor(720, 576, SOmarchyAmbientYUVOverride{}) == omarchyAmbientYUVHint(eOmarchyAmbientYUVMatrix::BT601));
    const SOmarchyAmbientYUVOverride uhd{.matrix = eOmarchyAmbientYUVMatrix::BT2020, .range = std::nullopt};
    const SOmarchyAmbientYUVOverride fullOnly{.matrix = std::nullopt, .range = eOmarchyAmbientYUVRange::FULL};
    const SOmarchyAmbientYUVOverride sdFull{.matrix = eOmarchyAmbientYUVMatrix::BT601, .range = eOmarchyAmbientYUVRange::FULL};
    check("a bt2020 override names BT.2020 at any size and keeps narrow range",
          omarchyAmbientYUVHintFor(3840, 2160, uhd) == SOmarchyAmbientYUVHint{OMARCHY_AMBIENT_EGL_ITU_REC2020, OMARCHY_AMBIENT_EGL_YUV_NARROW_RANGE} &&
              omarchyAmbientYUVHintFor(640, 480, uhd).colorSpace == OMARCHY_AMBIENT_EGL_ITU_REC2020);
    check("a range-only override keeps the size's matrix",
          omarchyAmbientYUVHintFor(1920, 1080, fullOnly) == SOmarchyAmbientYUVHint{OMARCHY_AMBIENT_EGL_ITU_REC709, OMARCHY_AMBIENT_EGL_YUV_FULL_RANGE} &&
              omarchyAmbientYUVHintFor(640, 480, fullOnly) == SOmarchyAmbientYUVHint{OMARCHY_AMBIENT_EGL_ITU_REC601, OMARCHY_AMBIENT_EGL_YUV_FULL_RANGE});
    check("bt601 full on a 1080p stream overrides both halves",
          omarchyAmbientYUVHintFor(1920, 1080, sdFull) == SOmarchyAmbientYUVHint{OMARCHY_AMBIENT_EGL_ITU_REC601, OMARCHY_AMBIENT_EGL_YUV_FULL_RANGE});
    check("a hint says which matrix it counts under",
          omarchyAmbientYUVHintMatrix(omarchyAmbientYUVHintFor(1, 1, uhd)) == eOmarchyAmbientYUVMatrix::BT2020 &&
              omarchyAmbientYUVHintMatrix(omarchyAmbientYUVHintFor(1920, 1080)) == eOmarchyAmbientYUVMatrix::BT709 &&
              omarchyAmbientYUVHintMatrix(omarchyAmbientYUVHintFor(640, 480)) == eOmarchyAmbientYUVMatrix::BT601);
    check("an empty override is empty, a half set one is not", SOmarchyAmbientYUVOverride{}.empty() && !uhd.empty() && !fullOnly.empty());

    const SOmarchyAmbientDmabuf p010{.width = 3840,
                                     .height = 2160,
                                     .format = DRM_FORMAT_P010,
                                     .planes = 2,
                                     .fds = {9, 9, -1, -1},
                                     .offsets = {0, 16588800, 0, 0},
                                     .strides = {7680, 7680, 0, 0},
                                     .modifier = DRM_FORMAT_MOD_INVALID};
    OmarchyAmbientEGLAttribs byHint{}, byMatrix{};
    const size_t n = omarchyAmbientYUVAttribs(p010, true, omarchyAmbientYUVHintFor(p010.width, p010.height, SOmarchyAmbientYUVOverride{eOmarchyAmbientYUVMatrix::BT2020, eOmarchyAmbientYUVRange::FULL}), byHint);
    check("the import of an overridden P010 frame names REC2020 and full range",
          n == 6 + 2 * 6 + 7 && byHint[n - 7] == OMARCHY_AMBIENT_EGL_YUV_COLOR_SPACE_HINT && byHint[n - 6] == OMARCHY_AMBIENT_EGL_ITU_REC2020 &&
              byHint[n - 5] == OMARCHY_AMBIENT_EGL_SAMPLE_RANGE_HINT && byHint[n - 4] == OMARCHY_AMBIENT_EGL_YUV_FULL_RANGE && byHint[n - 1] == OMARCHY_AMBIENT_EGL_NONE);
    const size_t m = omarchyAmbientYUVAttribs(p010, true, eOmarchyAmbientYUVMatrix::BT709, byMatrix);
    OmarchyAmbientEGLAttribs byAuto{};
    const size_t a = omarchyAmbientYUVAttribs(p010, true, omarchyAmbientYUVHintFor(p010.width, p010.height), byAuto);
    check("with no override the import is the one the matrix alone gave", m == a && byMatrix == byAuto && byMatrix[m - 6] == OMARCHY_AMBIENT_EGL_ITU_REC709);

    const auto list = omarchyAmbientParseYUV("ambient yuv");
    check("ambient yuv alone lists", list && list->list);
    const auto listPadded = omarchyAmbientParseYUV("ambient yuv  \n");
    check("padding after it still lists", listPadded && listPadded->list);
    const auto dp = omarchyAmbientParseYUV("ambient yuv DP-1 bt2020 full");
    check("ambient yuv DP-1 bt2020 full parses",
          dp && !dp->list && dp->output == "DP-1" && dp->over.matrix == eOmarchyAmbientYUVMatrix::BT2020 && dp->over.range == eOmarchyAmbientYUVRange::FULL);
    const auto noRange = omarchyAmbientParseYUV("ambient yuv eDP-1 bt601");
    check("the range may be left out: auto", noRange && noRange->output == "eDP-1" && noRange->over.matrix == eOmarchyAmbientYUVMatrix::BT601 && !noRange->over.range);
    const auto rangeOnly = omarchyAmbientParseYUV("ambient yuv HDMI-A-1 auto narrow");
    check("auto narrow sets the range only", rangeOnly && !rangeOnly->over.matrix && rangeOnly->over.range == eOmarchyAmbientYUVRange::NARROW);
    const auto clear = omarchyAmbientParseYUV("ambient yuv DP-1 auto auto");
    check("auto auto forgets the override", clear && !clear->list && clear->over.empty());
    const auto clearShort = omarchyAmbientParseYUV("ambient yuv DP-1 auto");
    check("and so does auto alone", clearShort && clearShort->over.empty());
    const auto every = omarchyAmbientParseYUV("ambient yuv *   bt709\tfull \n");
    check("* is every output, and padding is dropped",
          every && every->output == "*" && every->over.matrix == eOmarchyAmbientYUVMatrix::BT709 && every->over.range == eOmarchyAmbientYUVRange::FULL);
    check("an output without a matrix is refused", !omarchyAmbientParseYUV("ambient yuv DP-1"));
    check("an unknown matrix is refused, not taken for auto", !omarchyAmbientParseYUV("ambient yuv DP-1 bt470") && !omarchyAmbientParseYUV("ambient yuv DP-1 BT709"));
    check("an unknown range is refused", !omarchyAmbientParseYUV("ambient yuv DP-1 bt709 limited"));
    check("a fourth word is refused", !omarchyAmbientParseYUV("ambient yuv DP-1 bt709 full now"));
    check("ambient yuvx, ambient caps and ambient are not this command",
          !omarchyAmbientParseYUV("ambient yuvx DP-1 bt709") && !omarchyAmbientParseYUV("ambient caps") && !omarchyAmbientParseYUV("ambient"));
    check("overrides print as bt601/bt709/bt2020/auto and narrow/full/auto",
          omarchyAmbientYUVMatrixName(eOmarchyAmbientYUVMatrix::BT601) == "bt601" && omarchyAmbientYUVMatrixName(eOmarchyAmbientYUVMatrix::BT709) == "bt709" &&
              omarchyAmbientYUVMatrixName(eOmarchyAmbientYUVMatrix::BT2020) == "bt2020" && omarchyAmbientYUVMatrixName(std::nullopt) == "auto" &&
              omarchyAmbientYUVRangeName(eOmarchyAmbientYUVRange::NARROW) == "narrow" && omarchyAmbientYUVRangeName(eOmarchyAmbientYUVRange::FULL) == "full" &&
              omarchyAmbientYUVRangeName(std::nullopt) == "auto");
  }

  // Keys and buttons: a revalidation soon, never a walk at once.
  {
    SOmarchyAmbientGateInput typed = still;
    typed.sinceWalk = 10ms;
    typed.revalidate = 2000ms;
    typed.inputPending = true;
    typed.inputWait = 100ms;
    check("a key 10 ms after a walk walks nothing", omarchyAmbientWalkReason(typed) == eOmarchyAmbientWalk::NONE);
    typed.sinceWalk = 99ms;
    check("nor 99 ms after it", omarchyAmbientWalkReason(typed) == eOmarchyAmbientWalk::NONE);
    typed.sinceWalk = 100ms;
    check("100 ms after the last walk it is a revalidation, not a change",
          omarchyAmbientWalkReason(typed) == eOmarchyAmbientWalk::REVALIDATE && omarchyAmbientWalkForInput(typed));
    check("that walk finding nothing leaves the catch-all's backoff alone", omarchyAmbientRevalidateNext(typed, false) == 2000ms);
    check("and doubles the input wait", omarchyAmbientInputWaitNext(typed, false) == 200ms);
    check("finding a change puts both back to 100 ms", omarchyAmbientRevalidateNext(typed, true) == 100ms && omarchyAmbientInputWaitNext(typed, true) == 100ms);
    SOmarchyAmbientGateInput quiet = typed;
    quiet.inputPending = false;
    check("without input the same gate waits for the catch-all", omarchyAmbientWalkReason(quiet) == eOmarchyAmbientWalk::NONE && !omarchyAmbientWalkForInput(quiet));
    quiet.sinceWalk = 2000ms;
    check("whose walk is not counted as input's", omarchyAmbientWalkReason(quiet) == eOmarchyAmbientWalk::REVALIDATE && !omarchyAmbientWalkForInput(quiet));
    check("and leaves the input wait as it was", omarchyAmbientInputWaitNext(quiet, false) == 100ms);
    SOmarchyAmbientGateInput late = typed;
    late.sinceWalk = 2500ms;
    check("input after the catch-all was due anyway is the catch-all's walk", omarchyAmbientWalkReason(late) == eOmarchyAmbientWalk::REVALIDATE && !omarchyAmbientWalkForInput(late));
    SOmarchyAmbientGateInput shortCatch = typed;
    shortCatch.revalidate = 100ms;
    shortCatch.inputWait = 1000ms;
    shortCatch.sinceWalk = 100ms;
    check("input never delays the catch-all", omarchyAmbientWalkReason(shortCatch) == eOmarchyAmbientWalk::REVALIDATE);
    SOmarchyAmbientGateInput announced = typed;
    announced.generation++;
    announced.sinceWalk = 1ms;
    check("an announced change still walks at once, input pending or not", omarchyAmbientWalkReason(announced) == eOmarchyAmbientWalk::CHANGE);
    check("and puts the input wait back to 100 ms", omarchyAmbientInputWaitNext(announced, false) == 100ms);
    SOmarchyAmbientGateInput forced = typed;
    forced.force = true;
    forced.sinceWalk = 5ms;
    forced.inputWait = 400ms;
    check("a forced walk before the wait was over proves nothing: the wait stays", omarchyAmbientInputWaitNext(forced, false) == 400ms);

    check("the input wait is clamped to 100 ms .. 1 s",
          omarchyAmbientInputWaitClamp(0ms) == 100ms && omarchyAmbientInputWaitClamp(5000ms) == 1000ms && omarchyAmbientInputWaitClamp(400ms) == 400ms);
    check("two seconds without input put it back to 100 ms", omarchyAmbientInputWait(1000ms, false, 2000ms) == 100ms);
    check("not sooner, and not while input is pending", omarchyAmbientInputWait(1000ms, false, 1999ms) == 1000ms && omarchyAmbientInputWait(800ms, true, 5000ms) == 800ms);
    check("a plain key or Shift is typing", !omarchyAmbientKeyMayBind(0) && !omarchyAmbientKeyMayBind(1) && !omarchyAmbientKeyMayBind(2));
    check("Ctrl, Alt or Super held may be a bind",
          omarchyAmbientKeyMayBind(OMARCHY_AMBIENT_MOD_CTRL) && omarchyAmbientKeyMayBind(OMARCHY_AMBIENT_MOD_ALT) && omarchyAmbientKeyMayBind(OMARCHY_AMBIENT_MOD_SUPER | 1));

    // Typing ten keys a second for a minute at 60 looks a second, as the
    // plugin's look runs it: the walks, and what the catch-all backed off to.
    const auto simulate = [&](bool typing, bool bumpsGeneration, int *inputWalks, OmarchyAmbientClock::duration *revalidate) {
      SOmarchyAmbientGateInput gate = still;
      auto walkedAt = OmarchyAmbientClock::time_point{} + 1h;
      OmarchyAmbientClock::time_point inputAt{};
      auto wait = OMARCHY_AMBIENT_REVALIDATE_MIN, inputWait = OMARCHY_AMBIENT_INPUT_WAIT_MIN;
      int walks = 0;
      *inputWalks = 0;
      for (int look = 1; look <= 60 * 60; look++) {
        const auto now = OmarchyAmbientClock::time_point{} + 1h + look * 16667us;
        if (typing && look % 6 == 0) {
          if (bumpsGeneration)
            gate.generation++; // what the listeners did before
          else
            inputAt = now;
        }
        gate.sinceWalk = now - walkedAt;
        gate.revalidate = wait;
        gate.inputPending = walkedAt < inputAt;
        gate.inputWait = inputWait = omarchyAmbientInputWait(inputWait, gate.inputPending, now - inputAt);
        if (!omarchyAmbientMustWalk(gate))
          continue;
        walks++;
        *inputWalks += omarchyAmbientWalkForInput(gate);
        wait = omarchyAmbientRevalidateNext(gate, false);
        inputWait = omarchyAmbientInputWaitNext(gate, false);
        gate.walkedGeneration = gate.generation;
        walkedAt = now;
      }
      *revalidate = wait;
      return walks;
    };
    int inputWalks = 0, unused = 0;
    OmarchyAmbientClock::duration backoff{}, backoffBefore{}, backoffIdle{};
    const int walksBefore = simulate(true, true, &unused, &backoffBefore);
    const int walksNow = simulate(true, false, &inputWalks, &backoff);
    const int walksIdle = simulate(false, false, &unused, &backoffIdle);
    std::printf("     a minute of typing: %d walks before, %d now (%d asked by input); idle %d\n", walksBefore, walksNow, inputWalks, walksIdle);
    check("typing for a minute used to walk the scene once a key (600 walks)", walksBefore == 600 && backoffBefore == 100ms);
    check("now it walks about once a second (under 75 walks)", walksNow < 75 && walksNow >= 55 && inputWalks >= 50);
    // Input walks a second apart let it double up to 1.6 s and no further.
    check("and the catch-all's backoff is no longer put back to 100 ms by each key", backoff == 1600ms);
    check("a still desktop walks as before (about 34 in a minute)", walksIdle >= 30 && walksIdle <= 36 && backoffIdle == 2000ms);
  }

  // Viewported buffers and clip_damage: the size a commit leaves the layer.
  {
    const SOmarchyAmbientSize logical{1440, 900};
    // Ambient's SVG renderer on a 2880x1800 panel at scale 2: a 2429x1518
    // buffer under the 1440p pixel budget, buffer scale 1, viewport 1440x900.
    const auto svgSurface = omarchyAmbientSurfaceSize({2429, 1518}, 1, true, logical);
    check("a viewported buffer's surface has its destination's size", svgSurface == logical);
    check("and the commit leaves the layer its size: clipped like any other",
          omarchyAmbientCommitKeepsSize(omarchyAmbientCommitSize(svgSurface, 1, 2.0, true, logical), logical));
    check("the same on an output at scale 1 (a 5K panel drawn at 1440p)",
          omarchyAmbientCommitKeepsSize(omarchyAmbientCommitSize(omarchyAmbientSurfaceSize({2560, 1440}, 1, true, {5120, 2880}), 1, 1.0, true, {5120, 2880}), {5120, 2880}));
    check("and on a fractional one (1.25: 2880x1800 shows 2304x1440)",
          omarchyAmbientCommitKeepsSize(omarchyAmbientCommitSize(omarchyAmbientSurfaceSize({2429, 1518}, 1, true, {2304, 1440}), 1, 1.25, true, {2304, 1440}), {2304, 1440}));
    // The pixel budget changing (battery, the governor's slow class) changes
    // the buffer, never the destination.
    check("a smaller buffer under the same destination is no resize",
          omarchyAmbientCommitKeepsSize(omarchyAmbientCommitSize(omarchyAmbientSurfaceSize({1822, 1139}, 1, true, logical), 1, 2.0, true, logical), logical));
    const auto intSurface = omarchyAmbientSurfaceSize({2880, 1800}, 2, false, {});
    check("the old integer-scale buffer still gives the logical size", intSurface == logical && omarchyAmbientCommitKeepsSize(omarchyAmbientCommitSize(intSurface, 2, 2.0, false, {}), logical));
    const auto video = omarchyAmbientSurfaceSize({1920, 1080}, 1, true, {2560, 1440});
    check("a 1080p video scaled to a 1440p output is clipped too", omarchyAmbientCommitKeepsSize(omarchyAmbientCommitSize(video, 1, 1.0, true, {2560, 1440}), {2560, 1440}));
    check("a source rectangle without a destination gives its own size", omarchyAmbientSurfaceSize({1920, 1080}, 1, false, {}, true, {1280, 720}) == SOmarchyAmbientSize{1280, 720});
    check("a commit of another size is a resize, left to Hyprland",
          !omarchyAmbientCommitKeepsSize(omarchyAmbientCommitSize({1280, 800}, 1, 2.0, true, {1280, 800}), logical));
    check("a layer with no size yet is never clipped", !omarchyAmbientCommitKeepsSize({0, 0}, {0, 0}) && !omarchyAmbientCommitKeepsSize(logical, {1440, 0}));
  }

  // HDR colour management of YUV backgrounds: the RGB copy.
  {
    using M = eOmarchyAmbientYUVCMMode;
    const SOmarchyAmbientCMOutput sdr{.known = true, .inHDR = false, .noShaderCM = true, .cmEnabled = true};
    const SOmarchyAmbientCMOutput hdr{.known = true, .inHDR = true, .noShaderCM = false, .cmEnabled = true};
    const SOmarchyAmbientCMOutput wide{.known = true, .inHDR = false, .noShaderCM = false, .cmEnabled = true};
    const SOmarchyAmbientCMOutput hdrNoShader{.known = true, .inHDR = true, .noShaderCM = true, .cmEnabled = true};
    const SOmarchyAmbientCMOutput cmOff{.known = true, .inHDR = true, .noShaderCM = false, .cmEnabled = false};
    const SOmarchyAmbientCMOutput none{};
    check("auto: an SDR output keeps the zero-copy path", !omarchyAmbientWantCMBlit(M::AUTO, sdr));
    check("auto: an HDR output gets the copy", omarchyAmbientWantCMBlit(M::AUTO, hdr));
    check("auto: a wide gamut output (CM shader runs) gets the copy", omarchyAmbientWantCMBlit(M::AUTO, wide));
    check("auto: HDR counts even when the output says no shader CM", omarchyAmbientWantCMBlit(M::AUTO, hdrNoShader));
    check("auto: render:cm_enabled off means no copy", !omarchyAmbientWantCMBlit(M::AUTO, cmOff));
    check("auto: a layer with no output gets no copy", !omarchyAmbientWantCMBlit(M::AUTO, none));
    check("on: every output gets the copy, SDR and none alike", omarchyAmbientWantCMBlit(M::ON, sdr) && omarchyAmbientWantCMBlit(M::ON, none));
    check("off: no output gets it, HDR included", !omarchyAmbientWantCMBlit(M::OFF, hdr) && !omarchyAmbientWantCMBlit(M::OFF, wide));

    check("mode names", omarchyAmbientYUVCMModeName(M::AUTO) == "auto" && omarchyAmbientYUVCMModeName(M::ON) == "on" && omarchyAmbientYUVCMModeName(M::OFF) == "off");
    check("mode words", omarchyAmbientParseYUVCMMode("auto") == M::AUTO && omarchyAmbientParseYUVCMMode("on") == M::ON && omarchyAmbientParseYUVCMMode("1") == M::ON &&
                            omarchyAmbientParseYUVCMMode("off") == M::OFF && omarchyAmbientParseYUVCMMode("false") == M::OFF);
    check("a typo is no mode", !omarchyAmbientParseYUVCMMode("of") && !omarchyAmbientParseYUVCMMode("") && !omarchyAmbientParseYUVCMMode("AUTO"));

    const auto query = omarchyAmbientParseYUVCM("ambient yuv_cm");
    check("ambient yuv_cm alone asks for the mode", query && query->query);
    const auto queryBlank = omarchyAmbientParseYUVCM("ambient yuv_cm  \n");
    check("and so with trailing blanks", queryBlank && queryBlank->query);
    const auto on = omarchyAmbientParseYUVCM("ambient yuv_cm on");
    check("ambient yuv_cm on sets on", on && !on->query && on->mode == M::ON);
    const auto offTab = omarchyAmbientParseYUVCM("ambient yuv_cm\toff\n");
    check("ambient yuv_cm<TAB>off sets off", offTab && !offTab->query && offTab->mode == M::OFF);
    const auto autoMode = omarchyAmbientParseYUVCM("ambient yuv_cm auto");
    check("ambient yuv_cm auto sets auto", autoMode && !autoMode->query && autoMode->mode == M::AUTO);
    check("a bad word is refused", !omarchyAmbientParseYUVCM("ambient yuv_cm maybe"));
    check("two words are refused", !omarchyAmbientParseYUVCM("ambient yuv_cm on off"));
    check("ambient yuv_cmx is not the command", !omarchyAmbientIsYUVCMCommand("ambient yuv_cmx on") && !omarchyAmbientParseYUVCM("ambient yuv_cmx"));
    check("the yuv command's own words are not yuv_cm",
          !omarchyAmbientIsYUVCMCommand("ambient yuv") && !omarchyAmbientIsYUVCMCommand("ambient yuv * bt709") && omarchyAmbientIsYUVCMCommand("ambient yuv_cm"));
    check("and yuv_cm is no yuv override (it shares the prefix)", !omarchyAmbientParseYUV("ambient yuv_cm on"));

    using F = eOmarchyAmbientCMFormat;
    check("RGB10_A2 first", omarchyAmbientPickCMFormat(true, true) == F::RGB10A2 && omarchyAmbientPickCMFormat(true, false) == F::RGB10A2);
    check("RGBA8 when RGB10_A2 makes no complete framebuffer", omarchyAmbientPickCMFormat(false, true) == F::RGBA8);
    check("none when neither does", omarchyAmbientPickCMFormat(false, false) == F::NONE);
    check("format names", omarchyAmbientCMFormatName(F::RGB10A2) == "rgb10a2" && omarchyAmbientCMFormatName(F::RGBA8) == "rgba8" && omarchyAmbientCMFormatName(F::NONE) == "none");
    check("RGB10_A2 is XBGR2101010, RGBA8 is ABGR8888",
          omarchyAmbientCMDrmFormat(F::RGB10A2) == DRM_FORMAT_XBGR2101010 && omarchyAmbientCMDrmFormat(F::RGBA8) == DRM_FORMAT_ABGR8888 &&
              omarchyAmbientCMDrmFormat(F::NONE) == DRM_FORMAT_INVALID);
    check("the copy's formats are no YUV (never taken for a frame again)",
          !omarchyAmbientFormatYUV(omarchyAmbientCMDrmFormat(F::RGB10A2)) && !omarchyAmbientFormatYUV(omarchyAmbientCMDrmFormat(F::RGBA8)));
    check("hdr_yuv_cm caps text", omarchyAmbientProbeText(std::nullopt) == "unknown" && omarchyAmbientProbeText(true) == "1" && omarchyAmbientProbeText(false) == "0");

    using S = eOmarchyAmbientCMStep;
    const SOmarchyAmbientCMFrame base{.want = true, .external = true, .capable = true, .newBuffer = true};
    check("a new frame on a CM output is blitted", omarchyAmbientCMStepFor(base) == S::BLIT);
    auto f = base;
    f.want = false;
    f.showingCopy = true;
    check("not wanted (SDR, off): the copy is given back", omarchyAmbientCMStepFor(f) == S::RELEASE);
    f = base;
    f.external = false;
    check("a frame not on the external target: no copy", omarchyAmbientCMStepFor(f) == S::RELEASE);
    f = base;
    f.capable = false;
    check("no shader or framebuffer here: no copy", omarchyAmbientCMStepFor(f) == S::RELEASE);
    f = base;
    f.failedSource = true;
    check("a source a blit failed on: no copy, never again", omarchyAmbientCMStepFor(f) == S::RELEASE);
    f = base;
    f.newBuffer = false;
    f.showingCopy = true;
    check("a commit with no buffer keeps the copy", omarchyAmbientCMStepFor(f) == S::KEEP);
    f.force = true;
    check("unless forced (yuv or yuv_cm changed)", omarchyAmbientCMStepFor(f) == S::BLIT);
    f = base;
    f.newBuffer = false;
    f.showingCopy = false;
    check("first look after a map (surface draws the external texture) blits", omarchyAmbientCMStepFor(f) == S::BLIT);
    f = base;
    f.hidden = true;
    check("a hidden frame is skipped", omarchyAmbientCMStepFor(f) == S::SKIP);
    f.force = true;
    check("a stale copy that shows again is blitted, hidden flag or not", omarchyAmbientCMStepFor(f) == S::BLIT);
    f = base;
    f.hidden = true;
    f.want = false;
    check("hidden on SDR still releases (no copy owed)", omarchyAmbientCMStepFor(f) == S::RELEASE);
  }

  // Buffer-damage mapping through wp_viewport.source (workaround for Hyprland
  // 0.57 CWLSurface::computeDamage forgetting -viewport.source.pos()).
  {
    const SOmarchyAmbientSize buf{1280, 720};
    const SOmarchyAmbientSize surf{1975, 1277};
    const SOmarchyAmbientBox crop16x10{83.23, 0.0, 1113.54, 720.0};

    // Full buffer damage on 16:9 cover-cropped onto 16:10 must cover x=0..1975
    // (not leave x=0..147 or 0..294 undamaged).
    const auto full = omarchyAmbientMapBufferDamageRect({0, 0, 1280, 720}, buf, 1, true, crop16x10, surf);
    check("16:9 on 16:10 full damage starts at x=0", full && full->x == 0 && full->y == 0);
    check("16:9 on 16:10 full damage covers full surface", full && full->w == 1975 && full->h == 1277);

    // Partial left-edge damage inside crop starts at x=0.
    const auto left = omarchyAmbientMapBufferDamageRect({83, 0, 170, 720}, buf, 1, true, crop16x10, surf);
    check("16:9 on 16:10 left-edge partial damage starts at x=0", left && left->x == 0 && left->y == 0);
    check("16:9 on 16:10 left-edge partial damage reaches ~302", left && left->w >= 300 && left->w <= 303 && left->h == 1277);

    // Damage purely in the cropped-out left pillar maps to nothing.
    const auto outside = omarchyAmbientMapBufferDamageRect({0, 0, 80, 720}, buf, 1, true, crop16x10, surf);
    check("damage wholly left of viewport.source yields nullopt", !outside.has_value());

    // Vertical crop (src.y > 0, e.g. 4:3 video on 16:9 output) must start at y=0.
    const SOmarchyAmbientBox cropTop{0.0, 135.0, 1440.0, 810.0};
    const auto top = omarchyAmbientMapBufferDamageRect({0, 0, 1440, 1080}, {1440, 1080}, 1, true, cropTop, {1920, 1080});
    check("top-cropped video full damage starts at y=0 and fills 1920x1080",
          top && top->x == 0 && top->y == 0 && top->w == 1920 && top->h == 1080);

    // Buffer scale 2 with viewport.source in pre-scale coordinates.
    const auto hidpi = omarchyAmbientMapBufferDamageRect({0, 0, 2560, 1440}, {2560, 1440}, 2, true, {100.0, 0.0, 1080.0, 720.0}, {1600, 1067});
    check("buffer scale 2 viewport.source maps to full surface", hidpi && hidpi->x == 0 && hidpi->y == 0 && hidpi->w == 1600 && hidpi->h == 1067);

    // Uncropped buffer maps directly to surface.
    const auto uncropped = omarchyAmbientMapBufferDamageRect({0, 0, 1280, 720}, buf, 1, false, {}, surf);
    check("uncropped full damage covers full surface", uncropped && uncropped->x == 0 && uncropped->y == 0 && uncropped->w == 1975 && uncropped->h == 1277);
  }

  if (failures)
    std::printf("%d unit checks failed\n", failures);
  return failures ? 1 : 0;
}
