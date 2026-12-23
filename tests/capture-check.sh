#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0
# Copyright (C) 2026 Artur Andrzejczak <andrzejczak.artur@gmail.com>
#
# Capture test for the IMX500 driver. Run on the board.
#
#   sudo tests/capture-check.sh [/dev/videoN]
#
# For each mode it checks the frame rate, then switches the sensor to its
# solid-colour test pattern over I2C and checks that every pixel of a frame
# arrives with the programmed value at the Bayer position the format names.
# It fails on any VI error in the kernel log.
#
# Needs v4l2-ctl, i2ctransfer and python3 with numpy.
set -uo pipefail

DEV=${1:-/dev/video0}
[ "$(id -u)" = 0 ] || { echo "ERROR: run with sudo" >&2; exit 2; }
for t in v4l2-ctl i2ctransfer python3; do
	command -v $t >/dev/null || { echo "ERROR: $t not installed" >&2; exit 2; }
done

node=$(ls -d /sys/bus/i2c/drivers/imx500/*-001a 2>/dev/null | head -1)
[ -n "$node" ] || { echo "ERROR: imx500 driver not bound" >&2; exit 2; }
BUS=$(basename "$node" | cut -d- -f1)

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
FAIL=0

vi_errors() { dmesg | grep -cE 'corr_err|timed out'; }
reg() { i2ctransfer -f -y "$BUS" "$@"; }
fail() { echo "FAIL: $*"; FAIL=1; }

# check_mode <width> <height> <fps>
check_mode() {
	local w=$1 h=$2 fps=$3 fmt="width=$1,height=$2" out got fourcc

	out=$(timeout 60 v4l2-ctl -d "$DEV" --set-fmt-video="$fmt" \
		--stream-mmap --stream-count=$((fps * 4)) 2>&1)
	got=$(grep -o '[0-9.]* fps' <<<"$out" | tail -1 | cut -d' ' -f1)
	if python3 -c "import sys; sys.exit(abs(float('${got:-0}') / $fps - 1) > 0.02)"; then
		echo "ok:   ${w}x${h} at $got fps"
	else
		fail "${w}x${h}: ${got:-no} fps, expected $fps"
	fi

	# 12-bit values, one for each colour of the Bayer cell
	fourcc=$(v4l2-ctl -d "$DEV" --get-fmt-video | sed -n "s/.*Pixel Format *: '\(....\)'.*/\1/p")
	timeout 60 v4l2-ctl -d "$DEV" --set-fmt-video="$fmt" --stream-mmap \
		--stream-skip=$((fps * 3)) --stream-count=1 \
		--stream-to="$TMP/frame.raw" >/dev/null 2>&1 &
	sleep 1
	reg w4@0x1a 0x06 0x02 0x03 0xfc		# red
	reg w4@0x1a 0x06 0x04 0x02 0xfc		# green in the red row
	reg w4@0x1a 0x06 0x06 0x01 0xfc		# blue
	reg w4@0x1a 0x06 0x08 0x00 0xfc		# green in the blue row
	reg w3@0x1a 0x06 0x01 0x01
	wait

	if python3 - "$TMP/frame.raw" "$w" "$h" "$fourcc" <<'PY'
import sys
import numpy as np

path, w, h, fourcc = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), sys.argv[4]
value = {"R": 255, "g": 191, "B": 127, "G": 63}
order = {"RG10": "RgGB", "GR10": "gRBG", "GB10": "GBRg", "BG10": "BGgR"}[fourcc]
a = np.fromfile(path, dtype="<u2")
if a.size != w * h:
    sys.exit(f"frame holds {a.size} samples, expected {w * h}")
a = a.reshape(h, w) >> 6
for colour, (y, x) in zip(order, ((0, 0), (0, 1), (1, 0), (1, 1))):
    plane = a[y::2, x::2]
    if plane.min() != value[colour] or plane.max() != value[colour]:
        sys.exit(f"position ({y},{x}): {plane.min()} to {plane.max()}, "
                 f"expected {value[colour]}")
PY
	then
		echo "ok:   ${w}x${h} test pattern exact, $fourcc"
	else
		fail "${w}x${h}: test pattern mismatch"
	fi
}

# Argus leaves both set. They stop the VI and pin the frame rate.
v4l2-ctl -d "$DEV" --set-ctrl=bypass_mode=0,override_enable=0

before=$(vi_errors)
check_mode 4032 3040 10
check_mode 2016 1520 30
after=$(vi_errors)
[ "$after" = "$before" ] || fail "$((after - before)) VI errors in the kernel log"

[ $FAIL = 0 ] && echo "PASS" || echo "FAILED"
exit $FAIL
