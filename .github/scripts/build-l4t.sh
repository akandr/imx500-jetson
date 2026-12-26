#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0
# Copyright (C) 2026 Artur Andrzejczak <andrzejczak.artur@gmail.com>
#
# Build the driver against the kernel headers of one L4T line, without a
# Jetson.
#
#   .github/scripts/build-l4t.sh <l4t32|l4t35|jetpack6|jetpack7> [workdir]
#
# The headers come as .deb files from NVIDIA's apt repository. The newest
# version in the line is used.
#
# An aarch64 host is required. The header packages carry the kernel's host
# tools (fixdep, modpost) as aarch64 binaries.
#
# The module is a compile check. A module for use is built on the board,
# against the kernel that loads it.
set -uo pipefail

LINE=${1:-}
WORK=${2:-$PWD/.l4t-build}

PKGS="nvidia-l4t-kernel-headers nvidia-l4t-kernel-oot-headers"
case $LINE in
# L4T r32 for the Jetson Nano and r35 for the Xavier NX keep the tegracam
# headers in the kernel header package.
l4t32)		SOC=t210; DIST=r32.7; PKGS="nvidia-l4t-kernel-headers" ;;
l4t35)		SOC=t194; DIST=r35.6; PKGS="nvidia-l4t-kernel-headers" ;;
jetpack6)	SOC=t234; DIST=r36.5 ;;
jetpack7)	SOC=som;  DIST=r39.2 ;;
*)		echo "usage: $0 <l4t32|l4t35|jetpack6|jetpack7> [workdir]" >&2; exit 2 ;;
esac

[ "$(uname -m)" = aarch64 ] || { echo "ERROR: an aarch64 host is required" >&2; exit 2; }
for t in curl dpkg-deb dpkg make gcc modinfo; do
	command -v $t >/dev/null || { echo "ERROR: $t not installed" >&2; exit 2; }
done

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
[ -f "$HERE/driver/Makefile" ] || { echo "ERROR: cannot find driver/ from $HERE" >&2; exit 2; }

BASE=https://repo.download.nvidia.com/jetson/$SOC
SYS=$WORK/sysroot-$LINE
DEBS=$WORK/debs
BUILD=$WORK/build-$LINE
rm -rf "$SYS" "$BUILD"
mkdir -p "$SYS" "$DEBS" "$BUILD"

echo "== $LINE: L4T $DIST from $SOC"
INDEX=$DEBS/Packages-$SOC-$DIST
curl -fsSL --retry 3 -o "$INDEX" "$BASE/dists/$DIST/main/binary-arm64/Packages" \
	|| { echo "ERROR: cannot read the package index for $SOC $DIST" >&2; exit 1; }

versions() { awk -v want="$1" '
	/^Package: /{p = $2}
	$1 == "Version:" && p == want {print $2}
	' "$INDEX"; }

for pkg in $PKGS; do
	# dpkg ordering. A string compare puts 36.5.10 before 36.5.2.
	best=""
	while read -r v; do
		[ -n "$v" ] || continue
		if [ -z "$best" ] || dpkg --compare-versions "$v" gt "$best"; then best=$v; fi
	done < <(versions "$pkg")
	[ -n "$best" ] || { echo "ERROR: $pkg not in $SOC $DIST" >&2; exit 1; }

	read -r fn sha < <(awk -v want="$pkg" -v ver="$best" '
		/^Package: /{p = $2; f = ""; s = ""; v = ""}
		/^Version: /{v = $2}
		/^Filename: /{f = $2}
		/^SHA256: /{s = $2}
		/^$/{if (p == want && v == ver && f != "") {print f, s; exit}}
		END{if (p == want && v == ver && f != "") print f, s}
		' "$INDEX")
	[ -n "$fn" ] || { echo "ERROR: no Filename for $pkg $best" >&2; exit 1; }

	deb=$DEBS/$(basename "$fn")
	echo "   $pkg $best"
	if [ ! -s "$deb" ]; then
		curl -fsSL --retry 3 -o "$deb" "$BASE/$fn" || { echo "ERROR: download failed: $fn" >&2; exit 1; }
	fi
	if [ -n "$sha" ]; then
		echo "$sha  $deb" | sha256sum -c --quiet || { echo "ERROR: checksum mismatch on $deb" >&2; exit 1; }
	fi
	dpkg-deb -x "$deb" "$SYS" || { echo "ERROR: cannot unpack $deb" >&2; exit 1; }
done

HDRS=$(echo "$SYS"/usr/src/linux-headers-*_aarch64)
[ -d "$HDRS" ] || { echo "ERROR: no linux-headers directory in the package" >&2; exit 1; }
KVER=$(basename "$HDRS"); KVER=${KVER#linux-headers-}; KVER=${KVER%-ubuntu*}

# The link holds an absolute path, so it is read against the sysroot.
KDIR=$SYS$(readlink "$SYS/lib/modules/$KVER/build" 2>/dev/null)
[ -f "$KDIR/Makefile" ] || { echo "ERROR: no kernel build tree for $KVER" >&2; exit 1; }
# tegracam headers: nvidia-public on JetPack 7, nvidia-oot on JetPack 6,
# the kernel header package on L4T r32 and r35
NVSRC=""
for d in "$SYS"/usr/src/nvidia/nvidia-public "$SYS"/usr/src/nvidia/nvidia-oot "$HDRS"/nvidia; do
	[ -f "$d/include/media/tegracam_core.h" ] && { NVSRC=$d; break; }
done
[ -n "$NVSRC" ] || { echo "ERROR: no tegracam headers in the packages" >&2; exit 1; }
echo "   kernel $KVER, gcc $(gcc -dumpversion)"

cp -r "$HERE"/driver/. "$BUILD/"

LOG=$BUILD/build.log
echo "== build"
make -C "$BUILD" KVER="$KVER" KDIR="$KDIR" NVSRC="$NVSRC" KBUILD_EXTRA_WARN=1 2>&1 | tee "$LOG"
rc=${PIPESTATUS[0]}
[ "$rc" = 0 ] || { echo "FAIL $LINE: make exited $rc" >&2; exit 1; }
[ -f "$BUILD/imx500.ko" ] || { echo "FAIL $LINE: no module produced" >&2; exit 1; }

# modpost only warns about a symbol the kernel does not export.
if grep -qiE 'undefined|no symbol version' "$LOG"; then
	echo "FAIL $LINE: unresolved symbols against the $DIST headers" >&2
	grep -iE 'undefined|no symbol version' "$LOG" >&2
	exit 1
fi

# NVIDIA's headers produce warnings of their own. Only warnings that name
# a file of this driver count.
ours=$(grep -i 'warning' "$LOG" | grep -E 'imx500\.c|imx500_mode_tbls\.h|conftest\.h' || true)
if [ -n "$ours" ]; then
	echo "FAIL $LINE: the compiler warned about the driver sources" >&2
	printf '%s\n' "$ours" >&2
	exit 1
fi

got=$(modinfo -F vermagic "$BUILD/imx500.ko")
case $got in
"$KVER "*)	echo "PASS $LINE: built for $KVER (vermagic: $got)" ;;
*)		echo "FAIL $LINE: vermagic '$got' does not name $KVER" >&2; exit 1 ;;
esac
