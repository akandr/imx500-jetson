#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
# Copyright (C) 2026 Artur Andrzejczak <andrzejczak.artur@gmail.com>
"""Stream from a video node and print the frame rate and the number of
missing frames, from the timestamps and sequence numbers of the buffers.

  framerate.py /dev/video0 60

The format and the controls are set before, with v4l2-ctl. The v4l2-ctl of
L4T r32 does not print the buffers.
"""
import fcntl
import mmap
import os
import select
import statistics
import struct
import sys

VIDIOC_REQBUFS, VIDIOC_QUERYBUF = 0xC0145608, 0xC0585609
VIDIOC_QBUF, VIDIOC_DQBUF = 0xC058560F, 0xC0585611
VIDIOC_STREAMON, VIDIOC_STREAMOFF = 0x40045612, 0x40045613
CAPTURE, MMAP = 1, 1
TIMEOUT = 10


def v4l2_buffer(index=0):
    b = bytearray(88)
    struct.pack_into("II", b, 0, index, CAPTURE)
    struct.pack_into("I", b, 60, MMAP)
    return b


dev, count = sys.argv[1], int(sys.argv[2])
fd = os.open(dev, os.O_RDWR)
req = bytearray(struct.pack("IIII4x", 4, CAPTURE, MMAP, 0))
fcntl.ioctl(fd, VIDIOC_REQBUFS, req)
maps = []
for i in range(struct.unpack_from("I", req)[0]):
    b = v4l2_buffer(i)
    fcntl.ioctl(fd, VIDIOC_QUERYBUF, b)
    maps.append(mmap.mmap(fd, struct.unpack_from("I", b, 72)[0], mmap.MAP_SHARED,
                          mmap.PROT_READ, offset=struct.unpack_from("I", b, 64)[0]))
    fcntl.ioctl(fd, VIDIOC_QBUF, b)
fcntl.ioctl(fd, VIDIOC_STREAMON, struct.pack("i", CAPTURE))
ts, seq = [], []
while len(ts) < count and select.select([fd], [], [], TIMEOUT)[0]:
    b = v4l2_buffer()
    fcntl.ioctl(fd, VIDIOC_DQBUF, b)
    sec, usec = struct.unpack_from("qq", b, 24)
    ts.append(sec + usec / 1e6)
    seq.append(struct.unpack_from("I", b, 56)[0])
    fcntl.ioctl(fd, VIDIOC_QBUF, b)
fcntl.ioctl(fd, VIDIOC_STREAMOFF, struct.pack("i", CAPTURE))
if len(ts) < 3:
    sys.exit("no frames")
period = statistics.median(b - a for a, b in zip(ts, ts[1:]))
missing = sum(b - a - 1 for a, b in zip(seq, seq[1:]))
print("%.3f %d" % (1 / period, missing))
