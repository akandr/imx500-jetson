#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
# Copyright (C) 2026 Artur Andrzejczak <andrzejczak.artur@gmail.com>
"""Split the frames of the tensor overlay into two v4l2loopback devices:
the image as RGB at half resolution, and the tensor rows.

  sudo modprobe v4l2loopback devices=2 video_nr=10,11
  tools/split.py --image /dev/video10 --tensors /dev/video11

The image device then works as a camera of 1008x760 in RGB3. The tensor
device carries the rows after the image as Y16, for tensors.py:

  v4l2-ctl -d /dev/video11 --stream-mmap --stream-count=4 --stream-to=t.raw
  tools/tensors.py t.raw 2016 784 --image-height 0
"""
import argparse
import fcntl
import os
import re
import select
import struct
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from detectview import IMAGE_H, PH, PW, W, Capture, ctl, preview  # noqa: E402

VIDIOC_S_FMT = 0xC0D05605
OUTPUT, FIELD_NONE = 2, 1


def loopback(path, width, height, fourcc, bytes_per_pixel):
    fd = os.open(path, os.O_RDWR)
    fmt = bytearray(208)
    struct.pack_into("I", fmt, 0, OUTPUT)
    struct.pack_into("II4sIII", fmt, 8, width, height, fourcc, FIELD_NONE,
                     width * bytes_per_pixel, width * height * bytes_per_pixel)
    fcntl.ioctl(fd, VIDIOC_S_FMT, fmt)
    if struct.unpack_from("I", fmt, 24)[0] != width * bytes_per_pixel:
        sys.exit("%s did not take %dx%d %s" % (path, width, height, fourcc.decode()))
    return fd


def convert(fd, slot, ready):
    """Write the image of the newest frame. The conversion takes longer
    than a frame, and the tensor rows of every frame must pass."""
    shift, gains = None, [None] * 3
    while True:
        ready.wait()
        ready.clear()
        a = slot[0]
        if shift is None:
            shift = 6 if int(a[::61, ::61].max()) > 1023 else 0
        os.write(fd, preview(a, shift, gains).tobytes())
        slot[0] = None


def main():
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--device", default="/dev/video0")
    p.add_argument("--image", help="v4l2loopback device for the image")
    p.add_argument("--tensors", help="v4l2loopback device for the tensor rows")
    args = p.parse_args()
    if not args.image and not args.tensors:
        p.error("give --image, --tensors or both")

    m = re.search(r"Discrete %dx(\d+)" % W, ctl(args.device, "--list-formats-ext"))
    if not m or int(m.group(1)) <= IMAGE_H:
        p.error("%s has no mode with tensor rows" % args.device)
    height = int(m.group(1))
    ctl(args.device, "--set-fmt-video=width=%d,height=%d,pixelformat=RG10" % (W, height))
    image = args.image and loopback(args.image, PW, PH, b"RGB3", 3)
    tensors = args.tensors and loopback(args.tensors, W, height - IMAGE_H, b"Y16 ", 2)
    cap = Capture(args.device, W, height)
    count, shown = 0, time.time()
    slot, ready = [None], threading.Event()
    if image:
        threading.Thread(target=convert, args=(image, slot, ready), daemon=True).start()
    try:
        while True:
            if not select.select([cap.fd], [], [], 3.0)[0]:
                print("no frame for 3 s", flush=True)
                continue
            frames = cap.dequeue()
            for b in frames:
                a = cap.array(b)
                # every frame, a result sits in one frame of a few
                if tensors:
                    os.write(tensors, a[IMAGE_H:].tobytes())
                if image and b is frames[-1] and slot[0] is None:
                    slot[0] = a[:IMAGE_H].copy()
                    ready.set()
                cap.release(b)
                count += 1
            if time.time() - shown >= 5:
                print("%.1f frames/s" % (count / (time.time() - shown)), flush=True)
                count, shown = 0, time.time()
    except KeyboardInterrupt:
        pass
    finally:
        cap.close()


if __name__ == "__main__":
    main()
