// SPDX-License-Identifier: GPL-2.0
/*
 * Sony IMX500 (Raspberry Pi AI Camera) sensor driver for NVIDIA Tegra
 *
 * Copyright (C) 2026 Artur Andrzejczak <andrzejczak.artur@gmail.com>
 *
 * Register sequences, timing constants and the sensor start-up order are
 * taken from the Raspberry Pi kernel driver:
 *   drivers/media/i2c/imx500.c
 *   Copyright (C) 2024, Raspberry Pi Ltd
 *
 * The RP2040 command format is taken from:
 *   drivers/spi/spi-rp2040-gpio-bridge.c
 *   Copyright (C) 2023, 2024, Raspberry Pi Ltd
 *
 * The address and range of the temperature register are documented in
 * Sony's senscord-rpicam-imx500, libcamera_image_sensor_register.h.
 *
 * The tegracam glue follows NVIDIA's imx219.c:
 *   Copyright (c) 2015-2020, NVIDIA CORPORATION.  All rights reserved.
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/hwmon.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <linux/version.h>

#include <media/tegra_v4l2_camera.h>
#include <media/tegracam_core.h>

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
#define IMX500_REG_LONG_EXP_CIT_SHIFT	0x3100
#define IMX500_REG_LONG_EXP_SHIFT	0x3210
#define IMX500_REG_IMAGE_ONLY_MODE	0xa700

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
 * every frame of both modes arrived intact with 40 lines. With 28 lines of
 * the binned mode, 0.35 ms, the Tegra VI rejected every frame.
 */
#define IMX500_VBLANK_MIN		60
#define IMX500_ANA_GAIN_MAX		978
#define IMX500_DGTL_GAIN_UNITY		0x0100
#define IMX500_DGTL_GAIN_MAX		0x0fff

static const struct imx500_timing {
	u32 line_length;
	u32 height;
} imx500_timings[] = {
	[IMX500_MODE_4032x3040] = { 17900, 3040 },
	[IMX500_MODE_2016x1520] = { 9398, 1520 },
};

/* RP2040 on the camera module */
#define RP2040_I2C_ADDR			0x40
#define RP2040_INFO_SIZE		32
#define RP2040_STATUS_BUSY		BIT(0)
#define RP2040_FIXED_SIZE_CMD		0x81
#define RP2040_CMD_GPIO_ST_CL		0x0b
#define RP2040_CMD_GPIO_OE		0x0c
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
	bool				streaming;
	bool				powered;
	struct camera_common_data	*s_data;
	struct tegracam_device		*tc_dev;
};

static const struct regmap_config sensor_regmap_config = {
	.reg_bits = 16,
	.val_bits = 8,
	.use_single_read = true,
	.use_single_write = true,
};

/*
 * The module's RP2040 answers on the sensor's I2C bus and drives the
 * sensor's reset and clock enable. A read returns 32 bytes: status, MD5 of
 * its transfer buffer, firmware version, unique ID. Status bit 0 is busy,
 * bits 8 and up are GPIO levels.
 */
static int imx500_bridge_info(struct imx500 *priv, u8 *info)
{
	int ret, tries = 100;

	do {
		ret = i2c_master_recv(priv->bridge, info, RP2040_INFO_SIZE);
		if (ret != RP2040_INFO_SIZE)
			return ret < 0 ? ret : -EIO;
		if (!(info[0] & RP2040_STATUS_BUSY))
			return 0;
		usleep_range(1000, 2000);
	} while (--tries);

	return -ETIMEDOUT;
}

static int imx500_bridge_cmd(struct imx500 *priv, u8 cmd, u32 a, u32 b)
{
	u8 info[RP2040_INFO_SIZE];
	u8 buf[10];
	int ret, i;

	ret = imx500_bridge_info(priv, info);
	if (ret)
		return ret;

	buf[0] = RP2040_FIXED_SIZE_CMD;
	buf[1] = cmd;
	for (i = 0; i < 4; i++) {
		buf[2 + i] = a >> (8 * i);
		buf[6 + i] = b >> (8 * i);
	}

	ret = i2c_master_send(priv->bridge, buf, sizeof(buf));
	if (ret != sizeof(buf))
		return ret < 0 ? ret : -EIO;

	return 0;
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

static int imx500_set_gain(struct tegracam_device *tc_dev, s64 val)
{
	struct camera_common_data *s_data = tc_dev->s_data;
	const struct sensor_mode_properties *mode =
		&s_data->sensor_props.sensor_modes[s_data->mode_prop_idx];
	s64 factor = mode->control_properties.gain_factor;
	s64 dgain = IMX500_DGTL_GAIN_UNITY;
	s64 reg;
	int err;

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
		priv->frame_length = t->height + IMX500_VBLANK_MIN;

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

	if (frame_length < t->height + IMX500_VBLANK_MIN)
		frame_length = t->height + IMX500_VBLANK_MIN;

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
	if (priv->exposure)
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

	if (!priv->powered && imx500_sensor_on(priv))
		dev_err(s_data->dev, "could not turn the sensor on\n");
	s_data->power->state = SWITCH_ON;

	return 0;
}

static int imx500_power_off(struct camera_common_data *s_data)
{
	struct imx500 *priv = s_data->priv;

	imx500_sensor_off(priv);
	priv->streaming = false;
	priv->frame_length = 0;
	priv->long_exp_shift = 0;
	priv->exposure = 0;
	s_data->power->state = SWITCH_OFF;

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

static int imx500_set_mode(struct tegracam_device *tc_dev)
{
	struct imx500 *priv = tegracam_get_privdata(tc_dev);
	struct camera_common_data *s_data = tc_dev->s_data;
	int err = 0;

	if (!priv->powered)
		err = imx500_sensor_on(priv);
	/* The temperature sensor is off until stream start. */
	if (!err)
		err = imx500_write_reg(s_data, IMX500_REG_TEMP_CTRL, 0);
	if (!err)
		err = imx500_write_reg(s_data, IMX500_REG_IMAGE_ONLY_MODE, 1);
	if (!err)
		err = imx500_write_table(priv, imx500_common);
	if (!err)
		err = imx500_write_table(priv, imx500_mode_table[s_data->mode]);
	if (!err)
		err = imx500_write_reg(s_data, IMX500_REG_ORIENTATION,
				       imx500_orientation(s_data));
	if (err)
		return err;

	return imx500_apply_ctrls(tc_dev);
}

static int imx500_start_streaming(struct tegracam_device *tc_dev)
{
	struct imx500 *priv = tegracam_get_privdata(tc_dev);
	int err;

	err = imx500_write_table(priv, imx500_start_stream);
	if (!err)
		priv->streaming = true;

	return err;
}

static int imx500_stop_streaming(struct tegracam_device *tc_dev)
{
	struct imx500 *priv = tegracam_get_privdata(tc_dev);

	priv->streaming = false;

	return imx500_write_table(priv, imx500_stop_stream);
}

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

static const struct v4l2_subdev_internal_ops imx500_subdev_internal_ops = {
	.open = imx500_open,
};

static void imx500_ctrl_to_default(struct tegracam_device *tc_dev, u32 cid)
{
	struct v4l2_ctrl *ctrl;

	ctrl = v4l2_ctrl_find(&tc_dev->s_data->tegracam_ctrl_hdl->ctrl_handler,
			      cid);
	if (ctrl)
		v4l2_ctrl_s_ctrl_int64(ctrl, ctrl->default_value);
}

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

	priv->i2c_client = client;
	tc_dev->client = client;
	tc_dev->dev = dev;
	strscpy(tc_dev->name, "imx500", sizeof(tc_dev->name));
	tc_dev->dev_regmap_config = &sensor_regmap_config;
	tc_dev->sensor_ops = &imx500_common_ops;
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

static struct i2c_driver imx500_i2c_driver = {
	.driver = {
		.name = "imx500",
		.of_match_table = imx500_of_match,
	},
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 1, 0)
	.probe_new = imx500_probe,
	.remove = imx500_remove_int,
#else
	.probe = imx500_probe,
	.remove = imx500_remove,
#endif
	.id_table = imx500_id,
};
module_i2c_driver(imx500_i2c_driver);

MODULE_DESCRIPTION("Sony IMX500 sensor driver for NVIDIA Tegra");
MODULE_AUTHOR("Artur Andrzejczak <andrzejczak.artur@gmail.com>");
MODULE_LICENSE("GPL");
