#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
# Copyright (C) 2026 Artur Andrzejczak <andrzejczak.artur@gmail.com>
"""Convert one raw frame from the IMX500 tegracam driver to a PNG.

usage: raw2png.py <in.raw> <width> <height> <out.png> [frame]

The VI stores each 10-bit sample in the top bits of a little-endian 16-bit
word. The Bayer order is RGGB. The output is half the sensor resolution,
one pixel for each 2x2 cell, with the black level (64) removed, a
white point at the 99.7th percentile and gamma 2.2. There is no white
balance and no colour matrix, so colours are approximate. frame selects
a frame in a file that holds several, counted from 0, default the last.
"""
import sys

import numpy as np
from PIL import Image

if len(sys.argv) not in (5, 6):
    sys.exit(__doc__)

path, out = sys.argv[1], sys.argv[4]
w, h = int(sys.argv[2]), int(sys.argv[3])
raw = np.fromfile(path, dtype="<u2")
frames = raw.size // (w * h)
if frames == 0:
    sys.exit(f"{path}: shorter than one {w}x{h} frame")
n = int(sys.argv[5]) if len(sys.argv) == 6 else frames - 1
a = (raw[n * w * h:(n + 1) * w * h].reshape(h, w) >> 6).astype(np.float32)

r = a[0::2, 0::2]
g = (a[0::2, 1::2] + a[1::2, 0::2]) / 2
b = a[1::2, 1::2]
rgb = np.clip(np.stack([r, g, b], -1) - 64, 0, None)
white = max(np.percentile(rgb, 99.7), 1)
rgb = np.clip(rgb / white, 0, 1) ** (1 / 2.2)
Image.fromarray((rgb * 255).astype(np.uint8)).save(out)
print(f"{out}: frame {n} of {frames}, raw mean {a.mean():.1f}, max {a.max():.0f}")
