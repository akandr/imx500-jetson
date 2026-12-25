#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0
# Copyright (C) 2026 Artur Andrzejczak <andrzejczak.artur@gmail.com>
#
# Reload test for the IMX500 driver. Run on the board with no stream open.
#
#   sudo tests/reload-check.sh [--count N] [imx500.ko]
#
# It removes the module and loads it again, three times by default, from
# the installed copy or from the given file. After each load the exposure
# and frame rate controls have to hold their defaults. A stream started
# with override_enable set and no other control has to run at the default
# frame rate. Where a network was loaded before, the test waits for it
# after each load. It fails on a warning or a VI error in the kernel log.
# The copy loaded last stays loaded.
#
# Needs v4l2-ctl and python3.
set -uo pipefail

COUNT=3
[ "${1:-}" = --count ] && { COUNT=$2; shift 2; }
KO=${1:-}
[ "$(id -u)" = 0 ] || { echo "ERROR: run with sudo" >&2; exit 2; }
for t in v4l2-ctl python3; do
	command -v $t >/dev/null || { echo "ERROR: $t not installed" >&2; exit 2; }
done
[ -z "$KO" ] || [ -r "$KO" ] || { echo "ERROR: $KO not found" >&2; exit 2; }

nodes() { ls -d /sys/bus/i2c/drivers/imx500/*-001a 2>/dev/null; }

video_of() {
	local d

	for d in /dev/video*; do
		v4l2-ctl -d "$d" --info 2>/dev/null | grep -q "imx500 $1" || continue
		echo "$d"
		return
	done
}

field() {
	v4l2-ctl -d "$1" -l | sed -n "s/^ *$2 .* $3=\([0-9]*\).*/\1/p"
}

[ -n "$(nodes)" ] || { echo "ERROR: imx500 driver not bound" >&2; exit 2; }
NETWORK=""
for n in $(nodes); do
	[ -z "$(cat "$n/network" 2>/dev/null)" ] || NETWORK=1
done

FAIL=0
fail() { echo "FAIL: $*"; FAIL=1; }
START=$(date +%s)

check_node() {
	local name=${1##*/} dev def got c

	dev=$(video_of "$name")
	[ -n "$dev" ] || { fail "$name: no video device"; return; }
	for c in exposure frame_rate; do
		def=$(field "$dev" $c default)
		got=$(field "$dev" $c value)
		[ -n "$def" ] && [ "$got" = "$def" ] ||
			fail "$name: $c is $got after the load, default $def"
	done
	def=$(field "$dev" frame_rate default)
	v4l2-ctl -d "$dev" --set-ctrl=override_enable=1
	got=$(timeout 20 v4l2-ctl -d "$dev" --stream-mmap --stream-count=25 --verbose 2>&1 |
		python3 -c '
import re, statistics, sys
ts = [float(x) for x in re.findall(r"ts:\s*([0-9.]+)", sys.stdin.read())]
if len(ts) > 2:
    print("%.3f" % (1 / statistics.median(b - a for a, b in zip(ts, ts[1:]))))')
	v4l2-ctl -d "$dev" --set-ctrl=override_enable=0
	if [ -z "$got" ]; then
		fail "$name: no frames"
	elif ! python3 -c "import sys; sys.exit(abs($got * 1e6 / ${def:-1} - 1) > 0.02)"; then
		fail "$name: $got fps with override_enable set, default $((${def:-0} / 1000000))"
	else
		echo "ok:   $name at $got fps with override_enable set"
	fi
}

for i in $(seq 1 "$COUNT"); do
	rmmod imx500 2>/dev/null ||
		{ echo "ERROR: the module is in use" >&2; exit 2; }
	sleep 1
	if [ -n "$KO" ]; then insmod "$KO"; else modprobe imx500; fi ||
		{ echo "ERROR: the module does not load" >&2; exit 2; }
	for _ in $(seq 1 30); do
		[ -n "$(nodes)" ] && [ -n "$(video_of "$(basename "$(nodes | head -1)")")" ] && break
		sleep 1
	done
	if [ -n "$NETWORK" ]; then
		for n in $(nodes); do
			for _ in $(seq 1 600); do
				[ -n "$(cat "$n/network" 2>/dev/null)" ] && break
				sleep 1
			done
			[ -n "$(cat "$n/network" 2>/dev/null)" ] ||
				fail "${n##*/}: no network after load $i"
		done
	fi
	[ -n "$(nodes)" ] || { fail "load $i: the driver did not bind"; continue; }
	echo "load $i"
	for n in $(nodes); do
		check_node "$n"
	done
done

errors=$(journalctl -k --since "@$START" --no-pager 2>/dev/null |
	 grep -c 'WARNING:\|BUG:\|Oops\|corr_err')
[ "$errors" = 0 ] || fail "$errors warning or VI error lines in the kernel log"

[ $FAIL = 0 ] && echo PASS || echo FAILED
exit $FAIL
