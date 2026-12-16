// Unit checks of the plugin's decisions that need no compositor (logic.hpp).
// tools/verify.sh builds and runs it before starting Hyprland; it prints one
// ok/FAIL line per check, like verify.sh, and exits 1 on any failure.
//
//   g++ -std=c++23 -I. $(pkg-config --cflags libdrm) tools/unit.cpp -o unit
#include "logic.hpp"

#include <cstdio>
#include <string>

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
  {
    // A minute at 60 looks a second on a still desktop: the walks it takes
    // are all revalidations, at most one per 100 ms.
    SOmarchyAmbientGateInput gate = still;
    auto walkedAt = OmarchyAmbientClock::time_point{};
    int walks = 0, revalidated = 0;
    for (int look = 0; look < 60 * 60; look++) {
      const auto now = OmarchyAmbientClock::time_point{} + look * 16667us;
      gate.sinceWalk = now - walkedAt;
      const auto reason = omarchyAmbientWalkReason(gate);
      if (reason == eOmarchyAmbientWalk::NONE)
        continue;
      walks++;
      revalidated += reason == eOmarchyAmbientWalk::REVALIDATE;
      walkedAt = now;
    }
    check("a still minute: every walk is a revalidation", walks > 0 && walks == revalidated);
    check("a still minute: about 10 revalidations a second", revalidated >= 500 && revalidated <= 600);
  }

  // The clip fast path.
  const SOmarchyAmbientBox output{0, 0, 1280, 720};
  check("a full-output background on a bare desktop takes the fast path", omarchyAmbientClipFast(true, false, {0, 0, 1280, 720}, output));
  check("not with an opaque window over it", !omarchyAmbientClipFast(false, false, {0, 0, 1280, 720}, output));
  check("not while the glass hold cuts the damage", !omarchyAmbientClipFast(true, true, {0, 0, 1280, 720}, output));
  check("not for a background past its output", !omarchyAmbientClipFast(true, false, {-10, 0, 1290, 720}, output));
  check("not for an empty background", !omarchyAmbientClipFast(true, false, {0, 0, 0, 0}, output));
  check("a second output's background inside it", omarchyAmbientClipFast(true, false, {1280, 0, 1920, 1080}, {1280, 0, 1920, 1080}));

  // Glass bars.
  check("a full-width bar is glass", omarchyAmbientGlassBar({0, 0, 1280, 30}, output));
  check("a full-height side bar is glass", omarchyAmbientGlassBar({0, 0, 48, 720}, output));
  check("a full-output launcher is not", !omarchyAmbientGlassBar({0, 0, 1280, 720}, output));
  check("a floating dock is not", !omarchyAmbientGlassBar({400, 680, 480, 40}, output));
  check("an empty layer is not", !omarchyAmbientGlassBar({0, 0, 1280, 0}, output));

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
