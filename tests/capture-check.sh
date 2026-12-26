#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0
# Copyright (C) 2026 Artur Andrzejczak <andrzejczak.artur@gmail.com>
#
# Capture test for the IMX500 driver. Run on the board.
#
#   sudo tests/capture-check.sh [--raw-only] [/dev/videoN]
#
# For each mode it measures the frame period at the default and the
# highest frame rate, in the 4:3 modes also at the lowest, and checks that
# no frame is missing. At the highest rate it selects the solid-colour test pattern and checks that
# every pixel of a frame arrives with the programmed value at the Bayer
# position the format names. It then switches a running stream to the
# colour bars, and a frame has to hold the same bars on every line. It
# reads the sensor temperature and fails on any VI error in the kernel
# log. Where the Argus GStreamer source is installed it also counts the
# frames Argus delivers in each mode. --raw-only skips that part.
#
# With the tensors overlay the frame rate of the 4:3 modes stops at the
# default and the 16:9 modes stay without tensor lines. The test
# also counts the frames with valid output tensors and checks that the
# input tensor shows the inference window and that the sensor's auto
# exposure holds the image level, and the frame rate at an exposure bias
# of 0 and +2 EV. After the 16:9 streams it loads the smallest other
# network file of /lib/firmware and then the first network again.
#
# With the tensor node it streams both nodes together in every mode and
# counts the frames of each and the valid output tensors.
#
# Needs v4l2-ctl and python3 with numpy.
set -uo pipefail

RAW_ONLY=""
[ "${1:-}" = --raw-only ] && { RAW_ONLY=1; shift; }
DEV=${1:-/dev/video0}
[ "$(id -u)" = 0 ] || { echo "ERROR: run with sudo" >&2; exit 2; }
for t in v4l2-ctl python3; do
	command -v $t >/dev/null || { echo "ERROR: $t not installed" >&2; exit 2; }
done

node=$(v4l2-ctl -d "$DEV" --info 2>/dev/null | sed -n 's/.*imx500 \([0-9]*-001a\).*/\1/p')
node=$(ls -d /sys/bus/i2c/drivers/imx500/${node:-*-001a} 2>/dev/null | head -1)
[ -n "$node" ] || { echo "ERROR: imx500 driver not bound" >&2; exit 2; }
HWMON=$(grep -lx imx500 /sys/class/hwmon/hwmon*/name 2>/dev/null | head -1)
TESTS=$(dirname "$(readlink -f "$0")")
TOOLS=$TESTS/../tools

height() {
	v4l2-ctl -d "$DEV" --list-formats-ext |
		sed -n "s/.*Discrete $1x\([0-9]*\).*/\1/p" | head -1
}
H0=$(height 4032)
H1=$(height 2016)
H2=$(height 3840)
H3=$(height 1920)
[ -n "$H0" ] && [ -n "$H1" ] && [ -n "$H2" ] && [ -n "$H3" ] || { echo "ERROR: $DEV lists no IMX500 modes" >&2; exit 2; }
TENSORS=""
TDEV=""
bus=${node##*/}
for d in /dev/video*; do
	v4l2-ctl -d "$d" --info 2>/dev/null | grep -q "imx500-dnn ${bus%%-*}-" && TDEV=$d
done
if [ "$H0" != 3040 ] || [ -n "$TDEV" ]; then
	TENSORS=$(cat "$node/network" 2>/dev/null)
	[ -n "$TENSORS" ] || { echo "ERROR: no network is loaded, see the kernel log" >&2; exit 2; }
	echo "network $TENSORS${TDEV:+, tensor node $TDEV}"
fi

# The test leaves the frame rate control at its default. Argus leaves
# bypass_mode and override_enable set, and a raw capture then gets no frames.
restore() {
	local def

	def=$(v4l2-ctl -d "$DEV" -l | sed -n 's/.*frame_rate.* default=\([0-9]*\).*/\1/p')
	v4l2-ctl -d "$DEV" --set-ctrl=bypass_mode=0,override_enable=0${def:+,frame_rate=$def}
	v4l2-ctl -d "$DEV" --set-ctrl=test_pattern=0${TENSORS:+,auto_exposure=1,auto_exposure_bias=6}
	[ ! -e "$node/inference_window" ] || echo "0 0 4056 3040" > "$node/inference_window"
	rm -rf "$TMP"
}

TMP=$(mktemp -d)
trap restore EXIT
FAIL=0

fail() { echo "FAIL: $*"; FAIL=1; }

# Frame rate from the capture timestamps, and the count of missing frames.
# Every pixel of a frame of the solid-colour pattern, or the lines of a
# frame of the colour bars.
cat > "$TMP/pattern.py" <<'PY'
import sys
import numpy as np

path, w, h, fourcc = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), sys.argv[4]
value = {"R": 255, "g": 191, "B": 127, "G": 63}
a = np.fromfile(path, dtype="<u2")
if a.size != w * h:
    sys.exit(f"frame holds {a.size} samples, expected {w * h}")
# tensor lines follow the image
a = a.reshape(h, w)[:{4032: 3040, 2016: 1520, 3840: 2160, 1920: 1080}[w]]
# the VI of the Orin puts the 10 bits at the top of the word
a = a >> (6 if a.max() > 1023 else 0)
if fourcc == "bars":
    if (a[0::2] != a[0]).any() or (a[1::2] != a[1]).any():
        sys.exit("the bars differ from line to line")
    cells = a[0:2].reshape(2, -1, 2).transpose(1, 0, 2).reshape(-1, 4)
    bars = 1 + np.count_nonzero((cells[1:] != cells[:-1]).any(axis=1))
    if bars < 4:
        sys.exit(f"{bars} bars in a line")
    sys.exit(0)
order = {"RG10": "RgGB", "GR10": "gRBG", "GB10": "GBRg", "BG10": "BGgR"}[fourcc]
for colour, (y, x) in zip(order, ((0, 0), (0, 1), (1, 0), (1, 1))):
    plane = a[y::2, x::2]
    if plane.min() != value[colour] or plane.max() != value[colour]:
        sys.exit(f"position ({y},{x}): {plane.min()} to {plane.max()}, "
                 f"expected {value[colour]}")
PY

# The control ranges follow the mode, so the format is set first.
# set_rate <width> <height> <frame rate in 1/1000000 fps, or "default">
set_rate() {
	v4l2-ctl -d "$DEV" --set-fmt-video="width=$1,height=$2"
	if [ "$3" = default ]; then
		v4l2-ctl -d "$DEV" --set-ctrl=override_enable=0
	else
		v4l2-ctl -d "$DEV" --set-ctrl=override_enable=1,frame_rate="$3"
	fi
}

# check_rate <width> <height> <frame rate or "default"> <fps expected> <frames> [note]
check_rate() {
	local w=$1 h=$2 fps=$4 got missing

	set_rate "$w" "$h" "$3"
	read -r got missing < <(timeout 120 python3 "$TESTS/framerate.py" "$DEV" "$5" 2>/dev/null)
	if [ -z "${got:-}" ]; then
		fail "${w}x${h} at $fps fps: no frames"
	elif ! python3 -c "import sys; sys.exit(abs($got / $fps - 1) > 0.02)"; then
		fail "${w}x${h}: $got fps, expected $fps"
	elif [ "$missing" != 0 ]; then
		fail "${w}x${h} at $got fps: $missing frames missing"
	else
		echo "ok:   ${w}x${h} at $got fps${6:-}"
	fi
}

# The lowest frame rate of the control. The VI of the Jetson Nano drops a
# frame that takes more than 200 ms.
check_lowest() {
	local min

	v4l2-ctl -d "$DEV" --set-fmt-video="width=$1,height=$2"
	min=$(v4l2-ctl -d "$DEV" -l | sed -n 's/.*frame_rate .*min=\([0-9]*\).*/\1/p')
	check_rate "$1" "$2" "$min" "$(awk "BEGIN { print $min / 1000000 }")" 4
}

# check_pattern <width> <height> <frame rate> <frames in 6 s>
check_pattern() {
	local w=$1 h=$2 fourcc temp

	set_rate "$w" "$h" "$3"
	fourcc=$(v4l2-ctl -d "$DEV" --get-fmt-video | sed -n "s/.*Pixel Format *: '\(....\)'.*/\1/p")
	# 12-bit values, one for each colour of the Bayer cell. The sensor
	# sends the upper 10 bits.
	v4l2-ctl -d "$DEV" --set-ctrl=red_pixel_value=1020,green_red_pixel_value=764
	v4l2-ctl -d "$DEV" --set-ctrl=blue_pixel_value=508,green_blue_pixel_value=252
	v4l2-ctl -d "$DEV" --set-ctrl=test_pattern=1
	timeout 60 v4l2-ctl -d "$DEV" --stream-mmap --stream-skip=3 \
		--stream-count=1 --stream-to="$TMP/frame.raw" >/dev/null 2>&1
	v4l2-ctl -d "$DEV" --set-ctrl=test_pattern=0
	if python3 "$TMP/pattern.py" "$TMP/frame.raw" "$w" "$h" "$fourcc"; then
		echo "ok:   ${w}x${h} test pattern exact, $fourcc"
	else
		fail "${w}x${h}: test pattern mismatch"
	fi

	# The colour bars, switched on during a stream. A control call on the
	# streaming device took up to 1.9 s.
	timeout 60 v4l2-ctl -d "$DEV" --stream-mmap --stream-skip="$4" \
		--stream-count=1 --stream-to="$TMP/frame.raw" >/dev/null 2>&1 &
	sleep 1
	v4l2-ctl -d "$DEV" --set-ctrl=test_pattern=2
	# the reading fails until the stream runs
	for _ in 1 2 3 4 5 6; do
		temp=$(cat "${HWMON%name}temp1_input" 2>/dev/null) && [ "$temp" != 0 ] && break
		temp=""
		sleep 0.5
	done
	wait
	v4l2-ctl -d "$DEV" --set-ctrl=test_pattern=0
	if python3 "$TMP/pattern.py" "$TMP/frame.raw" "$w" "$h" bars; then
		echo "ok:   ${w}x${h} colour bars vertical"
	else
		fail "${w}x${h}: colour bars"
	fi
	if [ -n "$temp" ] && [ "$temp" -ge -20000 ] && [ "$temp" -le 80000 ]; then
		echo "ok:   sensor at $((temp / 1000)) C"
	else
		fail "no temperature reading during the stream"
	fi
}

# check_tensors <width> <height> <frames>
check_tensors() {
	local w=$1 h=$2 valid

	set_rate "$w" "$h" default
	timeout 60 v4l2-ctl -d "$DEV" --stream-mmap --stream-count="$3" \
		--stream-to="$TMP/frames.raw" >/dev/null 2>&1
	valid=$(python3 "$TOOLS/tensors.py" "$TMP/frames.raw" "$w" "$h" --all 2>/dev/null |
		grep -c 'output valid')
	rm -f "$TMP/frames.raw"
	# A network that runs longer than a frame fills every second frame,
	# the slowest one tested every sixth.
	if [ "$valid" -ge $(($3 / 8 + 1)) ]; then
		echo "ok:   ${w}x${h} output tensors valid in $valid of $3 frames"
	else
		fail "${w}x${h}: output tensors valid in $valid of $3 frames"
	fi
}

cat > "$TMP/window.py" <<'PY'
import sys
import numpy as np

sys.path.insert(0, sys.argv[1])
from tensors import find_header, input_tensor, row_bytes

w, h = int(sys.argv[3]), int(sys.argv[4])
image_h = {4032: 3040, 2016: 1520}[w]
window = [int(v) for v in sys.argv[5:9]]
frames = np.fromfile(sys.argv[2], dtype="<u2")
frames = frames[:frames.size // (w * h) * w * h].reshape(-1, h, w)
for f in frames[::-1]:
    rows = row_bytes(f[image_h:])
    row, header = find_header(rows, 0)
    if header and header["valid"]:
        break
else:
    sys.exit("none")
try:
    t = input_tensor(rows, row, header)
except ValueError:
    sys.exit("part")
grey = (t["data"] ^ 0x80 if t["signed"] else t["data"]).astype(float).mean(2)
# green of the image, averaged over 4x4 Bayer cells
g = (f[:image_h] >> (6 if f[:image_h].max() > 1023 else 0)).astype(float)
g = (g[0::2, 1::2] + g[1::2, 0::2]) / 2
g = g.reshape(g.shape[0] // 4, 4, g.shape[1] // 4, 4).mean((1, 3))


def part(left, top, width, height):
    """The part of the image that a window of the pixel array covers, at
    the size of the input tensor."""
    ny, nx = grey.shape
    x = ((left + (np.arange(nx) + 0.5) * width / nx - 12) * w / 4032 / 8).astype(int)
    y = ((top + (np.arange(ny) + 0.5) * height / ny) * image_h / 3040 / 8).astype(int)
    return g[np.ix_(y.clip(0, g.shape[0] - 1), x.clip(0, g.shape[1] - 1))]


def corr(a, b):
    a, b = a - a.mean(), b - b.mean()
    return (a * b).sum() / max(np.sqrt((a * a).sum() * (b * b).sum()), 1e-9)


print("%.2f %.2f %.1f" % (corr(grey, part(*window)), corr(grey, part(0, 0, 4056, 3040)),
                          part(*window).std()))
PY

# The input tensor has to show the part of the pixel array that the
# inference window names. Fine patterns lower the correlation with the
# image (0.72 on a resolution chart, 0.81 to 0.92 on video clips), so the
# margin over the whole array decides.
# check_window <width> <height>
check_window() {
	local w=$1 h=$2 win="1620 1216 2028 1520" r

	if [ ! -e "$node/inference_window" ]; then
		fail "no inference_window attribute"
		return
	fi
	set_rate "$w" "$h" default
	echo "$win" > "$node/inference_window"
	timeout 60 v4l2-ctl -d "$DEV" --stream-mmap --stream-skip=6 --stream-count=6 \
		--stream-to="$TMP/frames.raw" >/dev/null 2>&1
	# shellcheck disable=SC2086
	r=$(python3 "$TMP/window.py" "$TOOLS" "$TMP/frames.raw" "$w" "$h" $win 2>&1)
	rm -f "$TMP/frames.raw"
	echo "0 0 4056 3040" > "$node/inference_window"
	# shellcheck disable=SC2086
	set -- $r
	if [ "${1:-}" = part ]; then
		echo "skip: ${w}x${h} inference window, the mode holds a part of the input tensor"
	elif [ $# != 3 ]; then
		fail "${w}x${h} inference window: no valid input tensor"
	elif python3 -c "import sys; sys.exit(not $3 < 4)" 2>/dev/null; then
		echo "skip: ${w}x${h} inference window, the scene is too flat"
	elif python3 -c "import sys; sys.exit(not ($1 > 0.6 and $1 > $2 + 0.2))" 2>/dev/null; then
		echo "ok:   ${w}x${h} inference window, input tensor matches the window ($1, whole array $2)"
	else
		fail "${w}x${h} inference window: input tensor matches the window with $1, the whole array with $2"
	fi
}

cat > "$TMP/mean.py" <<'PY'
import sys
import numpy as np

w, h = int(sys.argv[2]), int(sys.argv[3])
a = np.fromfile(sys.argv[1], dtype="<u2").reshape(h, w)
a = a[:{4032: 3040, 2016: 1520}[w]]
print(f"{(a >> (6 if a.max() > 1023 else 0)).mean() - 64:.1f}")
PY

# mean_at <width> <height> <auto_exposure> <exposure in us> <frames to skip>
mean_at() {
	v4l2-ctl -d "$DEV" --set-ctrl=auto_exposure="$3",exposure="$4"
	timeout 60 v4l2-ctl -d "$DEV" --stream-mmap --stream-skip="$5" \
		--stream-count=1 --stream-to="$TMP/frame.raw" >/dev/null 2>&1
	python3 "$TMP/mean.py" "$TMP/frame.raw" "$1" "$2"
}

# In auto mode the sensor sets the exposure, and the exposure control has no
# effect on the image. The scene has to show a longer exposure. The two
# auto captures differed by up to 20 % with a video on the scene.
# check_auto <width> <height> <fps> <frames>
check_auto() {
	local w=$1 h=$2 m1 m2 a1 a2

	set_rate "$w" "$h" default
	v4l2-ctl -d "$DEV" --set-ctrl=gain=16
	m1=$(mean_at "$w" "$h" 1 2000 3)
	m2=$(mean_at "$w" "$h" 1 20000 3)
	a1=$(mean_at "$w" "$h" 0 2000 "$4")
	a2=$(mean_at "$w" "$h" 0 20000 "$4")
	if ! python3 -c "import sys; sys.exit(not $m2 > 2 * $m1 > 2)" 2>/dev/null; then
		echo "skip: ${w}x${h} auto exposure, the scene is too dark"
	elif python3 -c "import sys; sys.exit(abs($a1 / $a2 - 1) > 0.3)" 2>/dev/null; then
		echo "ok:   ${w}x${h} auto exposure holds $a1 and $a2, manual gives $m1 and $m2"
	else
		fail "${w}x${h} auto exposure: $a1 and $a2 at two settings of the exposure control"
	fi
	check_rate "$w" "$h" default "$3" "$4" " with auto exposure"
	# +2 EV takes the firmware to its longest shutter time
	v4l2-ctl -d "$DEV" --set-ctrl=auto_exposure_bias=12
	check_rate "$w" "$h" default "$3" "$4" " with auto exposure at +2 EV"
	v4l2-ctl -d "$DEV" --set-ctrl=auto_exposure_bias=6,auto_exposure=1
}

# The buffers that reach the sink are counted. gst-launch exits with 0 when
# Argus finds no camera.
# check_argus <mode> <width> <height> <fps>
# A stream in a mode without tensor lines must not block the next load.
check_reload() {
	local cur other="" size best=0 f how=" after a stream without tensor lines"

	[ -z "$TDEV" ] || how=" with the tensor node"

	cur=$(readlink -f "/lib/firmware/$TENSORS")
	for f in /lib/firmware/imx500_network*.rpk; do
		[ -e "$f" ] && [ "$(readlink -f "$f")" != "$cur" ] || continue
		size=$(stat -L -c %s "$f")
		if [ -z "$other" ] || [ "$size" -lt "$best" ]; then
			other=$(basename "$f")
			best=$size
		fi
	done
	if [ -z "$other" ]; then
		echo "skip: network change, /lib/firmware holds one network file"
	elif echo "$other" > "$node/network" 2>/dev/null &&
	     echo "$TENSORS" > "$node/network" 2>/dev/null; then
		echo "ok:   network change$how"
	else
		fail "network change$how"
	fi
}
# Both nodes at once. The image node starts first: a mode change under a
# running tensor node restarts the sensor and costs one frame.
# check_node <width> <height> <fps> <frames>
check_node() {
	local w=$1 h=$2 lines got missing valid

	set_rate "$w" "$h" default
	lines=$(v4l2-ctl -d "$TDEV" --get-fmt-video | sed -n 's/.*Width\/Height *: [0-9]*\/\([0-9]*\).*/\1/p')
	timeout 90 python3 "$TESTS/framerate.py" "$DEV" $(($4 + 3 * $3)) \
		> "$TMP/image.log" 2>/dev/null &
	sleep 1
	timeout 60 v4l2-ctl -d "$TDEV" --stream-mmap --stream-count="$4" \
		--stream-to="$TMP/frames.raw" >/dev/null 2>&1
	wait
	read -r got missing < "$TMP/image.log"
	valid=$(python3 "$TOOLS/tensors.py" "$TMP/frames.raw" 2560 "$lines" --all 2>/dev/null |
		grep -c 'output valid')
	rm -f "$TMP/frames.raw" "$TMP/image.log"
	if [ -z "${got:-}" ]; then
		fail "${w}x${h} with the tensor node: no image frames"
	elif [ "$missing" != 0 ]; then
		fail "${w}x${h} with the tensor node: $missing image frames missing"
	elif [ "$valid" -lt $(($4 / 4)) ]; then
		fail "${w}x${h}: output tensors valid in $valid of $4 frames of the tensor node"
	else
		echo "ok:   ${w}x${h} at $got fps with the tensor node, output tensors valid in $valid of $4 frames"
	fi
}

check_argus() {
	local out got

	out=$(timeout 90 gst-launch-1.0 -v nvarguscamerasrc sensor-mode="$1" num-buffers=30 \
		! "video/x-raw(memory:NVMM),width=$2,height=$3,framerate=$4/1" \
		! fakesink silent=false 2>&1)
	got=$(grep -c 'chain.*fakesink' <<<"$out")
	if [ "$got" -lt 30 ]; then
		fail "Argus ${2}x${3} at $4 fps: $got of 30 frames"
		grep -iE 'error|erroneous|fail|not-negotiated' <<<"$out" | head -1 | sed 's/^/      /'
	else
		echo "ok:   Argus ${2}x${3} at $4 fps"
	fi
}

# A marker in the kernel log. Counting lines of the whole log goes wrong
# once the log wraps.
MARK="imx500 capture-check $$"
echo "$MARK" > /dev/kmsg
v4l2-ctl -d "$DEV" --set-ctrl=bypass_mode=0

check_rate    4032 "$H0" default  10   40
if [ -z "$TENSORS" ]; then
	check_rate    4032 "$H0" 13400000 13.4 54
	check_pattern 4032 "$H0" 13400000 80
elif [ -n "$TDEV" ]; then
	check_pattern 4032 "$H0" default 60
	check_node    4032 "$H0" 10 20
	check_auto    4032 "$H0" 10 30
else
	check_pattern 4032 "$H0" default 60
	check_tensors 4032 "$H0" 6
	check_window  4032 "$H0"
	check_auto    4032 "$H0" 10 30
fi
check_lowest  4032 "$H0"
check_rate    2016 "$H1" default  30   120
if [ -z "$TENSORS" ]; then
	check_rate    2016 "$H1" 50000000 50   200
	check_pattern 2016 "$H1" 50000000 300
elif [ -n "$TDEV" ]; then
	check_pattern 2016 "$H1" default 180
	check_node    2016 "$H1" 30 60
	check_auto    2016 "$H1" 30 60
else
	check_pattern 2016 "$H1" default 180
	check_tensors 2016 "$H1" 20
	check_window  2016 "$H1"
	check_auto    2016 "$H1" 30 60
fi
check_lowest  2016 "$H1"
if [ -n "$TDEV" ]; then
	# inference runs in every mode and bounds its frame rate
	check_rate    3840 2160  default  12   36
	check_pattern 3840 2160  default  72
	check_node    3840 2160  12 24
	check_rate    1920 1080  default  36   144
	check_pattern 1920 1080  default  216
	check_node    1920 1080  36 72
elif [ "$H2" != 2160 ]; then
	# tensor rows in the 16:9 modes, on the Nano
	check_rate    3840 "$H2" default  12   36
	check_pattern 3840 "$H2" default  72
	check_tensors 3840 "$H2" 12
	check_rate    1920 "$H3" default  36   144
	check_pattern 1920 "$H3" default  216
	check_tensors 1920 "$H3" 36
else
	check_rate    3840 2160  default  15   45
	check_rate    3840 2160  18700000 18.7 75
	check_pattern 3840 2160  18700000 112
	check_rate    1920 1080  default  60   240
	check_rate    1920 1080  69000000 69   276
	check_pattern 1920 1080  69000000 414
fi
[ -z "$TENSORS" ] || check_reload

if [ -z "$RAW_ONLY" ] && gst-inspect-1.0 nvarguscamerasrc >/dev/null 2>&1; then
	check_argus 0 4032 "$H0" 10
	check_argus 1 2016 "$H1" 30
	[ -n "$TENSORS" ] || check_argus 1 2016 "$H1" 50
	if [ -n "$TDEV" ] || [ "$H2" != 2160 ]; then
		check_argus 2 3840 "$H2" 12
		check_argus 3 1920 "$H3" 36
	else
		check_argus 2 3840 2160 18
		check_argus 3 1920 1080 60
	fi
fi

log=$(dmesg | sed -n "/$MARK/,\$p")
if [ -z "$log" ]; then
	fail "the kernel log wrapped during the test"
else
	errors=$(grep -cE 'corr_err|timed out' <<<"$log")
	[ "$errors" = 0 ] || fail "$errors VI errors in the kernel log"
fi

[ $FAIL = 0 ] && echo "PASS" || echo "FAILED"
exit $FAIL
