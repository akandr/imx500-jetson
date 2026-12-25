#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
# Copyright (C) 2026 Artur Andrzejczak <andrzejczak.artur@gmail.com>
"""Print or set the input conversion of a network file.

  tools/netinput.py FILE.rpk
  tools/netinput.py FILE.rpk OUT.rpk --step STEP [--mean R,G,B] [--std R,G,B]

A network file ends with a cpio archive. Its member imx500_regs is a list
of registers the driver writes when it loads the network. Twelve of them
are a 3x4 matrix the sensor applies to the 8-bit pixel before the network:
three gains and an offset for each input channel. A gain is a 12-bit
two's complement number in units of 1/1024. An offset is a 13-bit two's
complement number in units of 1/16. Three more registers clip the result.

The second form writes a copy whose network receives
(pixel / 255 - mean) / std in steps of STEP, the quantisation step of the
input tensor. tools/tensors.py prints the step of a loaded network. The
default mean and standard deviation are the ImageNet values. The copy of
the matrix in network_info.txt is changed with it.

Checked on the sensor with a still image: gains from 0.25 to 1.5 and
offsets from -135 to 100.
"""
import argparse
import struct
import sys

MATRIX = 0xd76c
CLIP = (0xd784, 0xd788, 0xd78c)
GAIN_UNIT, OFFSET_UNIT = 1024, 16
GAIN_LIMIT, OFFSET_LIMIT = 2, 256
IMAGENET_MEAN, IMAGENET_STD = (0.485, 0.456, 0.406), (0.229, 0.224, 0.225)
RECORD = struct.Struct("<HBI")


def members(data):
    """Name, offset and size of every member of the cpio archive."""
    off = data.find(b"070701")
    while off >= 0 and data[off:off + 6] == b"070701":
        field = [int(data[off + 6 + 8 * i:off + 14 + 8 * i], 16) for i in range(13)]
        name = data[off + 110:off + 110 + field[11] - 1].decode(errors="replace")
        start = (off + 110 + field[11] + 3) & ~3
        if name == "TRAILER!!!":
            return
        yield name, start, field[6]
        off = (start + field[6] + 3) & ~3


def signed(value, bits):
    return value - (1 << bits) if value & (1 << (bits - 1)) else value


class Network:
    def __init__(self, path):
        self.data = bytearray(open(path, "rb").read())
        self.files = {name: (start, size) for name, start, size in members(self.data)}
        if "imx500_regs" not in self.files:
            sys.exit("%s: no register list" % path)
        start, size = self.files["imx500_regs"]
        self.regs = {}
        for pos in range(start, start + size - RECORD.size + 1, RECORD.size):
            addr, _, value = RECORD.unpack_from(self.data, pos)
            self.regs[addr] = (pos, value)
        if any(MATRIX + 2 * i not in self.regs for i in range(12)):
            sys.exit("%s: the register list has no input matrix" % path)

    def info(self, key):
        start, size = self.files.get("network_info.txt", (0, 0))
        for line in self.data[start:start + size].decode(errors="replace").splitlines():
            if line.startswith(key + "="):
                return line.split("=", 1)[1].strip()
        return "?"

    def matrix(self):
        rows = []
        for r in range(3):
            v = [self.regs[MATRIX + 2 * (4 * r + c)][1] for c in range(4)]
            rows.append([signed(x & 0xfff, 12) / GAIN_UNIT for x in v[:3]]
                        + [signed(v[3], 13) / OFFSET_UNIT])
        return rows

    def set(self, row, col, value):
        index = 4 * row + col
        pos, _ = self.regs[MATRIX + 2 * index]
        struct.pack_into("<I", self.data, pos + 3, value)
        self.regs[MATRIX + 2 * index] = (pos, value)
        key = ("inputTensorNorm_K%d%d=0x" % (row, col)).encode()
        start, size = self.files.get("network_info.txt", (0, 0))
        at = self.data.find(key, start, start + size)
        if at >= 0:
            self.data[at + len(key):at + len(key) + 4] = b"%04X" % value

    def describe(self):
        names = "RGB"
        print("input %sx%s %s" % (self.info("inputTensorWidth"),
                                  self.info("inputTensorHeight"),
                                  self.info("inputTensorFormat")))
        for r, row in enumerate(self.matrix()):
            terms = ["%.4f x %s" % (g, names[c]) for c, g in enumerate(row[:3]) if g]
            line = " + ".join(terms) if terms else "0"
            clip = self.regs.get(CLIP[r], (0, None))[1]
            limits = ""
            if clip is not None:
                limits = ", clip %d to %d" % (signed(clip & 0x1ff, 9), signed(clip >> 16, 9))
            print("  channel %d = %s %s %.2f%s"
                  % (r, line, "-" if row[3] < 0 else "+", abs(row[3]), limits))


def triple(text):
    values = [float(x) for x in text.split(",")]
    if len(values) != 3:
        raise argparse.ArgumentTypeError("three values, as in 0.485,0.456,0.406")
    return values


def step(text):
    if "/" in text:
        a, b = text.split("/", 1)
        return float(a) / float(b)
    return float(text)


def main():
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("file")
    p.add_argument("out", nargs="?")
    p.add_argument("--step", type=step, help="step of the input tensor, as in 1/32")
    p.add_argument("--mean", type=triple, default=IMAGENET_MEAN)
    p.add_argument("--std", type=triple, default=IMAGENET_STD)
    args = p.parse_args()

    net = Network(args.file)
    net.describe()
    if not args.out:
        return 0
    if not args.step:
        p.error("--step is needed to write a file")
    for r, row in enumerate(net.matrix()):
        cols = [c for c in range(3) if row[c]]
        if len(cols) != 1:
            sys.exit("channel %d mixes input channels, not changed" % r)
        c = cols[0]
        gain = 1 / (255 * args.std[c] * args.step)
        offset = -args.mean[c] / (args.std[c] * args.step)
        if not 0 < gain < GAIN_LIMIT or not -OFFSET_LIMIT <= offset < OFFSET_LIMIT:
            sys.exit("channel %d needs gain %.3f and offset %.1f, outside the range"
                     % (r, gain, offset))
        net.set(r, c, round(gain * GAIN_UNIT))
        net.set(r, 3, round(offset * OFFSET_UNIT) & 0x1fff)
    print("%s:" % args.out)
    net.describe()
    with open(args.out, "wb") as f:
        f.write(net.data)
    return 0


if __name__ == "__main__":
    sys.exit(main())
