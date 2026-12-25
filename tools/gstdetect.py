#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
# Copyright (C) 2026 Artur Andrzejczak <andrzejczak.artur@gmail.com>
"""Run a GStreamer pipeline on frames that carry the boxes of the network
as metadata.

  tools/gstdetect.py [--threshold 0.5] [PIPELINE]

v4l2src reads the frames of mode 1. Each frame becomes a 1008x760 BGRx
image, converted as in detectview.py, with the boxes of a detection network
attached as GstAnalyticsRelationMeta. A frame without a new result gets the
boxes of the last one. PIPELINE receives these buffers. The default draws
the boxes and shows them in a window:

  videoconvert ! objectdetectionoverlay ! videoconvert ! autovideosink

objectdetectionoverlay of GStreamer 1.24.2 fails to negotiate right after
an appsrc, so a videoconvert goes first. It also does not pass on the end
of the stream. With --frames the script stops two seconds after the last
frame.

Needs GStreamer 1.24 with the introspection data of gst-plugins-bad
(gir1.2-gst-plugins-bad-1.0), as in JetPack 7.
"""
import argparse
import os
import re
import signal
import sys
import time

import numpy as np

import gi
gi.require_version("Gst", "1.0")
gi.require_version("GstAnalytics", "1.0")
from gi.repository import GLib, Gst, GstAnalytics  # noqa: E402

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import postprocess as pp  # noqa: E402
from detectview import (IMAGE_H, PH, PW, W, ctl, inference_window,  # noqa: E402
                        network_file, placer, preview, sensor_node)
from tensors import find_header, output_tensors  # noqa: E402

RATE = 30
DEFAULT = "videoconvert ! objectdetectionoverlay ! videoconvert ! autovideosink"


def main():
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("pipeline", nargs="?", default=DEFAULT)
    p.add_argument("--device", default="/dev/video0")
    p.add_argument("--threshold", type=float, default=0.5,
                   help="lowest score of a box, default 0.5")
    p.add_argument("--bbox-order", choices=("xy", "yx"), default="",
                   help="order of the box corners where the network file does not say")
    p.add_argument("--frames", type=int, default=0, help="stop after this many frames")
    args = p.parse_args()

    m = re.search(r"Discrete %dx(\d+)" % W, ctl(args.device, "--list-formats-ext"))
    if not m or int(m.group(1)) <= IMAGE_H:
        p.error("%s has no mode with tensor lines" % args.device)
    height = int(m.group(1))
    node = sensor_node(args.device)
    info = network_file(node)
    ctl(args.device, "--set-ctrl", "bypass_mode=0,override_enable=0")
    ctl(args.device, "--set-ctrl", "auto_exposure=0")

    Gst.init(None)
    source = Gst.parse_launch(
        "v4l2src device=%s ! video/x-bayer,format=rggb10le,width=%d,height=%d,framerate=%d/1"
        " ! appsink name=sink max-buffers=2 drop=true sync=false"
        % (args.device, W, height, RATE))
    target = Gst.parse_launch(
        "appsrc name=src is-live=true format=time max-buffers=2 leaky-type=downstream"
        " caps=video/x-raw,format=BGRx,width=%d,height=%d,framerate=%d/1 ! %s"
        % (PW, PH, RATE, args.pipeline))
    sink, src = source.get_by_name("sink"), target.get_by_name("src")
    loop = GLib.MainLoop()
    state = {"boxes": [], "frames": 0, "results": 0, "start": 0.0, "shift": None,
             "gains": [None] * 3}
    frame = np.full((PH, PW, 4), 255, np.uint8)

    def on_sample(_sink):
        buf = sink.emit("pull-sample").get_buffer()
        if args.frames and state["frames"] >= args.frames:
            return Gst.FlowReturn.OK
        a = np.frombuffer(buf.extract_dup(0, W * height * 2), np.uint16).reshape(height, W)
        if state["shift"] is None:
            # the Tegra VI of JetPack 7 puts the 10 bits at the top of the word
            state["shift"] = 6 if int(a[:IMAGE_H:61, ::61].max()) > 1023 else 0
        rows = (a[IMAGE_H:] >> 8).astype(np.uint8)
        row, header = find_header(rows, 1)
        if header and header["valid"]:
            try:
                found = pp.boxes(output_tensors(rows, row, header), info, args.threshold,
                                 args.bbox_order)
            except ValueError:
                found = None
            if found is not None:
                state["boxes"] = found
                state["results"] += 1
        frame[..., 2::-1] = preview(a[:IMAGE_H], state["shift"], state["gains"])
        out = Gst.Buffer.new_wrapped(frame.tobytes())
        out.pts, out.dts, out.duration = buf.pts, buf.dts, buf.duration
        meta = GstAnalytics.buffer_add_analytics_relation_meta(out)
        place = placer(inference_window(node))
        for label, score, _cls, (y0, x0, y1, x1) in state["boxes"]:
            (x0, y0), (x1, y1) = place(x0, y0), place(x1, y1)
            x, y = max(int(x0), 0), max(int(y0), 0)
            w, h = min(int(x1), PW) - x, min(int(y1), PH) - y
            if w > 0 and h > 0:
                meta.add_od_mtd(GLib.quark_from_string(label), x, y, w, h, score)
        src.emit("push-buffer", out)
        if not state["frames"]:
            state["start"] = time.time()
        state["frames"] += 1
        if state["frames"] == args.frames:
            src.emit("end-of-stream")
            GLib.timeout_add_seconds(2, loop.quit)
        return Gst.FlowReturn.OK

    def on_message(_bus, msg):
        if msg.type == Gst.MessageType.ERROR:
            err, detail = msg.parse_error()
            print("%s: %s" % (msg.src.get_name(), err.message), file=sys.stderr)
            if detail:
                print(detail, file=sys.stderr)
            loop.quit()
        elif msg.type == Gst.MessageType.EOS:
            loop.quit()

    sink.set_property("emit-signals", True)
    sink.connect("new-sample", on_sample)
    for pipe in (source, target):
        bus = pipe.get_bus()
        bus.add_signal_watch()
        bus.connect("message", on_message)
    GLib.unix_signal_add(GLib.PRIORITY_DEFAULT, signal.SIGINT, lambda: loop.quit() or False)
    target.set_state(Gst.State.PLAYING)
    source.set_state(Gst.State.PLAYING)
    try:
        loop.run()
    finally:
        source.set_state(Gst.State.NULL)
        target.set_state(Gst.State.NULL)
    if state["frames"] > 1:
        seconds = time.time() - state["start"]
        print("%d frames at %.1f fps, %d results"
              % (state["frames"], (state["frames"] - 1) / seconds, state["results"]))
    return 0


if __name__ == "__main__":
    sys.exit(main())
