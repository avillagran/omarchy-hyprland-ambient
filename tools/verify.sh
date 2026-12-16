#!/bin/bash
# Checks ambient.so in a Hyprland that runs nowhere but here: nested in a
# headless labwc, with its own runtime directory. Run it through
# tools/verify, which starts the container; it refuses to run beside a
# real session.
#
#   verify.sh <ambient.so> <omarchy-ambient checkout>
set -u

plugin=$(realpath "$1")
ambient=$(realpath "$2")
[[ -z ${HYPRLAND_INSTANCE_SIGNATURE:-} && -z ${WAYLAND_DISPLAY:-} ]] || {
  echo "verify.sh runs only in the container (tools/verify)" >&2
  exit 2
}

scratch=$(mktemp -d)
export XDG_RUNTIME_DIR=$scratch/run HOME=$scratch/home
mkdir -m 700 -p "$XDG_RUNTIME_DIR" "$HOME"
failures=0
pids=()

ok() { echo "ok   $*"; }
bad() { echo "FAIL $*"; failures=$((failures + 1)); }
check() {
  local what=$1
  shift
  if "$@"; then ok "$what"; else bad "$what"; return 1; fi
}

cleanup() {
  local pid
  # A scene left stopped (kill -STOP) takes the signal only once it runs again.
  for pid in "${pids[@]}"; do kill "$pid" 2>/dev/null && kill -CONT "$pid" 2>/dev/null; done
  wait 2>/dev/null
}
trap cleanup EXIT

# The helpers, on the protocol code Ambient's build generates.
tools=$(dirname "$0")
make -s -C "$ambient" BUILD="$scratch/build" "$scratch/build/omarchy-ambient-layer.so" >/dev/null || exit 1
cc -O1 -I"$scratch/build" "$tools/lock.c" "$scratch/build/ext-session-lock-v1.c" -lwayland-client -o "$scratch/lock" || exit 1
cc -O1 -I"$scratch/build" "$tools/background.c" "$scratch/build/wlr-layer-shell-unstable-v1.c" "$scratch/build/xdg-shell.c" \
  -lwayland-client -o "$scratch/background" || exit 1

# The plugin's decisions that need no compositor (logic.hpp).
g++ -std=c++23 -O1 -Wall -Wextra -I"$tools/.." $(pkg-config --cflags libdrm) "$tools/unit.cpp" -o "$scratch/unit" || exit 1
# An NV12 video background on dmabufs, and a screenshot of one pixel.
proto=$scratch/proto
mkdir -p "$proto"
for xml in "$(pkg-config --variable=pkgdatadir wayland-protocols)/stable/linux-dmabuf/linux-dmabuf-v1.xml" "$tools/protocol/wlr-screencopy-unstable-v1.xml"; do
  base=$(basename "$xml" .xml)
  wayland-scanner client-header "$xml" "$proto/$base-client.h" && wayland-scanner private-code "$xml" "$proto/$base.c" || exit 1
done
cc -O1 -I"$proto" -I"$scratch/build" $(pkg-config --cflags libdrm) "$tools/nv12.c" "$proto/linux-dmabuf-v1.c" \
  "$scratch/build/wlr-layer-shell-unstable-v1.c" "$scratch/build/xdg-shell.c" -lwayland-client -lgbm -o "$scratch/nv12" || exit 1
cc -O1 -I"$proto" "$tools/shot.c" "$proto/wlr-screencopy-unstable-v1.c" -lwayland-client -o "$scratch/shot" || exit 1

while read -r status rest; do
  if [[ $status == ok ]]; then ok "$rest"; else bad "$rest"; fi
done < <("$scratch/unit")

# A layer surface that lives until its stdin closes: start_layer <fd> <namespace> [layer]
start_layer() {
  local fd=$1
  shift
  mkfifo "$scratch/layer$fd"
  "$scratch/background" "$@" <"$scratch/layer$fd" &
  pids+=($!)
  eval "exec $fd>\"\$scratch/layer$fd\""
  for _ in $(seq 50); do hyprctl layers -j | grep -q "\"$1\"" && return 0; sleep .1; done
  return 1
}
stop_layer() {
  eval "exec $1>&-"
  rm -f "$scratch/layer$1"
  sleep .3
}

# The parent: headless, so nothing shows anywhere. Its file capabilities do
# not survive a user namespace, a copy has none.
cp /usr/bin/labwc "$scratch/labwc"
WLR_BACKENDS=headless WLR_LIBINPUT_NO_DEVICES=1 WLR_RENDERER=gles2 WLR_RENDER_DRM_DEVICE=${RENDER_NODE:-/dev/dri/renderD128} \
  "$scratch/labwc" >"$scratch/labwc.log" 2>&1 &
pids+=($!)
export WAYLAND_DISPLAY=wayland-0
# The socket shows up before labwc has its outputs; wait until it lists one.
for _ in $(seq 50); do wayland-info 2>/dev/null | grep -q "'wl_output'" && break; sleep .1; done
sleep .3
export HYPRLAND_NO_SD_NOTIFY=1 HYPRLAND_NO_SD_VARS=1 HYPRLAND_NO_CRASHREPORTER=1

cat >"$scratch/hyprland.lua" <<'EOF'
hl.monitor({ output = "", mode = "1280x720@60", position = "0x0", scale = 1 })
hl.config({
  general = { gaps_in = 5, gaps_out = 10, border_size = 2 },
  animations = { enabled = false },
  misc = { disable_hyprland_logo = true, disable_splash_rendering = true },
  -- logs on, so debug:log_damage can show what an Ambient commit damages
  debug = { disable_logs = false },
})
-- A translucent bar Hyprland blurs live, for glass_hold_fps.
hl.layer_rule({ name = "glass-bar-blur", match = { namespace = "^glass-bar$" }, blur = true })
EOF
Hyprland --config "$scratch/hyprland.lua" >"$scratch/hyprland.log" 2>&1 &
hyprland=$!
pids+=($hyprland)
for _ in $(seq 100); do
  HYPRLAND_INSTANCE_SIGNATURE=$(hyprctl instances -j 2>/dev/null | jq -r '.[0].instance // empty' 2>/dev/null)
  [[ -n $HYPRLAND_INSTANCE_SIGNATURE ]] && break
  sleep .1
done
[[ -n $HYPRLAND_INSTANCE_SIGNATURE ]] || { echo "Hyprland did not start"; tail "$scratch/hyprland.log"; exit 1; }
export HYPRLAND_INSTANCE_SIGNATURE
export WAYLAND_DISPLAY=$(hyprctl instances -j | jq -r '.[0].wl_socket')
sleep .5

events=$scratch/events
python3 -u -c '
import socket, sys
s = socket.socket(socket.AF_UNIX)
s.connect(sys.argv[1])
f = open(sys.argv[2], "a", buffering=1)
for line in s.makefile():
    if line.startswith("ambient>>") or line.startswith("ambient_rects>>"):
        f.write(line)
' "$XDG_RUNTIME_DIR/hypr/$HYPRLAND_INSTANCE_SIGNATURE/.socket2.sock" "$events" &
pids+=($!)
: >"$events"
sleep .2

monitor=$(hyprctl monitors -j | jq -r '.[0].name')
state() { hyprctl ambient | awk -v m="$monitor" '$1 == m { print $2 }'; }
share() { hyprctl ambient | awk -v m="$monitor" '$1 == m { print $3 }'; }
dispatch() { hyprctl dispatch "$1" >/dev/null; }
eval_lua() { hyprctl eval "$1" >/dev/null; }

# Waits up to two seconds for the last event about the monitor to be $1.
event_is() {
  local i last
  for i in $(seq 20); do
    last=$(grep "^ambient>>$monitor," "$events" | tail -n 1)
    [[ $last == "ambient>>$monitor,$1" ]] && return 0
    sleep .1
  done
  echo "     last event: ${last:-none}, state: $(state) $(share)%"
  return 1
}
events_count() { grep -c "^ambient>>" "$events"; }
# Every state event for the monitor after the first $1 is $2.
events_since_are() {
  local others
  others=$(grep "^ambient>>" "$events" | tail -n +"$(($1 + 1))" | grep -vc "^ambient>>$monitor,$2\$")
  [[ $others == 0 ]] || { echo "     other events: $(grep "^ambient>>" "$events" | tail -n +"$(($1 + 1))" | tr '\n' ' ')"; return 1; }
}
rects_count() { grep -c "^ambient_rects>>$monitor\$" "$events"; }
# Waits up to two seconds for more ambient_rects events than $1.
rects_after() {
  local i
  for i in $(seq 20); do (($(rects_count) > $1)) && return 0; sleep .1; done
  return 1
}
# The output's JSON entry satisfies the jq expression $1.
json_is() { hyprctl ambient -j | jq -e --arg m "$monitor" ".[] | select(.name == \$m) | $1" >/dev/null; }
# One value of hyprctl ambient caps.
caps() { hyprctl ambient caps | awk -F= -v k="$1" '$1 == k { print $2 }'; }
# How much caps value $1 grew over the next $2 seconds (default 1).
caps_delta() {
  local from
  from=$(caps "$1")
  sleep "${2:-1}"
  echo $(($(caps "$1") - from))
}
# Two caps counters over the same second: "<growth of $1> <growth of $2>".
caps_deltas() {
  local a b
  a=$(caps "$1") b=$(caps "$2")
  sleep "${3:-1}"
  echo "$(($(caps "$1") - a)) $(($(caps "$2") - b))"
}
# The pixel at $1 $2 is within $6 of R G B $3 $4 $5.
pixel_near() {
  local got r g b
  got=$("$scratch/shot" "$1" "$2") || { echo "     no screenshot"; return 1; }
  read -r r g b <<<"$got"
  echo "     pixel ($1, $2): $got, want $3 $4 $5 (+-$6)"
  (((r - $3) ** 2 <= $6 ** 2 && (g - $4) ** 2 <= $6 ** 2 && (b - $5) ** 2 <= $6 ** 2))
}
area() { hyprctl ambient -j | jq --arg m "$monitor" ".[] | select(.name == \$m) | .$1 | map(.[2] * .[3]) | add // 0"; }
windows() { hyprctl clients -j | jq length; }
wait_windows() {
  local i
  for i in $(seq 50); do [[ $(windows) == "$1" ]] && return 0; sleep .1; done
  return 1
}
# The layer the namespace $1 is on: 0 background, 1 bottom, 2 top, 3 overlay.
layer_level() {
  hyprctl layers -j | jq -r --arg n "$1" '.[].levels | to_entries[] | select(any(.value[]; .namespace == $n)) | .key'
}
# The namespace $1 is on layer $2, and its output has an Ambient background
# or has none ($3: true or false).
layer_is() {
  local level
  level=$(layer_level "$1")
  [[ $level == "$2" ]] && json_is ".ambient == $3" && return 0
  echo "     $1 on layer ${level:-none}: $(hyprctl ambient -j)"
  return 1
}
# More ambient_rects events than $1 came, and the output's JSON satisfies $2.
rects_and_json() { rects_after "$1" && json_is "$2"; }
# Waits up to two seconds for more state events than $1, the last of them $2.
event_after() {
  local i
  for i in $(seq 20); do (($(events_count) > $1)) && break; sleep .1; done
  (($(events_count) > $1)) && event_is "$2"
}

echo "Hyprland $(hyprctl version -j | jq -r .version), output $monitor"

# Loading.
check "the plugin loads" bash -c "hyprctl plugin load '$plugin' | grep -q ok"
check "an empty desktop is visible" [ "$(state)" = visible ]
check "all of it" [ "$(share)" = 100.00 ]
check "json lists the output with no Ambient background" \
  bash -c "hyprctl ambient -j | jq -e '.[0] | .name == \"$monitor\" and .state == \"visible\" and .ambient == false' >/dev/null"
check "no events without an Ambient background" [ "$(events_count)" = 0 ]

# What this build can do: hyprctl ambient caps, beside the unchanged
# OUTPUT STATE PCT lines of hyprctl ambient.
check "hyprctl ambient keeps its OUTPUT STATE PCT lines" \
  bash -c "hyprctl ambient | awk 'NF && !(NF == 3 && \$2 ~ /^(visible|covered|off|locked)\$/ && \$3 ~ /^[0-9]+\\.[0-9][0-9]\$/) { bad = 1 } END { exit bad }'"
check "hyprctl ambient caps unlocks NV12 through GL_TEXTURE_EXTERNAL_OES (nv12_ext=$(caps nv12_ext), $(caps nv12_ext_reason))" [ "$(caps nv12_ext)" = 1 ]
check "caps tells clients to import YUV with create_immed" [ "$(caps yuv_import)" = create_immed ]
check "caps in JSON" bash -c "hyprctl -j ambient caps | jq -e '.nv12_ext == 1 and .scene_gate == 1 and .glass_hold_fps == 0 and (.arch | type == \"string\")' >/dev/null"
check "glass_hold_fps is off and scene_gate on by default" [ "$(caps glass_hold_fps) $(caps scene_gate)" = "0 1" ]
# Hyprland 0.57 has no keyword request; the plugin answers it for its values.
check "hyprctl keyword sets glass_hold_fps at once" bash -c '[ "$(hyprctl keyword plugin:ambient:glass_hold_fps 5)" = ok ] && [ "$(hyprctl ambient caps | sed -n "s/^glass_hold_fps=//p")" = 5 ]'
check "hyprctl keyword clamps to the value's range" bash -c 'hyprctl keyword plugin:ambient:glass_hold_fps 9999 >/dev/null && [ "$(hyprctl ambient caps | sed -n "s/^glass_hold_fps=//p")" = 240 ]'
hyprctl keyword plugin:ambient:glass_hold_fps 0 >/dev/null
check "caps counts revalidation walks apart" bash -c 'hyprctl -j ambient caps | jq -e "(.scene_revalidated | type == \"number\") and .scene_revalidated <= .scene_walks and (.yuv_reattach == 0 or .yuv_reattach == 1) and (.scene_revalidate_ms <= 2000) and ([.yuv_bt601, .clip_rebuilt] | all(type == \"number\"))" >/dev/null'

# A window with no Ambient background gets no events either.
foot --app-id=plain -e sleep 600 >/dev/null 2>&1 &
pids+=($!)
wait_windows 1
sleep .3
check "a window alone is covered in the query" [ "$(state)" = covered ]
check "but sends no event" [ "$(events_count)" = 0 ]
dispatch 'hl.dsp.window.close({ window = "class:plain" })'
wait_windows 0

# Ambient's screensaver sits on the overlay layer and is not watched.
start_layer 5 omarchy-ambient-test overlay
sleep .3
check "a screensaver layer sends no event" [ "$(events_count)" = 0 ]
stop_layer 5

# A background's name makes no background above the windows: neither OWE's
# nor Ambient's is watched on the top or the overlay layer, and a selector
# preview is watched on none.
for spec in "owe-background overlay 3" "owe-background top 2" "omarchy-ambient-video overlay 3" "omarchy-ambient-video top 2" \
  "omarchy-ambient top 2" "omarchy-ambient-selector-web bottom 1"; do
  read -r name layer level <<<"$spec"
  start_layer 5 "$name" "$layer"
  sleep .3
  check "$name on the $layer layer is no background" layer_is "$name" "$level" false
  check "and sends no event" [ "$(events_count)" = 0 ]
  stop_layer 5
done

# An Ambient background: the bottom layer, named after its source.
check "the background maps on the bottom layer" start_layer 6 omarchy-ambient-test bottom
check "its output announces itself visible" event_is visible
check "json marks the output as having one" bash -c "hyprctl ambient -j | jq -e '.[0].ambient' >/dev/null"
check "the background does not cover itself" [ "$(state)" = visible ]
check "json gives the output box" json_is '.output_box == [0, 0, 1280, 720]'
check "and all of it as showing" json_is '.visible_rects == [[0, 0, 1280, 720]]'
check "with no opaque window over it" json_is '.opaque_visible_rects == [[0, 0, 1280, 720]]'
check "the pointer is over no window" json_is '.cursor_over_window == false'
check "the background announces its rectangles" rects_after 0

# A layer over the whole output is a launcher or a picker; it hides nothing.
start_layer 7 launcher top
sleep .3
check "a full-output top layer leaves it visible" [ "$(state)" = visible ]
stop_layer 7

# One tiled window: only the gaps show.
foot --app-id=work -e sleep 600 >/dev/null 2>&1 &
pids+=($!)
wait_windows 1
check "a tiled window covers it" event_is covered
check "leaving only the gaps" awk -v s="$(share)" 'BEGIN { exit !(s > 0 && s < 5) }'
check "the shown rectangles add up to the share" awk -v a="$(area visible_rects)" -v s="$(share)" 'BEGIN { exit !(a > 0 && (a * 100 / 921600 - s) ^ 2 < 0.01) }'
# An opaque window hides its middle; its edges, corners and border do not count.
check "an opaque window hides all but its edges" \
  awk -v o="$(area opaque_visible_rects)" -v v="$(area visible_rects)" 'BEGIN { exit !(o > v && o < 921600 / 4) }'
check "the rectangles stay on the output" \
  json_is 'all(.visible_rects[], .opaque_visible_rects[]; .[0] >= 0 and .[1] >= 0 and .[0] + .[2] <= 1280 and .[1] + .[3] <= 720)'
eval_lua 'hl.config({ plugin = { ambient = { see_through = true } } })'
check "the opaque rectangles ignore see_through" \
  awk -v o="$(area opaque_visible_rects)" 'BEGIN { exit !(o > 0 && o < 921600 / 4) }'
eval_lua 'hl.config({ plugin = { ambient = { see_through = false } } })'
dispatch 'hl.dsp.cursor.move({ x = 640, y = 360 })'
sleep .2
check "the pointer over the window shows" json_is '.cursor_over_window == true'
rects=$(rects_count)
dispatch 'hl.dsp.cursor.move({ x = 3, y = 3 })'
check "the pointer leaving it for the gap sends the rectangles" rects_after "$rects"
check "and is over no window" json_is '.cursor_over_window == false'
dispatch 'hl.dsp.cursor.move({ x = 640, y = 360 })'

# The threshold is the user's.
eval_lua 'hl.config({ plugin = { ambient = { min_visible = 1 } } })'
check "a lower min_visible shows the gaps" event_is visible
eval_lua 'hl.config({ plugin = { ambient = { min_visible = 5 } } })'
check "and back" event_is covered

# A floating window covers part of it.
dispatch 'hl.dsp.window.float({ action = "toggle", window = "class:work" })'
dispatch 'hl.dsp.window.resize({ window = "class:work", x = 400, y = 300 })'
check "a small floating window leaves it visible" event_is visible
dispatch 'hl.dsp.window.float({ action = "toggle", window = "class:work" })'
check "tiled again, covered" event_is covered

# Fullscreen hides all of it.
dispatch 'hl.dsp.window.fullscreen({ mode = "fullscreen", window = "class:work" })'
sleep .3
check "fullscreen leaves nothing" [ "$(share)" = 0.00 ]
dispatch 'hl.dsp.window.fullscreen({ mode = "fullscreen", window = "class:work" })'
sleep .3

# Another workspace.
rects=$(rects_count)
dispatch 'hl.dsp.focus({ workspace = "2" })'
check "an empty workspace shows it" event_is visible
check "uncovering it sends its rectangles" rects_after "$rects"
check "with the pointer over no window" json_is '.cursor_over_window == false and .opaque_visible_rects == [[0, 0, 1280, 720]]'
rects=$(rects_count)
dispatch 'hl.dsp.focus({ workspace = "1" })'
check "back to the window" event_is covered
check "covering it sends them after a pause" rects_after "$rects"

# Closing the window.
dispatch 'hl.dsp.window.close({ window = "class:work" })'
wait_windows 0
check "closing the window shows it" event_is visible

# The output turning off draws no frame; its dpmsChanged signal has the
# liveness check run right away (and the once a second check would see it).
before=$(events_count)
dispatch "hl.dsp.dpms({ action = \"disable\", monitor = \"$monitor\" })"
check "an output that turns off is off" event_is off
check "with no other state on the way" events_since_are "$before" off
dispatch "hl.dsp.dpms({ action = \"enable\", monitor = \"$monitor\" })"
check "and back on, visible" event_is visible

# The lock screen. The helper holds the lock until its stdin closes.
before=$(events_count)
mkfifo "$scratch/lock.in"
"$scratch/lock" <"$scratch/lock.in" >"$scratch/lock.out" 2>&1 &
lock=$!
exec 7>"$scratch/lock.in"
for _ in $(seq 30); do grep -q locked "$scratch/lock.out" && break; sleep .1; done
check "the lock helper locked" grep -q "^locked" "$scratch/lock.out"
check "a locked session is locked" event_is locked
check "with no other state on the way" events_since_are "$before" locked
check "locked, nothing shows" json_is '.visible_rects == [] and .opaque_visible_rects == []'
exec 7>&-
for _ in $(seq 30); do kill -0 "$lock" 2>/dev/null || break; sleep .1; done
check "the lock helper unlocked and left" bash -c "! kill -0 $lock 2>/dev/null"
check "unlocked, visible again" event_is visible

# The background ending leaves nothing to watch.
before=$(events_count)
stop_layer 6
check "json drops the background" bash -c "hyprctl ambient -j | jq -e '.[0].ambient == false' >/dev/null"
foot --app-id=late -e sleep 600 >/dev/null 2>&1 &
pids+=($!)
wait_windows 1
sleep .5
check "and no events follow" [ "$(events_count)" = "$before" ]
dispatch 'hl.dsp.window.close({ window = "class:late" })'
wait_windows 0

# Every background the plugin knows by name, on both layers under the
# windows: OWE's (owe-render maps owe-background on the background layer),
# Ambient's by source, and the bare name of a scene started without one.
for spec in "owe-background background 0" "owe-background bottom 1" "omarchy-ambient-video background 0" \
  "omarchy-ambient-video bottom 1" "omarchy-ambient bottom 1"; do
  read -r name layer level <<<"$spec"
  what="$name on the $layer layer"
  before=$(events_count)
  rects=$(rects_count)
  start_layer 6 "$name" "$layer"
  check "$what is a background" layer_is "$name" "$level" true
  check "$what: its output announces itself visible" event_after "$before" visible
  check "$what: with its rectangles, all of the output" rects_and_json "$rects" '.opaque_visible_rects == [[0, 0, 1280, 720]]'
  foot --app-id=tile -e sleep 600 >/dev/null 2>&1 &
  pids+=($!)
  wait_windows 1
  check "$what: a tiled window covers it" event_is covered
  check "$what: and hides all but its edges" \
    awk -v o="$(area opaque_visible_rects)" -v v="$(area visible_rects)" 'BEGIN { exit !(o > v && o < 921600 / 4) }'
  dispatch 'hl.dsp.window.close({ window = "class:tile" })'
  wait_windows 0
  event_is visible >/dev/null
  stop_layer 6
  check "$what: its ending leaves nothing to watch" json_is '.ambient == false'
done

# An EGL background, the way Ambient's scenes draw: dmabuf buffers, a commit
# every frame. With debug:log_damage Hyprland logs each damage it adds.
if command -v weston-simple-egl >/dev/null; then
  log=$XDG_RUNTIME_DIR/hypr/$HYPRLAND_INSTANCE_SIGNATURE/hyprland.log
  # Hyprland writes its log through a buffer, so a line can land in the
  # file well after it happened. A mark is a hyprctl call, which the log
  # records as "accepted fd N from pid P"; what lies between two marks in
  # the file happened between them.
  log_mark() {
    local p
    hyprctl version >/dev/null &
    p=$!
    wait "$p"
    echo "$p"
  }
  # How often the log says $3 between marks $1 and $2, once $2 is written.
  log_between() {
    local i
    for i in $(seq 300); do
      grep -q "from pid $2\$" "$log" && break
      hyprctl version >/dev/null
    done
    awk -v a="from pid $1" -v b="from pid $2" -v pat="$3" '
      substr($0, length($0) - length(a) + 1) == a { on = 1; next }
      substr($0, length($0) - length(b) + 1) == b { exit }
      on && index($0, pat) { n++ }
      END { print n + 0 }' "$log"
  }
  # How often the log says $1 over the next second.
  damage_since() {
    local from
    from=$(log_mark)
    sleep 1
    log_between "$from" "$(log_mark)" "$1"
  }
  # How often the log says $2 after the last time it says $1. The mark makes
  # sure everything up to now is in the file before it is counted.
  log_after_last() {
    local to i
    to=$(log_mark)
    for i in $(seq 300); do
      grep -q "from pid $to\$" "$log" && break
      hyprctl version >/dev/null
    done
    awk -v reset="$1" -v pat="$2" -v b="from pid $to" '
      substr($0, length($0) - length(b) + 1) == b { exit }
      index($0, reset) { n = 0; next }
      index($0, pat) { n++ }
      END { print n + 0 }' "$log"
  }
  # Hyprland's damage for the whole surface, and the surface's own damage.
  whole='Damage: Box: xy: 0, 0 wh: 1280, 720'
  own='Damage: Surface'
  eval_lua 'hl.config({ debug = { log_damage = true } })'
  OMARCHY_AMBIENT_NAMESPACE=omarchy-ambient-egl LD_PRELOAD=$scratch/build/omarchy-ambient-layer.so \
    weston-simple-egl >"$scratch/egl.log" 2>&1 &
  background=$!
  pids+=($background)
  for _ in $(seq 50); do hyprctl layers -j | grep -q '"omarchy-ambient-egl"' && break; sleep .1; done
  sleep 1
  n=$(damage_since "$own")
  check "the EGL background commits every frame ($n a second)" [ "$n" -gt 20 ] || { sed "s/^/     /" "$scratch/egl.log"; hyprctl layers | sed "s/^/     /"; }
  n=$(damage_since "$whole")
  check "its commits skip Hyprland's whole-surface damage ($n)" [ "$n" = 0 ]
  eval_lua 'hl.config({ plugin = { ambient = { clip_damage = false } } })'
  n=$(damage_since "$whole")
  check "clip_damage = false gives it back ($n)" [ "$n" -gt 20 ]

  eval_lua 'hl.config({ plugin = { ambient = { clip_damage = true } } })'

  # The scene gate: on a bare desktop the scene commits every frame, each
  # commit and each frame takes a look, and nearly all of them reuse the last
  # walk over the windows and bars.
  sleep .3
  read -r walks cached < <(caps_deltas scene_walks scene_cached)
  check "a still desktop reuses the last walk ($cached looks cached, $walks walked in a second)" [ "$cached" -gt 30 -a "$walks" -le 20 ]
  read -r fast occluded < <(caps_deltas clip_fast clip_occluded)
  check "with no opaque window every commit takes the clip fast path ($fast fast, $occluded cut)" [ "$fast" -gt 20 -a "$occluded" = 0 ]
  # The fast path leaves the scene's own damage exactly as it declared it.
  extents() {
    local from to
    from=$(log_mark)
    sleep 1
    to=$(log_mark)
    log_between "$from" "$to" 'Damage: Surface (extents)' >/dev/null
    awk -v a="from pid $from" -v b="from pid $to" '
      substr($0, length($0) - length(a) + 1) == a { on = 1; next }
      substr($0, length($0) - length(b) + 1) == b { exit }
      on && /Damage: Surface \(extents\)/ { sub(/.*extents\): /, ""); print }' "$log" | sort -u | tr '\n' ' '
  }
  kept=$(extents)
  eval_lua 'hl.config({ plugin = { ambient = { clip_damage = false } } })'
  sleep .3
  own_damage=$(extents)
  eval_lua 'hl.config({ plugin = { ambient = { clip_damage = true } } })'
  check "the fast path keeps the damage the scene declared (${kept:-none})" [ -n "$kept" -a "$kept" = "$own_damage" ]
  eval_lua 'hl.config({ plugin = { ambient = { scene_gate = false } } })'
  sleep .3
  read -r walks cached < <(caps_deltas scene_walks scene_cached)
  check "scene_gate = false walks on every look ($walks walked, $cached cached)" [ "$walks" -gt 40 -a "$cached" = 0 ]
  eval_lua 'hl.config({ plugin = { ambient = { scene_gate = true } } })'
  sleep .3
  # A window opening is an event: the generation moves and the next look
  # walks, so the commits leave the fast path as soon as it is opaque.
  generation=$(caps scene_generation)
  foot --app-id=gate -e sleep 600 >/dev/null 2>&1 &
  pids+=($!)
  wait_windows 1
  check "a window opening moves the scene generation ($generation -> $(caps scene_generation))" [ "$(caps scene_generation)" -gt "$generation" ]
  # Floated, made small and moved by IPC with animations off: the window's
  # own resize signal announces the resize, no event the move, and the next
  # revalidating walk sees it (100 ms after a change, backing off to 2 s on a
  # still desktop). (Tiled, it would hide all of what the scene changes, and a
  # scene that gets no frame commits nothing.)
  dispatch 'hl.dsp.window.float({ action = "toggle", window = "class:gate" })'
  dispatch 'hl.dsp.window.resize({ window = "class:gate", x = 300, y = 200 })'
  dispatch 'hl.dsp.window.move({ window = "class:gate", x = 900, y = 480 })'
  sleep .3
  read -r fast occluded < <(caps_deltas clip_fast clip_occluded .5)
  check "an opaque window ends the fast path ($fast fast, $occluded cut)" [ "$fast" = 0 -a "$occluded" -gt 5 ]
  check "the walk follows a window moved by IPC with no event" \
    bash -c "hyprctl clients -j | jq -e '.[] | select(.class == \"gate\") | .at == [900, 480]' >/dev/null"
  check "and the clip with it: only the window's box is cut" \
    json_is '(.opaque_visible_rects | map(.[2] * .[3]) | add) > 921600 - 300 * 200 and (.opaque_visible_rects | map(.[2] * .[3]) | add) < 921600'
  dispatch 'hl.dsp.window.close({ window = "class:gate" })'
  wait_windows 0
  sleep .3
  read -r fast occluded < <(caps_deltas clip_fast clip_occluded .5)
  check "closed, the fast path is back ($fast fast, $occluded cut)" [ "$fast" -gt 5 -a "$occluded" = 0 ]

  # Glass hold. A translucent full-width bar Hyprland blurs live, 100 pixels
  # tall at 150 from the top, over the top of what the scene changes
  # (weston-simple-egl damages 319,179 642x362). Held, a commit's damage
  # starts below the bar, at 250.
  export BACKGROUND_BAR="100 150"
  start_layer 10 glass-bar top
  unset BACKGROUND_BAR
  sleep .5
  under='Damage: Surface (extents): xy: 319, 179'
  below='Damage: Surface (extents): xy: 319, 250'
  held=$(caps glass_held)
  n=$(damage_since "$under")
  check "glass_hold_fps = 0: every commit reaches under the bar ($n a second)" [ "$n" -gt 20 ]
  check "and nothing is held" [ "$(caps glass_held)" = "$held" ]
  eval_lua 'hl.config({ plugin = { ambient = { glass_hold_fps = 4 } } })'
  sleep .5
  from=$(log_mark)
  sleep 1
  to=$(log_mark)
  n=$(log_between "$from" "$to" "$under")
  m=$(log_between "$from" "$to" "$below")
  check "glass_hold_fps = 4: about 4 commits a second reach under the bar ($n)" [ "$n" -ge 2 -a "$n" -le 7 ]
  check "the others stop at its lower edge ($m)" [ "$m" -gt 15 ]
  check "caps counts the held commits" [ "$(caps glass_held)" -gt "$((held + 15))" ]
  released=$(caps glass_released)
  kill -STOP "$background"
  sleep .8
  check "a stopped scene gives the bar the frame it held back" [ "$(caps glass_released)" -gt "$released" ]
  kill -CONT "$background"
  eval_lua 'hl.config({ plugin = { ambient = { glass_hold_fps = 0 } } })'
  stop_layer 10
  check "Hyprland survives the glass hold" kill -0 "$hyprland"
  # A floating opaque window over the left of the output and past its edges:
  # the commits damage only the strip it leaves on the right.
  foot --app-id=over -e sleep 600 >/dev/null 2>&1 &
  pids+=($!)
  wait_windows 1
  dispatch 'hl.dsp.window.float({ action = "toggle", window = "class:over" })'
  dispatch 'hl.dsp.window.resize({ window = "class:over", x = 1000, y = 920 })'
  dispatch 'hl.dsp.window.move({ window = "class:over", x = -100, y = -100 })'
  sleep .5
  check "the window hides all but a strip on the right" json_is '.opaque_visible_rects | length == 1 and .[0][0] > 640 and .[0][1] == 0 and .[0][3] == 720'
  read -r strip < <(hyprctl ambient -j | jq -r --arg m "$monitor" '.[] | select(.name == $m) | .opaque_visible_rects[0][0]')
  # Surface damage over the next second, split at the strip: left right
  surface_sides() {
    local mark
    mark=$(wc -l <"$log")
    sleep 1
    tail -n +"$((mark + 1))" "$log" | awk -v strip="$strip" '/Damage: Surface \(extents\)/ {
      sub(/.*xy: /, ""); split($0, v, /[ ,]+/); if (v[1] + 0 < strip) left++; else right++ }
      END { print left + 0, right + 0 }'
  }
  read -r left right < <(surface_sides)
  check "its commits damage only the strip ($right a second, $left elsewhere)" [ "$left" = 0 -a "$right" -gt 20 ]
  eval_lua 'hl.config({ plugin = { ambient = { clip_damage = false } } })'
  read -r left right < <(surface_sides)
  check "clip_damage = false damages under the window again ($left a second)" [ "$left" -gt 20 ]
  eval_lua 'hl.config({ plugin = { ambient = { clip_damage = true } } })'
  check "Hyprland survives clipped commits under a window" kill -0 "$hyprland"
  dispatch 'hl.dsp.window.close({ window = "class:over" })'
  wait_windows 0
  # blur_fps. A translucent tiled window that Hyprland blurs (simple-egl
  # draws with alpha) makes Hyprland redraw the whole output each time the
  # background marks the blur behind it stale. foot does not do here: it
  # declares an empty blur region, so Hyprland never blurs it.
  weston-simple-egl >/dev/null 2>&1 &
  glass=$!
  pids+=($glass)
  wait_windows 1
  sleep .5
  eval_lua 'hl.config({ plugin = { ambient = { blur_fps = 0 } } })'
  sleep .5
  n=$(damage_since 'Damage: Monitor')
  check "blur_fps = 0: Hyprland redraws the output on every commit ($n a second)" [ "$n" -gt 15 ]
  eval_lua 'hl.config({ plugin = { ambient = { blur_fps = 2 } } })'
  sleep .5
  n=$(damage_since 'Damage: Monitor')
  check "blur_fps = 2: about twice a second ($n)" [ "$n" -ge 1 -a "$n" -le 5 ]
  # blur_fps_rest caps full-output blur recomputes while the pointer is over a window.
  dispatch 'hl.dsp.cursor.move({ x = 640, y = 360 })'
  eval_lua 'hl.config({ plugin = { ambient = { blur_fps = 60, blur_fps_rest = 2 } } })'
  sleep .5
  n=$(damage_since 'Damage: Monitor')
  check "blur_fps_rest = 2 over window caps blur recomputes ($n)" [ "$n" -ge 1 -a "$n" -le 5 ]
  eval_lua 'hl.config({ plugin = { ambient = { blur_fps = 2, blur_fps_rest = 0 } } })'
  sleep .5
  # The scene stopping on a frame the blur never saw: one more recompute.
  # Logged in order, though not at once: count what follows the last commit.
  kill -STOP "$background"
  sleep 1.5
  n=$(log_after_last 'Damage: Box: xy: 0, 0 wh: 0, 0' 'Damage: Monitor')
  check "a stopped scene gets the blur it was owed ($n)" [ "$n" -ge 1 ]
  kill -CONT "$background"

  # The blur is recomputed only for a change that lands where it is read.
  # The blurred window tiles on the left, an opaque one on the right, and a
  # floating opaque one hides all but a strip at the right edge: the
  # background still changes there, far from the blurred window.
  dispatch 'hl.dsp.cursor.move({ x = 1200, y = 360 })'
  foot --app-id=side -e sleep 600 >/dev/null 2>&1 &
  pids+=($!)
  wait_windows 2
  check "the blurred window tiles on the left" \
    bash -c "hyprctl clients -j | jq -e '.[] | select(.pid == $glass) | .at[0] + .size[0] < 700' >/dev/null"
  foot --app-id=lid -e sleep 600 >/dev/null 2>&1 &
  pids+=($!)
  wait_windows 3
  dispatch 'hl.dsp.window.float({ action = "toggle", window = "class:lid" })'
  dispatch 'hl.dsp.window.resize({ window = "class:lid", x = 1300, y = 1000 })'
  dispatch 'hl.dsp.window.move({ window = "class:lid", x = -100, y = -100 })'
  sleep .5
  check "the opaque windows leave the background only at the right edge" \
    json_is '(.opaque_visible_rects | length > 0) and all(.opaque_visible_rects[]; .[0] >= 1100)'
  eval_lua 'hl.config({ plugin = { ambient = { blur_fps = 0 } } })'
  sleep .5
  n=$(damage_since 'Damage: Monitor')
  check "blur_fps = 0: the strip still redraws the output on every commit ($n a second)" [ "$n" -gt 15 ]
  eval_lua 'hl.config({ plugin = { ambient = { blur_fps = 60 } } })'
  sleep .5
  n=$(damage_since 'Damage: Monitor')
  check "blur_fps = 60: a change far from the blurred window redraws nothing ($n)" [ "$n" = 0 ]
  # The background keeps changing in the strip without the blur seeing it.
  # With the scene stopped, the blurred window growing over what changed
  # gets the blur recomputed; with nothing unseen, the same move asks for
  # none. A resize, unlike a close, changes no focus, so Hyprland itself
  # damages no whole output for it.
  glass_width() { hyprctl clients -j | jq ".[] | select(.pid == $glass) | .size[0]"; }
  # Damage: Monitor over the second after the blurred window is resized to $1.
  widen_glass() {
    local from
    kill -STOP "$background"
    sleep .3
    from=$(log_mark)
    dispatch "hl.dsp.window.resize({ window = \"pid:$glass\", x = $1, y = 700 })"
    sleep 1
    log_between "$from" "$(log_mark)" 'Damage: Monitor'
    kill -CONT "$background"
  }
  before=$(glass_width)
  n=$(widen_glass 850)
  check "a blurred window growing over what changed unseen gets the blur ($n)" [ "$n" -ge 1 -a "$(glass_width)" -gt "$before" ]
  eval_lua 'hl.config({ plugin = { ambient = { blur_fps = 0 } } })'
  sleep .5
  before=$(glass_width)
  n=$(widen_glass 1000)
  check "with nothing unseen, the same move gets none ($n)" [ "$n" = 0 -a "$(glass_width)" -gt "$before" ]
  eval_lua 'hl.config({ plugin = { ambient = { blur_fps = 60, blur_fps_rest = 0 } } })'
  sleep .5
  # The same while a scene keeps committing. A background that does not wait
  # for the compositor (-b) commits a dozen times and more between two
  # frames, so a commit, not a frame, is first to see the blurred window in
  # its new place. Its commits change the middle of the output, hidden under
  # the floating window, and land nowhere the blur is read; the blurred
  # window growing over that middle still has to get the blur recomputed.
  kill -STOP "$background"
  OMARCHY_AMBIENT_NAMESPACE=omarchy-ambient-rush LD_PRELOAD=$scratch/build/omarchy-ambient-layer.so \
    weston-simple-egl -b -d 1000 >/dev/null 2>&1 &
  rush=$!
  pids+=($rush)
  for _ in $(seq 50); do hyprctl layers -j | grep -q '"omarchy-ambient-rush"' && break; sleep .1; done
  dispatch "hl.dsp.window.resize({ window = \"pid:$glass\", x = 500, y = 700 })"
  sleep .7
  n=$(damage_since 'Damage: Box: xy: 0, 0 wh: 0, 0')
  check "a background that does not wait commits many times a frame ($n a second)" [ "$n" -gt 200 ]
  before=$(glass_width)
  from=$(log_mark)
  dispatch "hl.dsp.window.resize({ window = \"pid:$glass\", x = 850, y = 700 })"
  sleep 1
  n=$(log_between "$from" "$(log_mark)" 'Damage: Monitor')
  check "a commit that finds the blurred window grown over what changed unseen gets the blur ($n)" [ "$n" -ge 1 -a "$(glass_width)" -gt "$before" ]
  kill "$rush"
  for _ in $(seq 50); do hyprctl layers -j | grep -q '"omarchy-ambient-rush"' || break; sleep .1; done
  kill -CONT "$background"
  sleep .5
  dispatch 'hl.dsp.window.resize({ window = "class:lid", x = 1500, y = 1000 })'
  sleep .5
  n=$(damage_since 'Damage: Monitor')
  check "a change hidden under opaque windows redraws nothing either ($n)" [ "$n" = 0 ]
  dispatch 'hl.dsp.window.close({ window = "class:side" })'
  dispatch 'hl.dsp.window.close({ window = "class:lid" })'
  wait_windows 1
  sleep .5
  n=$(damage_since 'Damage: Monitor')
  check "uncovered, the blurred window gets its blur again ($n a second)" [ "$n" -ge 10 ]
  check "Hyprland survives the spatial blur throttle" kill -0 "$hyprland"

  # The blur's reach follows decoration:blur the moment it is set, with no
  # window moving and no config reloading. With xray a floating window reads
  # the precomputed blur too: a small one at the left edge, while the scene
  # changes only the middle half of the output (weston-simple-egl's damage),
  # 107 pixels from it. The reach is 34 pixels with size 8 and one pass, 226
  # with three passes and 162 with size 40.
  blur() { eval_lua "hl.config({ decoration = { blur = { $1 } } })"; sleep .5; }
  blur 'size = 8, passes = 1, xray = true'
  dispatch "hl.dsp.window.float({ action = \"toggle\", window = \"pid:$glass\" })"
  dispatch "hl.dsp.window.resize({ window = \"pid:$glass\", x = 200, y = 300 })"
  dispatch "hl.dsp.window.move({ window = \"pid:$glass\", x = 10, y = 210 })"
  sleep .5
  check "the blurred window floats at the left edge, beside what the scene changes" \
    bash -c "hyprctl clients -j | jq -e '.[] | select(.pid == $glass) | .floating and .at == [10, 210] and .size == [200, 300]' >/dev/null"
  n=$(damage_since 'Damage: Monitor')
  check "the scene changes nothing within the blur's reach ($n)" [ "$n" = 0 ]
  blur 'passes = 3'
  n=$(damage_since 'Damage: Monitor')
  check "more blur passes reach what it changes at once ($n a second)" [ "$n" -ge 10 ]
  blur 'passes = 1'
  n=$(damage_since 'Damage: Monitor')
  check "and back, out of reach again ($n)" [ "$n" = 0 ]
  blur 'size = 40'
  n=$(damage_since 'Damage: Monitor')
  check "a larger blur size reaches it at once too ($n a second)" [ "$n" -ge 10 ]
  blur 'size = 8'
  n=$(damage_since 'Damage: Monitor')
  check "and back ($n)" [ "$n" = 0 ]
  blur 'xray = false'
  check "Hyprland survives the blur's reach changing" kill -0 "$hyprland"

  kill "$glass"
  wait_windows 0
  eval_lua 'hl.config({ plugin = { ambient = { blur_fps = 30 } } })'
  check "Hyprland survives the blur throttle" kill -0 "$hyprland"
  kill "$background"
  for _ in $(seq 50); do hyprctl layers -j | grep -q '"omarchy-ambient-egl"' || break; sleep .1; done
  sleep .3

  # The same work is saved for every background the plugin knows by name, on
  # either layer under the windows, committing the way OWE's renderer and
  # Ambient's scenes do: start_scene <namespace> <layer>
  start_scene() {
    OMARCHY_AMBIENT_NAMESPACE=$1 OMARCHY_AMBIENT_LAYER=$2 LD_PRELOAD=$scratch/build/omarchy-ambient-layer.so \
      weston-simple-egl >"$scratch/egl.log" 2>&1 &
    scene=$!
    pids+=($scene)
    for _ in $(seq 50); do hyprctl layers -j | grep -q "\"$1\"" && break; sleep .1; done
    sleep 1
  }
  stop_scene() {
    kill "$scene"
    for _ in $(seq 50); do hyprctl layers -j | grep -q "\"$1\"" || break; sleep .1; done
    sleep .3
  }
  ambient_set() { eval_lua "hl.config({ plugin = { ambient = { $1 } } })"; sleep .5; }
  for spec in "owe-background background 0" "omarchy-ambient-video background 0" "omarchy-ambient-video bottom 1"; do
    read -r name layer level <<<"$spec"
    what="$name on the $layer layer"
    ambient_set 'clip_damage = true, blur_fps = 0, blur_fps_rest = 0'
    start_scene "$name" "$layer"
    check "$what is an EGL background" layer_is "$name" "$level" true
    n=$(damage_since "$own")
    check "$what commits every frame ($n a second)" [ "$n" -gt 20 ] || sed "s/^/     /" "$scratch/egl.log"
    n=$(damage_since "$whole")
    check "$what: its commits skip Hyprland's whole-surface damage ($n)" [ "$n" = 0 ]
    ambient_set 'clip_damage = false'
    n=$(damage_since "$whole")
    check "$what: clip_damage = false gives it back ($n)" [ "$n" -gt 20 ]
    ambient_set 'clip_damage = true'
    # Under a floating opaque window, only the strip it leaves is damaged.
    foot --app-id=over -e sleep 600 >/dev/null 2>&1 &
    pids+=($!)
    wait_windows 1
    dispatch 'hl.dsp.window.float({ action = "toggle", window = "class:over" })'
    dispatch 'hl.dsp.window.resize({ window = "class:over", x = 1000, y = 920 })'
    dispatch 'hl.dsp.window.move({ window = "class:over", x = -100, y = -100 })'
    sleep .5
    check "$what: a window hides all but a strip on the right" \
      json_is '.opaque_visible_rects | length == 1 and .[0][0] > 640 and .[0][1] == 0 and .[0][3] == 720'
    read -r strip < <(hyprctl ambient -j | jq -r --arg m "$monitor" '.[] | select(.name == $m) | .opaque_visible_rects[0][0]')
    read -r left right < <(surface_sides)
    check "$what: its commits damage only the strip ($right a second, $left elsewhere)" [ "$left" = 0 -a "$right" -gt 20 ]
    dispatch 'hl.dsp.window.close({ window = "class:over" })'
    wait_windows 0
    # The blur behind a translucent tiled window, with the pointer over it.
    weston-simple-egl >/dev/null 2>&1 &
    glass=$!
    pids+=($glass)
    wait_windows 1
    dispatch 'hl.dsp.cursor.move({ x = 640, y = 360 })'
    sleep .5
    n=$(damage_since 'Damage: Monitor')
    check "$what: blur_fps = 0 redraws the output on every commit ($n a second)" [ "$n" -gt 15 ]
    ambient_set 'blur_fps = 2'
    n=$(damage_since 'Damage: Monitor')
    check "$what: blur_fps = 2, about twice a second ($n)" [ "$n" -ge 1 -a "$n" -le 5 ]
    ambient_set 'blur_fps = 60, blur_fps_rest = 2'
    n=$(damage_since 'Damage: Monitor')
    check "$what: blur_fps_rest = 2 caps it under the pointer ($n)" [ "$n" -ge 1 -a "$n" -le 5 ]
    # The spatial test: a small xray window at the left edge, 107 pixels from
    # what the scene changes. Out of the blur's reach with one pass, within it
    # with three.
    ambient_set 'blur_fps = 60, blur_fps_rest = 0'
    blur 'size = 8, passes = 1, xray = true'
    dispatch "hl.dsp.window.float({ action = \"toggle\", window = \"pid:$glass\" })"
    dispatch "hl.dsp.window.resize({ window = \"pid:$glass\", x = 200, y = 300 })"
    dispatch "hl.dsp.window.move({ window = \"pid:$glass\", x = 10, y = 210 })"
    sleep .5
    n=$(damage_since 'Damage: Monitor')
    check "$what: a change out of the blur's reach redraws nothing ($n)" [ "$n" = 0 ]
    blur 'passes = 3'
    n=$(damage_since 'Damage: Monitor')
    check "$what: one within its reach does ($n a second)" [ "$n" -ge 10 ]
    blur 'passes = 1, xray = false'
    kill "$glass"
    wait_windows 0
    stop_scene "$name"
    check "$what: its ending leaves nothing to watch" json_is '.ambient == false'
  done

  # Above the windows the same names get none of it: Hyprland handles their
  # commits alone, whole-surface damage included.
  for spec in "owe-background overlay 3" "owe-background top 2" "omarchy-ambient-video overlay 3" "omarchy-ambient-video top 2"; do
    read -r name layer level <<<"$spec"
    what="$name on the $layer layer"
    before=$(events_count)
    start_scene "$name" "$layer"
    check "$what is no EGL background" layer_is "$name" "$level" false
    n=$(damage_since "$whole")
    check "$what: its commits keep Hyprland's whole-surface damage ($n a second)" [ "$n" -gt 20 ]
    check "$what: and send no event" [ "$(events_count)" = "$before" ]
    stop_scene "$name"
  done
  ambient_set 'blur_fps = 30'
  check "Hyprland survives backgrounds by every name and layer" kill -0 "$hyprland"
  eval_lua 'hl.config({ debug = { log_damage = false } })'
else
  echo "skip the EGL background: no weston-simple-egl in the image"
fi

# YUV backgrounds: NV12 dmabufs the way a hardware decoder hands them out,
# created with create_immed, two buffers in turn. Hyprland 0.57 binds them as
# GL_TEXTURE_2D; the plugin moves each one to GL_TEXTURE_EXTERNAL_OES once.
# start_nv12 <fd> <namespace> <layer> <Y> <U> <V> [width height]
start_nv12() {
  local fd=$1 i
  shift
  mkfifo "$scratch/nv12-$fd"
  "$scratch/nv12" "$1" "$2" 30 "${@:3}" <"$scratch/nv12-$fd" >"$scratch/nv12-$fd.out" 2>&1 &
  pids+=($!)
  eval "exec $fd>\"\$scratch/nv12-$fd\""
  for i in $(seq 100); do grep -qE '^(committed|failed)' "$scratch/nv12-$fd.out" && break; sleep .1; done
  sleep .3
  grep -q '^committed' "$scratch/nv12-$fd.out" || { echo "     nv12 said: $(tr '\n' ' ' <"$scratch/nv12-$fd.out")"; return 1; }
}
stop_nv12() {
  eval "exec $1>&-"
  rm -f "$scratch/nv12-$1"
  sleep .3
}
rebound=$(caps yuv_rebound) bt709=$(caps yuv_bt709) yuvfailed=$(caps yuv_failed) refreshed=$(caps yuv_refreshed)
# HD (1280x720 fills the output): BT.709 narrow range red.
check "an NV12 background commits its frames (create_immed)" start_nv12 11 omarchy-ambient-nv12 bottom 63 102 240
check "the NV12 background is watched" json_is '.ambient == true'
check "both of its buffers move to GL_TEXTURE_EXTERNAL_OES, once each ($(caps yuv_rebound) rebound)" \
  [ "$(($(caps yuv_rebound) - rebound))" = 2 ]
check "an HD frame is imported again as BT.709 ($(($(caps yuv_bt709) - bt709)) of 2)" [ "$(($(caps yuv_bt709) - bt709))" = 2 ]
check "no rebind failed" [ "$(caps yuv_failed)" = "$yuvfailed" ]
# 30 commits from two buffers. On NVIDIA (yuv_reattach=1) each buffer
# committed again gets its image attached again, so a decoder's pool shows
# each new frame (NVIDIA samples what the image held when it was attached).
# Mesa's images are coherent through dma_fence: no GL call per commit.
if [ "$(caps yuv_reattach)" = 1 ]; then
  check "each buffer committed again gets its image attached again ($(($(caps yuv_refreshed) - refreshed)) of 28)" \
    [ "$(($(caps yuv_refreshed) - refreshed))" -ge 20 ]
else
  check "Mesa: no image is attached again per commit ($(($(caps yuv_refreshed) - refreshed)))" \
    [ "$(caps yuv_refreshed)" = "$refreshed" ]
fi
check "the HD NV12 background draws BT.709 red" pixel_near 640 360 255 0 0 16
stop_nv12 11
check "its ending leaves nothing to watch" json_is '.ambient == false'
# SD (720x480 at the top left): BT.601 narrow range red, named in the import
# like BT.709 is for HD, not left to the driver's default.
rebound=$(caps yuv_rebound) bt709=$(caps yuv_bt709) bt601=$(caps yuv_bt601)
check "an SD NV12 background commits its frames" start_nv12 11 omarchy-ambient-nv12 bottom 81 90 240 720 480
check "its buffers move to GL_TEXTURE_EXTERNAL_OES too" [ "$(($(caps yuv_rebound) - rebound))" = 2 ]
check "an SD frame is imported again as BT.601 ($(($(caps yuv_bt601) - bt601)) of 2), not as BT.709" \
  [ "$(($(caps yuv_bt601) - bt601))" = 2 -a "$(caps yuv_bt709)" = "$bt709" ]
check "the SD NV12 background draws BT.601 red" pixel_near 200 200 255 0 0 16
stop_nv12 11
# Above the windows the same name is no background: left as Hyprland made it.
rebound=$(caps yuv_rebound)
check "an NV12 layer on the top layer commits its frames" start_nv12 11 omarchy-ambient-nv12 top 63 102 240
check "and is not rebound (only backgrounds are)" [ "$(caps yuv_rebound)" = "$rebound" ]
stop_nv12 11
check "Hyprland survives NV12 backgrounds" kill -0 "$hyprland"

# Unloading and loading again.
for round in 1 2 3; do
  hyprctl plugin unload "$plugin" >/dev/null
  hyprctl ambient 2>&1 | grep -qv 'covered\|visible' || { bad "unload $round removes the command"; continue; }
  hyprctl plugin load "$plugin" | grep -q ok || { bad "load $round"; continue; }
  [[ $(state) =~ ^(visible|covered)$ ]] || bad "reload $round answers"
done
ok "unloads and loads three times"
check "Hyprland is still running" kill -0 "$hyprland"

# Ambient itself: its supervisor loads the plugin and stops a background
# nobody can see. The plugin is installed the way the package installs it.
hyprctl plugin unload "$plugin" >/dev/null
mkdir -p "$scratch/lib" "$scratch/sources/probe"
cp "$plugin" "$scratch/lib/ambient.so"
hyprctl version -j | jq -r .commit >"$scratch/lib/hyprland-commit"
printf 'name=Probe\noutputs=each\nplacements=background\n' >"$scratch/sources/probe/source.conf"
printf '#!/bin/bash\nBACKGROUND_FOREVER=1 exec %q "$OMARCHY_AMBIENT_NAMESPACE" bottom\n' "$scratch/background" >"$scratch/sources/probe/run"
chmod +x "$scratch/sources/probe/run"
OMARCHY_AMBIENT_PATH=$scratch/sources OMARCHY_AMBIENT_HYPRLAND_PLUGIN=$scratch/lib/ambient.so \
  setsid "$ambient/bin/omarchy-ambient" run probe >"$scratch/supervisor.log" 2>&1 &
supervisor=$!
pids+=($supervisor)
said() {
  local i
  for i in $(seq 30); do grep -q "$1" "$scratch/supervisor.log" && return 0; sleep .1; done
  echo "     supervisor said:"; sed 's/^/       /' "$scratch/supervisor.log"
  return 1
}
check "Ambient starts its background" said "started probe on $monitor"
check "and loads the plugin" bash -c "hyprctl ambient | grep -q '^$monitor '"
foot --app-id=cover -e sleep 600 >/dev/null 2>&1 &
pids+=($!)
wait_windows 1
check "a tiled window pauses the background" said "paused on $monitor"
check "the program is stopped" bash -c "ps -o stat= -C background | grep -q '^T'"
dispatch 'hl.dsp.window.close({ window = "class:cover" })'
wait_windows 0
check "closing it resumes the background" said "resumed on $monitor"
kill -- -"$supervisor" 2>/dev/null

echo
if ((failures)); then
  echo "$failures failed"
  tail -n 20 "$scratch/hyprland.log"
  exit 1
fi
echo "all passed"
