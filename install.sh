#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0
# Copyright (C) 2026 Artur Andrzejczak <andrzejczak.artur@gmail.com>
#
# Installer for the IMX500 driver on a Jetson Orin Nano/NX devkit with
# JetPack 6 or 7, a Jetson Xavier NX devkit with L4T r35 or a Jetson Nano
# 2GB devkit with L4T r32. Run on the board, then reboot.
#
#   sudo ./install.sh [--cam1 | --dual] [--tensors | --tensor-node] [--dkms]
#                     [--slow-i2c]
#   sudo ./install.sh --uninstall
#
# The camera is expected in CAM0, or in CAM1 with --cam1. --dual is for a
# camera in each connector and was not run on hardware. With --tensors
# every frame carries the output of the network in the sensor in rows
# after the image. With --tensor-node the output arrives on a second
# video node and the image modes keep their size. Both need the firmware
# files, see the README. With
# --dkms the module is built by DKMS and built again for a new kernel.
# The I2C bus of the camera connectors is set to 1 MHz. --slow-i2c keeps
# the speed of the board.
#
# The Nano has one camera connector and takes --tensors, --dkms and
# --slow-i2c.
#
# The Xavier NX takes every option.
#
# Builds the module, merges the overlay onto a copy of the booted device
# tree and points the default extlinux entry at that copy. The stock tree
# and a backup of extlinux.conf stay in place. On JetPack 7 it also writes
# an Argus tuning file and points nvargus-daemon at it. A service builds
# the tuning from isp/imx500.isp at the next boot, when the camera answers.
# On older releases isp/imx500.isp becomes the override file of Argus.
# --stock-tuning leaves the tuning of NVIDIA in place.
set -euo pipefail
cd "$(dirname "$0")"

[ "$(id -u)" = 0 ] || { echo "ERROR: run with sudo" >&2; exit 1; }

UNINSTALL=""
OWN_TUNING=1
TENSORS=""
CAM=""
DKMS=""
FAST_I2C=1
for arg in "$@"; do
	case "$arg" in
	--stock-tuning)	OWN_TUNING="" ;;
	--uninstall)	UNINSTALL=1 ;;
	--tensors)	TENSORS=rows ;;
	--tensor-node)	TENSORS=node ;;
	--cam1)		CAM=cam1- ;;
	--dual)		CAM=dual- ;;
	--dkms)		DKMS=1 ;;
	--fast-i2c)	;;
	--slow-i2c)	FAST_I2C="" ;;
	*)		echo "usage: $0 [--cam1 | --dual] [--tensors | --tensor-node] [--dkms] [--slow-i2c] [--stock-tuning] | --uninstall" >&2; exit 2 ;;
	esac
done

echo "== detect board =="
model=$(tr -d '\0' < /proc/device-tree/model 2>/dev/null || true)
compat=$(tr -d '\0' < /proc/device-tree/compatible 2>/dev/null || true)
echo "board: $model"

EXT=/boot/extlinux/extlinux.conf
EXT_BACKUP=$EXT.before-imx500
OV=/boot/kernel-imx500-merged.dtb
PRISTINE=/boot/kernel-imx500-base.dtb
BASE_SRC=/boot/kernel-imx500-base.src
NITO_DIR=/var/nvidia/nvcam/settings
NITO=$NITO_DIR/imx500.nito
NITO_CONF=/etc/systemd/system/nvargus-daemon.service.d/imx500-nito.conf
TUNING_LIB=/usr/local/lib/imx500
TUNING_UNIT=/etc/systemd/system/imx500-tuning.service
[ -r "$EXT" ] || { echo "ERROR: $EXT not found; this installer selects the DTB through it" >&2; exit 1; }
# Only the entry DEFAULT names is read and edited. Without DEFAULT that is
# the first LABEL.
LABEL=$(awk '$1 == "DEFAULT" { print $2; exit }' "$EXT")
entry_awk='
	function indent(s) { match(s, /^[ \t]*/); return substr(s, 1, RLENGTH) }
	function pick(line,   lbl) {
		lbl = line; sub(/^[ \t]*LABEL[ \t]+/, "", lbl); sub(/[ \t].*$/, "", lbl)
		if (want != "") return (lbl == want)
		if (seen) return 0
		seen = 1; return 1
	}'
BOOT_DTB=$(awk -v want="$LABEL" -v ov="$OV" "$entry_awk"'
	{
		if ($0 ~ /^[ \t]*LABEL[ \t]/) inblk = pick($0)
		if (inblk && $0 ~ /^[ \t]*FDT[ \t]/) {
			p = $0; sub(/^[ \t]*FDT[ \t]+/, "", p); sub(/[ \t]+$/, "", p)
			if (p != ov) { print p; exit }
		}
	}' "$EXT")

case "$compat" in
	*p3767*)
		BOARD=orin
		DTS=dt/orin/tegra234-p3767-imx500-${CAM}overlay.dts
		# parent of the mux that leads to both camera connectors
		I2C_BUS=cam_i2c
		DTS_TENSORS=dt/orin/tegra234-p3767-imx500-tensors-overlay.dts
		[ "$CAM" != dual- ] || DTS_TENSORS=dt/orin/tegra234-p3767-imx500-dual-tensors-overlay.dts
		if [ "$TENSORS" = node ]; then
			[ "$CAM" != dual- ] || { echo "ERROR: --tensor-node is for one camera" >&2; exit 2; }
			DTS_TENSORS=dt/orin/tegra234-p3767-imx500-${CAM}tensor-node-overlay.dts
		fi
		# Without an FDT line the board boots the tree it was flashed
		# with. Flashing leaves a copy in /boot/dtb. Boards set up another
		# way fall back to the running tree.
		flashed=(/boot/dtb/kernel_*.dtb)
		if [ -n "$BOOT_DTB" ]; then
			BASE=$BOOT_DTB
		elif [ ${#flashed[@]} -eq 1 ] && [ -e "${flashed[0]}" ]; then
			BASE=${flashed[0]}
		else
			BASE=/sys/firmware/fdt
		fi
		grep -qE "^# R(36|39) " /etc/nv_tegra_release || { echo "ERROR: JetPack 6 or 7 (L4T r36 or r39) expected" >&2; exit 1; }
		;;
	*p3668*)
		BOARD=xavier
		DTS=dt/xavier/tegra194-p3668-imx500-${CAM}overlay.dts
		DTS_TENSORS=dt/xavier/tegra194-p3668-imx500-tensors-overlay.dts
		[ "$CAM" != dual- ] || DTS_TENSORS=dt/xavier/tegra194-p3668-imx500-dual-tensors-overlay.dts
		if [ "$TENSORS" = node ]; then
			[ "$CAM" != dual- ] || { echo "ERROR: --tensor-node is for one camera" >&2; exit 2; }
			DTS_TENSORS=dt/xavier/tegra194-p3668-imx500-${CAM}tensor-node-overlay.dts
		fi
		I2C_BUS=cam_i2c
		# The FDT line may name a tree with the overlay of another
		# camera. The copy left by flashing is the stock tree of the
		# module the board reports.
		sku=$(printf '%s' "$compat" | grep -o 'p3668-[0-9]*' | head -1 || true)
		flashed=(/boot/dtb/kernel_tegra194-"${sku:-p3668}"-*.dtb)
		if [ -e "${flashed[0]}" ]; then
			BASE=${flashed[0]}
		elif [ -n "$BOOT_DTB" ]; then
			BASE=$BOOT_DTB
		else
			BASE=/sys/firmware/fdt
		fi
		grep -q "^# R35 " /etc/nv_tegra_release || { echo "ERROR: L4T r35 expected on the Xavier NX" >&2; exit 1; }
		;;
	*p3448-0003*)
		BOARD=nano
		[ -z "$CAM" ] || { echo "ERROR: the Nano 2GB has one camera connector" >&2; exit 2; }
		[ "$TENSORS" != node ] || { echo "ERROR: the VI of the Nano does not capture virtual channel 1, use --tensors" >&2; exit 2; }
		DTS=dt/nano/tegra210-p3448-imx500-overlay.dts
		DTS_TENSORS=dt/nano/tegra210-p3448-imx500-tensors-overlay.dts
		I2C_BUS=i2c7
		# The FDT line may name a tree with the overlay of another
		# camera. The copy left by flashing is the stock tree.
		flashed=(/boot/dtb/kernel_*.dtb)
		if [ ${#flashed[@]} -eq 1 ] && [ -e "${flashed[0]}" ]; then
			BASE=${flashed[0]}
		elif [ -n "$BOOT_DTB" ]; then
			BASE=$BOOT_DTB
		else
			BASE=/sys/firmware/fdt
		fi
		grep -q "^# R32 " /etc/nv_tegra_release || { echo "ERROR: L4T r32 expected on the Nano" >&2; exit 1; }
		;;
	*)
		echo "ERROR: unsupported board (compatible: $compat)" >&2; exit 1 ;;
esac
echo "board type: $BOARD"

KVER=$(uname -r)

DKMS_PKG=imx500-jetson/$(sed -n 's/^PACKAGE_VERSION="\(.*\)"/\1/p' driver/dkms.conf)
DKMS_SRC=/usr/src/${DKMS_PKG/\//-}
dkms_remove() {
	command -v dkms >/dev/null || return 0
	# every registered version, an earlier install may carry another one
	local v
	for v in $(dkms status 2>/dev/null | sed -n 's|^imx500-jetson[,/] *\([^,: ]*\).*|\1|p' | sort -u); do
		dkms remove "imx500-jetson/$v" --all >/dev/null 2>&1 || true
		rm -rf "/usr/src/imx500-jetson-$v"
	done
	rm -rf "$DKMS_SRC"
}

if [ -n "$UNINSTALL" ]; then
	echo "== uninstall =="
	# Installs before the Nano port named the backup extlinux.conf.orig.
	[ -e "$EXT_BACKUP" ] || EXT_BACKUP=$EXT.orig
	if [ -e "$EXT_BACKUP" ]; then
		cp "$EXT_BACKUP" "$EXT"
		echo "restored $EXT from the backup taken at install"
	else
		echo "no $EXT_BACKUP backup: leaving $EXT alone"
		echo "  check its FDT line by hand if it names $OV"
	fi
	dkms_remove
	rm -f "/lib/modules/$KVER/updates/imx500.ko" "$OV" "$PRISTINE" "$BASE_SRC"
	depmod -a "$KVER"
	rmmod imx500 2>/dev/null || true
	echo "removed the module and the files under /boot"
	if [ -e "$NITO_CONF" ]; then
		systemctl disable imx500-tuning.service 2>/dev/null || true
		rm -f "$NITO_CONF" "$NITO" "$NITO.pending" "$TUNING_UNIT"
		rm -f "$TUNING_LIB/make-nito.py" "$TUNING_LIB/imx500.isp"
		rmdir --ignore-fail-on-non-empty "$TUNING_LIB" 2>/dev/null || true
		rmdir --ignore-fail-on-non-empty "$(dirname "$NITO_CONF")"
		systemctl daemon-reload
		echo "removed the Argus tuning file and the nvargus-daemon drop-in"
	fi
	if cmp -s isp/imx500.isp "$NITO_DIR/camera_overrides.isp"; then
		rm -f "$NITO_DIR/camera_overrides.isp" "$NITO_DIR"/nvcam_cache_*.bin
		echo "removed the Argus override file"
	fi
	echo
	echo "Uninstalled. Reboot to go back to the stock device tree."
	exit 0
fi

APT_UPDATED=""
apt_install() {
	[ -n "$APT_UPDATED" ] || { apt-get update || true; APT_UPDATED=1; }
	apt-get install -y "$@"
}
command -v dtc >/dev/null || apt_install device-tree-compiler
command -v fdtoverlay >/dev/null || { echo "ERROR: fdtoverlay missing (device-tree-compiler too old)" >&2; exit 1; }
if [ ! -e "/lib/modules/$KVER/build" ] && ! ls -d /usr/src/linux-headers-"$KVER"-ubuntu*_aarch64 >/dev/null 2>&1; then
	apt_install nvidia-l4t-kernel-headers
fi
# tegracam headers: nvidia-public on JetPack 7, nvidia-oot on JetPack 6,
# the kernel header package on L4T r32 and r35
oot_headers() { [ -d /usr/src/nvidia/nvidia-public ] || [ -d /usr/src/nvidia/nvidia-oot ]; }
if [ "$BOARD" = orin ] && ! oot_headers; then
	apt_install nvidia-l4t-kernel-oot-headers
	oot_headers || { echo "ERROR: no tegracam headers under /usr/src/nvidia (nvidia-l4t-kernel-oot-headers)" >&2; exit 1; }
fi
command -v v4l2-ctl >/dev/null || apt_install v4l-utils

echo "== build kernel module =="
make -C driver

echo "== build & install device tree =="

if [ -r "$BASE_SRC" ]; then
	recorded=$(cat "$BASE_SRC")
	[ -e "$recorded" ] && BASE=$recorded
fi
# Never merge onto a tree that already carries the overlay. A stock live
# tree is saved as a snapshot, and later installs merge onto the snapshot.
MARK="sony,imx500"
snapshot=1
if [ -n "$BASE" ] && [ -e "$BASE" ] && [ "$BASE" != /sys/firmware/fdt ]; then
	:
elif [ "$BASE" = /sys/firmware/fdt ] && ! grep -aqF "$MARK" "$BASE"; then
	echo "the running device tree is stock, saving a new snapshot of it"
elif [ -e "$PRISTINE" ]; then
	echo "using the snapshot saved by an earlier install"
	BASE=$PRISTINE
	snapshot=""
fi
[ -n "$BASE" ] && [ -e "$BASE" ] || { echo "ERROR: base DTB not found" >&2; exit 1; }
if grep -aqF "$MARK" "$BASE"; then
	echo "ERROR: $BASE already carries the IMX500 overlay" >&2
	echo "  run sudo ./install.sh --uninstall, reboot, then install again" >&2
	exit 1
fi
if [ -n "$snapshot" ]; then
	cp "$BASE" "$PRISTINE"
	[ "$BASE" = /sys/firmware/fdt ] || printf '%s\n' "$BASE" > "$BASE_SRC"
fi
DTBO=$(mktemp --suffix=.dtbo)
DTBO_TENSORS=$(mktemp --suffix=.dtbo)
trap 'rm -f "$DTBO" "$DTBO_TENSORS"' EXIT
# dtc warns about the graph of an overlay fragment. This is expected.
dtc -@ -I dts -O dtb -o "$DTBO" "$DTS"
if [ -n "$TENSORS" ]; then
	dtc -@ -I dts -O dtb -o "$DTBO_TENSORS" "$DTS_TENSORS"
	fdtoverlay -i "$BASE" -o "$OV" "$DTBO" "$DTBO_TENSORS"
else
	fdtoverlay -i "$BASE" -o "$OV" "$DTBO"
fi
[ -z "$FAST_I2C" ] ||
	fdtput -t i "$OV" "$(fdtget -t s "$OV" /__symbols__ "$I2C_BUS")" clock-frequency 1000000

echo "== install kernel module =="
dkms_remove
if [ -n "$DKMS" ]; then
	command -v dkms >/dev/null || apt_install dkms
	# DKMS keeps a module it finds in updates and puts it back later
	rm -f "/lib/modules/$KVER/updates/imx500.ko"
	mkdir -p "$DKMS_SRC"
	cp -r driver/imx500.c driver/*.h driver/Makefile driver/dkms.conf \
		driver/compat "$DKMS_SRC"
	dkms add "$DKMS_PKG"
	dkms install "$DKMS_PKG" -k "$KVER"
else
	make -C driver install
fi

echo "== select the merged device tree =="
# Back up extlinux.conf unless its default entry already names the merged
# tree.
named=$(awk -v want="$LABEL" -v ov="$OV" "$entry_awk"'
	{
		if ($0 ~ /^[ \t]*LABEL[ \t]/) inblk = pick($0)
		if (inblk && $0 ~ /^[ \t]*FDT[ \t]/) {
			p = $0; sub(/^[ \t]*FDT[ \t]+/, "", p); sub(/[ \t]+$/, "", p)
			if (p == ov) { print 1; exit }
		}
	}' "$EXT")
[ -n "$named" ] || cp "$EXT" "$EXT_BACKUP"
# Leave exactly one FDT line in the default entry.
awk -v ov="$OV" -v want="$LABEL" "$entry_awk"'
	function flush(   k) {
		if (!n) return
		for (k = 1; k <= n; k++) {
			print buf[k]
			if (k == at) { print pad "FDT " ov; done = 1 }
		}
		n = 0; at = 0
	}
	{
		line = $0
		if (line ~ /^[ \t]*LABEL[ \t]/) {
			flush()
			inblk = pick(line)
			if (!inblk) { print line; next }
			buf[++n] = line; next
		}
		if (!inblk) { print line; next }
		if (line ~ /^[ \t]*FDT[ \t]/) next
		buf[++n] = line
		if (line ~ /^[ \t]*INITRD[ \t]/) { at = n; pad = indent(line) }
		else if (!at && line ~ /^[ \t]*LINUX[ \t]/) { at = n; pad = indent(line) }
	}
	END { flush(); exit(done ? 0 : 1) }
' "$EXT" > "$EXT.new" || { rm -f "$EXT.new"; echo "ERROR: boot entry ${LABEL:-(first)} in $EXT has no LINUX or INITRD line to attach $OV to" >&2; exit 1; }
cat "$EXT.new" > "$EXT"
rm -f "$EXT.new"
grep -qF "$OV" "$EXT" || { echo "ERROR: could not add FDT entry to $EXT" >&2; exit 1; }

# Argus on JetPack 7 picks the ISP tuning by the size and the highest frame
# rate of each mode. The variable applies to every camera Argus opens.
if grep -q "^# R39 " /etc/nv_tegra_release; then
	echo "== Argus tuning file =="
	if [ -r "$NITO_DIR/imx477.nito" ]; then
		SENSOR=$(fdtget -t s "$OV" /__symbols__ imx500_cam)
		modes=()
		for m in $(fdtget -l "$OV" "$SENSOR" | grep '^mode[0-9]' | sort -V); do
			w=$(fdtget -t s "$OV" "$SENSOR/$m" active_w)
			h=$(fdtget -t s "$OV" "$SENSOR/$m" active_h)
			fps=$(fdtget -t s "$OV" "$SENSOR/$m" max_framerate)
			modes+=("${w}x${h}@$(awk "BEGIN { print $fps / 1000000 }")")
		done
		[ ${#modes[@]} -gt 0 ] || { echo "ERROR: no modes under $SENSOR in $OV" >&2; exit 1; }
		python3 tools/make-nito.py -o "$NITO" "${modes[@]}"
		mkdir -p "$(dirname "$NITO_CONF")"
		printf '[Service]\nEnvironment=NVCAMERA_NITO_PATH=%s\n' "$NITO" > "$NITO_CONF"
		rm -f "$NITO.pending"
		if [ -n "$OWN_TUNING" ] && command -v gst-launch-1.0 >/dev/null; then
			# Argus builds the tuning only with the camera open, so
			# this runs once after the reboot.
			install -D -m 755 tools/make-nito.py "$TUNING_LIB/make-nito.py"
			install -m 644 isp/imx500.isp "$TUNING_LIB/imx500.isp"
			cat > "$TUNING_UNIT" <<-EOF
			[Unit]
			Description=Argus tuning for the IMX500 from isp/imx500.isp
			After=nvargus-daemon.service
			ConditionPathExists=$NITO.pending

			[Service]
			Type=oneshot
			ExecStartPre=/bin/sh -c 'for i in \$\$(seq 90); do [ -e /dev/video0 ] && exit 0; sleep 2; done; exit 1'
			ExecStart=/usr/bin/python3 $TUNING_LIB/make-nito.py --override $TUNING_LIB/imx500.isp
			ExecStartPost=/bin/rm -f $NITO.pending

			[Install]
			WantedBy=multi-user.target
			EOF
			touch "$NITO.pending"
			systemctl enable imx500-tuning.service >/dev/null 2>&1
			echo "the tuning from isp/imx500.isp is built at the next boot"
		else
			systemctl disable imx500-tuning.service 2>/dev/null || true
			rm -f "$TUNING_UNIT"
		fi
		systemctl daemon-reload
		if [ -e "$NITO_DIR/camera_overrides.isp" ]; then
			echo "NOTE: $NITO_DIR/camera_overrides.isp is applied to every sensor."
			echo "  Argus does not start with one written for another sensor."
		fi
	else
		echo "no $NITO_DIR/imx477.nito, skipping (Argus is not installed)"
	fi
fi

# Before JetPack 7 Argus reads the override file directly.
if ! grep -q "^# R39 " /etc/nv_tegra_release && [ -d "$NITO_DIR" ]; then
	OVR=$NITO_DIR/camera_overrides.isp
	if [ -z "$OWN_TUNING" ]; then
		! cmp -s isp/imx500.isp "$OVR" || rm -f "$OVR" "$NITO_DIR"/nvcam_cache_*.bin
	elif [ -e "$OVR" ] && ! cmp -s isp/imx500.isp "$OVR"; then
		echo "NOTE: keeping $OVR, it is not isp/imx500.isp."
		echo "  Argus does not start with one written for another sensor."
	else
		install -m 664 isp/imx500.isp "$OVR"
		rm -f "$NITO_DIR"/nvcam_cache_*.bin
		echo "installed isp/imx500.isp as the Argus override file"
	fi
fi

echo
height=1520
[ "$TENSORS" != rows ] || height=1776
[ "$TENSORS" != rows ] || [ "$BOARD" != nano ] || height=2304
if [ -n "$TENSORS" ]; then
	for f in imx500_loader.fpk imx500_firmware.fpk imx500_network.rpk; do
		[ -e "/lib/firmware/$f" ] ||
			echo "WARNING: /lib/firmware/$f is missing, see the README"
	done
fi
echo "Installed ($BOARD). Reboot, then test with:"
echo "  v4l2-ctl -d /dev/video0 --set-fmt-video=width=2016,height=$height,pixelformat=RG10 \\"
echo "    --stream-mmap --stream-count=30"
echo "To uninstall:"
echo "  sudo ./install.sh --uninstall && sudo reboot"
