# imx500-jetson

[![build](https://github.com/akandr/imx500-jetson/actions/workflows/build.yml/badge.svg)](https://github.com/akandr/imx500-jetson/actions/workflows/build.yml)

Linux driver for the Sony IMX500 (Raspberry Pi AI Camera) on NVIDIA Jetson.

The driver registers the sensor with NVIDIA's tegracam framework and
delivers RAW10 Bayer frames through V4L2 and Argus. By default the sensor
runs in its image-only mode and needs no firmware files. With the tensor
overlay the sensor also runs a neural network, and every frame carries the
output of the network in lines after the image.

| SSD MobileNet, object detection | YOLOv8n, object detection |
|---|---|
| ![People in a room with boxes](docs/demo-detection.gif) | ![Street with boxes](docs/demo-road.gif) |

| DeepLabV3+, segmentation | PoseNet, pose estimation |
|---|---|
| ![Street with class areas](docs/demo-segmentation.gif) | ![Driver with a skeleton](docs/demo-pose.gif) |

The camera films a monitor that plays video clips. The boxes, class areas
and skeletons are the output of the network in the sensor, drawn by
`tools/detectview.py`.

[Status](#status) | [Install](#install) | [Capture](#capture) |
[Argus](#argus) | [Neural network](#neural-network) |
[Jetson Nano](#jetson-nano) | [Jetson Xavier NX](#jetson-xavier-nx) |
[Test](#test) | [Notes](#notes) |
[Limitations](#limitations) | [Related](#related) |
[Origin and license](#origin-and-license)

## Status

Tested with one camera on a Jetson Orin Nano 8 GB devkit (P3767 + P3768)
and a Jetson Xavier NX devkit (P3668 + P3509), each in CAM0 and in CAM1,
and on a Jetson Nano 2GB devkit (P3448-0003 + P3542). Other Jetson boards
are not supported yet.

| Board | JetPack | L4T | Kernel | Raw V4L2 | Argus | Neural network |
|---|---|---|---|---|---|---|
| Nano 2GB | 4.6.6 | r32.7.6 | 4.9.337 | yes | yes | yes |
| Xavier NX | 5 | r35.6.5 | 5.10.216 | yes | yes | yes |
| Orin Nano | 6.2.2 | r36.5.0 | 5.15.185 | yes | yes | yes |
| Orin Nano | 7.2 | r39.2.1 | 6.8.12 | yes | yes | yes |

The sections [Jetson Nano](#jetson-nano) and
[Jetson Xavier NX](#jetson-xavier-nx) list what differs on those boards.

| Mode | Size | Default frame rate | Highest frame rate |
|---|---|---|---|
| 0 | 4032x3040 | 10 fps | 13.4 fps |
| 1 | 2016x1520, 2x2 binned | 30 fps | 50 fps |
| 2 | 3840x2160 | 15 fps | 18.7 fps |
| 3 | 1920x1080, 2x2 binned | 60 fps | 69 fps |

Modes 2 and 3 read the middle 2160 rows of the pixel array.

![ColorChecker frame](docs/colorchecker.jpg)

Part of a 4032x3040 frame converted with `tools/raw2png.py`.

## Install

Connect the camera to CAM0 or CAM1 with a 22-pin, 0.5 mm pitch camera
ribbon. The Nano takes the 22 to 15 pin ribbon. On the board:

```
git clone https://github.com/akandr/imx500-jetson
cd imx500-jetson
sudo ./install.sh
sudo reboot
```

| Option | Effect |
|---|---|
| `--cam1` | camera in CAM1 |
| `--dual` | a camera in each connector |
| `--tensors` | neural network, tensors in rows after the image, see [Neural network](#neural-network) |
| `--tensor-node` | neural network, tensors on a second video node, see [Tensor node](#tensor-node) |
| `--dkms` | DKMS builds the module, again after a kernel update |
| `--slow-i2c` | keep the I2C speed of the board, see [Loading](#loading) |
| `--stock-tuning` | leave out the ISP tuning of this repository, see [Colour](#colour) |

`--cam1` and `--dual` exclude each other, as do `--tensors` and
`--tensor-node`.

The installer builds the module, merges the device-tree overlay onto a
copy of the tree the board boots, and points the default entry of
`/boot/extlinux/extlinux.conf` at that copy. The previous `extlinux.conf`
is kept as `extlinux.conf.before-imx500`.

A [release](https://github.com/akandr/imx500-jetson/releases) carries the
source, the compiled overlays and one module for each L4T line. A
prebuilt module loads on the kernel named in `manifest.txt` only. On any
other kernel `install.sh` builds the module on the board.

To remove the driver:

```
sudo ./install.sh --uninstall
sudo reboot
```

### Orientation

The sensor node in `dt/orin/tegra234-p3767-imx500-overlay.dts` takes two
optional properties, `horizontal-mirror` and `vertical-flip`. Each changes
the Bayer order, so `pixel_phase` of both modes has to follow:

| Properties | `pixel_phase` |
|---|---|
| none | `rggb` |
| `horizontal-mirror` | `grbg` |
| `vertical-flip` | `gbrg` |
| both | `bggr` |

The driver does not probe when the two disagree. Run the installer again
after editing the overlay.

## Capture

The frame size selects the mode.

```
v4l2-ctl -d /dev/video0 --set-ctrl=exposure=33000,gain=64
v4l2-ctl -d /dev/video0 \
    --set-fmt-video=width=2016,height=1520,pixelformat=RG10 \
    --stream-mmap --stream-count=30 --stream-to=frames.raw
```

Samples are little-endian 16-bit words with the 10 data bits at the top.
On the Nano the 10 bits are at the bottom. The tools read both.
The Bayer order is RGGB. `tools/raw2png.py` converts a frame to a PNG
preview at half resolution, with a grey-world white balance and no colour
matrix:

```
tools/raw2png.py frames.raw 2016 1520 frame.png
```

| Control | Unit | Range |
|---|---|---|
| `exposure` | microseconds | up to 2000000 |
| `gain` | 1/16 | 16 to 5696. Analogue up to 356 (22x), digital above |
| `frame_rate` | 1/1000000 fps | 0.5 fps to the highest frame rate of the mode |

A stream starts at the default frame rate of its mode. A frame rate set
before the stream starts is applied only with `override_enable=1`. The
range of `frame_rate` follows the mode, so the format is set first:

```
v4l2-ctl -d /dev/video0 \
    --set-fmt-video=width=2016,height=1520,pixelformat=RG10
v4l2-ctl -d /dev/video0 --set-ctrl=override_enable=1,frame_rate=50000000
v4l2-ctl -d /dev/video0 --stream-mmap --stream-count=100
```

The exposure is limited to the frame period and follows it when the frame
rate changes. An exposure of 2 s needs the lowest frame rate:

```
v4l2-ctl -d /dev/video0 \
    --set-ctrl=override_enable=1,frame_rate=500000,exposure=2000000
```

Argus leaves `bypass_mode` and `override_enable` set. With `bypass_mode`
set a raw capture receives no frames. Clear both after an Argus session:

```
v4l2-ctl -d /dev/video0 --set-ctrl=bypass_mode=0,override_enable=0
```

### Test pattern

The control `test_pattern` replaces the image with a pattern from the
sensor:

| Value | Pattern |
|---|---|
| 0 | off |
| 1 | solid colour |
| 2 | eight vertical colour bars |
| 3 | colour bars that fade to grey |
| 4 | pseudorandom sequence (PN9) |

```
v4l2-ctl -d /dev/video0 --set-ctrl=test_pattern=2
```

![Test patterns 2, 3 and 4](docs/test-patterns.png)

Patterns 2, 3 and 4 in mode 0.

`red_pixel_value`, `green_red_pixel_value`, `blue_pixel_value` and
`green_blue_pixel_value` set the solid colour. They take 12 bits, and the
sensor sends the upper 10. A colour bar is 506 pixels wide in modes 0 and
1, and a frame of mode 1 shows the first four bars.

### Temperature

The sensor reports its temperature through a hwmon device named `imx500`.
The value is in millidegrees Celsius. The sensor measures only while it
streams, and a read without a stream fails with `ENODATA`.

```
cat "$(dirname "$(grep -l imx500 /sys/class/hwmon/hwmon*/name)")/temp1_input"
```

### Focus

The lens has a manual focus ring. `tools/focusview.py` runs on the board
and serves a web page with the live image, a 1:1 crop and a focus number
for the crop. A click on the image moves the crop. The lens is in focus
at the highest number.

```
python3 tools/focusview.py
```

The page is at `http://<board address>:8082/` and is open to every host
that reaches the board. The tool needs python3 with numpy and PIL.

## Argus

The camera also works through Argus and the ISP. The GStreamer element
comes from the package `nvidia-l4t-gstreamer`.

```
gst-launch-1.0 nvarguscamerasrc sensor-mode=1 num-buffers=30 ! \
    'video/x-raw(memory:NVMM),width=2016,height=1520,framerate=30/1' ! \
    nvjpegenc ! multifilesink location=frame_%02d.jpg
```

### Colour

NVIDIA ships no ISP tuning for the IMX500. `isp/imx500.isp` holds white
points and colour matrices for it, measured with a ColorChecker under
four light sources. The installer puts it in place.

On JetPack 4, 5 and 6 the file becomes
`/var/nvidia/nvcam/settings/camera_overrides.isp`, on top of the generic
tuning of Argus. An override file that is already there is kept.

On JetPack 7 Argus reads the tuning from a NITO file and ignores the
override file. The installer copies the file NVIDIA ships for the IMX477,
a sensor with the same pixel array, to
`/var/nvidia/nvcam/settings/imx500.nito` with the modes of this driver
and sets `NVCAMERA_NITO_PATH` for `nvargus-daemon`. The variable applies
to every camera Argus opens. At the next boot a service runs
`tools/make-nito.py --override isp/imx500.isp` once. The tool lets Argus
build its generic tuning with the override file and puts the result into
`imx500.nito`. With `--stock-tuning` the IMX477 copy stays.

A `camera_overrides.isp` written for another sensor stops Argus.

![ColorChecker through the ISP of the Orin with three tunings](docs/chart-isp-orin.jpg)

Orin with JetPack 7 under a neutral light.

![ColorChecker through the ISP of the Nano, generic tuning and override file](docs/chart-isp-nano.jpg)

Nano under a warm, a neutral and a cool light.

Mean CIE76 delta E of the 18 colour patches at equal lightness:

| Board | Lights | Generic tuning | IMX477 tuning | `isp/imx500.isp` |
|---|---|---|---|---|
| Orin, JetPack 7 | 2 | 9.9 to 11.4 | 6.3 to 7.9 | 4.5 to 4.8 |
| Orin, JetPack 6 | 3 | 9.3 to 13.5 | | 4.4 to 5.4 |
| Xavier NX | 4 | 11.7 to 14.8 | | 6.2 to 7.7 |
| Nano | 4 | 9.6 to 15.7 | | 3.9 to 6.2 |

In a mode with tensor lines Argus meters the exposure over the whole
frame, tensor lines included. In the 2016x1520 mode the colours shift. On
the Xavier NX the delta E with `isp/imx500.isp` rose from 7.8 to 9.1
under the cool light. With the metering limited to the image rows it was
7.7:

    gst-launch-1.0 nvarguscamerasrc aeregion="0 0 2016 1520 1" ! ...

The 4032x3040 mode showed no shift. With the tensor node the image
frame holds no tensor lines.

## Neural network

The IMX500 runs a neural network on its own processor and sends the
result with every frame. This needs the sensor firmware and a network
file. Neither is part of this repository. Raspberry Pi distributes both:
`imx500_loader.fpk` and `imx500_firmware.fpk` in the Debian package
`imx500-firmware`, and the network files in
[raspberrypi/imx500-models](https://github.com/raspberrypi/imx500-models).

```
sudo tools/get-firmware.sh
sudo ./install.sh --tensors
sudo reboot
```

`tools/get-firmware.sh` downloads the package and one network file,
checks the package against the checksum in Raspberry Pi's package index
and copies the files to `/lib/firmware`. The network file becomes
`imx500_network.rpk`. The default is the SSD MobileNet object detector.
Another file name from imx500-models can be given as an argument.

`--tensors` adds a second overlay. It appends lines for the tensors to
modes 0 and 1 and stops their frame rate at the default:

| Mode | Size | Image | Tensor lines | Frame rate |
|---|---|---|---|---|
| 0 | 4032x3168 | 4032x3040 | 128 | 0.5 to 10 fps |
| 1 | 2016x1776 | 2016x1520 | 256 | 0.5 to 30 fps |

Modes 2 and 3 stay as they are. They carry no tensor lines, and the
network does not run in them. `--tensor-node` is the other layout, see
[Tensor node](#tensor-node).

### Loading

The driver loads the firmware and `imx500_network.rpk` when it probes.
The module parameter `network` names another file. The first stream after
boot waits for the load.

A write to the sysfs file `network` of the sensor loads another network.
The write returns when the network is loaded. It fails with `EBUSY`
during a stream. The file reads back the name of the loaded network.

```
echo imx500_network_ssd_mobilenetv2_fpnlite_320x320_pp.rpk |
    sudo tee /sys/bus/i2c/drivers/imx500/*/network
```

The data goes to the sensor through the RP2040 of the camera module.
Over I2C a megabyte takes about 30 s. The RP2040 keeps the blocks in its
flash and sends them from there the next time, at 0.6 s for each
megabyte. The flash holds 12 MiB, and a new block replaces a random one,
so the first loads of a file get shorter: EfficientDet Lite0 (3.7 MB)
took 157 s, 33 s, 9 s, 5 s and 4 s. The kernel log gives the number of
blocks sent over I2C.

The installer sets the I2C bus of the camera connectors to 1 MHz.
`--slow-i2c` keeps the speed of the board.

The cache needs MD5 in the kernel (`CONFIG_CRYPTO_MD5`). Without it every
load goes over I2C.

A stream start in a mode with tensor lines fails when no network is
loaded. On JetPack 7 the next stream can then deliver no frames, and the
one after it works. A reboot after copying the firmware files avoids
this.

### Frame layout

The rows after the image hold one byte in the upper 8 bits of each 16-bit
sample. In mode 0 the first 2560 samples of a row carry data.

| Rows | Content |
|---|---|
| first | KPI line with the run times of the network |
| next | input tensor: a header row, then the image the network received |
| next | output tensors: a header row, then each tensor from a new row |
| last | PQ line |

The driver sets the CSI data type of the tensor lines to RAW10, and the
Tegra VI stores them as image lines.

A header marks its tensor as valid in the frames with a new result and
carries a count. The input tensor and the output tensors of one inference
have the same count, and the output can arrive one frame after the input.
The output tensors get the rows they need and the input tensor the other
rows of the mode. In a mode with too few rows for both, the frame holds
the first rows of the input tensor.

`tools/tensors.py` reads the tensors from a raw capture. It saves the
input tensor as a PNG and the output tensors as a NumPy archive:

```
v4l2-ctl -d /dev/video0 \
    --set-fmt-video=width=2016,height=1776,pixelformat=RG10 \
    --stream-mmap --stream-count=20 --stream-to=frames.raw
tools/tensors.py frames.raw 2016 1776 --input input.png --save output.npz
```

```
frame 18: input tensor input_7:0, 320x320x3
frame 19: output of ssdmobilenetv2fpnlite320x320_custom_pp_no_bg_mctq_Keras, network 13.6 ms, DSP 12.4 ms
  0 d_post_process/NMS:0 100x4: [0.722 0.005 0.996 0.215 0.961 0.43  0.997 0.458]
  1 d_post_process/NMS:0 100: [0.27  0.223 0.184 0.148 0.148 0.148 0.121 0.121]
  2 d_post_process/NMS:0 100: [ 1.  0. 61.  0.  0. 86.  0.  0.]
  3 d_post_process/NMS:0 1: [100.]
```

For this network the tensors are 100 boxes, their scores, their class
numbers and a count.

### Tensor node

`sudo ./install.sh --tensor-node` puts the tensors on a second video
node. The sensor sends them on virtual channel 1 of the CSI link. The
image modes keep their size and inference runs in all four.

| Node | Name | Frames |
|---|---|---|
| `/dev/video0` | `vi-output, imx500 9-001a` | image |
| `/dev/video1` | `vi-output, imx500-dnn 9-001b` | 2560x256, the tensor rows of one sensor frame |

With inference the modes run at 10, 30, 12 and 36 fps. The sensor
streams while either node streams. A tensor frame is read like the rows
of the layout above:

```
v4l2-ctl -d /dev/video1 --stream-mmap --stream-count=20 --stream-to=tensors.raw
tools/tensors.py tensors.raw 2560 256 --save output.npz
```

`tools/detectview.py` finds the tensor node and draws its results on the
image of any mode. With the eight networks of the table below no image
frame was flagged in any mode. An input tensor that needs more rows than
the output tensors leave free, as in the YOLO files, arrives cut.

With DeepLabV3+ the VI flags about one tensor frame in 12 at 25 and
30 fps. None of the flagged frames carried a result. At 20 fps and below
no frame was flagged. In a frame without a new result the firmware sends
the tensor lines at the end of the frame and cuts them when the next
frame starts. Readers skip a buffer with the error flag, as the tools
here do.

### Networks

Eight files of imx500-models were run. The table gives the frames that
carry a new result.

| File | Output tensors | Mode 1, 30 fps | Mode 0, 10 fps |
|---|---|---|---|
| `imx500_network_ssd_mobilenetv2_fpnlite_320x320_pp.rpk` | 100 boxes | every second frame | every frame |
| `imx500_network_efficientdet_lite0_pp.rpk` | 100 boxes | every second frame | every frame |
| `imx500_network_nanodet_plus_416x416_pp.rpk` | 300 boxes | every second frame | every frame |
| `imx500_network_yolov8n_pp.rpk` | 300 boxes | every fourth frame | every second frame |
| `imx500_network_yolo11n_pp.rpk` | 300 boxes | every fourth frame | every second frame |
| `imx500_network_posenet.rpk` | keypoint maps of 23x31 cells | every frame | every frame |
| `imx500_network_higherhrnet_coco.rpk` | three tensors of 30x17 values | every sixth frame | every third frame |
| `imx500_network_deeplabv3plus.rpk` | class map of 320x320 cells | every third frame | every second frame |

The output of two networks was compared with float models that received
the input tensor of the same inference. The class scores of SqueezeNet
1.0 follow those of the torchvision model with a correlation of 0.997
over 360 frames. Each of 574 boxes of EfficientDet Lite0 has a box of the
same class in the output of the `effdet` model, with a median IoU of
0.92.

With `--tensors` the input tensors of SSD MobileNet and EfficientDet
Lite0 fit into the tensor lines of both modes, and the input tensor of
HigherHRNet into those of mode 1. Of the other input tensors the frame
holds the first rows.

The Tegra VI flags some frames as errors when a network sends more than
154 lines of output tensors in mode 1 or more than 60 in mode 0. The
image of such a frame is complete. The driver warns at the load.
DeepLabV3+ needs 81 lines in mode 0, and 6 of 600 frames were flagged.

### Live view

`tools/detectview.py` runs on the board and serves a web page with the
image of mode 1 and the results drawn on it:

| Task of the network | Drawing |
|---|---|
| object detection | boxes with label and score |
| classification | the three best classes |
| pose estimation (PoseNet, HigherHRNet) | skeletons, and a face box from the keypoints of nose, eyes and ears |
| segmentation | class areas with a legend |

The task and the labels come from the network file. Boxes are drawn for
networks with the post-processing built in, such as the `_pp` files of
imx500-models. The YOLO files carry no description. They need
`--bbox-order xy` and get the COCO class names.

```
python3 tools/detectview.py --threshold 0.5
```

The page is at `http://<board address>:8083/` and is open to every host
that reaches the board. `--record FILE.gif` writes the annotated frames
to an animated GIF, and the page has a button for the same. The tool
switches the auto exposure of the sensor on while it runs. On the Orin
Nano it shows 20 to 25 frames per second. It needs python3 with numpy and
PIL.

### GStreamer

`tools/gstdetect.py` runs a GStreamer pipeline on 1008x760 frames that
carry the boxes of a detection network as `GstAnalyticsRelationMeta`. The
default pipeline draws them with the `objectdetectionoverlay` element of
GStreamer and opens a window:

```
tools/gstdetect.py "videoconvert ! objectdetectionoverlay ! videoconvert ! autovideosink"
```

The script delivers 20 to 24 frames per second on the Orin Nano. It needs
GStreamer 1.24. JetPack 6 has 1.20.

### Auto exposure

In the modes with tensor lines the firmware of the sensor can set
exposure and gain. `auto_exposure=0` selects auto mode. Manual mode,
`auto_exposure=1`, is the default.

```
v4l2-ctl -d /dev/video0 --set-ctrl=auto_exposure=0
```

In auto mode the `exposure` and `gain` controls have no effect on the
image. Their values apply again in manual mode. The driver limits the
exposure of the sensor to the frame period, and the frame rate stays as
set.

`auto_exposure_bias` moves the target in steps of 1/3 EV. Entry 6 of its
menu is 0 EV, entry 0 is -2 EV and entry 12 is +2 EV. After a step of
1 EV the image settled in 0.7 s at 30 fps.

In modes 2 and 3 the firmware does not regulate, and `exposure` and `gain`
apply in both settings of `auto_exposure`. With the tensor node it
regulates in all four modes.

Argus controls exposure and gain and needs manual mode. It delivers the
frames of both tensor modes, and the ISP treats the tensor lines as image
lines.

### Network input

The network receives the image, scaled by the sensor, with the
exposure and gain of the stream. The raw image carries no white balance.

In manual mode the module parameters `wb_red` and `wb_blue` set the gains
of red and blue against green for the network input, in units of 1/256.
The defaults 534 and 428 are the gains for 4500 K in the IMX500 tuning
file of Raspberry Pi's libcamera. A new value applies from the next
stream start.

```
echo 620 | sudo tee /sys/module/imx500/parameters/wb_red
```

In auto mode the sensor balances the colours of the network input, and
the two parameters are unused.

A network file sets a gain and an offset for each channel of the network
input. `tools/netinput.py` prints them and writes a copy for another
mean and standard deviation, by default the ImageNet values:

```
tools/netinput.py imx500_network_mnasnet1.0.rpk mnasnet_norm.rpk --step 1/32
```

`tools/tensors.py` prints the step of the input tensor. The published
MnasNet 1.0 file sets gain 1 and offset -128. Its class scores follow
torchvision MnasNet 1.0 with a correlation of 0.85 over 180 frames. The
scores of the copy follow it with 0.99.

### Inference window

By default the network receives the whole pixel array, 4056x3040.
`inference_window` selects a part of it as left, top, width and height:

```
echo "1014 760 2028 1520" | sudo tee /sys/bus/i2c/drivers/imx500/*-001a/inference_window
```

The sensor scales the window to the input size of the network. A write
takes effect in a running stream. The live view and `gstdetect.py` place
the results by the window.

### Own networks

A model becomes a network file in three steps: quantisation with Sony's
Model Compression Toolkit, conversion with `imxconv-pt` of the
`imx500-converter` package, and packaging with `imx500-package` of
Raspberry Pi's `imx500-tools` package. The
[AI Camera documentation](https://www.raspberrypi.com/documentation/accessories/ai-camera.html)
of Raspberry Pi describes them. The first two steps run on a PC. The
packager is an arm64 program and runs on the board with Java 17 or newer:

```
tools/get-packager.sh ~/imx500-tools
~/imx500-tools/usr/bin/imx500-package -i packerOut.zip -o out
sudo cp out/network.rpk /lib/firmware/imx500_network_own.rpk
```

The packaged file gives the network the 8-bit pixel value, or that
value less 128 when the input of the model is signed. Another
normalisation goes into the model, or into the file with
`tools/netinput.py`. torchvision SqueezeNet 1.0 with the ImageNet
normalisation folded into its first convolution went through these steps.
Its class scores in the sensor follow the float model with a correlation
of 0.998 over 360 frames.

## Jetson Nano

The installer takes `--tensors`, `--dkms`, `--slow-i2c` and
`--stock-tuning` on the Nano.
The board has one camera connector.

With `--tensors` every mode carries tensor rows:

| Mode | Frame | Image | Tensor rows | Frame rate |
|---|---|---|---|---|
| 0 | 4032x3616 | 4032x3040 | 576 | 6 to 10 fps |
| 1 | 2016x2304 | 2016x1520 | 784 | 6 to 30 fps |
| 2 | 3840x2416 | 3840x2160 | 256 | 6 to 12 fps |
| 3 | 1920x1896 | 1920x1080 | 816 | 6 to 36 fps |

Modes 0, 1 and 3 have room for the input tensor of the eight tested
networks, mode 2 for some of them.

- The tensor node is not available. The VI of the Tegra X1 does not
  separate virtual channel 1.
- The lowest frame rate is 6 fps and the longest exposure 166 ms. The VI
  drops a frame that takes more than 200 ms.
- The I2C adapter takes messages of up to 4096 bytes, one byte short of
  a write to the flash of the RP2040. A block that is not in the flash
  goes to the sensor directly and is not saved.
- `tools/detectview.py` shows 8 frames per second.

### Image and tensors as two devices

`tools/split.py` writes the frames of mode 1 to two v4l2loopback devices:
the image as RGB3 at 1008x760 and the tensor rows as Y16.

```
sudo apt install v4l2loopback-dkms
sudo modprobe v4l2loopback devices=2 video_nr=10,11
tools/split.py --image /dev/video10 --tensors /dev/video11 &
v4l2-ctl -d /dev/video11 --stream-mmap --stream-count=4 --stream-to=t.raw
tools/tensors.py t.raw 2016 784 --image-height 0
```

On the Nano with v4l2loopback 0.10 the tensor device carried 30 frames
per second and the image device 15. GStreamer read the image device with
`v4l2src`.

## Jetson Xavier NX

The driver builds for kernel 5.10 without changes. The installer takes
every option. The modes, the frame rates and the tensor layouts are those
of the Orin.

- The tensor node takes the VI channel of the other connector.
- Argus reads `isp/imx500.isp` as its override file, as on JetPack 6.
- `tools/split.py` carries 30 tensor frames and 16 image frames per second
  with v4l2loopback 0.12.
- `tools/gstdetect.py` does not run. L4T r35 has GStreamer 1.16.

## Test

```
sudo tests/capture-check.sh
sudo tests/reload-check.sh
```

`capture-check.sh` checks every mode: frame rate at the default and the
highest setting with no frame missing, the solid-colour test pattern
pixel for pixel, the sensor temperature, the frames Argus delivers and
the kernel log for VI errors. With a tensor layout it also checks the
output tensors, the auto exposure and a change of network.

`reload-check.sh` removes and loads the module three times and checks
the control defaults and the frame rate after each load.

## Notes

The camera module carries an RP2040 on the sensor's I2C bus, at address
0x40. It controls the reset and the clock of the sensor and passes the
firmware to it. The driver sends the commands to the RP2040, and no
separate bridge driver is needed.

Modes 0 and 1 are cropped from the sensor's native 4056 and 2028 pixel
widths to a multiple of 32. At the native widths the Tegra VI drops the
end of some lines.

The Raspberry Pi driver keeps at least 1117 lines of vertical blanking,
and the default frame rates of modes 0 and 1 are its highest. The highest
frame rates of this driver leave 60 lines. On the camera tested, frames
arrived intact down to 42 lines.

A control call on the video device takes 0.6 to 1.9 s while a stream of
mode 0 runs on JetPack 7, and 6 ms in mode 1.

## Limitations

- The output of the networks other than SqueezeNet and EfficientDet Lite0
  was checked by eye against the scene.
- With the IMX477 tuning frames turn magenta towards the edges.
  `isp/imx500.isp` was measured on one camera.
- Auto exposure needs the firmware and a mode with tensor lines, or the
  tensor node. It switches together with the white balance of the
  network input.
- On the Orin `--tensor-node` ran in CAM1. `tools/gstdetect.py` needs
  `--tensors`.
- `--dual` ran with one camera, in CAM1.
- `imx500-package` ran on JetPack 7 only.

## Related

[ov5647-jetson](https://github.com/akandr/ov5647-jetson) is a driver for the
OV5647 (Raspberry Pi Camera v1) on the same Jetson boards.

## Origin and license

GPL-2.0, see [LICENSE](LICENSE).

Copyright (C) 2026 Artur Andrzejczak.

Development was assisted with Claude.

The driver is new code for the tegracam framework. It builds on:

| Source | License | Taken from it |
|---|---|---|
| [`imx500.c`](https://github.com/raspberrypi/linux/blob/rpi-6.12.y/drivers/media/i2c/imx500.c), Raspberry Pi kernel | GPL-2.0 | register sequences, timing constants, start-up order, firmware download sequence |
| [`spi-rp2040-gpio-bridge.c`](https://github.com/raspberrypi/linux/blob/rpi-6.12.y/drivers/spi/spi-rp2040-gpio-bridge.c), Raspberry Pi kernel | GPL-2.0+ | RP2040 command format and block cache protocol |
| [`imx500_tensor_parser.cpp`](https://github.com/raspberrypi/libcamera/tree/next/src/ipa/rpi/cam_helper/imx500_tensor_parser) and `imx500.json`, Raspberry Pi libcamera | BSD-2-Clause | layout of the tensor lines, default white balance gains |
| [`imx500.py`](https://github.com/raspberrypi/picamera2/blob/main/picamera2/devices/imx500/imx500.py) and [`postprocess_highernet.py`](https://github.com/raspberrypi/picamera2/blob/main/picamera2/devices/imx500/postprocess_highernet.py), picamera2 | BSD-2-Clause | keys of the network description, HigherHRNet tensor layout and thresholds |
| `posenet_decoder.cpp`, Sony [aitrios-rpi-application-module-library](https://github.com/SonySemiconductorSolutions/aitrios-rpi-application-module-library) | Apache-2.0 | PoseNet tensor layout, skeleton edges, clipping of the offsets |
| [`libcamera_image_sensor_register.h`](https://github.com/SonySemiconductorSolutions/senscord-rpicam-imx500/blob/main/public/component/libcamera_image/src/libcamera_image_sensor_register.h), Sony senscord-rpicam-imx500 | Apache-2.0 | temperature and auto exposure registers with their units |
| `imx219.c` and its overlay, NVIDIA Jetson Linux | GPL-2.0 | structure of the tegracam glue and of the device-tree overlay |

The source files name the copyright holders.

The Argus tuning file is built on the board from the file NVIDIA installs
there and from the configuration Argus writes. This repository holds no
NVIDIA tuning data.

The animations at the top show parts of `classroom.mp4` and
`driver-action-recognition.mp4` from Intel's
[sample-videos](https://github.com/intel-iot-devkit/sample-videos),
CC BY 4.0, and of
[City Driving 4K: Kraków Poland 2024](https://commons.wikimedia.org/wiki/File:City_Driving_4K-_Krak%C3%B3w_Poland_2024.webm)
by Relaxing Roads 4K, CC BY 3.0. The clips were filmed from a monitor, cut
and scaled, and the results of the networks were drawn on them.
