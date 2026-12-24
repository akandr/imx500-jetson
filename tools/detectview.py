#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
# Copyright (C) 2026 Artur Andrzejczak <andrzejczak.artur@gmail.com>
"""Live page with the results of the network in the sensor. Runs on the board.

  tools/detectview.py [--port 8083] [--threshold 0.5] [/dev/videoN]
  tools/detectview.py --record FILE.gif [--seconds 5] [/dev/videoN]

The page shows the image of mode 1 with the boxes of an object detection
network or the best classes of a classification network. The task and the
labels are read from the loaded network file in /lib/firmware, where
Raspberry Pi packs them as network_intrinsics. A detection network has to
have its post-processing built in. The sensor's auto exposure is switched
on while the tool runs.

--record writes the annotated frames to an animated GIF and exits. The
button on the page writes detect-DATE-TIME.gif to the current directory.

The page is served to every host that reaches the board.
Needs the tensor overlay, numpy and PIL.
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
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

import numpy as np
from PIL import Image, ImageDraw, ImageFont

sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))
from tensors import find_header, output_tensors  # noqa: E402

W, IMAGE_H = 2016, 1520
PW, PH = W // 2, IMAGE_H // 2
# The network sees 4056 pixels of a line, the image holds the middle 4032.
X_SCALE, X_OFFSET = 4056 / 4032, 12 / 4032
BLACK = 64
GIF_WIDTH, GIF_FPS, GIF_COLOURS = 504, 10, 96
COLOURS = ["#ffcc00", "#66ff66", "#66ccff", "#ff6699", "#ff9933", "#cc99ff"]

# V4L2 ioctls and struct v4l2_buffer for a 64-bit kernel
VIDIOC_REQBUFS, VIDIOC_QUERYBUF = 0xC0145608, 0xC0585609
VIDIOC_QBUF, VIDIOC_DQBUF = 0xC058560F, 0xC0585611
VIDIOC_STREAMON, VIDIOC_STREAMOFF = 0x40045612, 0x40045613
CAPTURE, MMAP = 1, 1

st = dict(fps=0.0, results=0.0, network="", task="", text="", ms=0.0, recording=0,
          gif="")
view = {"jpeg": None}
# A browser splits the stream wherever the boundary occurs. A short one
# also occurs in the JPEG data.
BOUNDARY = "imx500-jpeg-frame"
record = {"frames": [], "start": 0.0, "until": 0.0, "path": ""}
cond = threading.Condition()
stop = threading.Event()


def ctl(dev, *args):
    return subprocess.run(["v4l2-ctl", "-d", dev, *args], capture_output=True,
                          text=True).stdout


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


def network_file():
    nodes = glob.glob("/sys/bus/i2c/drivers/imx500/*/network")
    name = open(nodes[0]).read().strip() if nodes else ""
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


def detections(outs, info, threshold):
    """Boxes of a network with the detection post-processing built in:
    boxes as y0, x0, y1, x1, then scores, classes and the count."""
    if len(outs) < 3 or outs[0]["data"].shape[-1] != 4:
        return None
    boxes = outs[0]["data"].reshape(-1, 4).copy()
    scores = outs[1]["data"].reshape(-1)
    classes = outs[2]["data"].reshape(-1)
    cpu = info.get("cpu", {})
    if cpu.get("bbox_order") == "xy":
        boxes = boxes[:, [1, 0, 3, 2]]
    if cpu.get("bbox_normalization") or boxes.max() > 2:
        boxes /= np.array([info["size"][1], info["size"][0]] * 2, np.float32).clip(1)
    found = []
    for box, score, cls in zip(boxes, scores, classes):
        if score >= threshold:
            k = int(cls)
            label = info["labels"][k] if k < len(info["labels"]) else str(k)
            found.append((label, float(score), k, box))
    return found


def best_classes(outs, info, count=3):
    v = outs[0]["data"].reshape(-1)
    labels = info["labels"]
    if len(labels) == v.size + 1:
        labels = labels[1:]
    if info.get("cpu", {}).get("softmax"):
        e = np.exp(v - v.max())
        v = e / e.sum()
    order = np.argsort(v)[::-1][:count]
    return [(labels[k] if k < len(labels) else str(k), float(v[k])) for k in order]


def load_font(size):
    for path in ("/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
                 "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf"):
        try:
            return ImageFont.truetype(path, size)
        except OSError:
            pass
    return ImageFont.load_default()


FONT = load_font(20)


def text_size(draw, text):
    box = draw.textbbox((0, 0), text, font=FONT)
    return box[2] - box[0], box[3] - box[1] + 6


def annotate(rgb, result):
    im = Image.fromarray(rgb)
    draw = ImageDraw.Draw(im)
    lines = []
    if result and result[0] == "boxes":
        for label, score, k, (y0, x0, y1, x1) in result[1]:
            colour = COLOURS[k % len(COLOURS)]
            x0, x1 = ((x * X_SCALE - X_OFFSET) * PW for x in (x0, x1))
            y0, y1 = y0 * PH, y1 * PH
            draw.rectangle((x0, y0, x1, y1), outline=colour, width=3)
            text = "%s %.0f%%" % (label, 100 * score)
            tw, th = text_size(draw, text)
            ty = y0 - th if y0 >= th else y0
            draw.rectangle((x0, ty, x0 + tw + 8, ty + th), fill=colour)
            draw.text((x0 + 4, ty + 1), text, fill="#000000", font=FONT)
            lines.append(text)
    elif result and result[0] == "classes":
        y = 8
        for label, score in result[1]:
            text = "%s %.2f" % (re.sub(r"^\d+:", "", label).split(",")[0], score)
            tw, th = text_size(draw, text)
            draw.rectangle((8, y, 16 + tw, y + th), fill="#000000")
            draw.text((12, y + 1), text, fill="#ffcc00", font=FONT)
            y += th + 2
            lines.append(text)
    return im, ", ".join(lines)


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


def grab(args, info, height):
    dev = args.device
    ctl(dev, "--set-ctrl", "bypass_mode=0,override_enable=0")
    ctl(dev, "--set-fmt-video=width=%d,height=%d,pixelformat=RG10" % (W, height))
    ctl(dev, "--set-ctrl", "auto_exposure=0")

    fd = os.open(dev, os.O_RDWR | os.O_NONBLOCK)
    req = bytearray(struct.pack("IIII4x", 4, CAPTURE, MMAP, 0))
    fcntl.ioctl(fd, VIDIOC_REQBUFS, req)
    maps = []
    for i in range(struct.unpack_from("I", req)[0]):
        b = v4l2_buffer(i)
        fcntl.ioctl(fd, VIDIOC_QUERYBUF, b)
        offset, length = struct.unpack_from("I", b, 64)[0], struct.unpack_from("I", b, 72)[0]
        maps.append(mmap.mmap(fd, length, mmap.MAP_SHARED, mmap.PROT_READ, offset=offset))
        fcntl.ioctl(fd, VIDIOC_QBUF, b)
    fcntl.ioctl(fd, VIDIOC_STREAMON, struct.pack("i", CAPTURE))

    shift, gains, result, shown, count, valid, last_gif = None, [None] * 3, None, time.time(), 0, 0, 0.0
    while not stop.is_set():
        if not select.select([fd], [], [], 3.0)[0]:
            print("no frame for 3 s", flush=True)
            continue
        newest = None
        while True:  # keep only the newest frame
            b = v4l2_buffer()
            try:
                fcntl.ioctl(fd, VIDIOC_DQBUF, b)
            except BlockingIOError:
                break
            if newest is not None:
                fcntl.ioctl(fd, VIDIOC_QBUF, newest)
            newest = b
        if newest is None:
            continue
        a = np.frombuffer(maps[struct.unpack_from("I", newest)[0]], np.uint16,
                          count=W * height).reshape(height, W)
        if shift is None:
            shift = 6 if int(a[:IMAGE_H:61, ::61].max()) > 1023 else 0
        rows = (a[IMAGE_H:] >> 8).astype(np.uint8)
        # strided reads from the capture buffer are slow, a copy is not
        image = np.array(a[:IMAGE_H])
        del a
        fcntl.ioctl(fd, VIDIOC_QBUF, newest)
        rgb = preview(image, shift, gains)

        row, header = find_header(rows, 1)
        if header and header["valid"]:
            try:
                outs = output_tensors(rows, row, header)
                if info.get("cpu", {}).get("post_processing"):
                    result = None
                elif info["task"] == "classification":
                    result = ("classes", best_classes(outs, info))
                else:
                    found = detections(outs, info, args.threshold)
                    result = ("boxes", found) if found is not None else None
                st["ms"] = struct.unpack_from("<I", rows[0], 36)[0] / 1000
                valid += 1
            except (ValueError, IndexError, struct.error):
                pass
        im, text = annotate(rgb, result)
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
    fcntl.ioctl(fd, VIDIOC_STREAMOFF, struct.pack("i", CAPTURE))
    os.close(fd)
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
    p.add_argument("--record", metavar="GIF", help="write a GIF and exit")
    p.add_argument("--seconds", type=float, default=5, help="length of the GIF")
    args = p.parse_args()

    m = re.search(r"Discrete %dx(\d+)" % W, ctl(args.device, "--list-formats-ext"))
    if not m or int(m.group(1)) <= IMAGE_H:
        p.error("%s has no mode with tensor lines" % args.device)
    info = network_file()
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
    worker = threading.Thread(target=grab, args=(args, info, int(m.group(1))), daemon=True)
    worker.start()
    while worker.is_alive() and not stop.is_set():
        time.sleep(0.2)
    stop.set()
    worker.join(timeout=5)


if __name__ == "__main__":
    main()
