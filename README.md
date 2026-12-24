# imx500-jetson

Linux driver for the Sony IMX500 (Raspberry Pi AI Camera) on NVIDIA Jetson.

The driver registers the sensor with NVIDIA's tegracam framework and
delivers RAW10 Bayer frames through V4L2 and Argus. By default the sensor
runs in its image-only mode and needs no firmware files. With the tensor
overlay the sensor also runs a neural network, and every frame carries the
output of the network in lines after the image.

## Status

Tested on a Jetson Orin Nano 8 GB devkit (P3767 + P3768) with one camera,
in CAM0 and in CAM1. Other Jetson boards are not supported yet.

| JetPack | L4T | Kernel | Raw V4L2 | Argus | Neural network |
|---|---|---|---|---|---|
| 6.2.2 | r36.5.0 | 5.15.185 | yes | yes | yes |
| 7.2 | r39.2.1 | 6.8.12 | yes | yes | yes |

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
ribbon. On the board:

```
git clone https://github.com/akandr/imx500-jetson
cd imx500-jetson
sudo ./install.sh
sudo reboot
```

For a camera in CAM1 run `sudo ./install.sh --cam1`. The option can be
combined with `--tensors` from the section on the neural network.

The installer builds the module, merges the device-tree overlay onto a
copy of the tree the board boots, and points the default entry of
`/boot/extlinux/extlinux.conf` at that copy. The previous `extlinux.conf`
is kept as `extlinux.conf.orig`.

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
sensor sends the upper 10. A colour bar is 506 pixels wide in both modes,
so a frame of mode 1 shows the first four bars.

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
the IMX477. Both sensors have 4056x3040 pixels of 1.55 um.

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
network does not run in them.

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

The data goes to the sensor through the RP2040 of the camera module. The
RP2040 saves the blocks it receives in its flash and sends them from
there the next time:

| Load | Time |
|---|---|
| first load of a file, over I2C | 32 to 45 s for each megabyte |
| SSD MobileNet (3962 kB) from the flash | 2.2 to 2.5 s |
| SqueezeNet (1566 kB) from the flash | 1.0 s |
| module load with the firmware and SSD MobileNet from the flash | 3.9 s |

The flash has room for 1536 blocks of 8183 bytes, 12.6 MB. A saved block
replaces a block at a random place. An upload removes blocks of other
files and some of its own, and the next loads of the file send the
missing blocks again. The kernel log gives their number:

```
imx500 9-001a: network loaded in 32726 ms, 76 blocks over I2C
```

| Load of EfficientDet Lite0 (3718 kB, 458 blocks) | Blocks over I2C | Time |
|---|---|---|
| first | 425 | 157.1 s |
| second | 76 | 32.7 s |
| third | 10 | 8.8 s |
| fourth | 3 | 5.3 s |
| fifth | 1 | 3.8 s |

A file of 65 kB was loaded between these loads. Another upload, of a
file with 232 blocks missing, removed 211 of the 1495 blocks that the
flash held of other files, blocks of the firmware among them.

The size and the random replacement are conclusions from counts on one
camera with RP2040 firmware version 15. The RP2040 was asked for every
block of twelve files before and after a load. It held 1536 blocks in
each of four counts.

The cache needs MD5 in the kernel (`CONFIG_CRYPTO_MD5`). Without it every
load goes over I2C.

A reset clears the firmware. A sensor with firmware stays in standby
between streams and is reset when the driver is removed.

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

The Tegra VI accepts lines of a second CSI data type before the image
only. The driver sets the data type of the tensor lines to RAW10, and the
VI stores them as image lines.

A header marks its tensor as valid in the frames with a new result. The
output tensors get the rows they need and the input tensor the other rows
of the mode. In a mode with too few rows for both, the frame holds the
first rows of the input tensor only. The lines of a mode are `active_h` in
`dt/orin/tegra234-p3767-imx500-tensors-overlay.dts` less the image height.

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

The tool prints the tensors as the network defines them. For this network
they are 100 boxes, their scores, their class numbers and a count.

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

The input tensors of SSD MobileNet and EfficientDet Lite0 fit into the
tensor lines of both modes. The input tensor of HigherHRNet fits into
those of mode 1. Of the other input tensors the frame holds the first
rows.

In a frame without a new result the firmware sends the tensor lines at
the end of the frame. Every line of output tensors delays the last line
by about 2 us, and the firmware cuts a frame that runs late. The Tegra VI
flags a cut frame as an error. Frames arrived whole with up to 154 lines
of output tensors in mode 1 and up to 60 in mode 0, over 1500 frames
each. The driver warns when a network needs more. Of the eight files
DeepLabV3+ is the one above the limit. It needs 81 lines in mode 0, and
the VI flagged 6 of 600 frames there.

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
`--bbox-order xy` and get the COCO class names. `tools/postprocess.py`
holds the decoders.

```
python3 tools/detectview.py --threshold 0.5
```

The page is at `http://<board address>:8083/` and is open to every host
that reaches the board. `--record FILE.gif` writes the annotated frames
to an animated GIF, and the page has a button for the same. The tool
switches the auto exposure of the sensor on while it runs. On the Orin
Nano it shows 24 frames per second with SSD MobileNet or YOLOv8n, 25
with HigherHRNet and 20 with PoseNet or DeepLabV3+. It needs python3 with
numpy and PIL.

### Auto exposure

In the modes with tensor lines the sensor can set exposure and gain by
itself. `auto_exposure=0` selects auto mode. Manual mode,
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

Argus controls exposure and gain itself and needs manual mode. In modes 2
and 3 the firmware does not regulate, and `exposure` and `gain` apply in
both settings of `auto_exposure`.

### Network input

The network receives the whole image, scaled by the sensor. Exposure and
gain act on this image as well. The raw image carries no white balance.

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

Argus delivers the frames of both tensor modes. The ISP treats the tensor
lines as image lines.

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

## Test

```
sudo tests/capture-check.sh
```

The script measures the frame rate of each mode at the default and the
highest setting, and of modes 0 and 1 at the lowest. It checks that no
frame is missing. It compares a frame of the solid-colour test pattern
with the programmed values, pixel for pixel, and checks that the colour
bars are vertical. It reads the sensor temperature, counts the frames
Argus delivers where Argus is installed, and fails on any VI error in the
kernel log. With the tensor overlay it also counts the frames with valid
output tensors and checks the auto exposure. After the streams of modes
2 and 3 it loads the smallest other network file of `/lib/firmware`,
where there is one, and then the first network again.

## Notes

The camera module carries an RP2040 on the sensor's I2C bus, at address
0x40. It controls the reset and the clock of the sensor and passes the
firmware to it. The driver sends the commands to the RP2040 itself, and
no separate bridge driver is needed.

Modes 0 and 1 are cropped from the sensor's native 4056 and 2028 pixel
widths to a multiple of 32. At the native widths the Tegra VI drops the
end of some lines.

The default frame rates of modes 0 and 1 are the highest of the Raspberry
Pi driver. That driver keeps at least 1117 lines of vertical blanking. In
image-only mode the sensor works with less, and the highest frame rates
of this driver leave 60 lines. On the one camera tested, frames arrived
intact down to 42 lines in modes 0 and 2 and down to 40 lines in modes 1
and 3. With two lines less the Tegra VI rejected every frame.

A control call on the video device is slow while a stream of mode 0 runs.
With `v4l2-ctl` on JetPack 7 a read or a write took 0.6 to 1.9 s. In mode 1
it took 6 ms.

## Limitations

- The first load of a network file takes 32 to 45 s for each megabyte.
  The flash of the RP2040 holds 12.6 MB and replaces blocks at random.
  The first loads after an upload are slower than later ones, and the
  section Loading has the numbers. Files that fill most of the flash do
  not settle. In a cycle through four files of 11.3 MB each load took 22
  to 52 s.
- The tensor overlay was tested with ten network files: the eight of the
  table above, `imx500_network_inputtensoronly.rpk` and
  `imx500_network_squeezenet1.0.rpk`. The output tensors were not
  compared with a reference. Boxes, skeletons and class areas were
  checked by eye against the scene.
- A network with more than 154 lines of output tensors in mode 1, or more
  than 60 in mode 0, loses frames. The section Networks has the numbers.
- `tools/detectview.py` draws no results of detection networks without
  built-in post-processing.
- Argus uses the ISP tuning of the IMX477. Colours are not calibrated for
  the IMX500.
- Auto exposure needs the firmware and a mode with tensor lines.
  Elsewhere exposure and gain are manual. Auto exposure and the white
  balance of the network input switch together.
- One camera at a time.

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
