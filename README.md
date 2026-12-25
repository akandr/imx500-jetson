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

## Status

Tested on a Jetson Orin Nano 8 GB devkit (P3767 + P3768) with one camera,
in CAM0 and in CAM1, and on a Jetson Nano 2GB devkit (P3448-0003 +
P3542). Other Jetson boards are not supported yet.

| Board | JetPack | L4T | Kernel | Raw V4L2 | Argus | Neural network |
|---|---|---|---|---|---|---|
| Nano 2GB | 4.6.6 | r32.7.6 | 4.9.337 | yes | yes | yes |
| Orin Nano | 6.2.2 | r36.5.0 | 5.15.185 | yes | yes | yes |
| Orin Nano | 7.2 | r39.2.1 | 6.8.12 | yes | yes | yes |

The section [Jetson Nano](#jetson-nano) lists what differs on that board.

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

For a camera in CAM1 run `sudo ./install.sh --cam1`. `--dual` is for a
camera in each connector. With `--dkms` the module is built by DKMS, and
the DKMS hook of the kernel package builds it again. The options can be
combined, except `--cam1` with `--dual`.

The installer builds the module, merges the device-tree overlay onto a
copy of the tree the board boots, and points the default entry of
`/boot/extlinux/extlinux.conf` at that copy. The previous `extlinux.conf`
is kept as `extlinux.conf.before-imx500`.

To remove the driver:

```
sudo ./install.sh --uninstall
sudo reboot
```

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

## Test pattern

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

## Temperature

The sensor reports its temperature through a hwmon device named `imx500`.
The value is in millidegrees Celsius. The sensor measures only while it
streams, and a read without a stream fails with `ENODATA`.

```
cat "$(dirname "$(grep -l imx500 /sys/class/hwmon/hwmon*/name)")/temp1_input"
```

## Focus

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

NVIDIA ships no ISP tuning for the IMX500. The driver uses the tuning of
the IMX477, a sensor with the same 4056x3040 pixels of 1.55 um.

On JetPack 6 the overlay selects that tuning with its `badge` property.
On JetPack 7 the installer runs `tools/make-nito.py`. The tool copies the
IMX477 tuning file of the board to
`/var/nvidia/nvcam/settings/imx500.nito` and replaces its mode list with
the modes of this driver. The installer then adds a drop-in that sets
`NVCAMERA_NITO_PATH` for `nvargus-daemon`. The variable applies to every
camera Argus opens.

Argus does not start with a `camera_overrides.isp` in
`/var/nvidia/nvcam/settings` that was written for another sensor.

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

The data goes to the sensor through the RP2040 of the camera module, at
32 to 45 s for each megabyte over I2C. The RP2040 saves the blocks in its
flash and sends them from there the next time, at 0.6 s for each
megabyte. On the camera tested the flash holds 1536 blocks of 8183 bytes,
and a saved block replaces a random one. A file loses blocks to later
uploads and to its own, and its next loads send them again:

| Load of EfficientDet Lite0 (3718 kB, 458 blocks) | Blocks over I2C | Time |
|---|---|---|
| first | 425 | 157.1 s |
| second | 76 | 32.7 s |
| third | 10 | 8.8 s |
| fourth | 3 | 5.3 s |
| fifth | 1 | 3.8 s |

The kernel log gives the number of blocks with every load. The loads of
the table ran at the bus speed of the board, 0.37 s for a block. The
installer sets the I2C bus of the camera connectors to 1 MHz, and a block
takes 0.24 s. `--slow-i2c` keeps the speed of the board.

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
frame was flagged in any mode. DeepLabV3+ had 9 % of the tensor frames
flagged at 30 and 36 fps, none of them with a result. An input tensor
that needs more rows than the output tensors leave free, as in the YOLO
files, arrives cut. Starting the image node under a running tensor node
costs one flagged frame.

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

The input tensors of SSD MobileNet and EfficientDet Lite0 fit into the
tensor lines of both modes. The input tensor of HigherHRNet fits into
those of mode 1. Of the other input tensors the frame holds the first
rows.

In a frame without a new result the firmware sends the tensor lines at
the end of the frame and cuts a frame that runs late. The Tegra VI
returns a cut frame with the error flag of the buffer. The image of such
a frame is complete. Frames arrived whole with up to 154 lines of output
tensors in mode 1 and up to 60 in mode 0. The driver warns when a network
needs more. DeepLabV3+ needs 81 lines in mode 0, and the VI flagged 6 of
600 frames there.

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

## Orientation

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

## Jetson Nano

The installer takes `--tensors`, `--dkms` and `--slow-i2c` on the Nano.
The board has one camera connector.

With `--tensors` every mode carries tensor rows:

| Mode | Frame | Image | Tensor rows | Frame rate |
|---|---|---|---|---|
| 0 | 4032x3616 | 4032x3040 | 576 | 6 to 10 fps |
| 1 | 2016x2304 | 2016x1520 | 784 | 6 to 30 fps |
| 2 | 3840x2416 | 3840x2160 | 256 | 6 to 12 fps |
| 3 | 1920x1896 | 1920x1080 | 816 | 6 to 36 fps |

Modes 0, 1 and 3 have room for the input tensor of the eight tested
networks, mode 2 for some of them. Mode 2 gave VI errors with 336 rows.
DeepLabV3+, HigherHRNet, YOLOv8n and PoseNet streamed 300 to 1080 frames
in each mode with no frame missing and no VI error.

- The tensor node is not available. With an overlay for it the second
  video node delivered frames without tensor lines, and the image node
  lost frames.
- The lowest frame rate is 6 fps and the longest exposure 166 ms. The VI
  of the Tegra X1 drops a frame that takes more than 200 ms. Frames
  arrived at 5 fps and none at 4.8 fps.
- The I2C adapter takes messages of up to 4096 bytes, one byte short of
  half a block for the flash of the RP2040. A block that is not in the
  flash goes to the sensor directly and is not saved. PoseNet (1661 kB)
  loaded in 16.1 s with 140 blocks over I2C at 1 MHz.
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

## Test

```
sudo tests/capture-check.sh
sudo tests/reload-check.sh
```

The first script measures the frame rate of each mode at the default and the
highest setting, and of modes 0 and 1 at the lowest, and checks that no
frame is missing. It compares a frame of the solid-colour test pattern
with the programmed values, pixel for pixel, and checks that the colour
bars are vertical. It reads the sensor temperature, counts the frames
Argus delivers and fails on any VI error in the kernel log. With the
tensor overlay it also counts the frames with valid output tensors,
checks the auto exposure and changes the network. With the tensor node
it streams both nodes together in every mode.

The second script removes the module and loads it again three times,
with no stream open. After each load the exposure and frame rate controls
have to hold their defaults, and a stream with `override_enable` set has
to run at the default frame rate.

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

- The first load of a network file takes about 30 s for each megabyte.
- The output of the networks other than SqueezeNet and EfficientDet Lite0
  was checked by eye against the scene.
- With more than 154 lines of output tensors in mode 1, or more than 60
  in mode 0, the VI flags some frames as errors.
- Argus uses the ISP tuning of the IMX477. Colours are not calibrated for
  the IMX500.
- Auto exposure needs the firmware and a mode with tensor lines, or the
  tensor node. It switches together with the white balance of the
  network input.
- `--tensor-node` ran in CAM1. `tools/gstdetect.py` needs `--tensors`.
- `--dual` ran with one camera, in CAM1.
- `imx500-package` ran on JetPack 7 only.

## Origin and license

GPL-2.0, see [LICENSE](LICENSE).

Copyright (C) 2026 Artur Andrzejczak.

Development was assisted with Claude.

The driver is new code for the tegracam framework. It builds on the
following work:

- Register sequences, timing constants, the sensor start-up order and
  the firmware download sequence come from the IMX500 driver in the
  Raspberry Pi kernel,
  [`drivers/media/i2c/imx500.c`](https://github.com/raspberrypi/linux/blob/rpi-6.12.y/drivers/media/i2c/imx500.c),
  Copyright (C) 2024 Raspberry Pi Ltd, GPL-2.0.
- The RP2040 command format and its block cache protocol come from
  [`drivers/spi/spi-rp2040-gpio-bridge.c`](https://github.com/raspberrypi/linux/blob/rpi-6.12.y/drivers/spi/spi-rp2040-gpio-bridge.c)
  in the same tree, Copyright (C) 2023, 2024 Raspberry Pi Ltd, GPL-2.0+.
- The layout of the tensor lines follows `imx500_tensor_parser.cpp` and
  its flatbuffer schema in
  [Raspberry Pi's libcamera](https://github.com/raspberrypi/libcamera/tree/next/src/ipa/rpi/cam_helper/imx500_tensor_parser),
  Copyright (C) 2024 Raspberry Pi Ltd, BSD-2-Clause. The default white
  balance gains come from the tuning file `imx500.json` in the same tree.
- The keys of the network description that `tools/detectview.py` reads
  follow
  [`imx500.py`](https://github.com/raspberrypi/picamera2/blob/main/picamera2/devices/imx500/imx500.py)
  of Raspberry Pi's picamera2, Copyright (c) 2021 Raspberry Pi,
  BSD-2-Clause. No code is taken from it.
- The PoseNet decoder of `tools/postprocess.py` uses the method of
  PersonLab (Papandreou et al., ECCV 2018). The tensor layout, the edges
  of the skeleton and the clipping of the offsets follow
  `posenet_decoder.cpp` in Sony's
  [aitrios-rpi-application-module-library](https://github.com/SonySemiconductorSolutions/aitrios-rpi-application-module-library),
  Copyright 2022 Google LLC, Apache-2.0.
- The HigherHRNet decoder of `tools/postprocess.py` groups keypoints by
  their tags, the method of associative embedding (Newell et al., NIPS
  2017). The tensor layout, the order of the keypoints and two thresholds
  follow
  [`postprocess_highernet.py`](https://github.com/raspberrypi/picamera2/blob/main/picamera2/devices/imx500/postprocess_highernet.py)
  of Raspberry Pi's picamera2, Copyright (c) 2021 Raspberry Pi,
  BSD-2-Clause.
- The temperature register and the auto exposure registers with their
  units are documented in
  [`libcamera_image_sensor_register.h`](https://github.com/SonySemiconductorSolutions/senscord-rpicam-imx500/blob/main/public/component/libcamera_image/src/libcamera_image_sensor_register.h)
  and `rpicam_app_adapter.cpp` of Sony's senscord-rpicam-imx500,
  Copyright 2023 Sony Semiconductor Solutions Corporation, Apache-2.0. No
  code is taken from it.
- The tegracam glue follows NVIDIA's `imx219.c` sensor driver, and the
  device-tree overlay follows NVIDIA's
  `tegra234-p3767-camera-p3768-imx219-A` overlay. Both are from Jetson
  Linux, Copyright NVIDIA Corporation, GPL-2.0.

The Argus tuning file is built on the board from the file NVIDIA installs
there. This repository holds no NVIDIA tuning data.

The animations at the top show parts of `classroom.mp4` and
`driver-action-recognition.mp4` from Intel's
[sample-videos](https://github.com/intel-iot-devkit/sample-videos),
CC BY 4.0, and of
[City Driving 4K: Kraków Poland 2024](https://commons.wikimedia.org/wiki/File:City_Driving_4K-_Krak%C3%B3w_Poland_2024.webm)
by Relaxing Roads 4K, CC BY 3.0. The clips were filmed from a monitor, cut
and scaled, and the results of the networks were drawn on them.
