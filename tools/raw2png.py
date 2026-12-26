#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
# Copyright (C) 2026 Artur Andrzejczak <andrzejczak.artur@gmail.com>
"""Convert one raw frame from the IMX500 driver to a PNG preview.

The output has half the sensor resolution, one pixel for each Bayer cell.
Black level 64 is removed, red and blue are scaled to the mean of green
(grey-world white balance) and gamma 2.2 is applied. There is no colour
matrix, so colours are approximate.
"""
import argparse

import numpy as np
from PIL import Image

p = argparse.ArgumentParser(description=__doc__,
                            formatter_class=argparse.RawDescriptionHelpFormatter)
p.add_argument("raw")
p.add_argument("width", type=int)
p.add_argument("height", type=int)
p.add_argument("png")
p.add_argument("--frame", type=int, default=-1,
               help="frame in a file that holds several, default the last")
p.add_argument("--order", default="rggb",
               choices=["rggb", "grbg", "gbrg", "bggr"],
               help="Bayer order, default rggb")
p.add_argument("--no-wb", action="store_true", help="skip the white balance")
args = p.parse_args()

w, h = args.width, args.height
# 10-bit samples in the top bits of little-endian 16-bit words
frames = np.memmap(args.raw, dtype="<u2", mode="r")
frames = frames[:frames.size // (w * h) * w * h].reshape(-1, h, w)
if not len(frames):
    p.error(f"{args.raw}: shorter than one {w}x{h} frame")
a = frames[args.frame]
# the VI of the Orin puts the 10 bits at the top of the word
a = (a >> (6 if a.max() > 1023 else 0)).astype(np.float32) - 64

cell = {c: [] for c in "rgb"}
for colour, (y, x) in zip(args.order, ((0, 0), (0, 1), (1, 0), (1, 1))):
    cell[colour].append(a[y::2, x::2])
rgb = np.stack([cell["r"][0], sum(cell["g"]) / 2, cell["b"][0]], -1)
rgb = np.clip(rgb, 0, None)

if not args.no_wb:
    mean = rgb.reshape(-1, 3).mean(0)
    rgb *= mean[1] / np.maximum(mean, 1e-6)
white = max(np.percentile(rgb, 99.7), 1)
rgb = np.clip(rgb / white, 0, 1) ** (1 / 2.2)
Image.fromarray((rgb * 255).astype(np.uint8)).save(args.png)
