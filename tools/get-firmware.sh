#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0
# Copyright (C) 2026 Artur Andrzejczak <andrzejczak.artur@gmail.com>
#
# Download the IMX500 firmware and one network file from Raspberry Pi and
# install them in /lib/firmware.
#
#   sudo tools/get-firmware.sh [NETWORK]
#
# NETWORK is a file name in github.com/raspberrypi/imx500-models. The
# default is imx500_network_ssd_mobilenetv2_fpnlite_320x320_pp.rpk. The
# file becomes imx500_network.rpk. The driver loads that name at probe.
#
# The firmware comes from the newest imx500-firmware package in Raspberry
# Pi's Debian archive and is checked against the SHA-256 in the package
# index. The files are Raspberry Pi's. This repository does not hold them.
set -euo pipefail

NETWORK=${1:-imx500_network_ssd_mobilenetv2_fpnlite_320x320_pp.rpk}
ARCHIVE=https://archive.raspberrypi.com/debian
MODELS=https://github.com/raspberrypi/imx500-models/raw/main
DEST=/lib/firmware

[ "$(id -u)" = 0 ] || { echo "ERROR: run with sudo" >&2; exit 2; }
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
case $NETWORK in
*/*|*[!A-Za-z0-9._+-]*) echo "ERROR: $NETWORK is not a file name" >&2; exit 2 ;;
esac

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

fetch "$TMP/Packages.gz" "$ARCHIVE/dists/trixie/main/binary-arm64/Packages.gz"
read -r file sum < <(zcat "$TMP/Packages.gz" | awk '
	/^Package: /{p = ($2 == "imx500-firmware")}
	p && /^Filename: /{f = $2}
	p && /^SHA256: /{s = $2}
	p && /^$/{exit}
	END{print f, s}')
[ -n "$file" ] && [ -n "$sum" ] || { echo "ERROR: imx500-firmware not in the package index" >&2; exit 1; }

echo "firmware: $(basename "$file")"
fetch "$TMP/fw.deb" "$ARCHIVE/$file"
echo "$sum  $TMP/fw.deb" | sha256sum -c --quiet
dpkg-deb -x "$TMP/fw.deb" "$TMP/fw"
install -m 644 "$TMP/fw/usr/lib/firmware/imx500_loader.fpk" \
	"$TMP/fw/usr/lib/firmware/imx500_firmware.fpk" "$DEST/"

echo "network:  $NETWORK"
fetch "$TMP/$NETWORK" "$MODELS/$NETWORK"
install -m 644 "$TMP/$NETWORK" "$DEST/"
ln -sf "$NETWORK" "$DEST/imx500_network.rpk"

install -D -m 644 "$TMP/fw/usr/share/doc/imx500-firmware/copyright" \
	/usr/share/doc/imx500-firmware/copyright

echo "Installed in $DEST, licence in /usr/share/doc/imx500-firmware/copyright."
if node=$(ls -d /sys/bus/i2c/drivers/imx500/*-001a 2>/dev/null | head -1) && [ -e "$node/network" ]; then
	echo "Load it now with: echo imx500_network.rpk | sudo tee $node/network"
else
	echo "Next: sudo ./install.sh --tensors, then reboot."
fi
