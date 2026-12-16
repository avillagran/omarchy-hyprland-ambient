# omarchy-hyprland-ambient

A Hyprland plugin that tells [Omarchy Ambient](https://github.com/avillagran/omarchy-ambient) how much of each output its live background really shows.

From outside the compositor, Ambient can only see fullscreen windows, the lock screen and outputs that are off. On a tiling desktop, though, windows usually cover the background edge to edge, and a scene nobody sees keeps the CPU and GPU busy, along with the blur that redraws behind translucent windows. The plugin answers from inside Hyprland: what is left of the output once the windows and the bars above the background are taken away. When less than `min_visible` percent shows, Ambient stops the scene with SIGSTOP. Its last frame stays on screen, so the thin strip in the gaps looks the same.

It also saves Hyprland work while the scene runs. Each frame of a live background makes Hyprland damage the whole output and recompute the blur behind translucent windows and bars. The plugin limits that damage to what no opaque window hides. It lets the blur be recomputed at most `blur_fps` times a second, and only when the part of the frame that changed lands near a window that actually reads that blur.

The plugin is optional. Without it, Ambient works as before.

## What it reports

```
$ hyprctl ambient
DP-1 covered 2.85
eDP-1 visible 29.53

$ hyprctl ambient -j
[{"name":"DP-1","state":"covered","visible":2.85,"ambient":true,"output_box":[0,0,1920,1080],...},
 {"name":"eDP-1","state":"visible","visible":29.53,"ambient":true,
  "output_box":[1920,0,1280,720],
  "visible_rects":[[902,0,378,720]],
  "opaque_visible_rects":[[888,0,392,720]],
  "cursor_over_window":true}]
```

The second field is the output's state:

| State | Meaning |
|---|---|
| `visible` | At least `min_visible` percent of the output shows the background |
| `covered` | Windows and bars hide all but less than that |
| `off` | The output is off (DPMS) |
| `locked` | The session is locked |

The third field is the percent of the output where the background shows. The plain-text output keeps this three-field format.

The JSON has these fields for each output:

| Field | Meaning |
|---|---|
| `name`, `state`, `visible` | The same three fields as the plain text |
| `ambient` | True for an output that has an Ambient background |
| `output_box` | `[x, y, w, h]`: the output's logical box, in global coordinates |
| `visible_rects` | Where the background shows, after windows and bars are taken away (the area behind `visible`) |
| `opaque_visible_rects` | Where no opaque window hides the background. Translucent windows and bars do not count, so their blur stays live |
| `cursor_over_window` | True while the pointer is over a window on that output, border included |

The rectangles are `[x, y, w, h]` in logical pixels, relative to the output's top left corner and clipped to it. They are disjoint, sorted top to bottom and then left to right. Both lists are empty while the output is `off` or `locked`.

A window counts toward `opaque_visible_rects` only when it certainly hides what is under it:

- Hyprland considers its surface opaque, at full opacity: no opacity rule below 1, no fade, and no translucent buffer such as a terminal with background opacity;
- it is not being dragged, and no plugin transform (a tilt or a wobble) is drawing it;
- its workspace is not sliding or fading in.

From such a window, the plugin counts only the part that it covers both where it is now and where it is headed, shrunk by its corner rounding (at least 12 logical pixels) at each edge. Rounded corners, borders, shadows and the first frame of a drag never uncover stale pixels that way.

On an output with an Ambient background, the plugin posts two events on socket2:

- `ambient>>OUTPUT,STATE` whenever the state changes;
- `ambient_rects>>OUTPUT` whenever `opaque_visible_rects` or `cursor_over_window` changes. It goes out at once when more of the background shows, or when the pointer leaves a window, so a client can redraw what was just uncovered on the next frame. When less shows, it waits 50 ms so an animation does not flood socket2. Read `hyprctl ambient -j` for the new values.

The plugin counts these as covering the background:

- windows on a workspace that is showing, at the place they are headed to rather than where an animation has them, plus their border;
- layers above the windows (bars, panels, notifications), unless one spans the whole output. A layer that big is a launcher or a picker that dims what is under it rather than hiding it.

The plugin takes a layer surface for an Ambient background when it sits on the background or bottom layer and carries one of these namespaces:

| Namespace | Whose |
|---|---|
| `omarchy-ambient-<source>` | An Ambient scene, named after its source (`omarchy-ambient-video`, `omarchy-ambient-svg`, ...) |
| `omarchy-ambient` | An Ambient scene started without a source name |
| `owe-background` | The video background of [OWE](https://github.com/omacom/owe) (`owe-render`), which maps on the background layer |

Both conditions must hold. The same names on the top or overlay layer are Ambient's screensavers and previews, and the plugin neither watches them nor touches their commits. The selector's previews (`omarchy-ambient-selector*`) are not backgrounds on any layer.

Because OWE's background is on the list, loading the plugin gives `owe-render` the same treatment as an Ambient scene: `ambient: true` and the events for its output, and the clipped damage and throttled blur described below.

## Less work for Hyprland

When a bottom-layer surface commits a frame, Hyprland's `CLayerSurface::onCommit` does two expensive things:

- it damages the surface's whole box, which on a background is the whole output;
- it marks the output's precomputed blur stale. With a translucent tiled window on the output, Hyprland then redraws the whole output and runs the blur passes over all of it on the next frame.

A 120 Hz scene therefore redraws and blurs the whole output 120 times a second. For the backgrounds it recognizes (see the namespaces above) the plugin changes that:

- `clip_damage` limits the damage of each frame to `opaque_visible_rects`, intersected with the damage the scene itself declared. The skipped areas are under opaque windows, and Hyprland still redraws them from the latest frame as soon as anything uncovers them.
- `blur_fps` lets a frame mark the blur stale at most that many times a second. If the scene pauses on a frame the blur has not seen yet, the plugin catches the blur up with one more redraw. When something else marked the blur stale already, the plugin leaves it marked.
- A frame marks the blur stale only when what it changed lands where the precomputed blur is read. The test is spatial. The plugin takes the boxes of the surfaces that read Hyprland's precomputed blur, grows them by twice the blur's reach, and checks whether they meet the frame's clipped damage. Readers are tiled windows with `new_optimizations`, and windows or layers with `xray`. A frame that changes the background only far from them, or only under opaque windows, leaves the blur as it is. Surfaces that blur live (floating windows, and bars without `xray`) get their blur redrawn by Hyprland wherever the damage lands, so they never need the precomputed one.
- What changed without the blur seeing it is remembered. When a window that reads the blur moves, grows or appears over such a part, the blur is recomputed: at once if nothing read it before, otherwise within `blur_fps`.

Hyprland handles the commit itself unchanged: buffers, frame callbacks, resizes, layer changes and keyboard focus. The plugin places one listener on the layer's commit signal right before `onCommit` and one right after. It never patches Hyprland's code, because Hyprland's function hooks work only on x86_64. This way works the same on x86_64 and aarch64 (Asahi). Before `onCommit`, the plugin takes the damage the scene declared, clips it, and sets it back. It also zeroes the size of the layer's box for that one call, so the whole-surface damage comes out empty; `onCommit` sets the size again from the surface right after. After `onCommit`, the plugin restores the blur state if the throttle says so.

The plugin leaves a commit alone in these cases:

- it is the first commit after the layer maps;
- it changes the layer's size, anchor, margin, layer or keyboard mode;
- the surface's size no longer matches its box;
- the buffer is in shared memory (SHM). Hyprland has already uploaded it, so its damage stays as it is.

A frame that brings a new buffer but declares no damage gets `opaque_visible_rects` damaged, as Hyprland would damage the whole surface.

With no opaque window anywhere on the output (a bare desktop), `opaque_visible_rects` is the whole output, and a background inside its output keeps the damage it declared exactly as it is: the plugin skips the region intersections altogether (`clip_fast` in `hyprctl ambient caps`).

## YUV backgrounds (NV12 straight from the video decoder)

Hyprland 0.57 imports every dmabuf as `GL_TEXTURE_2D`: the `GL_TEXTURE_EXTERNAL_OES` branch of `CGLTexture` is commented out. A background that hands it NV12, P010, YUYV or any other YUV frame straight from VA-API (`i965`, `iHD`) or V4L2 (`omarchy-m1-video` on Asahi) therefore draws black or garbage. For the backgrounds it recognizes, the plugin fixes that:

- Right after `onCommit` took a commit (before anything draws it), a YUV dmabuf texture still bound to `GL_TEXTURE_2D` gets a new GL texture name bound to the same EGLImage through `GL_TEXTURE_EXTERNAL_OES`, and its type becomes `TEXTURE_EXTERNAL`. OpenGL never lets a name move to another target, so the old name is deleted, once the new one works. Hyprland draws `TEXTURE_EXTERNAL` with its own `ext.frag` shader (`samplerExternalOES`, rounding, tint and discard; no colour management).
- A texture belongs to its `wl_buffer`, so a decoder cycling through a pool of buffers costs one rebind per buffer, ever.
- On NVIDIA, each time a background commits one of those buffers again, the image is attached to its texture again (one `glEGLImageTargetTexture2DOES`, no import, no new name): NVIDIA's driver takes what a YUV image holds when it is attached rather than when it is drawn, and would keep showing the buffer's first frame (`yuv_refreshed`). Mesa's dmabuf images are kept coherent by the kernel's `dma_fence`, so on Mesa (Intel, AMD, nouveau) the plugin makes no GL call per commit. `yuv_reattach` overrides the choice made from `GL_VENDOR` (`-1` auto, `0` never, `1` always); `hyprctl ambient caps` reports the outcome as `yuv_reattach=0|1`.
- Every frame is imported again with its matrix named and `EGL_YUV_NARROW_RANGE_EXT`: `EGL_ITU_REC709_EXT` from 720p up, `EGL_ITU_REC601_EXT` below. `EGL_EXT_image_dma_buf_import` leaves the matrix of an image imported without the hint to the driver, and NVIDIA, Mesa and AGX do not agree on it. The bit depth changes nothing: a 10-bit P010 frame (two planes of 16-bit samples, as Apple Silicon's decoder hands out) goes the same way as NV12. The new EGLImage replaces `CGLTexture::m_eglImage` only once the new name is bound to it; the old image is destroyed right then, and `~CGLTexture` destroys the new one. When the driver refuses the hint, the texture keeps Hyprland's image.
- `hyprctl ambient caps` says `nv12_ext=1` once the renderer has `GL_OES_EGL_image_external_essl3`, `glEGLImageTargetTexture2DOES` and a working `ext.frag`, and counts the rebinds (`yuv_rebound`, `yuv_bt709`, `yuv_bt601`, `yuv_failed`, `yuv_refreshed`). `yuv_rebound - yuv_bt709 - yuv_bt601` is the textures that kept Hyprland's unhinted image.

Hyprland advertises no YUV format in `zwp_linux_dmabuf_v1`, and its `create` request rejects a format that is not advertised. A client creates its YUV buffers with `create_immed`, which Hyprland accepts (`yuv_import=create_immed`). Everything runs on Hyprland's signals and member access, the same on x86_64 and aarch64.

## Glass hold

A layer above the windows that Hyprland blurs live (a `blur` layer rule without `xray`, or a blur region set through `ext-background-effect`) redraws its blur wherever the background's damage reaches under it, on every frame of the scene. `glass_hold_fps` leaves what the layer blurs (not the halo Hyprland's blur grows around damage) out of the background's damage except that many times a second. A release that ends a hold damages all of the glass: a background that damages only what changed (SVG, web) may not touch the parts held commits changed.

It is off by default (`0`). It changes what you see: between two releases, the blurred image behind the glass stands still while the scene moves around it, which reads as frosted glass over a slower picture. Try `glass_hold_fps = 8` with a solid-tinted bar.

- Any shape on the top or overlay layer counts: a bar from edge to edge, a dock in the middle of one, a full-output picker such as `omarchy-image-selector`. With a blur region from `ext-background-effect`, only that region is held; under a `blur` layer rule, the layer's whole box is, see-through parts included, so a mostly transparent full-output layer shows the scene at `glass_hold_fps` everywhere.
- For a second after a background maps nothing is held, so the fade in of a new background (Ambient's `--from-still` crossfade runs 250 to 300 ms) never steps behind the glass.
- While the scene keeps committing, the first commit after `1/glass_hold_fps` releases the hold by itself, on the scene's own beat. The glass timer draws nothing in between; it only catches up for a scene that stopped committing, once no commit was held for 60 ms and the hold is due. Glass over everything the scene changes leaves the scene without frames of its own, so there the timer paces it, at `glass_hold_fps` (about 13 a second at most).

## Cost

Before each frame on an output with an Ambient background, and on each frame the background commits, the plugin takes a look at the windows and bars. A look walks them and collects their boxes only when the scene may have changed: after a Hyprland event that can move a window, bar or workspace (window, layer, workspace, monitor and config events, and the input that runs a keybind or starts a drag), while a geometry or fade animation is in flight or a window is dragged, when the output or a setting the walk reads changed, and for what no event announces, 100 ms after the last walk, then at twice the wait each time a walk finds the scene unchanged, up to 2 s (100, 200, 400, 800, 1600, 2000 ms). Anything that says the scene may have changed puts the wait back to 100 ms, so a still desktop is walked every other second and a busy one within 100 ms. Otherwise it reuses the last walk. Besides the event bus, the plugin listens to each window's own resize signal, each output's `dpmsChanged` and `modeChanged`, and the commits of the other layers that change their size, anchor, margin, layer, input region or blur region; Hyprland 0.57 has no signal for a window moved without an animation, which is what the backing-off walk is left to catch. Cosmetic animations (border angles and colours, shadows, dimming) keep nothing walking. `hyprctl ambient` always walks. The rectangle work only runs when those boxes changed since the last walk. While the pointer moves, it hit-tests the cached window boxes in O(1) without rebuilding regions. Hyprland's blur reach is asked once per output scale, blur size and passes, and again at least once a second. The 1 Hz liveness timer arms only while at least one watched output is `visible` (zero idle wakeups when `covered`, `off`, or `locked`), and the blur and glass catch-up timers disarm whenever no output owes a frame. Outputs without an Ambient background cost nothing. A commit whose damage a reused walk would cut to nothing is clipped again by a fresh walk: a window moved without an event could otherwise leave the scene with no frame drawn, no frame callback, and no further commit. `scene_gate = false` walks on every look, the way earlier versions did; `scene_walks`, `scene_cached` and `scene_rechecked` in `hyprctl ambient caps` count the three kinds; `scene_revalidated` counts the walks among `scene_walks` that only the catch-all asked for, so `scene_walks - scene_revalidated` is the walks a change asked for, and `scene_revalidate_ms` is the wait it has backed off to (the longest of the watched outputs). With an opaque window over the output, the region a commit's damage is cut to is built once per scene and kept (`clip_rebuilt` counts the builds, `clip_occluded` the commits that used one).

## Settings

```lua
hl.config({ plugin = { ambient = {
  min_visible = 5,      -- percent of the output the background must show on to keep running (0-100)
  see_through = false,  -- true: translucent windows leave the background showing
  clip_damage = true,   -- redraw a background only where no opaque window hides it
  blur_fps = 15,        -- most times a second a background may make Hyprland recompute the blur (0-240; 0: every frame)
  blur_fps_rest = 3,    -- lower blur_fps cap while the pointer rests over an application window (0-240; 0: use blur_fps)
  occlude_opacity = 95, -- minimum window opacity percent treated as solid behind it (100: strictly opaque surfaces only)
  glass_hold_fps = 0,   -- times a second what a bar, dock or picker blurs live gets the background's damage (0-240; 0: every frame, off)
  scene_gate = true,    -- reuse the last walk over windows and bars until something moves (false: walk on every look)
  yuv_reattach = -1,    -- attach a YUV background's image again on each commit (-1: NVIDIA only, 0: never, 1: always)
} } })
```

Hyprland 0.57 answers `hyprctl keyword` with "unknown request"; the plugin answers it for its own values, so `hyprctl keyword plugin:ambient:glass_hold_fps 5` takes effect at once and lasts until the next config reload. `hyprctl eval 'hl.config({ plugin = { ambient = { glass_hold_fps = 5 } } })'` works too.

`see_through` keeps translucent windows from counting toward `state`, `visible`, `visible_rects` or `opaque_visible_rects`. With `see_through = false`, `occlude_opacity = 95` lets visually solid apps (such as Chromium without a Wayland opaque region, or Omarchy's default 96–98.5 % terminals) hide the background behind them while keeping glassy windows live; set `100` for strictly opaque Wayland surfaces only.

Set `clip_damage = false` and `blur_fps = 0` for Hyprland's own behavior. With `blur_fps = 15`, tiled translucent windows over a 120 Hz scene show its blur at 15 frames a second, while the scene itself keeps every frame. A window whose blur nothing changed under is not recomputed at all.

With Omarchy's defaults, a single tiled window on a 1080p output leaves about 3% of the background showing in the gaps, and each extra column adds about 0.5%. The default of 5% therefore pauses a tiled desktop and keeps a floating one running. Set `min_visible = 0` to keep the scene running whenever any part of it shows.

## Loading

Ambient loads the plugin by itself when it starts a live background (`hyprctl plugin load`). Your Hyprland config does not change.

Ambient first compares the Hyprland commit written in `hyprland-commit` next to the plugin with the Hyprland that is running. Right after a Hyprland upgrade, the session still runs the old Hyprland until you log in again, and loading a build made for the new one would fail.

To load the plugin yourself instead:

```lua
hl.plugin.load("/usr/lib/omarchy-hyprland-ambient/ambient.so")
```

## Building

The plugin needs the headers of the exact Hyprland it will run in.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
sudo cmake --install build   # /usr/local/lib/omarchy-hyprland-ambient/{ambient.so,hyprland-commit}
```

`packaging/arch/PKGBUILD` builds the package. Like every Hyprland plugin, the package must be rebuilt for each Hyprland release, so it depends on the exact Hyprland version it was built against.

## Verifying

```sh
tools/verify
```

This builds the plugin in a podman image that has Hyprland, labwc, foot and weston, then checks it in a Hyprland nested in a headless labwc inside the container. Nothing reaches your session or your screen. On an NVIDIA machine, the image also needs the `nvidia-utils` that matches the host's driver.

The checks run 256 cases:

- loading, plus unloading and loading again three times;
- tiled, floating and fullscreen windows, and workspace switches;
- `min_visible`;
- full-output layers;
- every recognized namespace (`owe-background`, `omarchy-ambient-video`, the bare `omarchy-ambient`) on the background and the bottom layer, and the same names on the top and overlay layers, which must stay unwatched;
- the JSON rectangles, `cursor_over_window` and `ambient_rects` events;
- an output turning off, and a real session lock, each reported with no other state on the way;
- `clip_damage` and `blur_fps` on an EGL background (`weston-simple-egl` through Ambient's layer shim), counted through `debug:log_damage`. These include the spatial blur test: no blur redraw for a change far from the blurred window or hidden under opaque windows, a redraw when the blurred window grows over a part that changed unseen, and normal redraws once the background under it changes;
- the same `clip_damage`, `blur_fps`, `blur_fps_rest` and spatial blur checks for `owe-background` on the background layer and `omarchy-ambient-video` on both layers, and whole-surface damage left alone for those names on the top and overlay layers;
- Ambient's own supervisor loading the plugin and stopping a background under a tiled window.

Without `weston-simple-egl` in the image, the EGL cases are skipped and the script says so.

`tools/verify.sh` runs inside the container and refuses to run beside a real session.

## License

MIT
