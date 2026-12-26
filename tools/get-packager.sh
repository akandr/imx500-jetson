#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0
# Copyright (C) 2026 Artur Andrzejczak <andrzejczak.artur@gmail.com>
#
# Download Raspberry Pi's imx500-tools package and unpack it in DIR. The
# package holds imx500-package, the program that makes a network file
# from the output of Sony's imxconv converter.
#
#   tools/get-packager.sh DIR
#   DIR/usr/bin/imx500-package -i packerOut.zip -o OUT
#
# The package is built for arm64. imx500-package needs Java 17 or newer,
# jq, bc, zip and unzip. The package comes from Raspberry Pi's Debian
# archive and is checked against the SHA-256 in the package index.
set -euo pipefail

[ $# = 1 ] || { echo "usage: $0 DIR" >&2; exit 2; }
DIR=$1
ARCHIVE=https://archive.raspberrypi.com/debian

for t in dpkg-deb sha256sum zcat; do
	command -v $t >/dev/null || { echo "ERROR: $t not installed" >&2; exit 2; }
done
# fetch <file> <url>
if command -v curl >/dev/null; then
	fetch() { curl -fsSL --retry 3 -o "$1" "$2"; }
elif command -v wget >/dev/null; then
	fetch() { wget -q --tries=3 -O "$1" "$2"; }
else
	echo "ERROR: neither curl nor wget is installed" >&2
	exit 2
fi

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

fetch "$TMP/Packages.gz" "$ARCHIVE/dists/trixie/main/binary-arm64/Packages.gz"
read -r file sum < <(zcat "$TMP/Packages.gz" | awk '
	/^Package: /{p = ($2 == "imx500-tools")}
	p && /^Filename: /{f = $2}
	p && /^SHA256: /{s = $2}
	p && /^$/{exit}
	END{print f, s}')
[ -n "$file" ] && [ -n "$sum" ] || { echo "ERROR: imx500-tools not in the package index" >&2; exit 1; }

echo "package: $(basename "$file")"
fetch "$TMP/tools.deb" "$ARCHIVE/$file"
echo "$sum  $TMP/tools.deb" | sha256sum -c --quiet
mkdir -p "$DIR"
dpkg-deb -x "$TMP/tools.deb" "$DIR"

echo "Unpacked in $DIR, licence in $DIR/usr/share/doc/imx500-tools/copyright."
for t in java jq bc zip unzip; do
	command -v $t >/dev/null || echo "missing for imx500-package: $t"
done
