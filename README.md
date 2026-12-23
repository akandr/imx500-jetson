# imx500-jetson

Linux driver for the Sony IMX500 (Raspberry Pi AI Camera) on NVIDIA Jetson.

The driver registers the sensor with NVIDIA's tegracam framework and
delivers RAW10 Bayer frames through V4L2. The sensor runs in its
image-only mode and needs no firmware files. Running a neural network in
the sensor is not supported.

## Status

Tested on a Jetson Orin Nano 8 GB devkit (P3767 + P3768), camera in CAM0.

| JetPack | L4T | Kernel | Raw V4L2 | Argus |
|---|---|---|---|---|
| 6.2.2 | r36.5.0 | 5.15.185 | yes | yes |
| 7.2 | r39.2.1 | 6.8.12 | yes | yes |

| Mode | Size | Default frame rate | Highest frame rate |
|---|---|---|---|
| 0 | 4032x3040 | 10 fps | 13.4 fps |
| 1 | 2016x1520, 2x2 binned | 30 fps | 50 fps |

The highest frame rates and exposures above 0.5 s were tested on
JetPack 7 only.

Other Jetson boards are not supported yet.

![ColorChecker frame](docs/colorchecker.jpg)

Part of a 4032x3040 frame converted with `tools/raw2png.py`.

## Install

Connect the camera to CAM0 with a 22-pin, 0.5 mm pitch camera ribbon.
On the board:

```
git clone https://github.com/akandr/imx500-jetson
cd imx500-jetson
sudo ./install.sh
sudo reboot
```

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
| `frame_rate` | 1/1000000 fps | 0.5 to 13.4 fps in mode 0, 0.5 to 50 fps in mode 1 |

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

On JetPack 6 the overlay names the IMX477 module in its `badge` property
and Argus applies that tuning. With a badge Argus does not know, the image
has a raised black level and weak colour.

On JetPack 7 the tuning comes from a NITO file. Argus picks a set in it by
the size and the highest frame rate of the sensor mode, and the IMX477
file lists 3840x2160 and 1920x1080 only. The installer runs
`tools/make-nito.py`. The tool copies the IMX477 file of the board to
`/var/nvidia/nvcam/settings/imx500.nito` and replaces the mode list with
the modes of this driver. The installer then adds a drop-in that sets
`NVCAMERA_NITO_PATH` for `nvargus-daemon`. The variable applies to every
camera Argus opens. The file depends on the modes in the overlay, and the
installer writes it again on every run.

A `camera_overrides.isp` in `/var/nvidia/nvcam/settings` is applied to
every sensor. Argus does not start with one written for another sensor.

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

The script measures the frame rate of both modes at the default, the
highest and the lowest setting and checks that no frame is missing. At the
highest frame rate it compares a frame of the sensor's solid-colour test
pattern with the programmed values, pixel for pixel. It reads the sensor
temperature and fails on any VI error in the kernel log. Where the Argus
GStreamer source is installed it also counts the frames Argus delivers in
each mode.

## Notes

The camera module carries an RP2040 on the sensor's I2C bus, at address
0x40. It controls the sensor's reset and clock enable. The driver sends
the GPIO commands to the RP2040 itself, so no separate bridge driver is
needed.

Both modes are cropped from the sensor's native 4056 and 2028 pixel
widths to a multiple of 32. At the native widths the Tegra VI drops the
end of some lines.

The default frame rates are the highest of the Raspberry Pi driver. That
driver keeps at least 1117 lines of vertical blanking. In image-only mode
the sensor works with less, and the highest frame rates of this driver
leave about 60 lines. They were tested on one camera.

## Limitations

- Image capture only. Loading firmware and a network into the sensor and
  receiving its output tensors are not implemented.
- Argus uses the ISP tuning of the IMX477. Colours are not calibrated for
  the IMX500.
- Raw capture has manual exposure and gain. The sensor's own automatic
  exposure and white balance need its firmware.
- One camera, in CAM0.

## Origin and license

GPL-2.0, see [LICENSE](LICENSE).

Copyright (C) 2026 Artur Andrzejczak.

Development was assisted with Claude.

The driver is new code for the tegracam framework. It builds on the
following work:

- Register sequences, timing constants and the sensor start-up order come
  from the IMX500 driver in the Raspberry Pi kernel,
  [`drivers/media/i2c/imx500.c`](https://github.com/raspberrypi/linux/blob/rpi-6.12.y/drivers/media/i2c/imx500.c),
  Copyright (C) 2024 Raspberry Pi Ltd, GPL-2.0.
- The RP2040 command format comes from
  [`drivers/spi/spi-rp2040-gpio-bridge.c`](https://github.com/raspberrypi/linux/blob/rpi-6.12.y/drivers/spi/spi-rp2040-gpio-bridge.c)
  in the same tree, Copyright (C) 2023, 2024 Raspberry Pi Ltd, GPL-2.0+.
- The address and range of the temperature register are documented in
  [`libcamera_image_sensor_register.h`](https://github.com/SonySemiconductorSolutions/senscord-rpicam-imx500/blob/main/public/component/libcamera_image/src/libcamera_image_sensor_register.h)
  of Sony's senscord-rpicam-imx500, Copyright 2023 Sony Semiconductor
  Solutions Corporation, Apache-2.0. No code is taken from it.
- The tegracam glue follows NVIDIA's `imx219.c` sensor driver, and the
  device-tree overlay follows NVIDIA's
  `tegra234-p3767-camera-p3768-imx219-A` overlay. Both are from Jetson
  Linux, Copyright NVIDIA Corporation, GPL-2.0.

The Argus tuning file is built on the board from the file NVIDIA installs
there. This repository holds no NVIDIA tuning data.
