#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
# Copyright (C) 2026 Artur Andrzejczak <andrzejczak.artur@gmail.com>
"""Live focus page for the IMX500 over raw V4L2. Runs on the board.

  tools/focusview.py [PORT] [/dev/videoN]    ->  http://<board>:8082/

The page shows the whole frame, a 1:1 crop of it and a focus number for
the crop. A click on the whole frame moves the crop. The number is the
gradient energy of the green samples divided by their squared mean, so
it does not follow exposure. The lens is in focus at the highest value.

The page is served to every host that reaches the board.
Needs numpy and PIL. Uses mode 0 (4032x3040, 10 fps).
"""
import fcntl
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
from PIL import Image

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8082
DEV = sys.argv[2] if len(sys.argv) > 2 else "/dev/video0"
W, H = 4032, 3040
BLACK = 64
FULL = 1023 - BLACK
CW, CH = 800, 600
EXP_STEP = 10000  # one half period of 50 Hz mains, in microseconds
GAIN_MIN, GAIN_MAX = 16, 356

st = dict(cx=W // 2, cy=H // 2, exp=20000, gain=16, ae=True, focus=0.0,
          fps=0.0, level=0.0, frames=0)
jpeg = {"full": None, "crop": None}
# A browser splits the stream wherever the boundary occurs. A short one
# also occurs in the JPEG data.
BOUNDARY = "imx500-jpeg-frame"
cond = threading.Condition()
stop = threading.Event()

# V4L2 ioctls and struct v4l2_buffer for a 64-bit kernel
VIDIOC_REQBUFS, VIDIOC_QUERYBUF = 0xC0145608, 0xC0585609
VIDIOC_QBUF, VIDIOC_DQBUF = 0xC058560F, 0xC0585611
VIDIOC_STREAMON, VIDIOC_STREAMOFF = 0x40045612, 0x40045613
CAPTURE, MMAP = 1, 1

LUT = (np.clip(np.arange(1024) / 1023.0, 0, 1) ** (1 / 2.2) * 255).astype(np.uint8)
yy, xx = np.indices((CH - 2, CW - 2))
NOT_GREEN = (yy + xx) % 2 == 0  # red and blue sites of an RGGB crop




class ThreadingHTTPServer(ThreadingMixIn, HTTPServer):
    """In http.server from Python 3.7. L4T r32 has Python 3.6."""
    daemon_threads = True

def ctl(*args):
    subprocess.run(["v4l2-ctl", "-d", DEV, *args],
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def v4l2_buffer(index=0):
    b = bytearray(88)
    struct.pack_into("II", b, 0, index, CAPTURE)
    struct.pack_into("I", b, 60, MMAP)
    return b


def tone(x, white):
    return LUT[np.clip(x * (1023.0 / max(white, 1.0)), 0, 1023).astype(np.uint16)]


def encode(arr, quality):
    out = io.BytesIO()
    Image.fromarray(arr).save(out, "JPEG", quality=quality)
    return out.getvalue()


def energy(p):
    dx = p[:, 1:] - p[:, :-1]
    dy = p[1:, :] - p[:-1, :]
    return float((dx * dx).mean() + (dy * dy).mean())


def auto_exposure(p99):
    """Keep the 99th percentile of green between 45 and 85 % of full scale."""
    if 0.45 * FULL < p99 < 0.85 * FULL:
        return False
    total = st["exp"] * st["gain"] / 16.0 * (0.65 * FULL) / max(p99, 4.0)
    if total < EXP_STEP:
        exp, gain = max(int(total), 200), GAIN_MIN
    else:
        exp = min(max(int(total / EXP_STEP), 1), 4) * EXP_STEP
        gain = int(round(16.0 * total / exp))
        if gain > GAIN_MAX:
            exp = min(max(int(total / (GAIN_MAX / 16.0) / EXP_STEP) + 1, 4), 9) * EXP_STEP
            gain = int(round(16.0 * total / exp))
        gain = min(max(gain, GAIN_MIN), GAIN_MAX)
    if exp == st["exp"] and gain == st["gain"]:
        return False
    st["exp"], st["gain"] = exp, gain
    ctl("--set-ctrl", "exposure=%d,gain=%d" % (exp, gain))
    return True


def overview(a, shift):
    """Whole frame at a quarter of the resolution. Reads from the capture
    buffer are slow, so this runs on every third frame only."""
    r = (a[0::4, 0::4] >> shift).astype(np.float32) - BLACK
    g = (a[0::4, 1::4] >> shift).astype(np.float32) - BLACK
    b = (a[1::4, 1::4] >> shift).astype(np.float32) - BLACK
    gs = g[::3, ::3]
    gm = float(np.mean(gs))
    r *= gm / max(float(np.mean(r[::3, ::3])), 1.0)
    b *= gm / max(float(np.mean(b[::3, ::3])), 1.0)
    p99 = float(np.percentile(gs, 99))
    full = encode(tone(np.stack([r, g, b], -1), p99 * 1.1), 80)
    with cond:
        jpeg["full"] = full
        st["level"] = p99 / FULL
        cond.notify_all()
    return p99


def crop_and_focus(a, shift):
    x0 = min(max(st["cx"] - CW // 2, 0), W - CW) & ~1
    y0 = min(max(st["cy"] - CH // 2, 0), H - CH) & ~1
    c = (a[y0:y0 + CH, x0:x0 + CW] >> shift).astype(np.float32) - BLACK
    gr, gb = c[0::2, 1::2], c[1::2, 0::2]
    mean = max(float(gr.mean() + gb.mean()) / 2, 1.0)
    focus = 1e4 * (energy(gr) + energy(gb)) / (2 * mean * mean)
    lum = c[1:-1, 1:-1].copy()
    avg = (c[:-2, 1:-1] + c[2:, 1:-1] + c[1:-1, :-2] + c[1:-1, 2:]) * 0.25
    lum[NOT_GREEN] = avg[NOT_GREEN]
    crop = encode(tone(lum, float(np.percentile(lum[::4, ::4], 99.5))), 92)

    with cond:
        jpeg["crop"] = crop
        st["focus"] = focus
        st["roi"] = [x0 / W, y0 / H, CW / W, CH / H]
        st["frames"] += 1
        cond.notify_all()


def grab():
    ctl("--set-ctrl", "bypass_mode=0,override_enable=0")
    # the frame of a tensor overlay has rows after the image
    out = subprocess.run(["v4l2-ctl", "-d", DEV, "--list-formats-ext"],
                         stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                         universal_newlines=True).stdout
    m = re.search(r"Discrete %dx(\d+)" % W, out)
    fh = int(m.group(1)) if m else H
    ctl("--set-fmt-video=width=%d,height=%d,pixelformat=RG10" % (W, fh))
    ctl("--set-ctrl", "auto_exposure=0")
    ctl("--set-ctrl", "exposure=%d,gain=%d" % (st["exp"], st["gain"]))

    fd = os.open(DEV, os.O_RDWR | os.O_NONBLOCK)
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

    shift, settle, shown, t_proc, dropped, count = None, 0, time.time(), 0.0, 0, 0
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
                dropped += 1
            newest = b
        if newest is None:
            continue
        t0 = time.time()
        a = np.frombuffer(maps[struct.unpack_from("I", newest)[0]], np.uint16,
                          count=W * fh).reshape(fh, W)[:H]
        if shift is None:
            shift = 6 if int(a[::61, ::61].max()) > 1023 else 0
        crop_and_focus(a, shift)
        p99 = overview(a, shift) if st["frames"] % 3 == 1 else None
        del a
        fcntl.ioctl(fd, VIDIOC_QBUF, newest)
        now = time.time()
        t_proc = 0.8 * t_proc + 0.2 * (now - t0)
        count += 1
        if settle:
            settle -= 1
        elif p99 is not None and st["ae"] and auto_exposure(p99):
            settle = 6
        if now - shown > 2:
            st["fps"] = count / (now - shown)
            shown, count = now, 0
            print("focus %7.1f  exposure %6d us  gain %4.1f  level %3.0f %%  %4.1f fps  crop %d,%d  work %.0f ms  dropped %d"
                  % (st["focus"], st["exp"], st["gain"] / 16.0, 100 * st["level"],
                     st["fps"], st["cx"], st["cy"], 1e3 * t_proc, dropped), flush=True)
    fcntl.ioctl(fd, VIDIOC_STREAMOFF, struct.pack("i", CAPTURE))
    os.close(fd)


PAGE = b"""<!doctype html><meta charset=utf-8><title>IMX500 focus</title>
<style>
body{background:#111;color:#eee;font:15px sans-serif;margin:8px}
.row{display:flex;gap:8px;align-items:flex-start;flex-wrap:wrap}
#wrap{position:relative;flex:1 1 600px;max-width:1008px;cursor:crosshair}
#wrap img{width:100%;display:block}
#box{position:absolute;border:2px solid #fc0;pointer-events:none}
#crop{image-rendering:pixelated}
#f{font:bold 96px monospace;color:#6f6}#m{font:bold 48px monospace;color:#fc0}
button{font-size:18px;padding:6px 14px;margin-left:10px}
canvas{background:#000;display:block;margin-top:6px;width:100%;height:160px}
</style>
<div class=row>
 <div id=wrap><img id=full src="/full"><div id=box></div></div>
 <div><img id=crop src="/crop"><div>1:1 crop, click the left image to move it</div></div>
</div>
<div>focus <span id=f>-</span> &nbsp; max <span id=m>-</span>
 <button onclick="best=0;hist=[]">reset max</button>
 <label><input type=checkbox id=ae checked onchange="fetch('/ae?on='+(this.checked?1:0))"> auto exposure</label>
 <button onclick="fetch('/quit');document.title='closed';this.textContent='closed'">Done</button>
 <span id=info></span></div>
<canvas id=cv width=1800 height=160></canvas>
<script>
let best=0,hist=[];
const fit=()=>{document.body.style.zoom=Math.max(1,innerWidth/1920)};fit();onresize=fit;
const cv=document.getElementById('cv'),x=cv.getContext('2d');
document.getElementById('wrap').onclick=e=>{const r=e.currentTarget.getBoundingClientRect();
 fetch('/roi?x='+((e.clientX-r.left)/r.width)+'&y='+((e.clientY-r.top)/r.height));best=0;hist=[];};
setInterval(async()=>{let s;try{s=await(await fetch('/stat')).json()}catch(e){return}
 const v=s.focus;best=Math.max(best,v);hist.push(v);if(hist.length>600)hist.shift();
 document.getElementById('f').textContent=v.toFixed(1);
 document.getElementById('m').textContent=best.toFixed(1);
 document.getElementById('f').style.color=v>0.97*best?'#6f6':'#f66';
 document.getElementById('info').textContent=' exposure '+(s.exp/1000)+' ms, gain '+(s.gain/16).toFixed(1)+
  ', level '+(100*s.level).toFixed(0)+' %, '+s.fps.toFixed(1)+' fps';
 const b=document.getElementById('box'),q=s.roi;if(q){b.style.left=100*q[0]+'%';b.style.top=100*q[1]+'%';
  b.style.width=100*q[2]+'%';b.style.height=100*q[3]+'%';}
 x.clearRect(0,0,cv.width,cv.height);const top=Math.max(best,1e-6)*1.05;
 x.strokeStyle='#fc0';x.beginPath();const yb=cv.height*(1-best/top);x.moveTo(0,yb);x.lineTo(cv.width,yb);x.stroke();
 x.strokeStyle='#6f6';x.lineWidth=2;x.beginPath();
 hist.forEach((h,i)=>{const px=i*cv.width/600,py=cv.height*(1-h/top);i?x.lineTo(px,py):x.moveTo(px,py)});x.stroke();
},150);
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
        q = parse_qs(url.query)
        if url.path == "/":
            self.reply(PAGE, "text/html")
        elif url.path == "/stat":
            self.reply(json.dumps(st).encode(), "application/json")
        elif url.path == "/roi":
            st["cx"] = int(float(q["x"][0]) * W)
            st["cy"] = int(float(q["y"][0]) * H)
            self.reply(b"ok")
        elif url.path == "/ae":
            st["ae"] = q["on"][0] == "1"
            self.reply(b"ok")
        elif url.path == "/quit":
            self.reply(b"ok")
            stop.set()
        elif url.path in ("/full", "/crop"):
            self.stream(url.path[1:])
        else:
            self.send_error(404)

    def stream(self, name):
        self.send_response(200)
        self.send_header("Content-Type", "multipart/x-mixed-replace; boundary=" + BOUNDARY)
        self.end_headers()
        last = None
        try:
            while not stop.is_set():
                with cond:
                    cond.wait_for(lambda: jpeg[name] is not last, timeout=2)
                    j = jpeg[name]
                if j is None or j is last:
                    continue
                last = j
                self.wfile.write(b"--%s\r\nContent-Type: image/jpeg\r\nContent-Length: %d\r\n\r\n"
                                 % (BOUNDARY.encode(), len(j)) + j + b"\r\n")
        except (BrokenPipeError, ConnectionResetError):
            pass


def main():
    for sig in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
        signal.signal(sig, lambda *a: stop.set())
    server = ThreadingHTTPServer(("", PORT), Handler)
    server.daemon_threads = True
    threading.Thread(target=server.serve_forever, daemon=True).start()
    worker = threading.Thread(target=grab, daemon=True)
    worker.start()
    print("http://0.0.0.0:%d/" % PORT, flush=True)
    while worker.is_alive() and not stop.is_set():
        time.sleep(0.2)
    stop.set()
    worker.join(timeout=3)
    print("final focus %.1f, exposure %d us, gain %.1f"
          % (st["focus"], st["exp"], st["gain"] / 16.0), flush=True)


main()
