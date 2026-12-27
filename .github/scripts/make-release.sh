#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0
# Copyright (C) 2026 Artur Andrzejczak <andrzejczak.artur@gmail.com>
#
# Build the files of a release: the source tarball, one module for each
# L4T line, the compiled overlays, a manifest and checksums.
#
#   .github/scripts/make-release.sh <tag> [outdir]
#
# The tag is v<version>, with the version of driver/dkms.conf. The modules
# are built against the newest kernel headers of each line. A module loads
# on a kernel with the same vermagic only, and the manifest lists it.
set -uo pipefail

TAG=${1:-}
[ -n "$TAG" ] || { echo "usage: $0 <tag> [outdir]" >&2; exit 2; }
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
OUT=${2:-$HERE/.release/$TAG}
WORK=${WORK:-$HERE/.l4t-build}
LINES_L4T=${LINES_L4T:-l4t32 l4t35 jetpack6 jetpack7}

ver=$(sed -n 's/^PACKAGE_VERSION="\(.*\)"/\1/p' "$HERE/driver/dkms.conf")
[ "$TAG" = "v$ver" ] || { echo "ERROR: tag $TAG, driver/dkms.conf has $ver" >&2; exit 1; }
grep -q "^MODULE_VERSION(\"$ver\");" "$HERE/driver/imx500.c" \
	|| { echo "ERROR: MODULE_VERSION in driver/imx500.c is not $ver" >&2; exit 1; }
for t in git dtc sha256sum modinfo tar; do
	command -v $t >/dev/null || { echo "ERROR: $t not installed" >&2; exit 2; }
done

[ -z "$(git -C "$HERE" status --porcelain)" ] \
	|| { echo "ERROR: the working tree has changes that are not committed" >&2; exit 1; }

NAME=imx500-jetson-$TAG
rm -rf "$OUT"
mkdir -p "$OUT"

echo "== source"
git -C "$HERE" archive --format=tar.gz --prefix="$NAME/" -o "$OUT/$NAME.tar.gz" HEAD || exit 1

echo "== overlays"
DTBO=$(mktemp -d)
mkdir "$DTBO/$NAME-overlays"
for dts in "$HERE"/dt/*/*.dts; do
	board=$(basename "$(dirname "$dts")")
	mkdir -p "$DTBO/$NAME-overlays/$board"
	dtc -@ -I dts -O dtb -o "$DTBO/$NAME-overlays/$board/$(basename "${dts%.dts}").dtbo" "$dts" 2>/dev/null \
		|| { echo "ERROR: $dts does not compile" >&2; exit 1; }
done
tar -C "$DTBO" --sort=name --owner=0 --group=0 --numeric-owner \
	-czf "$OUT/$NAME-overlays.tar.gz" "$NAME-overlays" || exit 1
rm -rf "$DTBO"

echo "== modules"
{
	echo "imx500-jetson $TAG, commit $(git -C "$HERE" rev-parse --short HEAD)"
	echo
	echo "A module loads on a kernel with the same vermagic only:"
	echo "  modinfo -F vermagic <file>"
	echo "On any other kernel install.sh builds the module on the board."
	echo
} > "$OUT/manifest.txt"
for line in $LINES_L4T; do
	"$HERE/.github/scripts/build-l4t.sh" "$line" "$WORK" > "$WORK-$line.log" 2>&1 \
		|| { tail -5 "$WORK-$line.log" >&2; echo "ERROR: $line does not build" >&2; exit 1; }
	ko=$WORK/build-$line/imx500.ko
	vermagic=$(modinfo -F vermagic "$ko")
	kver=${vermagic%% *}
	cp "$ko" "$OUT/imx500-$kver.ko" || exit 1
	printf '%-24s %s\n' "imx500-$kver.ko" "$vermagic" >> "$OUT/manifest.txt"
	echo "   imx500-$kver.ko"
done

( cd "$OUT" && sha256sum -- * > SHA256SUMS ) || exit 1
echo "== $OUT"
ls -l "$OUT" | awk 'NR > 1 {printf "   %9d %s\n", $5, $9}'
