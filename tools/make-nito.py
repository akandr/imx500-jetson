#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
# Copyright (C) 2026 Artur Andrzejczak <andrzejczak.artur@gmail.com>
"""Build an Argus tuning file for the IMX500 on JetPack 7. Runs on the board.

  tools/make-nito.py [-i IN.nito] [-o OUT.nito] [WIDTHxHEIGHT@FPS ...]
  tools/make-nito.py --override FILE.isp
  tools/make-nito.py --info FILE.nito

Argus on JetPack 7 takes the ISP tuning from a NITO file and picks a set in
it by the size and the highest frame rate of the sensor mode. NVIDIA ships
no file for the IMX500. The file for the IMX477, a sensor with the same
pixel array, lists 3840x2160 and 1920x1080 only.

The tool copies the IMX477 file of the board and replaces its mode list with
the modes of the IMX500 driver. Without mode arguments the modes come from
the device tree of the running system. The tuning data is not changed.

With --override the first tuning record is replaced. Argus on JetPack 7
finds a camera_overrides.isp and ignores it while a NITO file is in use.
With NVCAMERA_NITO_PATH=CONFIG it builds the configuration from its generic
tuning and the override file, writes it to a file and stops. That file has
the layout of the data of the first tuning record. The tool takes this dump
with the given override file and puts it into the copy. It restarts
nvargus-daemon twice and needs root and gst-launch-1.0.

File layout, all numbers little endian. The file is a row of records, each
a 16-byte type, a 64-bit length and the content. The first record is a
header and the last one holds the SHA-256 of all bytes before it. A tuning
record holds 48 bytes of identifiers and one inner record with the SHA-256
of its data, the data length and the data. The data of the first tuning
record has the mode count at offset 0x80, followed by 24 bytes for each
mode: width, height, 4, bit depth, frame rate as a 32-bit float, 0. The
list has room for 8 modes. In NVIDIA's files for the IMX219, IMX274 and
IMX477 the bytes up to offset 0x144 are zero and the next data starts there.
"""
import argparse
import glob
import hashlib
import os
import shutil
import struct
import subprocess
import sys
import tempfile

SETTINGS = "/var/nvidia/nvcam/settings/"
DT_MODES = "/sys/firmware/devicetree/base/**/imx500_*@1a/mode[0-9]*"
DROPIN = "/etc/systemd/system/nvargus-daemon.service.d/zz-imx500-dump.conf"
TUNING = bytes.fromhex("e497a7e8")
TRAILER = bytes.fromhex("29960556")
MODE_COUNT = 0x80
MODE_SIZE = 24
MODE_MAX = 8


def records(d):
    """(offset, type, length) of each top-level record."""
    out, off = [], 0
    while off + 24 <= len(d):
        length = struct.unpack_from("<Q", d, off + 16)[0]
        out.append((off, bytes(d[off:off + 4]), length))
        off += 24 + length
    if off != len(d) or len(out) < 3 or out[-1][1] != TRAILER or out[-1][2] != 32:
        sys.exit("not a NITO file of the known layout")
    return out


def tuning(d):
    """(hash offset, data offset, data length) of each tuning record."""
    out = []
    for off, kind, length in records(d)[1:-1]:
        if kind != TUNING:
            sys.exit("unknown record type %s" % kind.hex())
        inner = off + 24 + 48
        size = struct.unpack_from("<Q", d, inner + 24 + 32)[0]
        if inner + 24 + 40 + size != off + 24 + length:
            sys.exit("unexpected tuning record layout")
        out.append((inner + 24, inner + 24 + 40, size))
    return out


def sums_ok(d):
    last = records(d)[-1][0]
    return (all(hashlib.sha256(d[o:o + n]).digest() == d[h:h + 32]
                for h, o, n in tuning(d)) and
            hashlib.sha256(d[:last]).digest() == d[last + 24:last + 56])


def get_modes(d):
    data = tuning(d)[0][1]
    count = struct.unpack_from("<I", d, data + MODE_COUNT)[0]
    return [struct.unpack_from("<4IfI", d, data + MODE_COUNT + 4 + i * MODE_SIZE)
            for i in range(count)]


def set_modes(d, modes):
    data = tuning(d)[0][1]
    old = get_modes(d)
    bits = old[0][3]
    first = data + MODE_COUNT + 4
    if len(modes) > MODE_MAX or any(d[first + len(old) * MODE_SIZE:first + MODE_MAX * MODE_SIZE]):
        sys.exit("no room for %d modes" % len(modes))
    d[first:first + MODE_MAX * MODE_SIZE] = bytes(MODE_MAX * MODE_SIZE)
    struct.pack_into("<I", d, data + MODE_COUNT, len(modes))
    for i, (w, h, fps) in enumerate(modes):
        struct.pack_into("<4IfI", d, data + MODE_COUNT + 4 + i * MODE_SIZE,
                         w, h, 4, bits, fps, 0)
    for h, o, n in tuning(d):
        d[h:h + 32] = hashlib.sha256(bytes(d[o:o + n])).digest()
    last = records(d)[-1][0]
    d[last + 24:last + 56] = hashlib.sha256(bytes(d[:last])).digest()


def restart_argus():
    subprocess.run(["systemctl", "daemon-reload"], check=True)
    subprocess.run(["systemctl", "restart", "nvargus-daemon"], check=True)


def dump_config(override):
    """The configuration Argus builds from its generic tuning and override."""
    installed = SETTINGS + "camera_overrides.isp"
    tmp = tempfile.mkdtemp()
    dump = tmp + "/binary.cfg"
    kept = None
    if os.path.exists(installed):
        kept = tmp + "/camera_overrides.isp"
        shutil.move(installed, kept)
    try:
        shutil.copy(override, installed)
        os.makedirs(os.path.dirname(DROPIN), exist_ok=True)
        with open(DROPIN, "w") as f:
            f.write("[Service]\nEnvironment=NVCAMERA_NITO_PATH=CONFIG\n"
                    "Environment=HOME=/root\n"
                    "Environment=NVCAMERA_NITO_DUMP_PATH=%s\n" % dump)
        restart_argus()
        # Argus writes the dump when a client opens the camera, then fails.
        subprocess.run(["gst-launch-1.0", "-q", "nvarguscamerasrc",
                        "num-buffers=1", "!", "fakesink"], timeout=60,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        if not os.path.exists(dump):
            sys.exit("Argus wrote no configuration, see journalctl -u nvargus-daemon")
        return open(dump, "rb").read()
    finally:
        for f in (DROPIN, installed):
            if os.path.exists(f):
                os.remove(f)
        if kept:
            shutil.move(kept, installed)
        for f in glob.glob(SETTINGS + "nvcam_cache_*.bin"):
            os.remove(f)
        restart_argus()
        shutil.rmtree(tmp)


def set_config(d, cfg):
    data, size = tuning(d)[0][1:]
    if len(cfg) != size:
        sys.exit("the configuration has %d bytes, the tuning record %d" % (len(cfg), size))
    name = bytes(d[data:data + 0x40])
    d[data:data + size] = cfg
    d[data:data + 0x40] = name


def dt_modes():
    """Size and highest frame rate of each mode, in device-tree order."""
    def prop(node, name):
        return int(open(node + "/" + name, "rb").read().rstrip(b"\0"))

    nodes = sorted(glob.glob(DT_MODES, recursive=True))
    # two cameras list the same modes
    nodes = sorted((n for n in nodes if n.startswith(nodes[0].rsplit("/", 1)[0] + "/")),
                   key=lambda n: int(n.rsplit("mode", 1)[1]))
    return [(prop(n, "active_w"), prop(n, "active_h"),
             prop(n, "max_framerate") / 1e6) for n in nodes]


def show(path):
    d = open(path, "rb").read()
    data = tuning(d)[0][1]
    name = d[data:data + 0x40].split(b"\0")[0].decode(errors="replace")
    print("%s: tuning %s, checksums %s" % (path, name, "ok" if sums_ok(d) else "BAD"))
    for w, h, _, bits, fps, _ in get_modes(d):
        print("  %dx%d, %d bit, %g fps" % (w, h, bits, fps))


def main():
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--info", metavar="FILE", help="print the mode list of a file")
    p.add_argument("-i", dest="src", default=SETTINGS + "imx477.nito")
    p.add_argument("-o", dest="dst", default=SETTINGS + "imx500.nito")
    p.add_argument("--override", metavar="FILE.isp",
                   help="build the first tuning record from this override file")
    p.add_argument("modes", nargs="*", metavar="WIDTHxHEIGHT@FPS")
    a = p.parse_args()

    if a.info:
        show(a.info)
        return

    if a.modes:
        modes = []
        for m in a.modes:
            size, fps = m.split("@")
            w, h = size.split("x")
            modes.append((int(w), int(h), float(fps)))
    else:
        modes = dt_modes()
    if not modes:
        sys.exit("no IMX500 modes in the device tree, give them as arguments")

    d = bytearray(open(a.src, "rb").read())
    if not sums_ok(d):
        sys.exit("%s: checksum mismatch" % a.src)
    if a.override:
        set_config(d, dump_config(a.override))
    set_modes(d, modes)
    open(a.dst, "wb").write(d)
    show(a.dst)


if __name__ == "__main__":
    main()
