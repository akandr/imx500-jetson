#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
# Copyright (C) 2026 Artur Andrzejczak <andrzejczak.artur@gmail.com>
"""Live page with the results of the network in the sensor. Runs on the board.

  tools/detectview.py [--port 8083] [--threshold 0.5] [--bbox-order xy]
                      [/dev/videoN]
  tools/detectview.py --record FILE.gif [--seconds 5] [/dev/videoN]

The page shows the image of mode 1 with the result of the network: the
boxes of an object detection network, the best classes of a classification
network, the skeletons of PoseNet and HigherHRNet or the class areas of a
segmentation network. The task and the labels are read from the loaded
network file in /lib/firmware, where Raspberry Pi packs them as
network_intrinsics. A detection network has to have its post-processing
built in. The YOLO files of imx500-models carry no description and need
--bbox-order xy. The sensor's auto exposure is switched on while the tool
runs.

--record writes the annotated frames to an animated GIF and exits. The
button on the page writes detect-DATE-TIME.gif to the current directory.

The tensors are read from the rows after the image, or from the tensor
node where the sensor has one.

The page is served to every host that reaches the board.
Needs a tensor overlay, numpy and PIL.
"""
import argparse
import fcntl
import glob
import io
import json
import mmap
import os
import re
import select
import signal
import struct
import subprocess
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, HTTPServer
from socketserver import ThreadingMixIn
from urllib.parse import parse_qs, urlparse

import numpy as np
from PIL import Image, ImageDraw, ImageFont

sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))
import postprocess as pp  # noqa: E402
from tensors import find_header, output_tensors, row_bytes  # noqa: E402

W, IMAGE_H = 2016, 1520
TENSOR_W = 2560
PW, PH = W // 2, IMAGE_H // 2
# The pixel array, and the part of a line the image holds.
ARRAY_W, ARRAY_H, IMAGE_X0, IMAGE_W = 4056, 3040, 12, 4032
BLACK = 64
GIF_WIDTH, GIF_FPS, GIF_COLOURS = 504, 10, 96
COLOURS = ["#ffcc00", "#66ff66", "#66ccff", "#ff6699", "#ff9933", "#cc99ff"]
# Lines of a skeleton, as pairs of keypoints.
LIMBS = ((5, 6), (5, 7), (7, 9), (6, 8), (8, 10), (5, 11), (6, 12), (11, 12), (11, 13), (13, 15),
         (12, 14), (14, 16))
KEYPOINT_MIN = 0.5
MASK_ALPHA = 120

# V4L2 ioctls and struct v4l2_buffer for a 64-bit kernel
VIDIOC_REQBUFS, VIDIOC_QUERYBUF = 0xC0145608, 0xC0585609
VIDIOC_QBUF, VIDIOC_DQBUF = 0xC058560F, 0xC0585611
VIDIOC_STREAMON, VIDIOC_STREAMOFF = 0x40045612, 0x40045613
CAPTURE, MMAP = 1, 1
BUF_FLAG_ERROR = 0x40

st = dict(fps=0.0, results=0.0, network="", task="", text="", ms=0.0, recording=0,
          gif="")
view = {"jpeg": None}
# A browser splits the stream wherever the boundary occurs. A short one
# also occurs in the JPEG data.
BOUNDARY = "imx500-jpeg-frame"
record = {"frames": [], "start": 0.0, "until": 0.0, "path": ""}
cond = threading.Condition()
stop = threading.Event()




class ThreadingHTTPServer(ThreadingMixIn, HTTPServer):
    """In http.server from Python 3.7. L4T r32 has Python 3.6."""
    daemon_threads = True

def ctl(dev, *args):
    return subprocess.run(["v4l2-ctl", "-d", dev, *args], stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, universal_newlines=True).stdout


def cpio_entries(data):
    """Files of the newc archive at the end of a network file."""
    pos = data.find(b"070701")
    while 0 <= pos and data[pos:pos + 6] == b"070701":
        size = int(data[pos + 54:pos + 62], 16)
        name_size = int(data[pos + 94:pos + 102], 16)
        name = data[pos + 110:pos + 110 + name_size - 1].decode(errors="replace")
        start = (pos + 110 + name_size + 3) & ~3
        if name == "TRAILER!!!":
            return
        yield name, data[start:start + size]
        pos = (start + size + 3) & ~3


def sensor_node(dev):
    """The sysfs directory of the sensor behind a video device."""
    m = re.search(r"imx500 (\d+-001a)", ctl(dev, "--info"))
    nodes = glob.glob("/sys/bus/i2c/drivers/imx500/%s" % (m.group(1) if m else "*-001a"))
    return nodes[0] if nodes else ""


def tensor_node(dev):
    """The video device with the tensors of the sensor behind dev."""
    m = re.search(r"imx500 (\d+)-001a", ctl(dev, "--info"))
    for path in sorted(glob.glob("/sys/class/video4linux/video*/name")):
        with open(path) as f:
            name = f.read()
        if "imx500-dnn" in name and (not m or " %s-" % m.group(1) in name):
            return "/dev/" + path.split("/")[-2]
    return ""


def inference_window(node):
    """Left, top, width and height of the part of the pixel array the
    network sees."""
    try:
        with open(node + "/inference_window") as f:
            left, top, width, height = (int(v) for v in f.read().split())
        return left, top, width, height
    except (OSError, ValueError):
        return 0, 0, ARRAY_W, ARRAY_H


def placer(window, pw=None, ph=None):
    """place(x, y): the preview pixel of a position in the network input."""
    left, top, width, height = window
    pw, ph = pw or PW, ph or PH
    return lambda x, y: ((left + x * width - IMAGE_X0) * pw / IMAGE_W,
                         (top + y * height) * ph / ARRAY_H)


def network_file(node):
    try:
        name = open(node + "/network").read().strip()
    except OSError:
        name = ""
    path = os.path.realpath("/lib/firmware/" + name)
    info = {"name": os.path.basename(path), "task": "", "labels": [], "size": (0, 0)}
    try:
        files = dict(cpio_entries(open(path, "rb").read()))
    except OSError:
        return info
    text = files.get("network_info.txt", b"").decode(errors="replace")
    size = [re.search(r"inputTensor%s=(\d+)" % k, text) for k in ("Width", "Height")]
    if all(size):
        info["size"] = tuple(int(m.group(1)) for m in size)
    try:
        intr = json.loads(files.get("network_intrinsics", b"{}"))
    except ValueError:
        intr = {}
    classes = intr.get("classes", {})
    labels = classes.get("labels", [])
    if classes.get("ignore_undefined"):
        labels = [x for x in labels if x and x != "-"]
    info.update(task=intr.get("task", ""), labels=labels, cpu=intr.get("cpu", {}))
    return info


def load_font(size):
    for path in ("/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
                 "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf"):
        try:
            return ImageFont.truetype(path, size)
        except OSError:
            pass
    return ImageFont.load_default()


FONT = load_font(20)


def text_size(draw, text, font):
    """Pillow 5 of L4T r32 has no textbbox."""
    if hasattr(draw, "textbbox"):
        box = draw.textbbox((0, 0), text, font=font)
        return box[2] - box[0], box[3] - box[1] + 6
    w, h = draw.textsize(text, font=font)
    return w, h + 6


def outline(draw, box, colour, width):
    """Pillow 5 of L4T r32 draws a rectangle one pixel wide."""
    x0, y0, x1, y1 = box
    for i in range(width):
        draw.rectangle((x0 + i, y0 + i, x1 - i, y1 - i), outline=colour)


def tag(draw, x, y, text, colour, font):
    """A label above x, y, or below it at the top edge."""
    tw, th = text_size(draw, text, font)
    x, y = max(x, 0), max(y, 0)
    ty = y - th if y >= th else y
    draw.rectangle((x, ty, x + tw + 8, ty + th), fill=colour)
    draw.text((x + 4, ty + 1), text, fill="#000000", font=font)
    return tw + 8, th


def draw(im, result, place, font=None, width=3):
    """Draw a result on im and return it as text. place(x, y) gives the
    pixel of a position in the network input."""
    font = font or FONT
    d = ImageDraw.Draw(im)
    lines = []
    kind = result[0] if result else ""
    if kind == "boxes":
        for label, score, k, (y0, x0, y1, x1) in result[1]:
            colour = COLOURS[k % len(COLOURS)]
            (x0, y0), (x1, y1) = place(x0, y0), place(x1, y1)
            outline(d, (x0, y0, x1, y1), colour, width)
            text = "%s %.0f%%" % (label, 100 * score)
            tag(d, x0, y0, text, colour, font)
            lines.append(text)
    elif kind == "classes":
        y = 8
        for label, score in result[1]:
            text = "%s %.2f" % (re.sub(r"^\d+:", "", label).split(",")[0], score)
            tw, th = text_size(d, text, font)
            d.rectangle((8, y, 16 + tw, y + th), fill="#000000")
            d.text((12, y + 1), text, fill="#ffcc00", font=font)
            y += th + 2
            lines.append(text)
    elif kind == "poses":
        low = result[2] if len(result) > 2 else KEYPOINT_MIN
        for score, kp in result[1]:
            pts = [place(x, y) for y, x, _ in kp]
            seen = kp[:, 2] >= low
            for a, b in LIMBS:
                if seen[a] and seen[b]:
                    d.line((pts[a], pts[b]), fill=COLOURS[0], width=width)
            r = width + 1
            for (x, y), s in zip(pts, seen):
                if s:
                    d.ellipse((x - r, y - r, x + r, y + r), fill=COLOURS[1])
            # nose, eyes and ears give the place of the face
            face = [pts[i] for i in range(5) if seen[i]]
            if len(face) >= 3:
                cx = sum(x for x, _ in face) / len(face)
                cy = sum(y for _, y in face) / len(face)
                r = max(((x - cx) ** 2 + (y - cy) ** 2) ** 0.5 for x, y in face)
                outline(d, (cx - 1.3 * r, cy - 1.5 * r, cx + 1.3 * r, cy + 1.7 * r),
                        COLOURS[2], width)
                tag(d, cx - 1.3 * r, cy - 1.5 * r, "face", COLOURS[2], font)
        if result[1]:
            lines.append("%d pose%s" % (len(result[1]), "" if len(result[1]) == 1 else "s"))
    elif kind == "mask":
        m, labels = result[1]
        (x0, y0), (x1, y1) = place(0, 0), place(1, 1)
        size = (int(round(x1 - x0)), int(round(y1 - y0)))
        colours = np.array([[int(c[i:i + 2], 16) for i in (1, 3, 5)] for c in COLOURS], np.uint8)
        layer = Image.fromarray(colours[m % len(COLOURS)]).resize(size, Image.NEAREST)
        alpha = Image.fromarray(((m > 0) * MASK_ALPHA).astype(np.uint8)).resize(size, Image.NEAREST)
        im.paste(layer, (int(round(x0)), int(round(y0))), alpha)
        x = 8
        for k in np.unique(m):
            if k and (m == k).mean() >= 0.005:
                text = labels[k] if k < len(labels) else str(k)
                x += tag(d, x, 40, text, COLOURS[k % len(COLOURS)], font)[0] + 6
                lines.append(text)
    return ", ".join(lines)


def result_of(outs, info, args):
    """The result of the loaded network from its output tensors."""
    if info.get("cpu", {}).get("post_processing"):
        return None
    if info["task"] == "classification":
        return ("classes", pp.best_classes(outs, info))
    if info["task"] == "pose estimation":
        found = pp.poses(outs, args.threshold)
        if found is not None:
            return ("poses", found)
        found = pp.tag_poses(outs, args.threshold)
        return ("poses", found, pp.TAG_KEYPOINT_MIN) if found is not None else None
    if info["task"] == "segmentation":
        m = pp.class_map(outs)
        return ("mask", (m, info["labels"] or pp.VOC)) if m is not None else None
    found = pp.boxes(outs, info, args.threshold, args.bbox_order)
    return ("boxes", found) if found is not None else None


def annotate(rgb, result, window=(0, 0, ARRAY_W, ARRAY_H)):
    im = Image.fromarray(rgb)
    place = placer(window)
    if window != (0, 0, ARRAY_W, ARRAY_H):
        ImageDraw.Draw(im).rectangle(place(0, 0) + place(1, 1), outline="#ffffff")
    text = draw(im, result, place)
    return im, text


def preview(a, shift, gains):
    """Half resolution, one pixel for each Bayer cell."""
    planes = (a[0::2, 0::2], a[0::2, 1::2], a[1::2, 1::2])
    r, g, b = ((p[::8, ::8] >> shift).astype(np.float32) - BLACK for p in planes)
    gm = max(float(g.mean()), 1.0)
    target = (gm / max(float(r.mean()), 1.0), gm / max(float(b.mean()), 1.0),
              float(np.percentile(g, 99.5)) * 1.1)
    for i in range(3):  # slow changes only, the page would flicker
        gains[i] = target[i] if gains[i] is None else 0.9 * gains[i] + 0.1 * target[i]
    level = ((np.arange(1 << 16) >> shift).astype(np.float32) - BLACK) / max(gains[2], 1.0)
    rgb = np.empty((PH, PW, 3), np.uint8)
    for c, gain in enumerate((gains[0], 1.0, gains[1])):
        lut = (np.clip(level * gain, 0, 1) ** (1 / 2.2) * 255).astype(np.uint8)
        rgb[..., c] = lut[planes[c]]
    return rgb


def v4l2_buffer(index=0):
    b = bytearray(88)
    struct.pack_into("II", b, 0, index, CAPTURE)
    struct.pack_into("I", b, 60, MMAP)
    return b


def save_gif():
    frames, record["frames"] = record["frames"], []
    if not frames:
        return
    period = (frames[-1][0] - frames[0][0]) / max(len(frames) - 1, 1)
    images = [f[1] for f in frames]
    # one palette for all frames, taken from three of them and the box colours
    w, h = images[0].size
    key = Image.new("RGB", (w, 3 * h + 8))
    for i, im in enumerate((images[0], images[len(images) // 2], images[-1])):
        key.paste(im, (0, i * h))
    for i, colour in enumerate(COLOURS):
        key.paste(colour, (i * 16, 3 * h, i * 16 + 16, 3 * h + 8))
    palette = key.quantize(colors=GIF_COLOURS)
    images = [im.quantize(palette=palette, dither=Image.NONE) for im in images]
    images[0].save(record["path"], save_all=True, append_images=images[1:],
                   duration=max(int(1000 * period), 20), loop=0)
    st["gif"] = record["path"]
    print("wrote %s, %d frames" % (record["path"], len(images)), flush=True)


class Capture:
    """Frames of a video node, through mmap."""

    def __init__(self, dev, width, height):
        self.width, self.height = width, height
        self.fd = os.open(dev, os.O_RDWR | os.O_NONBLOCK)
        req = bytearray(struct.pack("IIII4x", 4, CAPTURE, MMAP, 0))
        fcntl.ioctl(self.fd, VIDIOC_REQBUFS, req)
        self.maps = []
        for i in range(struct.unpack_from("I", req)[0]):
            b = v4l2_buffer(i)
            fcntl.ioctl(self.fd, VIDIOC_QUERYBUF, b)
            offset, length = struct.unpack_from("I", b, 64)[0], struct.unpack_from("I", b, 72)[0]
            self.maps.append(mmap.mmap(self.fd, length, mmap.MAP_SHARED, mmap.PROT_READ,
                                       offset=offset))
            fcntl.ioctl(self.fd, VIDIOC_QBUF, b)
        fcntl.ioctl(self.fd, VIDIOC_STREAMON, struct.pack("i", CAPTURE))

    def dequeue(self):
        """The frames that wait, oldest first."""
        frames = []
        while True:
            b = v4l2_buffer()
            try:
                fcntl.ioctl(self.fd, VIDIOC_DQBUF, b)
            except BlockingIOError:
                return frames
            frames.append(b)

    def array(self, b):
        return np.frombuffer(self.maps[struct.unpack_from("I", b)[0]], np.uint16,
                             count=self.width * self.height).reshape(self.height, self.width)

    def release(self, b):
        fcntl.ioctl(self.fd, VIDIOC_QBUF, b)

    def close(self):
        fcntl.ioctl(self.fd, VIDIOC_STREAMOFF, struct.pack("i", CAPTURE))
        os.close(self.fd)


def grab(args, info, height, tensors):
    dev = args.device
    node = sensor_node(dev)
    ctl(dev, "--set-ctrl", "bypass_mode=0,override_enable=0")
    ctl(dev, "--set-fmt-video=width=%d,height=%d,pixelformat=RG10" % (W, height))
    ctl(dev, "--set-ctrl", "auto_exposure=0")

    cap = Capture(dev, W, height)
    tcap = Capture(*tensors) if tensors else None

    shift, gains, result, shown, count, valid, last_gif = None, [None] * 3, None, time.time(), 0, 0, 0.0
    while not stop.is_set():
        if not select.select([cap.fd], [], [], 3.0)[0]:
            print("no frame for 3 s", flush=True)
            continue
        frames = cap.dequeue()
        if not frames:
            continue
        for b in frames[:-1]:  # keep only the newest frame
            cap.release(b)
        a = cap.array(frames[-1])
        if shift is None:
            shift = 6 if int(a[:IMAGE_H:61, ::61].max()) > 1023 else 0
        tensor_rows = [] if tcap else [row_bytes(a[IMAGE_H:])]
        # strided reads from the capture buffer are slow, a copy is not
        image = np.array(a[:IMAGE_H])
        del a
        cap.release(frames[-1])
        rgb = preview(image, shift, gains)

        for b in tcap.dequeue() if tcap else ():
            # the VI flags a frame of the tensor node that the sensor cut short
            if not struct.unpack_from("I", b, 12)[0] & BUF_FLAG_ERROR:
                tensor_rows.append(row_bytes(tcap.array(b)))
            tcap.release(b)
        for rows in tensor_rows:
            row, header = find_header(rows, 1)
            if not header or not header["valid"]:
                continue
            try:
                result = result_of(output_tensors(rows, row, header), info, args)
                st["ms"] = struct.unpack_from("<I", rows[0], 36)[0] / 1000
                valid += 1
            except (ValueError, IndexError, struct.error):
                pass
        im, text = annotate(rgb, result, inference_window(node))
        out = io.BytesIO()
        im.save(out, "JPEG", quality=85)
        now = time.time()
        count += 1
        with cond:
            view["jpeg"] = out.getvalue()
            st["text"] = text
            if record["until"]:
                if now >= record["start"] and now - last_gif >= 1 / GIF_FPS:
                    record["frames"].append((now, im.resize((GIF_WIDTH, GIF_WIDTH * PH // PW))))
                    last_gif = now
                st["recording"] = max(int(record["until"] - now), 0)
                if now >= record["until"]:
                    record["until"] = 0.0
                    save_gif()
                    if args.record:
                        stop.set()
            cond.notify_all()
        if now - shown > 2:
            st["fps"], st["results"] = count / (now - shown), valid / (now - shown)
            shown, count, valid = now, 0, 0
            print("%4.1f fps, %4.1f results/s, network %.1f ms  %s"
                  % (st["fps"], st["results"], st["ms"], text), flush=True)
    if tcap:
        tcap.close()
    cap.close()
    ctl(dev, "--set-ctrl", "auto_exposure=1")


PAGE = b"""<!doctype html><meta charset=utf-8><title>IMX500 network</title>
<style>
body{background:#111;color:#eee;font:16px sans-serif;margin:8px}
img{max-width:100%;display:block}
button{font-size:18px;padding:6px 14px;margin-right:10px}
#t{font:bold 22px sans-serif;color:#fc0}
</style>
<img src="/view">
<p id=t></p><p id=info></p>
<button onclick="fetch('/record?s=5')">Record 5 s</button>
<button onclick="fetch('/quit');this.textContent='closed'">Done</button>
<a id=gif href="/gif" hidden>last recording</a>
<script>
setInterval(async()=>{let s;try{s=await(await fetch('/stat')).json()}catch(e){return}
 document.getElementById('t').textContent=s.text;
 document.getElementById('info').textContent=s.network+', '+(s.task||'unknown task')+', '+s.fps.toFixed(1)+' fps, '+
  s.results.toFixed(1)+' results/s, network '+s.ms.toFixed(1)+' ms'+(s.recording?', recording '+s.recording+' s':'');
 document.getElementById('gif').hidden=!s.gif;
},300);
</script>"""


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def reply(self, body, ctype="text/plain"):
        self.send_response(200)
        self.send_header("Content-Type", ctype)
        self.send_header("Cache-Control", "no-store")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        url = urlparse(self.path)
        if url.path == "/":
            self.reply(PAGE, "text/html")
        elif url.path == "/stat":
            self.reply(json.dumps(st).encode(), "application/json")
        elif url.path == "/record":
            seconds = min(max(float(parse_qs(url.query).get("s", ["5"])[0]), 1), 30)
            with cond:
                record["path"] = time.strftime("detect-%Y%m%d-%H%M%S.gif")
                record["start"] = time.time()
                record["until"] = record["start"] + seconds
            self.reply(b"ok")
        elif url.path == "/gif" and st["gif"]:
            self.reply(open(st["gif"], "rb").read(), "image/gif")
        elif url.path == "/quit":
            self.reply(b"ok")
            stop.set()
        elif url.path == "/view":
            self.stream()
        else:
            self.send_error(404)

    def stream(self):
        self.send_response(200)
        self.send_header("Content-Type", "multipart/x-mixed-replace; boundary=" + BOUNDARY)
        self.end_headers()
        last = None
        try:
            while not stop.is_set():
                with cond:
                    cond.wait_for(lambda: view["jpeg"] is not last, timeout=2)
                    j = view["jpeg"]
                if j is None or j is last:
                    continue
                last = j
                self.wfile.write(b"--%s\r\nContent-Type: image/jpeg\r\nContent-Length: %d\r\n\r\n"
                                 % (BOUNDARY.encode(), len(j)) + j + b"\r\n")
        except (BrokenPipeError, ConnectionResetError):
            pass


def main():
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("device", nargs="?", default="/dev/video0")
    p.add_argument("--port", type=int, default=8083)
    p.add_argument("--threshold", type=float, default=0.5,
                   help="lowest score of a box, default 0.5")
    p.add_argument("--bbox-order", choices=("xy", "yx"), default="",
                   help="order of the box corners where the network file does not say")
    p.add_argument("--record", metavar="GIF", help="write a GIF and exit")
    p.add_argument("--seconds", type=float, default=5, help="length of the GIF")
    args = p.parse_args()

    m = re.search(r"Discrete %dx(\d+)" % W, ctl(args.device, "--list-formats-ext"))
    if not m:
        p.error("%s is no IMX500" % args.device)
    tensors = None
    if int(m.group(1)) <= IMAGE_H:
        tdev = tensor_node(args.device)
        t = re.search(r"Discrete %dx(\d+)" % TENSOR_W, ctl(tdev, "--list-formats-ext")) if tdev else None
        if not t:
            p.error("%s has no mode with tensor lines and no tensor node" % args.device)
        tensors = (tdev, TENSOR_W, int(t.group(1)))
    info = network_file(sensor_node(args.device))
    st["network"], st["task"] = info["name"], info["task"]
    post = info.get("cpu", {}).get("post_processing")
    if post:
        print("%s needs the post-processing %s on the host. No results are drawn."
              % (info["name"], post), flush=True)

    for sig in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
        signal.signal(sig, lambda *a: stop.set())
    if args.record:
        record["path"] = args.record
        record["start"] = time.time() + 3  # the exposure settles first
        record["until"] = record["start"] + args.seconds
    else:
        server = ThreadingHTTPServer(("", args.port), Handler)
        server.daemon_threads = True
        threading.Thread(target=server.serve_forever, daemon=True).start()
        print("http://0.0.0.0:%d/" % args.port, flush=True)
    worker = threading.Thread(target=grab, args=(args, info, int(m.group(1)), tensors),
                              daemon=True)
    worker.start()
    while worker.is_alive() and not stop.is_set():
        time.sleep(0.2)
    stop.set()
    worker.join(timeout=5)


if __name__ == "__main__":
    main()
