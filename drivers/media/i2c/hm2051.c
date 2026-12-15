// SPDX-License-Identifier: GPL-2.0
/*
 * Himax HM2051 CMOS image sensor V4L2 subdevice driver
 * Register tables and mode parameters extracted from Intel Unicam Windows driver.
 */

#include <linux/acpi.h>
#include <linux/clk.h>
#include <linux/container_of.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <media/v4l2-cci.h>
#include <media/v4l2-common.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-fwnode.h>
#include <media/v4l2-subdev.h>

#define HM2051_REG_CHIP_ID_H		CCI_REG8(0x0001)
#define HM2051_REG_CHIP_ID_L		CCI_REG8(0x0002)
#define HM2051_CHIP_ID			0x2051

#define HM2051_REG_CMU_UPDATE		CCI_REG8(0x0000)
#define HM2051_REG_EXPOSURE_H		CCI_REG8(0x0015)
#define HM2051_REG_EXPOSURE_L		CCI_REG8(0x0016)
#define HM2051_REG_GAIN			CCI_REG8(0x0018)

#define HM2051_EXPOSURE_MIN		1
#define HM2051_EXPOSURE_MAX		0x1fff
#define HM2051_EXPOSURE_DEFAULT		4000

#define HM2051_GAIN_MIN			0
#define HM2051_GAIN_MAX			0xff
#define HM2051_GAIN_DEFAULT		200

#define HM2051_PIXEL_RATE		48000000ULL
#define HM2051_LINK_FREQ		240000000ULL

#define HM2051_NATIVE_WIDTH		1616
#define HM2051_NATIVE_HEIGHT		1216

struct hm2051_reg_block {
	const struct cci_reg_sequence *regs;
	unsigned int num_regs;
	unsigned int delay_ms;
};

struct hm2051_mode {
	u32 width;
	u32 height;
	u32 fps;
	u32 hts;
	u32 vts;
	const struct hm2051_reg_block *blocks;
	unsigned int num_blocks;
};

static const struct cci_reg_sequence hm2051_init_regs_part0[] = {
	{ CCI_REG8(0x0022), 0x00 },
	{ CCI_REG8(0x0000), 0x00 },
	{ CCI_REG8(0x0100), 0x00 },
	{ CCI_REG8(0x0101), 0x00 },
	{ CCI_REG8(0x0005), 0x02 },
};

static const struct cci_reg_sequence hm2051_init_regs_part1[] = {
	{ CCI_REG8(0x0026), 0x08 },
	{ CCI_REG8(0x002a), 0x52 },
	{ CCI_REG8(0x0006), 0x00 },
	{ CCI_REG8(0x000f), 0x00 },
	{ CCI_REG8(0x0024), 0x40 },
	{ CCI_REG8(0x0027), 0x23 },
	{ CCI_REG8(0x0065), 0x01 },
	{ CCI_REG8(0x0074), 0x13 },
	{ CCI_REG8(0x002b), 0x00 },
	{ CCI_REG8(0x002c), 0x06 },
	{ CCI_REG8(0x0040), 0x00 },
	{ CCI_REG8(0x0044), 0x03 },
	{ CCI_REG8(0x0045), 0x63 },
	{ CCI_REG8(0x0046), 0x5f },
	{ CCI_REG8(0x0049), 0xc0 },
	{ CCI_REG8(0x004b), 0x03 },
	{ CCI_REG8(0x0070), 0x2f },
	{ CCI_REG8(0x0072), 0xfb },
	{ CCI_REG8(0x0073), 0x77 },
	{ CCI_REG8(0x0075), 0x40 },
	{ CCI_REG8(0x0078), 0x65 },
	{ CCI_REG8(0x0080), 0x98 },
	{ CCI_REG8(0x0082), 0x09 },
	{ CCI_REG8(0x0083), 0x3c },
	{ CCI_REG8(0x0087), 0x41 },
	{ CCI_REG8(0x008d), 0x20 },
	{ CCI_REG8(0x008e), 0x30 },
	{ CCI_REG8(0x009d), 0x11 },
	{ CCI_REG8(0x009e), 0x12 },
	{ CCI_REG8(0x0090), 0x00 },
	{ CCI_REG8(0x0091), 0x01 },
	{ CCI_REG8(0x0092), 0x02 },
	{ CCI_REG8(0x0093), 0x03 },
	{ CCI_REG8(0x00c0), 0x64 },
	{ CCI_REG8(0x00c1), 0x15 },
	{ CCI_REG8(0x00c2), 0x00 },
	{ CCI_REG8(0x00c3), 0x02 },
	{ CCI_REG8(0x00c4), 0x0b },
	{ CCI_REG8(0x00c6), 0x83 },
	{ CCI_REG8(0x00c7), 0x02 },
	{ CCI_REG8(0x00cc), 0x00 },
	{ CCI_REG8(0x4b3b), 0x12 },
	{ CCI_REG8(0x4b41), 0x10 },
	{ CCI_REG8(0x0165), 0x03 },
	{ CCI_REG8(0x018c), 0x00 },
	{ CCI_REG8(0x0195), 0x06 },
	{ CCI_REG8(0x0196), 0x4f },
	{ CCI_REG8(0x0197), 0x04 },
	{ CCI_REG8(0x0198), 0xbf },
	{ CCI_REG8(0x0144), 0x12 },
	{ CCI_REG8(0x0140), 0x20 },
	{ CCI_REG8(0x015a), 0x80 },
	{ CCI_REG8(0x015d), 0x20 },
	{ CCI_REG8(0x0160), 0x65 },
	{ CCI_REG8(0x001d), 0x40 },
	{ CCI_REG8(0x0006), 0x00 },
	{ CCI_REG8(0x000d), 0x00 },
	{ CCI_REG8(0x000e), 0x00 },
	{ CCI_REG8(0x000f), 0x00 },
	{ CCI_REG8(0x0024), 0x40 },
	{ CCI_REG8(0x0027), 0x23 },
	{ CCI_REG8(0x0065), 0x01 },
	{ CCI_REG8(0x0074), 0x13 },
	{ CCI_REG8(0x0160), 0x65 },
	{ CCI_REG8(0x0183), 0x00 },
	{ CCI_REG8(0x0123), 0xc5 },
	{ CCI_REG8(0x4b50), 0x08 },
	{ CCI_REG8(0x4b51), 0xe2 },
	{ CCI_REG8(0x4b0a), 0x06 },
	{ CCI_REG8(0x4b0b), 0x50 },
	{ CCI_REG8(0x4b20), 0x9e },
	{ CCI_REG8(0x4b07), 0xbd },
	{ CCI_REG8(0x4b30), 0x0e },
	{ CCI_REG8(0x4b30), 0x0f },
};

static const struct hm2051_reg_block hm2051_init_regs_blocks[] = {
	{ hm2051_init_regs_part0, ARRAY_SIZE(hm2051_init_regs_part0), 100 },
	{ hm2051_init_regs_part1, ARRAY_SIZE(hm2051_init_regs_part1), 0 },
};

static const struct cci_reg_sequence hm2051_1616x1216_regs_part0[] = {
	{ CCI_REG8(0x0022), 0x00 },
	{ CCI_REG8(0x0000), 0x00 },
	{ CCI_REG8(0x0100), 0x00 },
	{ CCI_REG8(0x0101), 0x00 },
	{ CCI_REG8(0x0005), 0x02 },
};

static const struct cci_reg_sequence hm2051_1616x1216_regs_part1[] = {
	{ CCI_REG8(0x0026), 0x07 },
	{ CCI_REG8(0x002a), 0x43 },
	{ CCI_REG8(0x0006), 0x00 },
	{ CCI_REG8(0x000f), 0x00 },
	{ CCI_REG8(0x0024), 0x40 },
	{ CCI_REG8(0x0027), 0x23 },
	{ CCI_REG8(0x0065), 0x01 },
	{ CCI_REG8(0x0074), 0x13 },
	{ CCI_REG8(0x002b), 0x00 },
	{ CCI_REG8(0x002c), 0x06 },
	{ CCI_REG8(0x0040), 0x00 },
	{ CCI_REG8(0x0044), 0x03 },
	{ CCI_REG8(0x0045), 0x63 },
	{ CCI_REG8(0x0046), 0x5f },
	{ CCI_REG8(0x0049), 0xc0 },
	{ CCI_REG8(0x004b), 0x03 },
	{ CCI_REG8(0x0070), 0x2f },
	{ CCI_REG8(0x0072), 0xfb },
	{ CCI_REG8(0x0073), 0x77 },
	{ CCI_REG8(0x0075), 0x40 },
	{ CCI_REG8(0x0078), 0x65 },
	{ CCI_REG8(0x0080), 0x98 },
	{ CCI_REG8(0x0082), 0x09 },
	{ CCI_REG8(0x0083), 0x3c },
	{ CCI_REG8(0x0087), 0x41 },
	{ CCI_REG8(0x008d), 0x20 },
	{ CCI_REG8(0x008e), 0x30 },
	{ CCI_REG8(0x009d), 0x11 },
	{ CCI_REG8(0x009e), 0x12 },
	{ CCI_REG8(0x0090), 0x00 },
	{ CCI_REG8(0x0091), 0x01 },
	{ CCI_REG8(0x0092), 0x02 },
	{ CCI_REG8(0x0093), 0x03 },
	{ CCI_REG8(0x00c0), 0x64 },
	{ CCI_REG8(0x00c1), 0x15 },
	{ CCI_REG8(0x00c2), 0x00 },
	{ CCI_REG8(0x00c3), 0x02 },
	{ CCI_REG8(0x00c4), 0x0b },
	{ CCI_REG8(0x00c6), 0x83 },
	{ CCI_REG8(0x00c7), 0x02 },
	{ CCI_REG8(0x00cc), 0x00 },
	{ CCI_REG8(0x4b3b), 0x12 },
	{ CCI_REG8(0x4b41), 0x10 },
	{ CCI_REG8(0x0165), 0x03 },
	{ CCI_REG8(0x018c), 0x00 },
	{ CCI_REG8(0x0195), 0x06 },
	{ CCI_REG8(0x0196), 0x4f },
	{ CCI_REG8(0x0197), 0x04 },
	{ CCI_REG8(0x0198), 0xbf },
	{ CCI_REG8(0x0144), 0x12 },
	{ CCI_REG8(0x0140), 0x20 },
	{ CCI_REG8(0x015a), 0x80 },
	{ CCI_REG8(0x015d), 0x20 },
	{ CCI_REG8(0x0160), 0x65 },
	{ CCI_REG8(0x001d), 0x40 },
	{ CCI_REG8(0x0006), 0x00 },
	{ CCI_REG8(0x000d), 0x00 },
	{ CCI_REG8(0x000e), 0x00 },
	{ CCI_REG8(0x000f), 0x00 },
	{ CCI_REG8(0x0024), 0x40 },
	{ CCI_REG8(0x0027), 0x23 },
	{ CCI_REG8(0x0065), 0x01 },
	{ CCI_REG8(0x0074), 0x13 },
	{ CCI_REG8(0x0160), 0x65 },
	{ CCI_REG8(0x0183), 0x00 },
	{ CCI_REG8(0x0123), 0xc5 },
	{ CCI_REG8(0x4b50), 0x08 },
	{ CCI_REG8(0x4b51), 0xe2 },
	{ CCI_REG8(0x4b0a), 0x06 },
	{ CCI_REG8(0x4b0b), 0x50 },
	{ CCI_REG8(0x4b20), 0x9e },
	{ CCI_REG8(0x4b07), 0xbd },
	{ CCI_REG8(0x4b30), 0x0e },
	{ CCI_REG8(0x4b30), 0x0f },
	{ CCI_REG8(0x0000), 0x00 },
	{ CCI_REG8(0x0100), 0x00 },
	{ CCI_REG8(0x0101), 0x00 },
	{ CCI_REG8(0x0005), 0x02 },
	{ CCI_REG8(0x0025), 0x00 },
	{ CCI_REG8(0x0100), 0x01 },
	{ CCI_REG8(0x0165), 0x03 },
	{ CCI_REG8(0x018c), 0x00 },
	{ CCI_REG8(0x0195), 0x06 },
	{ CCI_REG8(0x0196), 0x4f },
	{ CCI_REG8(0x0197), 0x04 },
	{ CCI_REG8(0x0198), 0xbf },
	{ CCI_REG8(0x0144), 0x10 },
	{ CCI_REG8(0x0140), 0x20 },
	{ CCI_REG8(0x015a), 0x30 },
	{ CCI_REG8(0x015d), 0xff },
	{ CCI_REG8(0x0160), 0x61 },
};

static const struct hm2051_reg_block hm2051_1616x1216_regs_blocks[] = {
	{ hm2051_1616x1216_regs_part0, ARRAY_SIZE(hm2051_1616x1216_regs_part0), 150 },
	{ hm2051_1616x1216_regs_part1, ARRAY_SIZE(hm2051_1616x1216_regs_part1), 0 },
};

static const struct cci_reg_sequence hm2051_1296x736_regs_part0[] = {
	{ CCI_REG8(0x0022), 0x00 },
};

static const struct cci_reg_sequence hm2051_1296x736_regs_part1[] = {
	{ CCI_REG8(0x0000), 0x00 },
	{ CCI_REG8(0x0100), 0x00 },
	{ CCI_REG8(0x0101), 0x00 },
};

static const struct cci_reg_sequence hm2051_1296x736_regs_part2[] = {
	{ CCI_REG8(0x0005), 0x02 },
};

static const struct cci_reg_sequence hm2051_1296x736_regs_part3[] = {
	{ CCI_REG8(0x0026), 0x07 },
	{ CCI_REG8(0x002a), 0x43 },
	{ CCI_REG8(0x0006), 0x04 },
	{ CCI_REG8(0x000f), 0x00 },
	{ CCI_REG8(0x0024), 0x40 },
	{ CCI_REG8(0x0027), 0x23 },
	{ CCI_REG8(0x0065), 0x01 },
	{ CCI_REG8(0x0074), 0x1b },
	{ CCI_REG8(0x002b), 0x00 },
	{ CCI_REG8(0x002c), 0x06 },
	{ CCI_REG8(0x0040), 0x00 },
	{ CCI_REG8(0x0044), 0x03 },
	{ CCI_REG8(0x0045), 0x63 },
	{ CCI_REG8(0x0046), 0x5f },
	{ CCI_REG8(0x0049), 0xc0 },
	{ CCI_REG8(0x004b), 0x03 },
	{ CCI_REG8(0x0070), 0x2f },
	{ CCI_REG8(0x0072), 0xfb },
	{ CCI_REG8(0x0073), 0x77 },
	{ CCI_REG8(0x0075), 0x40 },
	{ CCI_REG8(0x0078), 0x65 },
	{ CCI_REG8(0x0080), 0x98 },
	{ CCI_REG8(0x0082), 0x09 },
	{ CCI_REG8(0x0083), 0x3c },
	{ CCI_REG8(0x0087), 0x41 },
	{ CCI_REG8(0x008d), 0x20 },
	{ CCI_REG8(0x008e), 0x30 },
	{ CCI_REG8(0x009d), 0x11 },
	{ CCI_REG8(0x009e), 0x12 },
	{ CCI_REG8(0x0090), 0x00 },
	{ CCI_REG8(0x0091), 0x01 },
	{ CCI_REG8(0x0092), 0x02 },
	{ CCI_REG8(0x0093), 0x03 },
	{ CCI_REG8(0x00c0), 0x64 },
	{ CCI_REG8(0x00c1), 0x15 },
	{ CCI_REG8(0x00c2), 0x00 },
	{ CCI_REG8(0x00c3), 0x02 },
	{ CCI_REG8(0x00c4), 0x0b },
	{ CCI_REG8(0x00c6), 0x83 },
	{ CCI_REG8(0x00c7), 0x02 },
	{ CCI_REG8(0x00cc), 0x00 },
	{ CCI_REG8(0x4b3b), 0x12 },
	{ CCI_REG8(0x4b41), 0x10 },
	{ CCI_REG8(0x0165), 0x03 },
	{ CCI_REG8(0x018c), 0x00 },
	{ CCI_REG8(0x0195), 0x06 },
	{ CCI_REG8(0x0196), 0x4f },
	{ CCI_REG8(0x0197), 0x04 },
	{ CCI_REG8(0x0198), 0xbf },
	{ CCI_REG8(0x0144), 0x12 },
	{ CCI_REG8(0x0140), 0x20 },
	{ CCI_REG8(0x015a), 0x80 },
	{ CCI_REG8(0x015d), 0x20 },
	{ CCI_REG8(0x0160), 0x65 },
	{ CCI_REG8(0x0123), 0xd5 },
	{ CCI_REG8(0x0660), 0x00 },
	{ CCI_REG8(0x0661), 0xa0 },
	{ CCI_REG8(0x0662), 0x05 },
	{ CCI_REG8(0x0663), 0xaf },
	{ CCI_REG8(0x0664), 0x00 },
	{ CCI_REG8(0x0665), 0x2e },
	{ CCI_REG8(0x0666), 0x03 },
	{ CCI_REG8(0x0667), 0x0d },
	{ CCI_REG8(0x4b50), 0x00 },
	{ CCI_REG8(0x4b51), 0xcd },
	{ CCI_REG8(0x4b0a), 0x05 },
	{ CCI_REG8(0x4b0b), 0x10 },
	{ CCI_REG8(0x4b20), 0xde },
	{ CCI_REG8(0x4b07), 0xbd },
	{ CCI_REG8(0x0000), 0x00 },
	{ CCI_REG8(0x0100), 0x00 },
	{ CCI_REG8(0x0101), 0x00 },
	{ CCI_REG8(0x0005), 0x03 },
	{ CCI_REG8(0x0025), 0x00 },
	{ CCI_REG8(0x0100), 0x01 },
	{ CCI_REG8(0x0165), 0x03 },
	{ CCI_REG8(0x018c), 0x00 },
	{ CCI_REG8(0x0195), 0x06 },
	{ CCI_REG8(0x0196), 0x4f },
	{ CCI_REG8(0x0197), 0x04 },
	{ CCI_REG8(0x0198), 0xbf },
	{ CCI_REG8(0x0144), 0x10 },
	{ CCI_REG8(0x0140), 0x20 },
	{ CCI_REG8(0x015a), 0x30 },
	{ CCI_REG8(0x015d), 0xff },
	{ CCI_REG8(0x0160), 0x61 },
};

static const struct hm2051_reg_block hm2051_1296x736_regs_blocks[] = {
	{ hm2051_1296x736_regs_part0, ARRAY_SIZE(hm2051_1296x736_regs_part0), 40 },
	{ hm2051_1296x736_regs_part1, ARRAY_SIZE(hm2051_1296x736_regs_part1), 50 },
	{ hm2051_1296x736_regs_part2, ARRAY_SIZE(hm2051_1296x736_regs_part2), 100 },
	{ hm2051_1296x736_regs_part3, ARRAY_SIZE(hm2051_1296x736_regs_part3), 0 },
};

static const struct cci_reg_sequence hm2051_stream_on_regs[] = {
	{ CCI_REG8(0x0100), 0x01 },
	{ CCI_REG8(0x0101), 0x01 },
	{ CCI_REG8(0x0005), 0x01 },
};

static const struct cci_reg_sequence hm2051_stream_off_regs[] = {
	{ CCI_REG8(0x0005), 0x00 },
};

static const struct hm2051_mode supported_modes[] = {
	{
		.width = 1616,
		.height = 1216,
		.fps = 30,
		.hts = 1800,
		.vts = 1260,
		.blocks = hm2051_1616x1216_regs_blocks,
		.num_blocks = ARRAY_SIZE(hm2051_1616x1216_regs_blocks),
	},
	{
		.width = 1296,
		.height = 736,
		.fps = 30,
		.hts = 1800,
		.vts = 800,
		.blocks = hm2051_1296x736_regs_blocks,
		.num_blocks = ARRAY_SIZE(hm2051_1296x736_regs_blocks),
	},
};

static const s64 link_freq_menu_items[] = {
	HM2051_LINK_FREQ,
};

struct hm2051 {
	struct v4l2_subdev sd;
	struct media_pad pad;
	struct v4l2_ctrl_handler ctrl_handler;
	struct regmap *regmap;
	struct clk *xvclk;
	struct gpio_desc *reset_gpio;
	struct gpio_desc *powerdown_gpio;
	struct v4l2_ctrl *pixel_rate;
	struct v4l2_ctrl *link_freq;
	struct v4l2_ctrl *hblank;
	struct v4l2_ctrl *vblank;
	struct v4l2_ctrl *exposure;
	struct v4l2_ctrl *gain;
	const struct hm2051_mode *cur_mode;
};

static inline struct hm2051 *to_hm2051(struct v4l2_subdev *sd)
{
	return container_of_const(sd, struct hm2051, sd);
}

static int hm2051_write_reg_blocks(struct regmap *regmap,
				   const struct hm2051_reg_block *blocks,
				   unsigned int num_blocks)
{
	unsigned int i;
	int ret = 0;

	for (i = 0; i < num_blocks; i++) {
		ret = cci_multi_reg_write(regmap, blocks[i].regs,
					  blocks[i].num_regs, NULL);
		if (ret)
			return ret;

		if (blocks[i].delay_ms)
			msleep(blocks[i].delay_ms);
	}

	return 0;
}

static int hm2051_power_on(struct hm2051 *hm2051)
{
	int ret;

	ret = clk_prepare_enable(hm2051->xvclk);
	if (ret)
		return ret;

	gpiod_set_value_cansleep(hm2051->powerdown_gpio, 0);
	gpiod_set_value_cansleep(hm2051->reset_gpio, 0);
	usleep_range(5000, 10000);
	return 0;
}

static void hm2051_power_off(struct hm2051 *hm2051)
{
	gpiod_set_value_cansleep(hm2051->reset_gpio, 1);
	gpiod_set_value_cansleep(hm2051->powerdown_gpio, 1);
	clk_disable_unprepare(hm2051->xvclk);
}

static int hm2051_identify(struct hm2051 *hm2051)
{
	struct i2c_client *client = v4l2_get_subdevdata(&hm2051->sd);
	u64 id_h = 0, id_l = 0;
	u16 id;
	int ret = 0;

	cci_read(hm2051->regmap, HM2051_REG_CHIP_ID_H, &id_h, &ret);
	cci_read(hm2051->regmap, HM2051_REG_CHIP_ID_L, &id_l, &ret);
	if (ret)
		return ret;

	id = ((u16)id_h << 8) | id_l;

	if (id != HM2051_CHIP_ID) {
		dev_err(&client->dev, "chip id mismatch: 0x%04x (expected 0x%04x)\n",
			id, HM2051_CHIP_ID);
		return -ENODEV;
	}

	dev_info(&client->dev, "found HM2051 sensor (chip id 0x%04x)\n", id);
	return 0;
}

static int hm2051_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct hm2051 *hm2051 = container_of(ctrl->handler, struct hm2051,
					     ctrl_handler);
	struct i2c_client *client = v4l2_get_subdevdata(&hm2051->sd);
	int ret = 0;

	if (pm_runtime_get_if_in_use(&client->dev) <= 0)
		return 0;

	switch (ctrl->id) {
	case V4L2_CID_EXPOSURE:
		cci_write(hm2051->regmap, HM2051_REG_EXPOSURE_H, (ctrl->val >> 8) & 0xff, &ret);
		cci_write(hm2051->regmap, HM2051_REG_EXPOSURE_L, ctrl->val & 0xff, &ret);
		cci_write(hm2051->regmap, HM2051_REG_CMU_UPDATE, 0x01, &ret);
		break;
	case V4L2_CID_ANALOGUE_GAIN:
		cci_write(hm2051->regmap, HM2051_REG_GAIN, ctrl->val & 0xff,
			  &ret);
		cci_write(hm2051->regmap, HM2051_REG_CMU_UPDATE, 0x01, &ret);
		break;
	default:
		ret = -EINVAL;
		break;
	}

	pm_runtime_put(&client->dev);
	return ret;
}

static const struct v4l2_ctrl_ops hm2051_ctrl_ops = {
	.s_ctrl = hm2051_set_ctrl,
};

static int hm2051_init_controls(struct hm2051 *hm2051)
{
	struct v4l2_ctrl_handler *hdl = &hm2051->ctrl_handler;
	const struct hm2051_mode *mode = hm2051->cur_mode;
	s64 hblank, vblank;
	int ret;

	ret = v4l2_ctrl_handler_init(hdl, 6);
	if (ret)
		return ret;

	hm2051->pixel_rate = v4l2_ctrl_new_std(hdl, &hm2051_ctrl_ops,
					       V4L2_CID_PIXEL_RATE,
					       HM2051_PIXEL_RATE,
					       HM2051_PIXEL_RATE, 1,
					       HM2051_PIXEL_RATE);

	hm2051->link_freq = v4l2_ctrl_new_int_menu(hdl, &hm2051_ctrl_ops,
						   V4L2_CID_LINK_FREQ,
						   ARRAY_SIZE(link_freq_menu_items) - 1,
						   0, link_freq_menu_items);
	if (hm2051->link_freq)
		hm2051->link_freq->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	hblank = mode->hts - mode->width;
	hm2051->hblank = v4l2_ctrl_new_std(hdl, &hm2051_ctrl_ops,
					   V4L2_CID_HBLANK, hblank, hblank, 1,
					   hblank);
	if (hm2051->hblank)
		hm2051->hblank->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	vblank = mode->vts - mode->height;
	hm2051->vblank = v4l2_ctrl_new_std(hdl, &hm2051_ctrl_ops,
					   V4L2_CID_VBLANK, vblank, vblank, 1,
					   vblank);
	if (hm2051->vblank)
		hm2051->vblank->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	hm2051->exposure = v4l2_ctrl_new_std(hdl, &hm2051_ctrl_ops,
					     V4L2_CID_EXPOSURE,
					     HM2051_EXPOSURE_MIN,
					     HM2051_EXPOSURE_MAX, 1,
					     HM2051_EXPOSURE_DEFAULT);

	hm2051->gain = v4l2_ctrl_new_std(hdl, &hm2051_ctrl_ops,
					 V4L2_CID_ANALOGUE_GAIN,
					 HM2051_GAIN_MIN, HM2051_GAIN_MAX, 1,
					 HM2051_GAIN_DEFAULT);

	if (hdl->error) {
		ret = hdl->error;
		v4l2_ctrl_handler_free(hdl);
		return ret;
	}

	hm2051->sd.ctrl_handler = hdl;
	return 0;
}

static int hm2051_enum_mbus_code(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *sd_state,
				 struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index > 0)
		return -EINVAL;

	code->code = MEDIA_BUS_FMT_SBGGR10_1X10;
	return 0;
}

static int hm2051_enum_frame_size(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *sd_state,
				  struct v4l2_subdev_frame_size_enum *fse)
{
	if (fse->index >= ARRAY_SIZE(supported_modes))
		return -EINVAL;

	if (fse->code != MEDIA_BUS_FMT_SBGGR10_1X10)
		return -EINVAL;

	fse->min_width = supported_modes[fse->index].width;
	fse->max_width = fse->min_width;
	fse->min_height = supported_modes[fse->index].height;
	fse->max_height = fse->min_height;
	return 0;
}

static int hm2051_enum_frame_interval(struct v4l2_subdev *sd,
				      struct v4l2_subdev_state *sd_state,
				      struct v4l2_subdev_frame_interval_enum *fie)
{
	unsigned int i;

	if (fie->index > 0 || fie->code != MEDIA_BUS_FMT_SBGGR10_1X10)
		return -EINVAL;

	for (i = 0; i < ARRAY_SIZE(supported_modes); i++) {
		if (fie->width == supported_modes[i].width &&
		    fie->height == supported_modes[i].height) {
			fie->interval.numerator = 1;
			fie->interval.denominator = supported_modes[i].fps;
			return 0;
		}
	}

	return -EINVAL;
}

static void hm2051_fill_pad_format(const struct hm2051_mode *mode,
				   struct v4l2_mbus_framefmt *fmt)
{
	fmt->width = mode->width;
	fmt->height = mode->height;
	fmt->code = MEDIA_BUS_FMT_SBGGR10_1X10;
	fmt->field = V4L2_FIELD_NONE;
	fmt->colorspace = V4L2_COLORSPACE_RAW;
}

static int hm2051_init_state(struct v4l2_subdev *sd,
			     struct v4l2_subdev_state *sd_state)
{
	struct v4l2_mbus_framefmt *fmt =
		v4l2_subdev_state_get_format(sd_state, 0);

	hm2051_fill_pad_format(&supported_modes[0], fmt);
	return 0;
}

static int hm2051_set_pad_format(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *sd_state,
				 struct v4l2_subdev_format *fmt)
{
	struct hm2051 *hm2051 = to_hm2051(sd);
	const struct hm2051_mode *mode;
	struct v4l2_mbus_framefmt *framefmt;

	mode = v4l2_find_nearest_size(supported_modes,
				      ARRAY_SIZE(supported_modes),
				      width, height,
				      fmt->format.width, fmt->format.height);

	hm2051_fill_pad_format(mode, &fmt->format);

	framefmt = v4l2_subdev_state_get_format(sd_state, 0);
	*framefmt = fmt->format;

	if (fmt->which == V4L2_SUBDEV_FORMAT_ACTIVE)
		hm2051->cur_mode = mode;

	return 0;
}

static int hm2051_get_selection(struct v4l2_subdev *sd,
				struct v4l2_subdev_state *sd_state,
				struct v4l2_subdev_selection *sel)
{
	switch (sel->target) {
	case V4L2_SEL_TGT_NATIVE_SIZE:
	case V4L2_SEL_TGT_CROP_BOUNDS:
	case V4L2_SEL_TGT_CROP_DEFAULT:
		sel->r.left = 0;
		sel->r.top = 0;
		sel->r.width = HM2051_NATIVE_WIDTH;
		sel->r.height = HM2051_NATIVE_HEIGHT;
		return 0;
	default:
		return -EINVAL;
	}
}

static int hm2051_enable_streams(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *state, u32 pad,
				 u64 streams_mask)
{
	struct hm2051 *hm2051 = to_hm2051(sd);
	struct i2c_client *client = v4l2_get_subdevdata(sd);
	const struct v4l2_mbus_framefmt *fmt;
	const struct hm2051_mode *mode;
	int ret;

	ret = pm_runtime_resume_and_get(&client->dev);
	if (ret < 0)
		return ret;

	ret = hm2051_write_reg_blocks(hm2051->regmap, hm2051_init_regs_blocks,
				      ARRAY_SIZE(hm2051_init_regs_blocks));
	if (ret)
		goto err_rpm;

	fmt = v4l2_subdev_state_get_format(state, pad);
	mode = v4l2_find_nearest_size(supported_modes,
				      ARRAY_SIZE(supported_modes),
				      width, height, fmt->width, fmt->height);

	ret = hm2051_write_reg_blocks(hm2051->regmap, mode->blocks,
				      mode->num_blocks);
	if (ret)
		goto err_rpm;

	ret = __v4l2_ctrl_handler_setup(&hm2051->ctrl_handler);
	if (ret)
		goto err_rpm;

	ret = cci_multi_reg_write(hm2051->regmap, hm2051_stream_on_regs,
				  ARRAY_SIZE(hm2051_stream_on_regs), NULL);
	if (ret)
		goto err_rpm;

	return 0;

err_rpm:
	pm_runtime_put(&client->dev);
	return ret;
}

static int hm2051_disable_streams(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *state, u32 pad,
				  u64 streams_mask)
{
	struct hm2051 *hm2051 = to_hm2051(sd);
	struct i2c_client *client = v4l2_get_subdevdata(sd);

	cci_multi_reg_write(hm2051->regmap, hm2051_stream_off_regs,
			    ARRAY_SIZE(hm2051_stream_off_regs), NULL);
	pm_runtime_put(&client->dev);

	return 0;
}

static const struct v4l2_subdev_video_ops hm2051_video_ops = {
	.s_stream = v4l2_subdev_s_stream_helper,
};

static const struct v4l2_subdev_pad_ops hm2051_pad_ops = {
	.enum_mbus_code = hm2051_enum_mbus_code,
	.enum_frame_size = hm2051_enum_frame_size,
	.enum_frame_interval = hm2051_enum_frame_interval,
	.get_fmt = v4l2_subdev_get_fmt,
	.set_fmt = hm2051_set_pad_format,
	.get_selection = hm2051_get_selection,
	.enable_streams = hm2051_enable_streams,
	.disable_streams = hm2051_disable_streams,
};

static const struct v4l2_subdev_ops hm2051_subdev_ops = {
	.video = &hm2051_video_ops,
	.pad = &hm2051_pad_ops,
};

static const struct v4l2_subdev_internal_ops hm2051_internal_ops = {
	.init_state = hm2051_init_state,
};

static int hm2051_probe(struct i2c_client *client)
{
	struct hm2051 *hm2051;
	int ret;

	hm2051 = devm_kzalloc(&client->dev, sizeof(*hm2051), GFP_KERNEL);
	if (!hm2051)
		return -ENOMEM;

	hm2051->regmap = devm_cci_regmap_init_i2c(client, 16);
	if (IS_ERR(hm2051->regmap))
		return dev_err_probe(&client->dev, PTR_ERR(hm2051->regmap),
				     "failed to init CCI regmap\n");

	hm2051->cur_mode = &supported_modes[0];

	hm2051->xvclk = devm_v4l2_sensor_clk_get(&client->dev, "xvclk");
	if (IS_ERR(hm2051->xvclk))
		return dev_err_probe(&client->dev, PTR_ERR(hm2051->xvclk),
				     "failed to get xvclk\n");

	hm2051->reset_gpio = devm_gpiod_get_optional(&client->dev, "reset",
						     GPIOD_OUT_HIGH);
	if (IS_ERR(hm2051->reset_gpio))
		return PTR_ERR(hm2051->reset_gpio);

	hm2051->powerdown_gpio = devm_gpiod_get_optional(&client->dev, "powerdown",
							 GPIOD_OUT_HIGH);
	if (IS_ERR(hm2051->powerdown_gpio))
		return PTR_ERR(hm2051->powerdown_gpio);

	v4l2_i2c_subdev_init(&hm2051->sd, client, &hm2051_subdev_ops);
	hm2051->sd.internal_ops = &hm2051_internal_ops;
	hm2051->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	hm2051->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;

	hm2051->pad.flags = MEDIA_PAD_FL_SOURCE;
	ret = media_entity_pads_init(&hm2051->sd.entity, 1, &hm2051->pad);
	if (ret)
		return ret;

	ret = hm2051_init_controls(hm2051);
	if (ret)
		goto err_media;

	ret = hm2051_power_on(hm2051);
	if (ret)
		goto err_ctrl;

	pm_runtime_set_active(&client->dev);
	pm_runtime_enable(&client->dev);

	ret = hm2051_identify(hm2051);
	if (ret) {
		hm2051_power_off(hm2051);
		goto err_rpm;
	}

	hm2051->sd.state_lock = hm2051->ctrl_handler.lock;
	ret = v4l2_subdev_init_finalize(&hm2051->sd);
	if (ret)
		goto err_rpm;

	ret = v4l2_async_register_subdev_sensor(&hm2051->sd);
	if (ret)
		goto err_subdev_cleanup;

	pm_runtime_idle(&client->dev);
	return 0;

err_subdev_cleanup:
	v4l2_subdev_cleanup(&hm2051->sd);
err_rpm:
	pm_runtime_disable(&client->dev);
	pm_runtime_set_suspended(&client->dev);
err_ctrl:
	v4l2_ctrl_handler_free(&hm2051->ctrl_handler);
err_media:
	media_entity_cleanup(&hm2051->sd.entity);
	return ret;
}

static void hm2051_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct hm2051 *hm2051 = to_hm2051(sd);

	v4l2_async_unregister_subdev(sd);
	v4l2_subdev_cleanup(sd);
	media_entity_cleanup(&sd->entity);
	v4l2_ctrl_handler_free(&hm2051->ctrl_handler);
	pm_runtime_disable(&client->dev);
	pm_runtime_set_suspended(&client->dev);
}

static const struct acpi_device_id hm2051_acpi_ids[] = {
	{ "HIMX2051" },
	{ }
};
MODULE_DEVICE_TABLE(acpi, hm2051_acpi_ids);

static const struct i2c_device_id hm2051_id_table[] = {
	{ "hm2051" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, hm2051_id_table);

static struct i2c_driver hm2051_i2c_driver = {
	.driver = {
		.name = "hm2051",
		.acpi_match_table = hm2051_acpi_ids,
	},
	.probe = hm2051_probe,
	.remove = hm2051_remove,
	.id_table = hm2051_id_table,
};
module_i2c_driver(hm2051_i2c_driver);

MODULE_DESCRIPTION("Himax HM2051 CMOS image sensor driver");
MODULE_LICENSE("GPL");
