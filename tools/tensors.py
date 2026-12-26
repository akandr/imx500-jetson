#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
# Copyright (C) 2026 Artur Andrzejczak <andrzejczak.artur@gmail.com>
"""Read the tensors in raw frames from a mode with tensor lines, or in
raw frames of the tensor node.

  tools/tensors.py FILE WIDTH HEIGHT [--frame N] [--input PNG] [--save NPZ]
  tools/tensors.py FILE WIDTH HEIGHT --all

Without --frame the newest frame with a valid tensor is read. A network that
runs longer than one frame marks its tensors valid in some frames only.

A frame of the tensor node is 2560 wide and holds tensor rows only. The
rows after the image hold one byte in the upper 8 bits of each 16-bit
sample. Row 0 is the KPI line with the run times of the network. The input
tensor and the output tensors follow, each with a header row. The last row
holds the PQ settings.

A header row starts with 12 bytes: valid flag, frame count, bytes of data
in a row (16 bit), size of the parameter block (16 bit), network id (16
bit), type (0 input, 1 output). The parameter block follows. It is a
flatbuffer with the name, dimensions and scaling of every tensor. The data
starts in the next row. Each output tensor starts in a new row.

The layout follows imx500_tensor_parser.cpp and its flatbuffer schema in
Raspberry Pi's libcamera, Copyright (C) 2024 Raspberry Pi Ltd, BSD-2-Clause.
"""
import argparse
import struct
import sys

import numpy as np

HEADER = struct.Struct("<BBHHHB")
HEADER_SIZE = 12
TENSOR_NODE_WIDTH = 2560
IMAGE_HEIGHT = {4032: 3040, 2016: 1520, 3840: 2160, 1920: 1080,
                TENSOR_NODE_WIDTH: 0}


class Table:
    """One table of a flatbuffer. Fields are named by their vtable offset."""

    def __init__(self, buf, pos):
        self.buf, self.pos = buf, pos
        self.vtable = pos - struct.unpack_from("<i", buf, pos)[0]
        self.vtable_size = struct.unpack_from("<H", buf, self.vtable)[0]

    def offset(self, field):
        if field >= self.vtable_size:
            return 0
        return struct.unpack_from("<H", self.buf, self.vtable + field)[0]

    def scalar(self, field, fmt):
        off = self.offset(field)
        return struct.unpack_from("<" + fmt, self.buf, self.pos + off)[0] if off else 0

    def indirect(self, field):
        off = self.offset(field)
        if not off:
            return None
        pos = self.pos + off
        return pos + struct.unpack_from("<I", self.buf, pos)[0]

    def string(self, field):
        pos = self.indirect(field)
        if pos is None:
            return ""
        size = struct.unpack_from("<I", self.buf, pos)[0]
        return self.buf[pos + 4:pos + 4 + size].decode(errors="replace")

    def tables(self, field):
        pos = self.indirect(field)
        if pos is None:
            return []
        count = struct.unpack_from("<I", self.buf, pos)[0]
        return [Table(self.buf, p + struct.unpack_from("<I", self.buf, p)[0])
                for p in range(pos + 4, pos + 4 + 4 * count, 4)]


def tensor_info(table, output):
    """Fields of FBInputTensor and FBOutputTensor."""
    info = {"name": table.string(6),
            "dims": [{"size": d.scalar(6, "H"), "index": d.scalar(8, "B"),
                      "padding": d.scalar(10, "B")} for d in table.tables(10)]}
    first = 12
    if output:
        info["bits"] = table.scalar(12, "B")
        first = 14
    info["shift"] = table.scalar(first, "H")
    info["scale"] = table.scalar(first + 2, "f")
    info["signed"] = table.scalar(first + 4, "B") == 0
    return info


def network(rows, row, header):
    ap = rows[row, HEADER_SIZE:HEADER_SIZE + header["ap_size"]].tobytes()
    root = Table(ap, struct.unpack_from("<I", ap)[0])
    for net in root.tables(4):
        if net.scalar(4, "H") == header["network"]:
            return net
    raise ValueError("no parameters for network %d" % header["network"])



def row_bytes(rows):
    """The bytes of tensor rows. A RAW10 sample holds one byte in its upper
    8 bits. The VI of the Orin puts the 10 bits at the top of the word, the
    VI of the Nano at the bottom."""
    return (rows >> (8 if int(rows.max()) > 1023 else 2)).astype(np.uint8)


def find_header(rows, kind, start=1):
    for i in range(start, len(rows)):
        valid, count, line_len, ap_size, net_id, tensor_type = HEADER.unpack_from(rows[i])
        if not (valid <= 1 and tensor_type == kind and 0 < line_len <= rows.shape[1]
                and HEADER_SIZE + ap_size <= line_len):
            continue
        header = {"valid": bool(valid), "count": count, "line_len": line_len,
                  "ap_size": ap_size, "network": net_id}
        try:
            network(rows, i, header)
        except (ValueError, IndexError, struct.error):
            continue  # rows of the input tensor can start like a header
        return i, header
    return None, None


def input_tensor(rows, row, header):
    net = network(rows, row, header)
    info = tensor_info(net.tables(10)[0], False)
    size = {d["index"]: (d["size"], d["size"] + d["padding"]) for d in info["dims"]}
    (w, ws), (h, hs), (c, _) = size[0], size[1], size[2]
    end, _ = find_header(rows, 1, row + 1)
    body = rows[row + 1:end, :header["line_len"]].reshape(-1)[:c * ws * hs]
    if body.size < c * ws * hs:
        raise ValueError("the frame holds %d of %d bytes of the input tensor"
                         % (body.size, c * ws * hs))
    info["data"] = body.reshape(c, hs, ws)[:, :h, :w].transpose(1, 2, 0)
    return info


def output_tensors(rows, row, header):
    net = network(rows, row, header)
    out = []
    row += 1
    for table in net.tables(12):
        info = tensor_info(table, True)
        shape = [d["size"] for d in info["dims"]]
        size = int(np.prod(shape)) * info["bits"] // 8
        n = -(-size // header["line_len"])
        raw = rows[row:row + n, :header["line_len"]].reshape(-1)[:size].tobytes()
        if len(raw) < size:
            raise ValueError("the frame holds %d of %d bytes of %s"
                             % (len(raw), size, info["name"]))
        dtype = np.dtype("<%s%d" % ("i" if info["signed"] else "u", info["bits"] // 8))
        values = (np.frombuffer(raw, dtype).astype(np.float32) - info["shift"]) * info["scale"]
        # the data is stored with the dimensions in the order of their index
        order = sorted(range(len(shape)), key=lambda k: info["dims"][k]["index"])
        values = values.reshape([shape[k] for k in reversed(order)])
        info["data"] = values.transpose([len(order) - 1 - order.index(k)
                                         for k in range(len(shape))])
        info["network"] = net.string(6) or net.string(8)
        out.append(info)
        row += n
    return out


def main():
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("raw")
    p.add_argument("width", type=int)
    p.add_argument("height", type=int)
    p.add_argument("--image-height", type=int,
                   help="rows of the image, default by width")
    p.add_argument("--frame", type=int,
                   help="frame in a file that holds several")
    p.add_argument("--all", action="store_true",
                   help="print one line for every frame")
    p.add_argument("--input", metavar="PNG", help="save the input tensor")
    p.add_argument("--save", metavar="NPZ", help="save the output tensors")
    args = p.parse_args()

    w, h = args.width, args.height
    image_h = IMAGE_HEIGHT.get(w) if args.image_height is None else args.image_height
    if image_h is None or image_h >= h:
        p.error("no tensor lines in a %dx%d frame" % (w, h))
    frames = np.memmap(args.raw, dtype="<u2", mode="r")
    frames = frames[:frames.size // (w * h) * w * h].reshape(-1, h, w)
    if not len(frames):
        p.error(f"{args.raw}: shorter than one {w}x{h} frame")

    def tensor_rows(k):
        return row_bytes(frames[k, image_h:])

    if args.all:
        for k in range(len(frames)):
            rows = tensor_rows(k)
            dnn, dsp = struct.unpack_from("<II", rows[0], 36)
            _, hin = find_header(rows, 0)
            _, hout = find_header(rows, 1)
            print("frame %d: input %s, output %s, network %.1f ms, DSP %.1f ms"
                  % (k, *("none" if x is None else
                          "%s count %d" % ("valid" if x["valid"] else "old", x["count"])
                          for x in (hin, hout)), dnn / 1000, dsp / 1000))
        return 0

    def newest(kind):
        """Tensor rows, header row and header of the frame to read."""
        order = [args.frame] if args.frame is not None else range(len(frames) - 1, -1, -1)
        for k in order:
            rows = tensor_rows(k)
            row, header = find_header(rows, kind)
            if header and (header["valid"] or args.frame is not None):
                return k % len(frames), rows, row, header
        return None, None, None, None

    k, rows, row, header = newest(0)
    t = None
    if header and header["valid"]:
        try:
            t = input_tensor(rows, row, header)
        except ValueError as e:
            print("frame %d: %s" % (k, e))
    elif header:
        print("frame %d: the input tensor is not valid" % k)
    if t:
        data = t["data"]
        inv = 1 / t["scale"] if t["scale"] else 0
        print("frame %d: input tensor %s, %dx%dx%d, %s, step %s"
              % (k, t["name"], data.shape[1], data.shape[0], data.shape[2],
                 "signed" if t["signed"] else "unsigned",
                 "1/%d" % round(inv) if abs(inv - round(inv)) < 1e-6 and inv >= 1
                 else "%g" % t["scale"]))
        if args.input:
            from PIL import Image
            if t["signed"]:
                data = data ^ 0x80
            Image.fromarray(data.squeeze()).save(args.input)
    elif not header:
        print("no input tensor")
    if args.input and not t:
        p.error("no valid input tensor to save")

    k, rows, row, header = newest(1)
    if not header:
        print("no output tensors")
        return 1
    if not header["valid"]:
        print("frame %d: the output tensors are not valid" % k)
        return 1
    dnn, dsp = struct.unpack_from("<II", rows[0], 36)
    outs = output_tensors(rows, row, header)
    print("frame %d: output of %s, network %.1f ms, DSP %.1f ms"
          % (k, outs[0]["network"] if outs else "?", dnn / 1000, dsp / 1000))
    np.set_printoptions(precision=3, suppress=True, linewidth=100, threshold=12)
    for i, t in enumerate(outs):
        print("  %d %s %s: %s" % (i, t["name"], "x".join(map(str, t["data"].shape)),
                                  t["data"].reshape(-1)[:8]))
    if args.save:
        np.savez(args.save, **{"output%d" % i: t["data"] for i, t in enumerate(outs)})
    return 0


if __name__ == "__main__":
    sys.exit(main())
