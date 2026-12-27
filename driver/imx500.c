// SPDX-License-Identifier: GPL-2.0
/*
 * Sony IMX500 (Raspberry Pi AI Camera) sensor driver for NVIDIA Tegra
 *
 * Copyright (C) 2026 Artur Andrzejczak <andrzejczak.artur@gmail.com>
 *
 * Register sequences, timing constants, the sensor start-up order and the
 * firmware download sequence are taken from the Raspberry Pi kernel driver:
 *   drivers/media/i2c/imx500.c
 *   Copyright (C) 2024, Raspberry Pi Ltd
 *
 * The RP2040 command format and block cache protocol are taken from:
 *   drivers/spi/spi-rp2040-gpio-bridge.c
 *   Copyright (C) 2023, 2024, Raspberry Pi Ltd
 *
 * The temperature register and the auto exposure registers with their
 * units are documented in Sony's senscord-rpicam-imx500,
 * libcamera_image_sensor_register.h and rpicam_app_adapter.cpp.
 *
 * The tegracam glue follows NVIDIA's imx219.c:
 *   Copyright (c) 2015-2020, NVIDIA CORPORATION.  All rights reserved.
 */

#include <crypto/hash.h>
#include <crypto/md5.h>
#include <linux/crc32.h>
#include <linux/ctype.h>
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/hwmon.h>
#include <linux/i2c.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/version.h>
#include <linux/workqueue.h>

/* L4T r32 for the Jetson Nano has kernel 4.9. */
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 20, 0)
#define IMX500_KERNEL_4_9

#define dev_err_probe(dev, err, ...) \
	({ dev_err(dev, __VA_ARGS__); (err); })

static inline struct i2c_client *
i2c_new_client_device(struct i2c_adapter *adap,
		      const struct i2c_board_info *info)
{
	return i2c_new_device(adap, info) ?: ERR_PTR(-ENODEV);
}

static inline struct i2c_client *
i2c_new_dummy_device(struct i2c_adapter *adap, u16 addr)
{
	return i2c_new_dummy(adap, addr) ?: ERR_PTR(-ENODEV);
}

#define HWMON_CHANNEL_INFO(stype, ...)		\
	(&(struct hwmon_channel_info) {		\
		.type = hwmon_##stype,		\
		.config = (u32 []) {		\
			__VA_ARGS__, 0		\
		}				\
	})
#endif

#include <media/tegra_v4l2_camera.h>
#include <media/v4l2-ctrls.h>
#include <media/tegracam_core.h>

#include "imx500_dnn_tbls.h"
#include "imx500_mode_tbls.h"

/* sensor registers */
#define IMX500_REG_CHIP_ID		0x0016
#define IMX500_CHIP_ID			0x0500
#define IMX500_REG_ORIENTATION		0x0101
#define IMX500_REG_GROUP_HOLD		0x0104
#define IMX500_REG_TEMP_CTRL		0x0138
#define IMX500_REG_TEMPERATURE		0x013a
#define IMX500_REG_EXPOSURE		0x0202
#define IMX500_REG_ANALOG_GAIN		0x0204
#define IMX500_REG_DIGITAL_GAIN		0x020e
#define IMX500_REG_FRAME_LENGTH		0x0340
#define IMX500_REG_DIG_CROP_X_OFFSET	0x0408
#define IMX500_REG_DIG_CROP_WIDTH	0x040c
#define IMX500_REG_TEST_PATTERN		0x0600
#define IMX500_REG_TEST_COLOUR(n)	(0x0602 + 2 * (n))	/* R, Gr, B, Gb */
#define IMX500_REG_LONG_EXP_CIT_SHIFT	0x3100
#define IMX500_REG_LONG_EXP_SHIFT	0x3210
#define IMX500_REG_IMAGE_ONLY_MODE	0xa700

/* output of the four inference channels on the CSI-2 link */
#define IMX500_REG_DD_OUTPUT_EN		0x3050
#define IMX500_REG_DD_X_OUT_SIZE(ch)	(0x3054 + 2 * (ch))
#define IMX500_REG_DD_Y_OUT_SIZE(ch)	(0x305c + 2 * (ch))
#define IMX500_REG_DD_VCID(ch)		(0x3064 + (ch))
#define IMX500_REG_DD_DT(ch)		(0x3068 + (ch))
#define IMX500_REG_DD_PACKING(ch)	(0x306c + (ch))
#define IMX500_DD_DT_RAW10		0x2b
#define IMX500_DD_PACKING_10BPP		3

/* firmware download */
#define IMX500_REG_DD_CMD_INT		0x3080
#define IMX500_REG_DD_ST_TRANS_CMD	0xd000
#define IMX500_REG_DD_UPDATE_CMD	0xd001
#define IMX500_REG_DD_LOAD_MODE		0xd002
#define IMX500_REG_DD_IMAGE_TYPE	0xd003
#define IMX500_REG_DD_DOWNLOAD_DIV_NUM	0xd004
#define IMX500_REG_DD_FLASH_TYPE	0xd005
#define IMX500_REG_DD_DOWNLOAD_SIZE	0xd008
#define IMX500_REG_DD_REF_STS		0xd010
#define IMX500_REG_DD_CMD_REPLY_STS	0xd014
#define IMX500_DD_REPLY_READY		0x00
#define IMX500_DD_REPLY_DONE		0x01
#define IMX500_DD_REPLY_UPDATE		0x10	/* set in replies to an update */
#define IMX500_REG_DD_DOWNLOAD_STS	0xd015
#define IMX500_DD_DOWNLOAD_STS_BUSY	1
#define IMX500_REG_DD_SYS_STATE		0xd02a
#define IMX500_DD_SYS_STATE_NETWORK	2	/* standby with a network */
#define IMX500_REG_MAIN_FW_VERSION	0xd07c
#define IMX500_REG_STRM_MODE_SEL	0xd100
#define IMX500_STRM_MODE_DNN		4
#define IMX500_REG_AWB_MODE		0xd23c	/* 0 is auto */
#define IMX500_REG_AE_MODE		0xd23d	/* 0 is auto */
#define IMX500_REG_EVREF		0xd260
#define IMX500_REG_AGCGAIN_MAX		0xd26e
#define IMX500_REG_AELINE_LIMIT_F	0xd2b2
#define IMX500_REG_AELINE_MAXSHT_LIMIT	0xd2b4
/* the part of the pixel array the network sees */
#define IMX500_REG_DWP_AP_VC_VOFF	0xd500
#define IMX500_REG_DWP_AP_VC_HOFF	0xd502
#define IMX500_REG_DWP_AP_VC_VSIZE	0xd504
#define IMX500_REG_DWP_AP_VC_HSIZE	0xd506
#define IMX500_PIXEL_ARRAY_WIDTH	4056
#define IMX500_PIXEL_ARRAY_HEIGHT	3040
#define IMX500_REG_NETWORK_SEL		0xd701
#define IMX500_REG_ISP_MANUAL_MODE	0xd800
#define IMX500_REG_COLOUR_BALANCE_R	0xd804
#define IMX500_REG_COLOUR_BALANCE_GR	0xd806
#define IMX500_REG_COLOUR_BALANCE_GB	0xd808
#define IMX500_REG_COLOUR_BALANCE_B	0xd80a
#define IMX500_COLOUR_BALANCE_UNITY	0x0100
#define IMX500_COLOUR_BALANCE_MAX	0x0fffU

#define IMX500_FW_LOADER_NAME		"imx500_loader.fpk"
#define IMX500_FW_MAIN_NAME		"imx500_firmware.fpk"

enum imx500_fw_type {
	IMX500_FW_LOADER,
	IMX500_FW_MAIN,
	IMX500_FW_NETWORK,
};

enum imx500_dd_channel {
	IMX500_CH_KPI,
	IMX500_CH_INPUT,
	IMX500_CH_OUTPUT,
	IMX500_CH_PQ,
	IMX500_NUM_CH,
};

/*
 * Line lengths are in periods of the sensor's internal pixel clock. The
 * CSI-2 link runs at a lower rate, described by pix_clk_hz in the device
 * tree. Exposure and frame length are computed from the values below.
 */
#define IMX500_PIXEL_RATE		744000000ULL
#define IMX500_FRAME_LENGTH_MAX		0xffdc
#define IMX500_LONG_EXP_SHIFT_MAX	7
#define IMX500_EXPOSURE_MIN		8
#define IMX500_EXPOSURE_OFFSET		22	/* lines below frame length */
/*
 * The Raspberry Pi driver keeps at least 1117 lines of vertical blanking
 * and gives no reason. Image-only mode works with less. On the Orin Nano
 * every frame arrived intact with 42 lines in the modes without binning
 * and with 40 lines in the binned ones. With two lines less the Tegra VI
 * rejected every frame.
 */
#define IMX500_VBLANK_MIN		60
/*
 * With inference on the sensor sends the tensor lines after the image, at
 * the time the network has its result. The limit of the Raspberry Pi driver
 * applies. With SSD MobileNet the last tensor line of a 2016x1520 frame left
 * the sensor up to 32.5 ms after the frame start, of 33.3 ms at this limit.
 */
#define IMX500_VBLANK_MIN_DNN		1117
/* A tensor line carries at most this many bytes, as on the Raspberry Pi. */
#define IMX500_TENSOR_LINE_MAX		2560
/*
 * tegracam ties a video node to an I2C client. The node for the tensors
 * takes an address no device of the camera module answers at. Nothing is
 * sent to it.
 */
#define IMX500_TENSORS_I2C_ADDR		0x1b
#define IMX500_TENSORS_VC		1
#define IMX500_TENSOR_LINES_MIN		4
#define IMX500_NW_LINES_MAX		2046
#define IMX500_ANA_GAIN_MAX		978
#define IMX500_DGTL_GAIN_UNITY		0x0100
#define IMX500_DGTL_GAIN_MAX		0x0fff
/* 12 bits. A 10-bit mode sends the upper 10. */
#define IMX500_TEST_COLOUR_MAX		0x0fff
/*
 * The firmware counts the shutter limit of its auto exposure in units of
 * 100 us at an input clock of 27 MHz. The module supplies 24 MHz, and a
 * unit measured 112.8 us in both modes. With a limit above the frame length
 * the firmware lengthens the frame. 113.5 us keeps the limit below it.
 */
#define IMX500_AE_SHUTTER_UNIT_NS	113500
/* 51 dB in units of 0.3 dB, the range of the gain control */
#define IMX500_AE_GAIN_MAX		170
#define IMX500_EV_BIAS_DEFAULT		6

/*
 * In a frame without a new result the firmware sends the tensor lines at
 * the end of the frame, and each line of the output channel delays the last
 * one by 2 us. The firmware cuts a frame that runs late and the Tegra VI
 * rejects it. output_lines is the highest count that passed 1500 frames:
 * 60 at 4032x3168, where one frame in 100 was cut with 81, and 154 at
 * 2016x1776, where one in 250 was cut with 160.
 */
static const struct imx500_timing {
	u32 line_length;
	u32 height;
	u32 width;	/* before the digital crop */
	u32 output_lines;
} imx500_timings[] = {
	[IMX500_MODE_4032x3040] = { 17900, 3040, 4056, 60 },
	[IMX500_MODE_2016x1520] = { 9398, 1520, 2028, 154 },
	[IMX500_MODE_3840x2160] = { 17900, 2160, 4056, 60 },
	[IMX500_MODE_1920x1080] = { 9398, 1080, 2028, 154 },
};

static const s64 imx500_ev_bias_menu[] = {
	-2000, -1667, -1333, -1000, -667, -333, 0,
	333, 667, 1000, 1333, 1667, 2000,
};

/* The EV reference of the firmware, 0x1888 after a load, times 2^bias. */
static const u16 imx500_evref[] = {
	1570, 1978, 2492, 3140, 3956, 4984, 0x1888,
	7912, 9969, 12560, 15825, 19938, 25120,
};

/* The index is the value of the test pattern register. */
static const char * const imx500_test_pattern_menu[] = {
	"Disabled",
	"Solid Colour",
	"Eight Vertical Colour Bars",
	"Colour Bars With Fade to Grey",
	"Pseudorandom Sequence (PN9)",
};

/* RP2040 on the camera module */
#define RP2040_I2C_ADDR			0x40
#define RP2040_INFO_SIZE		32
#define RP2040_INFO_MD5			4
#define RP2040_STATUS_BUSY		BIT(0)
#define RP2040_BUSY_TIMEOUT_MS		5000
#define RP2040_FIXED_SIZE_CMD		0x81
#define RP2040_CMD_SAVE_CACHE		0x07
#define RP2040_CMD_SEND_BUFFER		0x08
#define RP2040_CMD_GPIO_ST_CL		0x0b
#define RP2040_CMD_GPIO_OE		0x0c
#define RP2040_CMD_READ_CSUM		0x11
#define RP2040_CMD_SEND_MANIFEST	0x13
#define RP2040_BUFFER_LOW		0x80
#define RP2040_BUFFER_HIGH		0x82
/* The RP2040 keeps 9 bytes of a flash block of 8 KiB for itself. */
#define RP2040_BLOCK_SIZE		(SZ_8K - 9)
#define RP2040_DIRECT_CMD		0x00
#define RP2040_DIRECT_CS		0x07
#define RP2040_DIRECT_CS_ACTIVE		0x10
#define RP2040_DIRECT_EMIT		0x08
#define RP2040_EMIT_MAX			4096
#define RP2040_GPIO(n)			BIT((n) + 8)
#define RP2040_GPIO_LED			RP2040_GPIO(19)
#define RP2040_GPIO_RESET		RP2040_GPIO(20)
#define RP2040_GPIO_CLK_EN		RP2040_GPIO(21)
#define RP2040_GPIO_USED		\
	(RP2040_GPIO_LED | RP2040_GPIO_RESET | RP2040_GPIO_CLK_EN)
#define RP2040_STARTUP_MS		300

/* Indexed by the orientation register: bit 0 mirrors, bit 1 flips. */
static const u32 imx500_pixel_formats[] = {
	V4L2_PIX_FMT_SRGGB10,
	V4L2_PIX_FMT_SGRBG10,
	V4L2_PIX_FMT_SGBRG10,
	V4L2_PIX_FMT_SBGGR10,
};

static const struct of_device_id imx500_of_match[] = {
	{ .compatible = "sony,imx500", },
	{ },
};
MODULE_DEVICE_TABLE(of, imx500_of_match);

static char *network = "imx500_network.rpk";
module_param(network, charp, 0444);
MODULE_PARM_DESC(network, "network file loaded at probe for the modes with tensor lines");

/*
 * The network gets an image from the sensor's own pipeline. The pipeline
 * has no automatic white balance. The defaults are the gains for 4500 K in
 * Raspberry Pi's libcamera tuning file for the IMX500.
 */
static uint wb_red = 534;
module_param(wb_red, uint, 0644);
MODULE_PARM_DESC(wb_red, "red gain of the network input, 256 is 1.0");

static uint wb_blue = 428;
module_param(wb_blue, uint, 0644);
MODULE_PARM_DESC(wb_blue, "blue gain of the network input, 256 is 1.0");

static const u32 ctrl_cid_list[] = {
	TEGRA_CAMERA_CID_GAIN,
	TEGRA_CAMERA_CID_EXPOSURE,
	TEGRA_CAMERA_CID_FRAME_RATE,
	TEGRA_CAMERA_CID_SENSOR_MODE_ID,
};

struct imx500 {
	struct i2c_client		*i2c_client;
	struct i2c_client		*bridge;
	struct gpio_desc		*enable_gpio;
	u32				frame_length;
	unsigned int			long_exp_shift;
	s64				exposure;
	s64				gain;
	bool				streaming;
	/*
	 * Held for the test pattern, auto exposure and inference window
	 * registers. A control writes them while in_use is set, a stream
	 * start writes them and sets in_use.
	 */
	struct mutex			ctrl_lock;
	struct v4l2_rect		window;
	u32				test_pattern;
	u32				test_colour[4];
	bool				auto_exposure;
	u32				ev_bias;
	/* lines after the image in each mode, from active_h */
	u32				tensor_lines[ARRAY_SIZE(imx500_frmfmt)];
	bool				tensor_modes;
	/*
	 * Second video node, for the tensors on virtual channel 1, and the
	 * lines of its frame. The sensor streams while either node does.
	 */
	struct i2c_client		*tensors;
	struct tegracam_device		*tensors_tc;
	struct camera_common_sensor_ops	tensors_ops;
	struct camera_common_frmfmt	tensors_frmfmt;
	u32				side_lines;
	bool				image_on;
	bool				tensors_on;
	/* held for a load and for a stream start, in_use bars a load */
	struct mutex			lock;
	struct work_struct		load_work;
	/* NULL without MD5 in the kernel, data then goes around the cache */
	struct crypto_shash		*md5;
	/* blocks the RP2040 did not hold, counted from the start of a load */
	u32				i2c_blocks;
	bool				removing;
	bool				powered;
	bool				in_use;
	bool				fw_loaded;
	bool				nw_loaded;
	int				load_err;
	/* protects nw_name */
	spinlock_t			name_lock;
	char				nw_name[64];
	u32				nw_crc;
	size_t				nw_size;
	/* input and output tensor lines of 2560 bytes the network asks for */
	u32				nw_lines[2];
	u32				nw_outputs;
	struct camera_common_frmfmt	frmfmt[ARRAY_SIZE(imx500_frmfmt)];
	struct camera_common_sensor_ops	ops;
	struct camera_common_data	*s_data;
	struct tegracam_device		*tc_dev;
};

static const struct regmap_config sensor_regmap_config = {
	.reg_bits = 16,
	.val_bits = 8,
#ifdef IMX500_KERNEL_4_9
	.use_single_rw = true,
#else
	.use_single_read = true,
	.use_single_write = true,
#endif
};

/*
 * The module's RP2040 answers on the sensor's I2C bus and drives the
 * sensor's reset and clock enable. A read returns 32 bytes: status, MD5 of
 * its transfer buffer, firmware version, unique ID. Status bit 0 is busy,
 * bits 8 and up are GPIO levels.
 */
static int imx500_bridge_info(struct imx500 *priv, u8 *info)
{
	unsigned long timeout = jiffies +
				msecs_to_jiffies(RP2040_BUSY_TIMEOUT_MS);
	int ret;

	for (;;) {
		ret = i2c_master_recv(priv->bridge, info, RP2040_INFO_SIZE);
		if (ret != RP2040_INFO_SIZE)
			return ret < 0 ? ret : -EIO;
		if (!(info[0] & RP2040_STATUS_BUSY))
			return 0;
		if (time_after(jiffies, timeout))
			return -ETIMEDOUT;
		usleep_range(1000, 2000);
	}
}

static int imx500_bridge_send(struct imx500 *priv, const u8 *buf, size_t len)
{
	u8 info[RP2040_INFO_SIZE];
	int ret;

	ret = imx500_bridge_info(priv, info);
	if (ret)
		return ret;

	ret = i2c_master_send(priv->bridge, buf, len);
	if (ret != len)
		return ret < 0 ? ret : -EIO;

	return 0;
}

static int imx500_bridge_cmd(struct imx500 *priv, u8 cmd, u32 a, u32 b)
{
	u8 buf[10];
	int i;

	buf[0] = RP2040_FIXED_SIZE_CMD;
	buf[1] = cmd;
	for (i = 0; i < 4; i++) {
		buf[2 + i] = a >> (8 * i);
		buf[6 + i] = b >> (8 * i);
	}

	return imx500_bridge_send(priv, buf, sizeof(buf));
}

static int imx500_bridge_gpio(struct imx500 *priv, u32 set, u32 clear)
{
	int err;

	err = imx500_bridge_cmd(priv, RP2040_CMD_GPIO_ST_CL, set, clear);
	if (err)
		dev_err(&priv->i2c_client->dev,
			"RP2040 GPIO command failed (%d)\n", err);

	return err;
}

static int imx500_bridge_digest_cmd(struct imx500 *priv, u8 cmd,
				    const u8 *digest)
{
	u8 buf[2 + MD5_DIGEST_SIZE] = { RP2040_FIXED_SIZE_CMD, cmd };

	memcpy(buf + 2, digest, MD5_DIGEST_SIZE);

	return imx500_bridge_send(priv, buf, sizeof(buf));
}

/* The I2C adapter of the Jetson Nano takes a message of up to 4096 bytes. */
static size_t imx500_bridge_max_write(struct imx500 *priv)
{
	const struct i2c_adapter_quirks *quirks = priv->bridge->adapter->quirks;

	return quirks && quirks->max_write_len ? quirks->max_write_len :
						 SIZE_MAX;
}

/* The RP2040 names a block by its MD5 with 0xff up to the block size. */
static int imx500_bridge_block_hash(struct imx500 *priv, const u8 *data,
				    size_t len, u8 *digest)
{
	static const u8 pad[64] = { [0 ... 63] = 0xff };
	size_t rest = RP2040_BLOCK_SIZE - len;
	SHASH_DESC_ON_STACK(desc, priv->md5);
	int err;

	desc->tfm = priv->md5;
	err = crypto_shash_init(desc);
	if (!err)
		err = crypto_shash_update(desc, data, len);
	while (rest && !err) {
		size_t n = min(rest, sizeof(pad));

		err = crypto_shash_update(desc, pad, n);
		rest -= n;
	}
	if (!err)
		err = crypto_shash_final(desc, digest);

	return err;
}

/*
 * Fill the RP2040's buffer with a block. The RP2040 takes it from its flash
 * when it holds a block with this MD5. Any other block goes over I2C, at
 * 31 kB/s on a 400 kHz bus, and the RP2040 saves it to the flash. The flash
 * has room for 1536 blocks, and a saved block replaces a random one.
 *
 * Half of the buffer takes one message of 4097 bytes. Returns 1 for a block
 * that is not in the flash when the adapter cannot send that message.
 */
static int imx500_bridge_load_block(struct imx500 *priv, u8 *buf,
				    const u8 *data, size_t len, u8 *digest)
{
	size_t n = min_t(size_t, len, RP2040_EMIT_MAX);
	u8 info[RP2040_INFO_SIZE];
	int err;

	err = imx500_bridge_block_hash(priv, data, len, digest);
	if (!err)
		err = imx500_bridge_digest_cmd(priv, RP2040_CMD_READ_CSUM,
					       digest);
	if (!err)
		err = imx500_bridge_info(priv, info);
	if (err || !memcmp(info + RP2040_INFO_MD5, digest, MD5_DIGEST_SIZE))
		return err;
	if (imx500_bridge_max_write(priv) < RP2040_EMIT_MAX + 1)
		return 1;

	buf[0] = RP2040_BUFFER_LOW;
	memcpy(buf + 1, data, n);
	err = imx500_bridge_send(priv, buf, n + 1);
	if (!err && len > n) {
		buf[0] = RP2040_BUFFER_HIGH;
		memcpy(buf + 1, data + n, len - n);
		err = imx500_bridge_send(priv, buf, len - n + 1);
	}
	if (!err)
		err = imx500_bridge_info(priv, info);
	if (err)
		return err;
	if (memcmp(info + RP2040_INFO_MD5, digest, MD5_DIGEST_SIZE))
		return -EREMOTEIO;

	priv->i2c_blocks++;

	return imx500_bridge_cmd(priv, RP2040_CMD_SAVE_CACHE, 0, 0);
}

/*
 * A manifest lists the MD5 sums of the blocks of one transfer, and the
 * RP2040 sends them from its flash, 1 MiB in 0.6 s. It checks the list
 * first. With a block missing it sends nothing and sets a status bit.
 * Returns 1 in that case.
 */
static int imx500_bridge_send_manifest(struct imx500 *priv, u8 *buf,
				       const u8 *data, size_t len)
{
	size_t size = (DIV_ROUND_UP(len, RP2040_BLOCK_SIZE) + 1) *
		      MD5_DIGEST_SIZE;
	u8 digest[MD5_DIGEST_SIZE];
	u8 info[RP2040_INFO_SIZE];
	u8 *manifest, *pos;
	int err = 0;

	if (size > RP2040_BLOCK_SIZE)
		return 1;

	manifest = kzalloc(size, GFP_KERNEL);
	if (!manifest)
		return -ENOMEM;

	memcpy(manifest, "DATA_MANFST", 12);
	manifest[12] = len;
	manifest[13] = len >> 8;
	manifest[14] = len >> 16;
	manifest[15] = len >> 24;
	for (pos = manifest + MD5_DIGEST_SIZE; len && !err;
	     pos += MD5_DIGEST_SIZE) {
		size_t n = min_t(size_t, len, RP2040_BLOCK_SIZE);

		err = imx500_bridge_block_hash(priv, data, n, pos);
		data += n;
		len -= n;
	}
	if (!err)
		err = imx500_bridge_load_block(priv, buf, manifest, size,
					       digest);
	if (!err)
		err = imx500_bridge_digest_cmd(priv, RP2040_CMD_SEND_MANIFEST,
					       digest);
	if (!err)
		err = imx500_bridge_info(priv, info);
	kfree(manifest);
	if (err)
		return err;

	return info[0] ? 1 : 0;
}

static int imx500_bridge_emit(struct imx500 *priv, u8 *buf, const u8 *data,
			      size_t len);

static int imx500_bridge_emit_cached(struct imx500 *priv, u8 *buf,
				     const u8 *data, size_t len)
{
	u8 digest[MD5_DIGEST_SIZE];
	u8 info[RP2040_INFO_SIZE];
	int err = 1;

	if (len > 2 * RP2040_BLOCK_SIZE)
		err = imx500_bridge_send_manifest(priv, buf, data, len);
	if (err <= 0)
		return err;

	err = 0;
	while (len && !err) {
		size_t n = min_t(size_t, len, RP2040_BLOCK_SIZE);

		if (priv->removing || fatal_signal_pending(current))
			return -EINTR;

		err = imx500_bridge_load_block(priv, buf, data, n, digest);
		if (err > 0) {
			priv->i2c_blocks++;
			err = imx500_bridge_emit(priv, buf, data, n);
			data += n;
			len -= n;
			continue;
		}
		if (!err)
			err = imx500_bridge_cmd(priv, RP2040_CMD_SEND_BUFFER,
						0, n);
		/* The chip select stays active until the block is out. */
		if (!err)
			err = imx500_bridge_info(priv, info);
		data += n;
		len -= n;
	}

	return err;
}

/* Each command carries up to 4096 bytes, 39 kB/s on a 400 kHz bus. */
static int imx500_bridge_emit(struct imx500 *priv, u8 *buf, const u8 *data,
			      size_t len)
{
	size_t max = min_t(size_t, RP2040_EMIT_MAX,
			   imx500_bridge_max_write(priv) - 2);
	int err = 0;

	buf[0] = RP2040_DIRECT_CMD;
	buf[1] = RP2040_DIRECT_EMIT;

	while (len && !err) {
		size_t n = min(len, max);

		if (priv->removing || fatal_signal_pending(current))
			return -EINTR;

		memcpy(buf + 2, data, n);
		err = imx500_bridge_send(priv, buf, n + 2);
		data += n;
		len -= n;
	}

	return err;
}

/* The RP2040 clocks the bytes out on the SPI input of the sensor. */
static int imx500_bridge_spi_write(struct imx500 *priv, const u8 *data,
				   size_t len)
{
	u8 cs[] = { RP2040_DIRECT_CMD, RP2040_DIRECT_CS,
		    RP2040_DIRECT_CS_ACTIVE };
	int err, err2;
	u8 *buf;

	buf = kmalloc(RP2040_EMIT_MAX + 2, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	err = imx500_bridge_send(priv, cs, sizeof(cs));
	if (!err && priv->md5)
		err = imx500_bridge_emit_cached(priv, buf, data, len);
	else if (!err)
		err = imx500_bridge_emit(priv, buf, data, len);

	cs[2] = 0;
	err2 = imx500_bridge_send(priv, cs, sizeof(cs));
	kfree(buf);

	return err ? err : err2;
}

static int imx500_bridge_init(struct imx500 *priv)
{
	struct device *dev = &priv->i2c_client->dev;
	u8 info[RP2040_INFO_SIZE];
	int err;

	err = imx500_bridge_info(priv, info);
	if (err) {
		dev_err(dev, "no answer from the RP2040 at 0x%02x (%d)\n",
			priv->bridge->addr, err);
		return err;
	}

	dev_info(dev, "RP2040 firmware version %u, id %*phN\n",
		 info[20] | info[21] << 8 | info[22] << 16 | info[23] << 24,
		 8, &info[24]);

	/* RP2040 pins are inputs after its reset. */
	err = imx500_bridge_gpio(priv, 0, RP2040_GPIO_USED);
	if (err)
		return err;

	return imx500_bridge_cmd(priv, RP2040_CMD_GPIO_OE, RP2040_GPIO_USED,
				 (u32)~RP2040_GPIO_USED);
}

static int imx500_read_reg(struct camera_common_data *s_data, u16 addr,
			   u8 *val)
{
	unsigned int reg_val;
	int err;

	err = regmap_read(s_data->regmap, addr, &reg_val);
	if (!err)
		*val = reg_val;

	return err;
}

static int imx500_write_reg(struct camera_common_data *s_data, u16 addr,
			    u8 val)
{
	int err;

	err = regmap_write(s_data->regmap, addr, val);
	if (err)
		dev_err(s_data->dev, "write of 0x%04x failed (%d)\n", addr, err);

	return err;
}

static int imx500_write_reg16(struct camera_common_data *s_data, u16 addr,
			      u16 val)
{
	int err;

	err = imx500_write_reg(s_data, addr, val >> 8);
	if (!err)
		err = imx500_write_reg(s_data, addr + 1, val & 0xff);

	return err;
}

/* Registers wider than a byte are big-endian. */
static int imx500_write_regn(struct camera_common_data *s_data, u16 addr,
			     unsigned int len, u32 val)
{
	int err = 0;

	while (len-- && !err)
		err = imx500_write_reg(s_data, addr++, val >> (8 * len));

	return err;
}

static int imx500_write_regs(struct camera_common_data *s_data,
			     const struct imx500_reg *regs, unsigned int num)
{
	unsigned int i;
	int err = 0;

	for (i = 0; i < num && !err; i++)
		err = imx500_write_regn(s_data, regs[i].addr, regs[i].len,
					regs[i].val);

	return err;
}

static int imx500_write_table(struct imx500 *priv, const struct reg_8 *table)
{
	return regmap_util_write_table_8(priv->s_data->regmap, table, NULL, 0,
					 IMX500_TABLE_WAIT_MS,
					 IMX500_TABLE_END);
}

static int imx500_set_group_hold(struct tegracam_device *tc_dev, bool val)
{
	return imx500_write_reg(tc_dev->s_data, IMX500_REG_GROUP_HOLD, val);
}

/* Inference runs in a mode with tensor lines, or for the tensor node. */
static bool imx500_dnn(struct imx500 *priv, unsigned int mode)
{
	return priv->tensor_lines[mode] ||
	       (priv->side_lines && priv->nw_loaded);
}

/* The firmware sets the exposure with inference only. */
static bool imx500_ae_active(struct imx500 *priv)
{
	return priv->auto_exposure && imx500_dnn(priv, priv->s_data->mode);
}

static int imx500_set_gain(struct tegracam_device *tc_dev, s64 val)
{
	struct camera_common_data *s_data = tc_dev->s_data;
	struct imx500 *priv = tc_dev->priv;
	const struct sensor_mode_properties *mode =
		&s_data->sensor_props.sensor_modes[s_data->mode_prop_idx];
	s64 factor = mode->control_properties.gain_factor;
	s64 dgain = IMX500_DGTL_GAIN_UNITY;
	s64 reg;
	int err;

	priv->gain = val;
	if (imx500_ae_active(priv))
		return 0;

	if (!factor) {
		dev_err(tc_dev->dev, "gain_factor is zero\n");
		return -EINVAL;
	}
	if (val < factor)
		val = factor;

	/* analogue gain = 1024 / (1024 - reg) */
	reg = 1024 - div64_s64(1024 * factor, val);
	if (reg < 0) {
		reg = 0;
	} else if (reg > IMX500_ANA_GAIN_MAX) {
		/* Digital gain supplies the part above the analogue range. */
		reg = IMX500_ANA_GAIN_MAX;
		dgain = div64_s64(val * (1024 - reg) * IMX500_DGTL_GAIN_UNITY,
				  1024 * factor);
		dgain = clamp_t(s64, dgain, IMX500_DGTL_GAIN_UNITY,
				IMX500_DGTL_GAIN_MAX);
	}

	dev_dbg(tc_dev->dev, "gain %lld/%lld, reg %lld, digital %lld\n", val,
		factor, reg, dgain);

	err = imx500_write_reg16(s_data, IMX500_REG_ANALOG_GAIN, reg);
	if (err)
		return err;

	return imx500_write_reg16(s_data, IMX500_REG_DIGITAL_GAIN, dgain);
}

static u32 imx500_frame_length_min(struct imx500 *priv, unsigned int mode)
{
	return imx500_timings[mode].height +
	       (priv->tensor_lines[mode] || priv->side_lines ?
		IMX500_VBLANK_MIN_DNN : IMX500_VBLANK_MIN);
}

static int imx500_set_exposure(struct tegracam_device *tc_dev, s64 val)
{
	struct camera_common_data *s_data = tc_dev->s_data;
	struct imx500 *priv = tc_dev->priv;
	const struct sensor_mode_properties *mode =
		&s_data->sensor_props.sensor_modes[s_data->mode_prop_idx];
	const struct imx500_timing *t = &imx500_timings[s_data->mode];
	unsigned int shift = priv->long_exp_shift;
	u64 lines, max_lines;

	if (!mode->control_properties.exposure_factor) {
		dev_err(tc_dev->dev, "exposure_factor is zero\n");
		return -EINVAL;
	}
	if (val < 0)
		val = 0;
	priv->exposure = val;

	if (!priv->frame_length)
		priv->frame_length = imx500_frame_length_min(priv,
							     s_data->mode);
	if (imx500_ae_active(priv))
		return 0;

	/* The register counts units of 2^shift lines, like the frame length. */
	lines = div64_u64(val * IMX500_PIXEL_RATE,
			  (u64)mode->control_properties.exposure_factor *
			  t->line_length) >> shift;
	max_lines = (priv->frame_length >> shift) - IMX500_EXPOSURE_OFFSET;
	if (lines < IMX500_EXPOSURE_MIN)
		lines = IMX500_EXPOSURE_MIN;
	else if (lines > max_lines)
		lines = max_lines;

	dev_dbg(tc_dev->dev, "exposure %lld us, %llu lines << %u\n", val,
		lines, shift);

	return imx500_write_reg16(s_data, IMX500_REG_EXPOSURE, lines);
}

static int imx500_set_ae_limit(struct imx500 *priv)
{
	struct camera_common_data *s_data = priv->s_data;
	const struct imx500_timing *t = &imx500_timings[s_data->mode];
	u64 lines = (priv->frame_length >> priv->long_exp_shift) -
		    IMX500_EXPOSURE_OFFSET;
	u64 limit = div64_u64(lines * t->line_length * NSEC_PER_SEC,
			      IMX500_PIXEL_RATE * IMX500_AE_SHUTTER_UNIT_NS);

	return imx500_write_reg16(s_data, IMX500_REG_AELINE_MAXSHT_LIMIT,
				  clamp_t(u64, limit, 1, U16_MAX));
}

static int imx500_set_frame_rate(struct tegracam_device *tc_dev, s64 val)
{
	struct camera_common_data *s_data = tc_dev->s_data;
	struct imx500 *priv = tc_dev->priv;
	const struct sensor_mode_properties *mode =
		&s_data->sensor_props.sensor_modes[s_data->mode_prop_idx];
	const struct imx500_timing *t = &imx500_timings[s_data->mode];
	unsigned int shift = 0;
	u64 frame_length;
	int err;

	if (val <= 0)
		return -EINVAL;

	frame_length = div64_u64(IMX500_PIXEL_RATE *
				 mode->control_properties.framerate_factor,
				 (u64)t->line_length * val);

	if (frame_length < imx500_frame_length_min(priv, s_data->mode))
		frame_length = imx500_frame_length_min(priv, s_data->mode);

	/*
	 * A frame longer than the register holds is counted in units of
	 * 2^shift lines. The same shift then applies to the exposure.
	 */
	while (frame_length >> shift > IMX500_FRAME_LENGTH_MAX &&
	       shift < IMX500_LONG_EXP_SHIFT_MAX)
		shift++;
	frame_length >>= shift;
	if (frame_length > IMX500_FRAME_LENGTH_MAX)
		frame_length = IMX500_FRAME_LENGTH_MAX;

	dev_dbg(tc_dev->dev, "frame rate %lld, %llu lines << %u\n", val,
		frame_length, shift);

	err = imx500_write_reg16(s_data, IMX500_REG_FRAME_LENGTH, frame_length);
	if (!err)
		err = imx500_write_reg(s_data, IMX500_REG_LONG_EXP_CIT_SHIFT,
				       shift);
	if (!err)
		err = imx500_write_reg(s_data, IMX500_REG_LONG_EXP_SHIFT,
				       shift);
	if (err)
		return err;

	priv->frame_length = frame_length << shift;
	priv->long_exp_shift = shift;

	/* The frame length bounds the exposure. */
	if (imx500_ae_active(priv))
		err = imx500_set_ae_limit(priv);
	else if (priv->exposure)
		err = imx500_set_exposure(tc_dev, priv->exposure);

	return err;
}

static struct tegracam_ctrl_ops imx500_ctrl_ops = {
	.numctrls = ARRAY_SIZE(ctrl_cid_list),
	.ctrl_cid_list = ctrl_cid_list,
	.set_gain = imx500_set_gain,
	.set_exposure = imx500_set_exposure,
	.set_frame_rate = imx500_set_frame_rate,
	.set_group_hold = imx500_set_group_hold,
};

/*
 * The module stays powered from probe to remove. Sensor on and off toggle
 * the sensor's clock and reset, and the sensor loses its registers.
 */
static int imx500_sensor_on(struct imx500 *priv)
{
	int err;

	err = imx500_bridge_gpio(priv, RP2040_GPIO_CLK_EN, 0);
	if (!err)
		err = imx500_bridge_gpio(priv, RP2040_GPIO_RESET, 0);
	if (err)
		return err;

	usleep_range(9000, 12000);
	priv->powered = true;

	return 0;
}

static void imx500_sensor_off(struct imx500 *priv)
{
	imx500_bridge_gpio(priv, 0, RP2040_GPIO_RESET);
	imx500_bridge_gpio(priv, 0, RP2040_GPIO_CLK_EN);
	priv->powered = false;
}

/*
 * No error is returned. After a failed power_on tegra-capture-vi keeps its
 * buffers on the capture list and its power count raised. vb2 frees the
 * buffers, the next stream writes to them, and power_on is not called
 * again. set_mode turns the sensor on if needed and returns the error.
 */
static int imx500_power_on(struct camera_common_data *s_data)
{
	struct imx500 *priv = s_data->priv;

	/* set_mode cannot wait for a load, the capture times out in 2.5 s. */
	flush_work(&priv->load_work);

	mutex_lock(&priv->lock);
	if (!priv->powered && imx500_sensor_on(priv))
		dev_err(s_data->dev, "could not turn the sensor on\n");
	s_data->power->state = SWITCH_ON;
	mutex_unlock(&priv->lock);

	return 0;
}

static void imx500_clear_in_use(struct imx500 *priv)
{
	mutex_lock(&priv->ctrl_lock);
	priv->in_use = false;
	mutex_unlock(&priv->ctrl_lock);
}

/*
 * Called with the lock held. Reset clears the firmware. A sensor with
 * firmware stays in standby between streams.
 */
static void imx500_standby(struct imx500 *priv)
{
	imx500_clear_in_use(priv);
	if (!priv->fw_loaded)
		imx500_sensor_off(priv);
	priv->streaming = false;
	priv->frame_length = 0;
	priv->long_exp_shift = 0;
	priv->exposure = 0;
}

static int imx500_power_off(struct camera_common_data *s_data)
{
	struct imx500 *priv = s_data->priv;

	mutex_lock(&priv->lock);
	/* The tensor node may go on. */
	if (!priv->tensors_on)
		imx500_standby(priv);
	s_data->power->state = SWITCH_OFF;
	mutex_unlock(&priv->lock);

	return 0;
}

static int imx500_power_get(struct tegracam_device *tc_dev)
{
	tc_dev->s_data->power->state = SWITCH_OFF;

	return 0;
}

static int imx500_power_put(struct tegracam_device *tc_dev)
{
	return 0;
}

static struct camera_common_pdata *
imx500_parse_dt(struct tegracam_device *tc_dev)
{
	struct device_node *np = tc_dev->dev->of_node;
	struct camera_common_pdata *pdata;

	pdata = devm_kzalloc(tc_dev->dev, sizeof(*pdata), GFP_KERNEL);
	if (!pdata)
		return NULL;

	pdata->h_mirror = of_property_read_bool(np, "horizontal-mirror");
	pdata->v_flip = of_property_read_bool(np, "vertical-flip");

	return pdata;
}

static u8 imx500_orientation(struct camera_common_data *s_data)
{
	return s_data->pdata->h_mirror | s_data->pdata->v_flip << 1;
}

/*
 * A mirror or flip reverses the readout and with it the Bayer order. The
 * format comes from pixel_phase in the device tree, so the two must agree.
 */
static int imx500_check_pixel_phase(struct camera_common_data *s_data)
{
	u32 fmt = imx500_pixel_formats[imx500_orientation(s_data)];
	unsigned int i;

	for (i = 0; i < s_data->sensor_props.num_modes; i++) {
		const struct sensor_image_properties *image =
			&s_data->sensor_props.sensor_modes[i].image_properties;

		if (image->pixel_format != fmt) {
			dev_err(s_data->dev,
				"mode%u: pixel_phase must give %p4cc for this orientation\n",
				i, &fmt);
			return -EINVAL;
		}
	}

	return 0;
}

/*
 * With the crop of a mode the colour bars move to the right from line to
 * line, by 12 pixels at 4032 of 4056. They are vertical with the whole line
 * as the crop window. The output size still cuts the line to the mode.
 */
static int imx500_set_test_pattern(struct imx500 *priv)
{
	struct camera_common_data *s_data = priv->s_data;
	u32 line = imx500_timings[s_data->mode].width;
	u32 width = priv->frmfmt[s_data->mode].size.width;
	bool on = priv->test_pattern;
	const struct imx500_reg regs[] = {
		{ IMX500_REG_DIG_CROP_X_OFFSET, 2,
		  on ? 0 : (line - width) / 2 },
		{ IMX500_REG_DIG_CROP_WIDTH, 2, on ? line : width },
		{ IMX500_REG_TEST_COLOUR(0), 2, priv->test_colour[0] },
		{ IMX500_REG_TEST_COLOUR(1), 2, priv->test_colour[1] },
		{ IMX500_REG_TEST_COLOUR(2), 2, priv->test_colour[2] },
		{ IMX500_REG_TEST_COLOUR(3), 2, priv->test_colour[3] },
		{ IMX500_REG_TEST_PATTERN, 2, priv->test_pattern },
	};

	return imx500_write_regs(s_data, regs, ARRAY_SIZE(regs));
}

/*
 * The firmware starts with its ISP in manual mode. With the mode off it
 * sets exposure and gain of the sensor and balances the colours of the
 * network input. The registers keep their values between streams.
 */
static int imx500_set_auto_exposure(struct imx500 *priv)
{
	struct camera_common_data *s_data = priv->s_data;
	const struct imx500_reg regs[] = {
		{ IMX500_REG_AELINE_LIMIT_F, 1, 1 },
		{ IMX500_REG_AGCGAIN_MAX, 1, IMX500_AE_GAIN_MAX },
		{ IMX500_REG_EVREF, 2, imx500_evref[priv->ev_bias] },
		{ IMX500_REG_AE_MODE, 1, 0 },
		{ IMX500_REG_AWB_MODE, 1, 0 },
		{ IMX500_REG_ISP_MANUAL_MODE, 1, !priv->auto_exposure },
	};
	int err;

	if (!imx500_dnn(priv, s_data->mode))
		return 0;

	err = imx500_set_ae_limit(priv);
	if (!err)
		err = imx500_write_regs(s_data, regs, ARRAY_SIZE(regs));
	if (err || priv->auto_exposure)
		return err;

	/* The firmware leaves its last gain and exposure in the registers. */
	err = imx500_set_gain(priv->tc_dev, priv->gain);
	if (!err)
		err = imx500_set_exposure(priv->tc_dev, priv->exposure);

	return err;
}

static int imx500_set_window(struct imx500 *priv)
{
	const struct imx500_reg regs[] = {
		{ IMX500_REG_DWP_AP_VC_HOFF, 2, priv->window.left },
		{ IMX500_REG_DWP_AP_VC_VOFF, 2, priv->window.top },
		{ IMX500_REG_DWP_AP_VC_HSIZE, 2, priv->window.width },
		{ IMX500_REG_DWP_AP_VC_VSIZE, 2, priv->window.height },
	};

	if (!imx500_dnn(priv, priv->s_data->mode))
		return 0;

	return imx500_write_regs(priv->s_data, regs, ARRAY_SIZE(regs));
}

static int imx500_s_ctrl(struct v4l2_ctrl *ctrl)
{
	struct tegracam_ctrl_handler *hdl =
		container_of(ctrl->handler, struct tegracam_ctrl_handler,
			     ctrl_handler);
	struct imx500 *priv = tegracam_get_privdata(hdl->tc_dev);
	bool ae = false;
	int err = 0;

	mutex_lock(&priv->ctrl_lock);
	switch (ctrl->id) {
	case V4L2_CID_EXPOSURE_AUTO:
		priv->auto_exposure = ctrl->val == V4L2_EXPOSURE_AUTO;
		ae = true;
		break;
	case V4L2_CID_AUTO_EXPOSURE_BIAS:
		priv->ev_bias = ctrl->val;
		ae = true;
		break;
	case V4L2_CID_TEST_PATTERN:
		priv->test_pattern = ctrl->val;
		break;
	default:
		priv->test_colour[ctrl->id - V4L2_CID_TEST_PATTERN_RED] =
			ctrl->val;
	}
	if (priv->in_use)
		err = ae ? imx500_set_auto_exposure(priv) :
			   imx500_set_test_pattern(priv);
	mutex_unlock(&priv->ctrl_lock);

	return err;
}

static const struct v4l2_ctrl_ops imx500_v4l2_ctrl_ops = {
	.s_ctrl = imx500_s_ctrl,
};

/*
 * tegracam applies stored controls after set_mode only with override_enable
 * set, and it is off by default. The frame rate control reads its minimum
 * until something sets it, so the device tree default is used instead.
 */
static int imx500_apply_ctrls(struct tegracam_device *tc_dev)
{
	struct camera_common_data *s_data = tc_dev->s_data;
	struct v4l2_ctrl_handler *hdl =
		&s_data->tegracam_ctrl_hdl->ctrl_handler;
	const struct sensor_mode_properties *mode =
		&s_data->sensor_props.sensor_modes[s_data->mode_prop_idx];
	struct v4l2_ctrl *ctrl;
	int err;

	err = imx500_set_frame_rate(tc_dev,
				    mode->control_properties.default_framerate);
	if (err)
		return err;

	ctrl = v4l2_ctrl_find(hdl, TEGRA_CAMERA_CID_GAIN);
	if (ctrl)
		err = imx500_set_gain(tc_dev, v4l2_ctrl_g_ctrl_int64(ctrl));

	ctrl = v4l2_ctrl_find(hdl, TEGRA_CAMERA_CID_EXPOSURE);
	if (ctrl && !err)
		err = imx500_set_exposure(tc_dev, v4l2_ctrl_g_ctrl_int64(ctrl));

	return err;
}

static int imx500_poll_reg(struct camera_common_data *s_data, u16 addr,
			   u8 old, unsigned int tries, u8 *val)
{
	int err;

	do {
		err = imx500_read_reg(s_data, addr, val);
		if (err)
			return err;
		if (*val != old)
			return 0;
		msleep(50);
	} while (--tries);

	return -ETIMEDOUT;
}

/*
 * A firmware file is a row of blocks. A block has a 32-byte header that
 * starts with "9464" and the big-endian size of header and body, and a
 * 64-byte footer that ends in "3695".
 */
static size_t imx500_fw_valid_size(const u8 *data, size_t len)
{
	size_t total = 0;

	while (len - total >= 32 && !memcmp(data + total, "9464", 4)) {
		const u8 *blk = data + total;
		size_t body = (u32)blk[4] << 24 | blk[5] << 16 | blk[6] << 8 |
			      blk[7];
		size_t size = body + 64;

		/* A block locked to one device has 32 more bytes. */
		if (blk[0x0e] & 1)
			size += 32;
		if (size > len - total || memcmp(blk + body + 60, "3695", 4))
			break;
		total += size;
	}

	return total;
}

/* Send one firmware image through the RP2040, in parts of 1 MiB. */
static int imx500_fw_transfer(struct imx500 *priv, const u8 *fw, size_t len,
			      enum imx500_fw_type type, bool update)
{
	struct camera_common_data *s_data = priv->s_data;
	size_t size = imx500_fw_valid_size(fw, len);
	const struct imx500_reg request[] = {
		{ IMX500_REG_DD_FLASH_TYPE, 1, 2 },
		{ IMX500_REG_DD_LOAD_MODE, 1, 0 },	/* from the host */
		{ IMX500_REG_DD_IMAGE_TYPE, 1, type },
		{ IMX500_REG_DD_DOWNLOAD_DIV_NUM, 1, (size - 1) / SZ_1M },
		{ IMX500_REG_DD_DOWNLOAD_SIZE, 4, size },
		{ update ? IMX500_REG_DD_UPDATE_CMD :
			   IMX500_REG_DD_ST_TRANS_CMD, 1, update ? 0 : type },
		{ IMX500_REG_DD_CMD_INT, 1, update },
	};
	u8 flag = update ? IMX500_DD_REPLY_UPDATE : 0;
	u8 count, reply, sts;
	size_t off;
	int err;

	if (!size || size % 4)
		return -EINVAL;

	/* The first byte of the status counts the replies. */
	err = imx500_read_reg(s_data, IMX500_REG_DD_REF_STS, &count);
	if (!err)
		err = imx500_write_regs(s_data, request, ARRAY_SIZE(request));
	if (!err)
		err = imx500_poll_reg(s_data, IMX500_REG_DD_REF_STS, count, 20,
				      &count);
	if (!err)
		err = imx500_read_reg(s_data, IMX500_REG_DD_CMD_REPLY_STS,
				      &reply);
	if (err)
		return err;
	if (reply != (flag | IMX500_DD_REPLY_READY))
		return -EBUSY;

	/* The module's LED is on while data goes to the sensor. */
	imx500_bridge_gpio(priv, RP2040_GPIO_LED, 0);
	for (off = 0; off < size && !err; off += SZ_1M) {
		err = imx500_poll_reg(s_data, IMX500_REG_DD_DOWNLOAD_STS,
				      IMX500_DD_DOWNLOAD_STS_BUSY, 100, &sts);
		if (!err)
			err = imx500_bridge_spi_write(priv, fw + off,
						      min_t(size_t, size - off,
							    SZ_1M));
	}
	imx500_bridge_gpio(priv, 0, RP2040_GPIO_LED);
	if (err)
		return err;

	err = imx500_poll_reg(s_data, IMX500_REG_DD_REF_STS, count, 20, &count);
	if (!err)
		err = imx500_read_reg(s_data, IMX500_REG_DD_CMD_REPLY_STS,
				      &reply);
	if (err)
		return err;

	return reply == (flag | IMX500_DD_REPLY_DONE) ? 0 : -EREMOTEIO;
}

static int imx500_load_firmware(struct imx500 *priv)
{
	struct camera_common_data *s_data = priv->s_data;
	const struct firmware *loader = NULL, *fw = NULL;
	struct device *dev = s_data->dev;
	u8 ver[4];
	int err;

	err = request_firmware(&loader, IMX500_FW_LOADER_NAME, dev);
	if (!err)
		err = request_firmware(&fw, IMX500_FW_MAIN_NAME, dev);
	if (err) {
		dev_err(dev, "the modes with tensor lines need %s and %s\n",
			IMX500_FW_LOADER_NAME, IMX500_FW_MAIN_NAME);
		goto out;
	}

	err = imx500_write_reg(s_data, IMX500_REG_IMAGE_ONLY_MODE, 0);
	if (!err)
		err = imx500_write_table(priv, imx500_common);
	if (!err)
		err = imx500_fw_transfer(priv, loader->data, loader->size,
					 IMX500_FW_LOADER, false);
	if (!err)
		err = imx500_fw_transfer(priv, fw->data, fw->size,
					 IMX500_FW_MAIN, false);
	if (!err)
		err = regmap_bulk_read(s_data->regmap,
				       IMX500_REG_MAIN_FW_VERSION, ver,
				       sizeof(ver));
	if (!err)
		err = imx500_write_regs(s_data, imx500_dnn_regs,
					ARRAY_SIZE(imx500_dnn_regs));
	if (err) {
		dev_err(dev, "firmware load failed (%d)\n", err);
		goto out;
	}

	dev_info(dev, "firmware version %02x.%02x.%02x\n", ver[1], ver[2],
		 ver[3]);
	priv->fw_loaded = true;
	priv->nw_loaded = false;
out:
	release_firmware(fw);
	release_firmware(loader);

	return err;
}

/* A network file ends with a newc cpio archive. */
static const u8 *imx500_find_nw_file(const u8 *data, size_t len,
				     const char *name, size_t *size)
{
	const size_t hdr = 110;

	while (len >= hdr && !memcmp(data, "070701", 6)) {
		char field[9] = "";
		u32 filesize, namesize;
		size_t start, next;

		memcpy(field, data + 54, 8);
		if (kstrtou32(field, 16, &filesize))
			break;
		memcpy(field, data + 94, 8);
		if (kstrtou32(field, 16, &namesize))
			break;

		start = ALIGN(hdr + namesize, 4);
		if (start > len || filesize > len - start)
			break;
		if (namesize == strlen(name) + 1 &&
		    !memcmp(data + hdr, name, namesize)) {
			*size = filesize;
			return data + start;
		}

		next = start + ALIGN(filesize, 4);
		if (next > len)
			break;
		data += next;
		len -= next;
	}

	return NULL;
}

/*
 * A network file holds the network and a list of registers for its input.
 * The list may set the input conversion block, 0xd600 to 0xd7ff, and the
 * line counts of the two tensors.
 */
static int imx500_write_nw_regs(struct imx500 *priv, const u8 *regs,
				size_t size, u32 *lines)
{
	struct camera_common_data *s_data = priv->s_data;
	size_t i;
	int err;

	lines[0] = 0;
	lines[1] = 0;

	for (i = 0; i < size; i += 7) {
		u16 addr = regs[i] | regs[i + 1] << 8;
		u8 len = regs[i + 2];
		u32 val = regs[i + 3] | regs[i + 4] << 8 | regs[i + 5] << 16 |
			  (u32)regs[i + 6] << 24;

		if (addr == IMX500_REG_DD_Y_OUT_SIZE(IMX500_CH_INPUT) ||
		    addr == IMX500_REG_DD_Y_OUT_SIZE(IMX500_CH_OUTPUT)) {
			if (val > IMX500_NW_LINES_MAX)
				return -EINVAL;
			lines[addr == IMX500_REG_DD_Y_OUT_SIZE(IMX500_CH_OUTPUT)] = val;
			continue;
		}

		if (addr < 0xd600 || addr > 0xd7ff ||
		    (len != 1 && len != 2 && len != 4))
			return -EINVAL;

		err = imx500_write_regn(s_data, addr, len, val);
		if (err)
			return err;
	}

	return 0;
}

/* network_info.txt of a network file has the line outputTensorNum=<count>. */
static u32 imx500_nw_outputs(const u8 *data, size_t len)
{
	static const char key[] = "outputTensorNum=";
	const char *info, *p;
	size_t size;
	u32 count = 0;

	info = (const char *)imx500_find_nw_file(data, len, "network_info.txt",
						 &size);
	p = info ? strnstr(info, key, size) : NULL;
	if (!p)
		return 0;

	for (p += strlen(key); p < info + size && isdigit(*p) &&
	     count < IMX500_NW_LINES_MAX; p++)
		count = count * 10 + *p - '0';

	return count;
}

/*
 * The network counts lines of 2560 bytes, a header line and then the data.
 * Each tensor starts on a new line, so a narrower mode can need one more
 * line for every tensor after the first.
 */
static u32 imx500_scale_lines(u32 lines, u32 width, u32 tensors)
{
	if (lines < 2 || width >= IMX500_TENSOR_LINE_MAX)
		return lines;

	return DIV_ROUND_UP((lines - 1) * IMX500_TENSOR_LINE_MAX, width) +
	       clamp(tensors, 1U, lines - 1);
}

/* Bytes in a tensor line. The frame of the tensor node has its own width. */
static u32 imx500_tensor_width(struct imx500 *priv, unsigned int mode)
{
	return priv->side_lines ? IMX500_TENSOR_LINE_MAX :
				  priv->frmfmt[mode].size.width;
}

/*
 * Lines of the two tensor channels in a mode. The output channel gets the
 * lines its tensors need and the input channel the rest of the mode. With
 * fewer lines than *in_full the input tensor is cut short.
 */
static int imx500_tensor_layout(struct imx500 *priv, unsigned int mode,
				u32 *in, u32 *out, u32 *in_full)
{
	u32 width = imx500_tensor_width(priv, mode);
	u32 room = (priv->side_lines ?: priv->tensor_lines[mode]) - 2;

	*in_full = imx500_scale_lines(priv->nw_lines[0], width, 1);
	*out = imx500_scale_lines(priv->nw_lines[1], width,
				  priv->nw_outputs ?: priv->nw_lines[1]);
	if (*out > room)
		return -ENOSPC;
	*in = room - *out;

	return 0;
}

static void imx500_set_nw_name(struct imx500 *priv, const char *name)
{
	spin_lock(&priv->name_lock);
	strscpy(priv->nw_name, name, sizeof(priv->nw_name));
	spin_unlock(&priv->name_lock);
}

static int imx500_load_network(struct imx500 *priv, const char *name)
{
	struct camera_common_data *s_data = priv->s_data;
	struct device *dev = s_data->dev;
	const struct firmware *fw;
	size_t valid, size = 0;
	const u8 *regs;
	unsigned int mode;
	ktime_t start;
	u32 lines[2];
	u8 state;
	u32 crc;
	int err;

	err = request_firmware(&fw, name, dev);
	if (err) {
		dev_err(dev, "could not read the network file %s (%d)\n",
			name, err);
		return err;
	}

	crc = crc32(~0, fw->data, fw->size);
	if (priv->nw_loaded && priv->nw_size == fw->size && priv->nw_crc == crc)
		goto loaded;

	valid = imx500_fw_valid_size(fw->data, fw->size);
	regs = imx500_find_nw_file(fw->data + valid, fw->size - valid,
				   "imx500_regs", &size);
	if (!valid || !regs || size % 7) {
		dev_err(dev, "%s is not a network file\n", name);
		err = -EINVAL;
		goto out;
	}

	dev_info(dev, "loading %s, %zu kB\n", name, valid / 1000);
	start = ktime_get();
	priv->i2c_blocks = 0;
	priv->nw_loaded = false;
	imx500_set_nw_name(priv, "");

	err = imx500_write_nw_regs(priv, regs, size, lines);
	if (!err)
		err = imx500_read_reg(s_data, IMX500_REG_DD_SYS_STATE, &state);
	if (!err)
		err = imx500_fw_transfer(priv, fw->data, fw->size,
					 IMX500_FW_NETWORK,
					 state == IMX500_DD_SYS_STATE_NETWORK);
	if (!err)
		err = imx500_write_reg(s_data, IMX500_REG_NETWORK_SEL, 0);
	if (err) {
		dev_err(dev, "load of %s failed (%d)\n", name, err);
		priv->fw_loaded = false;
		goto out;
	}

	if (priv->md5)
		dev_info(dev, "network loaded in %lld ms, %u blocks over I2C\n",
			 ktime_ms_delta(ktime_get(), start), priv->i2c_blocks);
	else
		dev_info(dev, "network loaded in %lld ms\n",
			 ktime_ms_delta(ktime_get(), start));
	priv->nw_lines[0] = lines[0];
	priv->nw_lines[1] = lines[1];
	priv->nw_outputs = imx500_nw_outputs(fw->data + valid, fw->size - valid);
	priv->nw_crc = crc;
	priv->nw_size = fw->size;
	priv->nw_loaded = true;

	for (mode = 0; mode < ARRAY_SIZE(priv->frmfmt); mode++) {
		u32 in, out, in_full;

		if (priv->side_lines) {
			if (imx500_tensor_layout(priv, mode, &in, &out,
						 &in_full))
				dev_warn(dev, "the tensor frame has too few lines for the output tensors\n");
			else if (in < in_full)
				dev_info(dev, "the tensor frame has no room for the input tensor\n");
			break;
		}
		if (!priv->tensor_lines[mode] ||
		    imx500_tensor_layout(priv, mode, &in, &out, &in_full))
			continue;
		if (in < in_full)
			dev_info(dev, "mode%u has no room for the input tensor\n",
				 mode);
		if (out > imx500_timings[mode].output_lines)
			dev_warn(dev,
				 "mode%u: %u lines of output tensors, the VI can reject frames above %u\n",
				 mode, out, imx500_timings[mode].output_lines);
	}
loaded:
	imx500_set_nw_name(priv, name);
out:
	release_firmware(fw);

	return err;
}

/*
 * Called with the lock held. A firmware load starts from reset, an earlier
 * one may have stopped half way. The firmware does not load with the
 * temperature sensor on. A sensor without firmware is left off.
 */
static int imx500_load(struct imx500 *priv, const char *name)
{
	int err = 0;

	if (!priv->fw_loaded) {
		priv->nw_loaded = false;
		imx500_set_nw_name(priv, "");
		imx500_sensor_off(priv);
		usleep_range(1000, 2000);
		err = imx500_sensor_on(priv);
		if (!err)
			err = imx500_load_firmware(priv);
	}
	if (!err)
		err = imx500_write_reg(priv->s_data, IMX500_REG_TEMP_CTRL, 0);
	/*
	 * A stream in a mode without tensor lines leaves the image-only mode
	 * set, and the firmware then does not answer a network update.
	 */
	if (!err)
		err = imx500_write_reg(priv->s_data, IMX500_REG_IMAGE_ONLY_MODE,
				       0);
	if (!err)
		err = imx500_load_network(priv, name);
	if (!priv->fw_loaded)
		imx500_sensor_off(priv);
	priv->load_err = err;

	return err;
}

/* An I2C transfer to the RP2040 can time out while the system boots. */
static void imx500_load_work(struct work_struct *work)
{
	struct imx500 *priv = container_of(work, struct imx500, load_work);
	unsigned int tries = 3;
	int err;

	mutex_lock(&priv->lock);
	do {
		if (priv->in_use || priv->removing)
			break;
		err = imx500_load(priv, network);
	} while (err && err != -ENOENT && err != -EINVAL && --tries);
	mutex_unlock(&priv->lock);
}

/*
 * Tegra's VI drops a frame with lines of another data type after the image.
 * The four inference channels are sent as RAW10 lines of the image width
 * with one byte in the upper 8 bits of each pixel. Order: one KPI line, the
 * input tensor, the output tensors, one PQ line. The input channel takes
 * the lines no tensor needs, and the frame always has the height of the
 * mode.
 */
static int imx500_setup_inference(struct imx500 *priv)
{
	struct camera_common_data *s_data = priv->s_data;
	u32 width = imx500_tensor_width(priv, s_data->mode);
	u32 lines[IMX500_NUM_CH] = { 1, 0, 0, 1 };
	unsigned int ch;
	u32 in_full;
	int err;

	err = imx500_tensor_layout(priv, s_data->mode, &lines[IMX500_CH_INPUT],
				   &lines[IMX500_CH_OUTPUT], &in_full);
	if (err) {
		dev_err(s_data->dev,
			"too few tensor lines for the output tensors\n");
		return err;
	}

	for (ch = 0; ch < IMX500_NUM_CH && !err; ch++) {
		const struct imx500_reg regs[] = {
			{ IMX500_REG_DD_X_OUT_SIZE(ch), 2, width },
			{ IMX500_REG_DD_Y_OUT_SIZE(ch), 2, lines[ch] },
			{ IMX500_REG_DD_VCID(ch), 1,
			  priv->side_lines ? IMX500_TENSORS_VC : 0 },
			{ IMX500_REG_DD_DT(ch), 1, IMX500_DD_DT_RAW10 },
			{ IMX500_REG_DD_PACKING(ch), 1,
			  IMX500_DD_PACKING_10BPP },
		};

		err = imx500_write_regs(s_data, regs, ARRAY_SIZE(regs));
	}
	if (!err) {
		const struct imx500_reg regs[] = {
			/* image and inference data, both on the link */
			{ IMX500_REG_DD_OUTPUT_EN, 1, 1 },
			{ IMX500_REG_DD_OUTPUT_EN + 1, 1, 1 },
			{ IMX500_REG_DD_OUTPUT_EN + 2, 1, 1 },
			{ IMX500_REG_COLOUR_BALANCE_R, 2,
			  clamp(wb_red, 1U, IMX500_COLOUR_BALANCE_MAX) },
			{ IMX500_REG_COLOUR_BALANCE_GR, 2,
			  IMX500_COLOUR_BALANCE_UNITY },
			{ IMX500_REG_COLOUR_BALANCE_GB, 2,
			  IMX500_COLOUR_BALANCE_UNITY },
			{ IMX500_REG_COLOUR_BALANCE_B, 2,
			  clamp(wb_blue, 1U, IMX500_COLOUR_BALANCE_MAX) },
			{ IMX500_REG_STRM_MODE_SEL, 1, IMX500_STRM_MODE_DNN },
		};

		err = imx500_write_regs(s_data, regs, ARRAY_SIZE(regs));
	}

	return err;
}

/* Called with the lock held. */
static int imx500_sensor_stop(struct imx500 *priv)
{
	int err;

	priv->streaming = false;
	err = imx500_write_table(priv, imx500_stop_stream);
	imx500_clear_in_use(priv);

	return err;
}

/* Called with the lock held and the sensor not streaming. */
static int imx500_configure(struct imx500 *priv)
{
	struct tegracam_device *tc_dev = priv->tc_dev;
	struct camera_common_data *s_data = tc_dev->s_data;
	bool dnn = imx500_dnn(priv, s_data->mode);
	int err = 0;

	if (priv->tensor_lines[s_data->mode] && !priv->nw_loaded) {
		dev_err(tc_dev->dev, "mode%u needs a network, none is loaded\n",
			s_data->mode);
		return priv->load_err ? priv->load_err : -EAGAIN;
	}

	if (!priv->powered)
		err = imx500_sensor_on(priv);
	/* The temperature sensor is off until stream start. */
	if (!err)
		err = imx500_write_reg(s_data, IMX500_REG_TEMP_CTRL, 0);
	if (!err)
		err = imx500_write_reg(s_data, IMX500_REG_IMAGE_ONLY_MODE,
				       !dnn);
	if (!err)
		err = imx500_write_table(priv, imx500_common);
	if (!err && dnn)
		err = imx500_setup_inference(priv);
	if (!err)
		err = imx500_write_table(priv, imx500_mode_table[s_data->mode]);
	if (!err && imx500_window_table[s_data->mode])
		err = imx500_write_table(priv,
					 imx500_window_table[s_data->mode]);
	if (!err)
		err = imx500_write_reg(s_data, IMX500_REG_ORIENTATION,
				       imx500_orientation(s_data));
	if (!err)
		err = imx500_apply_ctrls(tc_dev);
	if (!err) {
		mutex_lock(&priv->ctrl_lock);
		err = imx500_set_test_pattern(priv);
		if (!err)
			err = imx500_set_auto_exposure(priv);
		if (!err)
			err = imx500_set_window(priv);
		priv->in_use = !err;
		mutex_unlock(&priv->ctrl_lock);
	}

	return err;
}

/*
 * tegra-capture-vi waits 2.5 s for the first frame from the moment it calls
 * set_mode. Once that time ran out it drops every later frame. A load takes
 * longer, so a stream start does not wait for one.
 */
static int imx500_set_mode(struct tegracam_device *tc_dev)
{
	struct imx500 *priv = tegracam_get_privdata(tc_dev);
	int err;

	if (!mutex_trylock(&priv->lock)) {
		dev_err(tc_dev->dev, "a network is loading\n");
		return -EBUSY;
	}
	/* The tensor node keeps the sensor streaming, in another mode perhaps. */
	if (priv->streaming)
		imx500_sensor_stop(priv);
	err = imx500_configure(priv);
	mutex_unlock(&priv->lock);

	return err;
}

/* Called with the lock held. */
static int imx500_sensor_start(struct imx500 *priv)
{
	int err;

	if (priv->streaming)
		return 0;

	err = imx500_write_table(priv, imx500_start_stream);
	if (err)
		imx500_clear_in_use(priv);
	else
		priv->streaming = true;

	return err;
}

static int imx500_start_streaming(struct tegracam_device *tc_dev)
{
	struct imx500 *priv = tegracam_get_privdata(tc_dev);
	int err;

	mutex_lock(&priv->lock);
	err = imx500_sensor_start(priv);
	priv->image_on = !err;
	mutex_unlock(&priv->lock);

	return err;
}

static int imx500_stop_streaming(struct tegracam_device *tc_dev)
{
	struct imx500 *priv = tegracam_get_privdata(tc_dev);
	int err = 0;

	mutex_lock(&priv->lock);
	priv->image_on = false;
	if (!priv->tensors_on)
		err = imx500_sensor_stop(priv);
	mutex_unlock(&priv->lock);

	return err;
}

/*
 * The tensor node. The sensor sends the tensor lines on virtual channel 1
 * in every stream once a network is loaded, and the node only tells the VI
 * to capture them. Alone it streams the sensor in the mode last set on the
 * image node.
 */
static int imx500_tensors_power_on(struct camera_common_data *s_data)
{
	struct imx500 *priv = s_data->priv;

	flush_work(&priv->load_work);
	s_data->power->state = SWITCH_ON;

	return 0;
}

static int imx500_tensors_power_off(struct camera_common_data *s_data)
{
	s_data->power->state = SWITCH_OFF;

	return 0;
}

static int imx500_tensors_set_mode(struct tegracam_device *tc_dev)
{
	struct imx500 *priv = tegracam_get_privdata(tc_dev);
	int err = 0;

	if (!mutex_trylock(&priv->lock)) {
		dev_err(tc_dev->dev, "a network is loading\n");
		return -EBUSY;
	}
	if (!priv->nw_loaded) {
		dev_err(tc_dev->dev, "no network is loaded\n");
		err = priv->load_err ? priv->load_err : -EAGAIN;
	} else if (!priv->streaming) {
		err = imx500_configure(priv);
	}
	mutex_unlock(&priv->lock);

	return err;
}

static int imx500_tensors_start_streaming(struct tegracam_device *tc_dev)
{
	struct imx500 *priv = tegracam_get_privdata(tc_dev);
	int err;

	mutex_lock(&priv->lock);
	err = imx500_sensor_start(priv);
	priv->tensors_on = !err;
	mutex_unlock(&priv->lock);

	return err;
}

static int imx500_tensors_stop_streaming(struct tegracam_device *tc_dev)
{
	struct imx500 *priv = tegracam_get_privdata(tc_dev);
	int err = 0;

	mutex_lock(&priv->lock);
	priv->tensors_on = false;
	if (!priv->image_on) {
		err = imx500_sensor_stop(priv);
		/* The image node skipped this at its power off. */
		if (priv->s_data->power->state == SWITCH_OFF)
			imx500_standby(priv);
	}
	mutex_unlock(&priv->lock);

	return err;
}

static const int imx500_tensors_fps[] = { 30 };

static const u32 imx500_tensors_cid_list[] = {
	TEGRA_CAMERA_CID_SENSOR_MODE_ID,
};

/* tegracam refuses a control list without a group hold operation. */
static int imx500_tensors_set_group_hold(struct tegracam_device *tc_dev,
					 bool val)
{
	return 0;
}

static struct tegracam_ctrl_ops imx500_tensors_ctrl_ops = {
	.numctrls = ARRAY_SIZE(imx500_tensors_cid_list),
	.ctrl_cid_list = imx500_tensors_cid_list,
	.set_group_hold = imx500_tensors_set_group_hold,
};

static const struct camera_common_sensor_ops imx500_tensors_ops = {
	.numfrmfmts = 1,
	.power_on = imx500_tensors_power_on,
	.power_off = imx500_tensors_power_off,
	.parse_dt = imx500_parse_dt,
	.power_get = imx500_power_get,
	.power_put = imx500_power_put,
	.set_mode = imx500_tensors_set_mode,
	.start_streaming = imx500_tensors_start_streaming,
	.stop_streaming = imx500_tensors_stop_streaming,
};

static struct camera_common_sensor_ops imx500_common_ops = {
	.numfrmfmts = ARRAY_SIZE(imx500_frmfmt),
	.frmfmt_table = imx500_frmfmt,
	.power_on = imx500_power_on,
	.power_off = imx500_power_off,
	.write_reg = imx500_write_reg,
	.read_reg = imx500_read_reg,
	.parse_dt = imx500_parse_dt,
	.power_get = imx500_power_get,
	.power_put = imx500_power_put,
	.set_mode = imx500_set_mode,
	.start_streaming = imx500_start_streaming,
	.stop_streaming = imx500_stop_streaming,
};

/*
 * A mode with an active_h above the image height carries tensor lines in
 * the rows after the image.
 */
/* The frame of the tensor node, from the mode of the tensors child node. */
static int imx500_parse_tensors(struct imx500 *priv, struct device *dev)
{
	struct device_node *np, *mode;
	const char *w = NULL, *h = NULL;
	u32 width = 0, height = 0;
	unsigned int i;

	np = of_get_child_by_name(dev->of_node, "tensors");
	if (!np)
		return 0;
	mode = of_get_child_by_name(np, "mode0");
	of_node_put(np);
	if (mode) {
		of_property_read_string(mode, "active_w", &w);
		of_property_read_string(mode, "active_h", &h);
		of_node_put(mode);
	}

	if (!w || !h || kstrtou32(w, 10, &width) || kstrtou32(h, 10, &height) ||
	    width != IMX500_TENSOR_LINE_MAX ||
	    height < IMX500_TENSOR_LINES_MIN || priv->tensor_modes) {
		dev_err(dev, "tensors: mode0 must be %u wide and %u lines or more, with no tensor lines in the image modes\n",
			IMX500_TENSOR_LINE_MAX, IMX500_TENSOR_LINES_MIN);
		return -EINVAL;
	}

	priv->tensor_modes = true;
	priv->side_lines = height;
	priv->tensors_ops = imx500_tensors_ops;
	priv->tensors_ops.frmfmt_table = &priv->tensors_frmfmt;
	priv->tensors_frmfmt.size.width = width;
	priv->tensors_frmfmt.size.height = height;
	priv->tensors_frmfmt.framerates = imx500_tensors_fps;
	priv->tensors_frmfmt.num_framerates = ARRAY_SIZE(imx500_tensors_fps);
	/* the first entry is the rate at the blanking for tensors */
	for (i = 0; i < ARRAY_SIZE(priv->frmfmt); i++)
		priv->frmfmt[i].num_framerates = 1;

	return 0;
}

static int imx500_parse_modes(struct imx500 *priv, struct device *dev)
{
	unsigned int i;

	priv->ops = imx500_common_ops;
	priv->ops.frmfmt_table = priv->frmfmt;
	memcpy(priv->frmfmt, imx500_frmfmt, sizeof(priv->frmfmt));

	for (i = 0; i < ARRAY_SIZE(priv->frmfmt); i++) {
		u32 image = imx500_timings[i].height;
		struct device_node *mode;
		const char *str = NULL;
		u32 height = 0;
		char name[8];

		snprintf(name, sizeof(name), "mode%u", i);
		mode = of_get_child_by_name(dev->of_node, name);
		if (!mode)
			continue;
		of_property_read_string(mode, "active_h", &str);
		of_node_put(mode);

		if (!str || kstrtou32(str, 10, &height) || height < image ||
		    (height > image &&
		     height - image < IMX500_TENSOR_LINES_MIN)) {
			dev_err(dev, "%s: active_h must be %u, or %u or more\n",
				name, image, image + IMX500_TENSOR_LINES_MIN);
			return -EINVAL;
		}
		if (height == image)
			continue;

		priv->tensor_modes = true;
		priv->tensor_lines[i] = height - image;
		priv->frmfmt[i].size.height = height;
		/* the first entry is the rate at the blanking for tensors */
		priv->frmfmt[i].num_framerates = 1;
	}

	return imx500_parse_tensors(priv, dev);
}

static int imx500_board_setup(struct imx500 *priv)
{
	struct camera_common_data *s_data = priv->s_data;
	struct device *dev = s_data->dev;
	u8 id[2];
	int err;

	err = imx500_bridge_init(priv);
	if (err)
		return err;

	err = imx500_sensor_on(priv);
	if (err)
		return err;

	err = imx500_read_reg(s_data, IMX500_REG_CHIP_ID, &id[0]);
	if (!err)
		err = imx500_read_reg(s_data, IMX500_REG_CHIP_ID + 1, &id[1]);
	if (err) {
		dev_err(dev, "could not read the chip id (%d)\n", err);
	} else if ((id[0] << 8 | id[1]) != IMX500_CHIP_ID) {
		dev_err(dev, "chip id 0x%02x%02x is not an IMX500\n",
			id[0], id[1]);
		err = -ENODEV;
	}

	imx500_power_off(s_data);

	return err;
}

static umode_t imx500_hwmon_is_visible(const void *data,
				       enum hwmon_sensor_types type, u32 attr,
				       int channel)
{
	return 0444;
}

/* The sensor measures its temperature only while it streams. */
static int imx500_hwmon_read(struct device *dev, enum hwmon_sensor_types type,
			     u32 attr, int channel, long *val)
{
	struct imx500 *priv = dev_get_drvdata(dev);
	u8 reg;

	if (!priv->streaming ||
	    imx500_read_reg(priv->s_data, IMX500_REG_TEMPERATURE, &reg))
		return -ENODATA;

	/* degrees Celsius, valid from -20 to 80 */
	*val = clamp_t(s8, reg, -20, 80) * 1000;

	return 0;
}

static const struct hwmon_ops imx500_hwmon_ops = {
	.is_visible = imx500_hwmon_is_visible,
	.read = imx500_hwmon_read,
};

static const struct hwmon_channel_info *imx500_hwmon_info[] = {
	HWMON_CHANNEL_INFO(temp, HWMON_T_INPUT),
	NULL
};

static const struct hwmon_chip_info imx500_hwmon_chip_info = {
	.ops = &imx500_hwmon_ops,
	.info = imx500_hwmon_info,
};

static int imx500_open(struct v4l2_subdev *sd, struct v4l2_subdev_fh *fh)
{
	return 0;
}

/*
 * tegracam has no test pattern and no auto exposure control. It creates its
 * control handler and registers the subdevice in one call, and the VI copies
 * the control list once the subdevice is bound. The standard controls are
 * added in between. Auto exposure needs the firmware.
 */
static int imx500_registered(struct v4l2_subdev *sd)
{
	struct camera_common_data *s_data =
		container_of(sd, struct camera_common_data, subdev);
	struct v4l2_ctrl_handler *hdl = sd->ctrl_handler;
	struct imx500 *priv = s_data->priv;
	unsigned int i;

	if (v4l2_ctrl_find(hdl, V4L2_CID_TEST_PATTERN))
		return 0;

	v4l2_ctrl_new_std_menu_items(hdl, &imx500_v4l2_ctrl_ops,
				     V4L2_CID_TEST_PATTERN,
				     ARRAY_SIZE(imx500_test_pattern_menu) - 1,
				     0, 0, imx500_test_pattern_menu);
	for (i = 0; i < ARRAY_SIZE(priv->test_colour); i++) {
		priv->test_colour[i] = IMX500_TEST_COLOUR_MAX;
		v4l2_ctrl_new_std(hdl, &imx500_v4l2_ctrl_ops,
				  V4L2_CID_TEST_PATTERN_RED + i, 0,
				  IMX500_TEST_COLOUR_MAX, 1,
				  IMX500_TEST_COLOUR_MAX);
	}
	if (priv->tensor_modes) {
		priv->ev_bias = IMX500_EV_BIAS_DEFAULT;
		v4l2_ctrl_new_std_menu(hdl, &imx500_v4l2_ctrl_ops,
				       V4L2_CID_EXPOSURE_AUTO,
				       V4L2_EXPOSURE_MANUAL, 0,
				       V4L2_EXPOSURE_MANUAL);
		v4l2_ctrl_new_int_menu(hdl, &imx500_v4l2_ctrl_ops,
				       V4L2_CID_AUTO_EXPOSURE_BIAS,
				       ARRAY_SIZE(imx500_ev_bias_menu) - 1,
				       IMX500_EV_BIAS_DEFAULT,
				       imx500_ev_bias_menu);
	}

	return hdl->error;
}

static const struct v4l2_subdev_internal_ops imx500_subdev_internal_ops = {
	.open = imx500_open,
	.registered = imx500_registered,
};

static void imx500_ctrl_to_default(struct tegracam_device *tc_dev, u32 cid)
{
	struct v4l2_ctrl *ctrl;

	ctrl = v4l2_ctrl_find(&tc_dev->s_data->tegracam_ctrl_hdl->ctrl_handler,
			      cid);
	if (ctrl)
		v4l2_ctrl_s_ctrl_int64(ctrl, ctrl->default_value);
}

static ssize_t network_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	struct imx500 *priv = to_camera_common_data(dev)->priv;
	ssize_t len;

	spin_lock(&priv->name_lock);
	len = sysfs_emit(buf, "%s\n", priv->nw_name);
	spin_unlock(&priv->name_lock);

	return len;
}

/* Returns when the network is loaded. That takes 25 s for each megabyte. */
static ssize_t network_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct imx500 *priv = to_camera_common_data(dev)->priv;
	char buf_name[sizeof(priv->nw_name)];
	char *name;
	int err;

	if (count >= sizeof(buf_name))
		return -ENAMETOOLONG;
	strscpy(buf_name, buf, sizeof(buf_name));
	name = strim(buf_name);
	if (!*name)
		return -EINVAL;

	err = mutex_lock_killable(&priv->lock);
	if (err)
		return err;
	err = priv->in_use ? -EBUSY : imx500_load(priv, name);
	mutex_unlock(&priv->lock);

	return err ? err : count;
}
static DEVICE_ATTR_RW(network);

static ssize_t inference_window_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	struct imx500 *priv = to_camera_common_data(dev)->priv;
	ssize_t len;

	mutex_lock(&priv->ctrl_lock);
	len = sysfs_emit(buf, "%d %d %u %u\n", priv->window.left,
			 priv->window.top, priv->window.width,
			 priv->window.height);
	mutex_unlock(&priv->ctrl_lock);

	return len;
}

/* Left, top, width and height in the 4056x3040 pixel array. */
static ssize_t inference_window_store(struct device *dev,
				      struct device_attribute *attr,
				      const char *buf, size_t count)
{
	struct imx500 *priv = to_camera_common_data(dev)->priv;
	unsigned int left, top, width, height;
	int err = 0;

	if (sscanf(buf, "%u %u %u %u", &left, &top, &width, &height) != 4)
		return -EINVAL;
	if (!width || !height || left >= IMX500_PIXEL_ARRAY_WIDTH ||
	    top >= IMX500_PIXEL_ARRAY_HEIGHT ||
	    width > IMX500_PIXEL_ARRAY_WIDTH - left ||
	    height > IMX500_PIXEL_ARRAY_HEIGHT - top)
		return -EINVAL;

	mutex_lock(&priv->ctrl_lock);
	priv->window.left = left;
	priv->window.top = top;
	priv->window.width = width;
	priv->window.height = height;
	if (priv->in_use)
		err = imx500_set_window(priv);
	mutex_unlock(&priv->ctrl_lock);

	return err ? err : count;
}
static DEVICE_ATTR_RW(inference_window);

static umode_t imx500_attr_is_visible(struct kobject *kobj,
				      struct attribute *attr, int n)
{
	struct imx500 *priv = to_camera_common_data(kobj_to_dev(kobj))->priv;

	return priv->tensor_modes ? attr->mode : 0;
}

static struct attribute *imx500_attrs[] = {
	&dev_attr_network.attr,
	&dev_attr_inference_window.attr,
	NULL
};

static const struct attribute_group imx500_group = {
	.attrs = imx500_attrs,
	.is_visible = imx500_attr_is_visible,
};

static const struct attribute_group *imx500_groups[] = {
	&imx500_group,
	NULL
};

static int imx500_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct tegracam_device *tc_dev;
	struct device *hwmon;
	struct imx500 *priv;
	int err;

	if (!dev->of_node)
		return -EINVAL;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;
	mutex_init(&priv->lock);
	mutex_init(&priv->ctrl_lock);
	priv->window.width = IMX500_PIXEL_ARRAY_WIDTH;
	priv->window.height = IMX500_PIXEL_ARRAY_HEIGHT;
	spin_lock_init(&priv->name_lock);
	INIT_WORK(&priv->load_work, imx500_load_work);

	tc_dev = devm_kzalloc(dev, sizeof(*tc_dev), GFP_KERNEL);
	if (!tc_dev)
		return -ENOMEM;

	/* Gates the module's regulators, RP2040 included. */
	priv->enable_gpio = devm_gpiod_get_optional(dev, "enable",
						    GPIOD_OUT_HIGH);
	if (IS_ERR(priv->enable_gpio))
		return dev_err_probe(dev, PTR_ERR(priv->enable_gpio),
				     "could not get the enable GPIO\n");
	msleep(RP2040_STARTUP_MS);

	priv->bridge = i2c_new_dummy_device(client->adapter, RP2040_I2C_ADDR);
	if (IS_ERR(priv->bridge)) {
		err = PTR_ERR(priv->bridge);
		goto err_disable;
	}

	err = imx500_parse_modes(priv, dev);
	if (err)
		goto err_bridge;

	priv->i2c_client = client;
	tc_dev->client = client;
	tc_dev->dev = dev;
	strscpy(tc_dev->name, "imx500", sizeof(tc_dev->name));
	tc_dev->dev_regmap_config = &sensor_regmap_config;
	tc_dev->sensor_ops = &priv->ops;
	tc_dev->v4l2sd_internal_ops = &imx500_subdev_internal_ops;
	tc_dev->tcctrl_ops = &imx500_ctrl_ops;

	err = tegracam_device_register(tc_dev);
	if (err)
		goto err_bridge;
	priv->tc_dev = tc_dev;
	priv->s_data = tc_dev->s_data;
	tegracam_set_privdata(tc_dev, priv);

	err = imx500_check_pixel_phase(priv->s_data);
	if (!err)
		err = imx500_board_setup(priv);
	if (err)
		goto err_unregister;

	err = tegracam_v4l2subdev_register(tc_dev, true);
	if (err)
		goto err_unregister;

	/* Both controls would start at their minimum. */
	imx500_ctrl_to_default(tc_dev, TEGRA_CAMERA_CID_EXPOSURE);
	imx500_ctrl_to_default(tc_dev, TEGRA_CAMERA_CID_FRAME_RATE);

	hwmon = devm_hwmon_device_register_with_info(dev, "imx500", priv,
						     &imx500_hwmon_chip_info,
						     NULL);
	if (IS_ERR(hwmon))
		dev_warn(dev, "no temperature reading (%ld)\n",
			 PTR_ERR(hwmon));

	if (priv->side_lines) {
		struct i2c_board_info info = {
			I2C_BOARD_INFO("imx500-dnn",
				       IMX500_TENSORS_I2C_ADDR),
			.platform_data = priv,
		};

		info.of_node = of_get_child_by_name(dev->of_node, "tensors");
		priv->tensors = i2c_new_client_device(client->adapter, &info);
		of_node_put(info.of_node);
		if (IS_ERR(priv->tensors)) {
			dev_warn(dev, "no tensor node (%ld)\n",
				 PTR_ERR(priv->tensors));
			priv->tensors = NULL;
		}
	}

	if (priv->tensor_modes) {
		priv->md5 = crypto_alloc_shash("md5", 0, 0);
		if (IS_ERR(priv->md5)) {
			dev_info(dev, "no MD5 (%ld), loads go around the RP2040 cache\n",
				 PTR_ERR(priv->md5));
			priv->md5 = NULL;
		}
		schedule_work(&priv->load_work);
	}

#ifdef IMX500_KERNEL_4_9
	err = sysfs_create_groups(&dev->kobj, imx500_groups);
	if (err)
		dev_warn(dev, "no sysfs attributes (%d)\n", err);
#endif

	return 0;

err_unregister:
	tegracam_device_unregister(tc_dev);
err_bridge:
	i2c_unregister_device(priv->bridge);
err_disable:
	gpiod_set_value_cansleep(priv->enable_gpio, 0);

	return err;
}

static void imx500_remove(struct i2c_client *client)
{
	struct camera_common_data *s_data = to_camera_common_data(&client->dev);
	struct imx500 *priv = s_data->priv;

	priv->removing = true;
#ifdef IMX500_KERNEL_4_9
	sysfs_remove_groups(&client->dev.kobj, imx500_groups);
#endif
	cancel_work_sync(&priv->load_work);
	/* kernel 4.9 takes no NULL here */
	if (priv->tensors)
		i2c_unregister_device(priv->tensors);
	crypto_free_shash(priv->md5);
	priv->fw_loaded = false;
	priv->tensors_on = false;
	imx500_power_off(s_data);
	tegracam_v4l2subdev_unregister(priv->tc_dev);
	tegracam_device_unregister(priv->tc_dev);
	i2c_unregister_device(priv->bridge);
	gpiod_set_value_cansleep(priv->enable_gpio, 0);
}

static const struct i2c_device_id imx500_id[] = {
	{ "imx500" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, imx500_id);

/* The 5.15 kernel of JetPack 6 has the older i2c_driver callbacks. */
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 1, 0)
static int imx500_remove_int(struct i2c_client *client)
{
	imx500_remove(client);
	return 0;
}
#endif

#ifdef IMX500_KERNEL_4_9
static int imx500_probe_id(struct i2c_client *client,
			   const struct i2c_device_id *id)
{
	return imx500_probe(client);
}

static int imx500_tensors_probe(struct i2c_client *client);

static int imx500_tensors_probe_id(struct i2c_client *client,
				   const struct i2c_device_id *id)
{
	return imx500_tensors_probe(client);
}
#endif

static struct i2c_driver imx500_i2c_driver = {
	.driver = {
		.name = "imx500",
		.of_match_table = imx500_of_match,
#ifndef IMX500_KERNEL_4_9
		.dev_groups = imx500_groups,
#endif
	},
#ifdef IMX500_KERNEL_4_9
	.probe = imx500_probe_id,
	.remove = imx500_remove_int,
#elif LINUX_VERSION_CODE < KERNEL_VERSION(6, 1, 0)
	.probe_new = imx500_probe,
	.remove = imx500_remove_int,
#else
	.probe = imx500_probe,
	.remove = imx500_remove,
#endif
	.id_table = imx500_id,
};

static int imx500_tensors_probe(struct i2c_client *client)
{
	struct imx500 *priv = dev_get_platdata(&client->dev);
	struct device *dev = &client->dev;
	struct tegracam_device *tc_dev;
	int err;

	if (!priv)
		return -ENODEV;

	tc_dev = devm_kzalloc(dev, sizeof(*tc_dev), GFP_KERNEL);
	if (!tc_dev)
		return -ENOMEM;

	tc_dev->client = client;
	tc_dev->dev = dev;
	strscpy(tc_dev->name, "imx500-dnn", sizeof(tc_dev->name));
	tc_dev->dev_regmap_config = &sensor_regmap_config;
	tc_dev->sensor_ops = &priv->tensors_ops;
	tc_dev->tcctrl_ops = &imx500_tensors_ctrl_ops;

	err = tegracam_device_register(tc_dev);
	if (err)
		return err;
	tegracam_set_privdata(tc_dev, priv);

	err = tegracam_v4l2subdev_register(tc_dev, true);
	if (err) {
		tegracam_device_unregister(tc_dev);
		return err;
	}
	priv->tensors_tc = tc_dev;

	return 0;
}

static void imx500_tensors_remove(struct i2c_client *client)
{
	struct imx500 *priv = dev_get_platdata(&client->dev);

	tegracam_v4l2subdev_unregister(priv->tensors_tc);
	tegracam_device_unregister(priv->tensors_tc);
}

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 1, 0)
static int imx500_tensors_remove_int(struct i2c_client *client)
{
	imx500_tensors_remove(client);
	return 0;
}
#endif

static const struct i2c_device_id imx500_tensors_id[] = {
	{ "imx500-dnn" },
	{ }
};

static struct i2c_driver imx500_tensors_i2c_driver = {
	.driver = {
		.name = "imx500-dnn",
	},
#ifdef IMX500_KERNEL_4_9
	.probe = imx500_tensors_probe_id,
	.remove = imx500_tensors_remove_int,
#elif LINUX_VERSION_CODE < KERNEL_VERSION(6, 1, 0)
	.probe_new = imx500_tensors_probe,
	.remove = imx500_tensors_remove_int,
#else
	.probe = imx500_tensors_probe,
	.remove = imx500_tensors_remove,
#endif
	.id_table = imx500_tensors_id,
};

static int __init imx500_init(void)
{
	int err;

	err = i2c_add_driver(&imx500_tensors_i2c_driver);
	if (err)
		return err;

	err = i2c_add_driver(&imx500_i2c_driver);
	if (err)
		i2c_del_driver(&imx500_tensors_i2c_driver);

	return err;
}
module_init(imx500_init);

static void __exit imx500_exit(void)
{
	i2c_del_driver(&imx500_i2c_driver);
	i2c_del_driver(&imx500_tensors_i2c_driver);
}
module_exit(imx500_exit);

MODULE_FIRMWARE(IMX500_FW_LOADER_NAME);
MODULE_FIRMWARE(IMX500_FW_MAIN_NAME);
MODULE_SOFTDEP("pre: md5");
MODULE_DESCRIPTION("Sony IMX500 sensor driver for NVIDIA Tegra");
MODULE_AUTHOR("Artur Andrzejczak <andrzejczak.artur@gmail.com>");
MODULE_LICENSE("GPL");
MODULE_VERSION("1.0.0");
