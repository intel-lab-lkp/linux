// SPDX-License-Identifier: GPL-2.0-only
/*
 * OmniVision OV12A10 camera sensor driver
 *
 * Copyright (C) 2026 Franco Biasin <franconbiasin@gmail.com>
 *
 * Structure follows the ov2735 driver. Register values were read from the
 * vendor camera stack of the Xiaomi Mi A2 Lite.
 */
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>

#include <media/v4l2-cci.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-fwnode.h>
#include <media/v4l2-subdev.h>

#define OV12A10_XCLK_FREQ		24000000
#define OV12A10_LINK_FREQ		560000000ULL	/* 448 Mpx/s out * 10 bpp / 4 lanes / 2 */
#define OV12A10_LANES			4
#define OV12A10_PIXEL_RATE		432000000ULL	/* 108 MHz pclk, 4 pixels per clock */
#define OV12A10_HTS			4256		/* 1064 clocks * 4 */
#define OV12A10_MBUS_CODE		MEDIA_BUS_FMT_SBGGR10_1X10

#define OV12A10_REG_MODE_SELECT		CCI_REG8(0x0100)
#define OV12A10_REG_SOFT_RESET		CCI_REG8(0x0103)
#define OV12A10_REG_CHIP_ID		CCI_REG24(0x300a)
#define OV12A10_CHIP_ID			0x561241
#define OV12A10_REG_EXPOSURE		CCI_REG24(0x3500)	/* 1/16 line */
#define OV12A10_EXPOSURE_MIN		4
#define OV12A10_EXPOSURE_MARGIN		8
#define OV12A10_REG_GAIN		CCI_REG16(0x3508)	/* 128 = 1x */
#define OV12A10_GAIN_MIN		0x80
#define OV12A10_GAIN_MAX		0x7c0
#define OV12A10_REG_VTS			CCI_REG16(0x380e)
#define OV12A10_VTS_MAX			0x7ff7
#define OV12A10_REG_TEST_PATTERN	CCI_REG8(0x4503)
#define OV12A10_TEST_PATTERN_ENABLE	BIT(7)

static const struct cci_reg_sequence ov12a10_common_regs[] = {
	{ CCI_REG8(0x0302), 0x46 }, { CCI_REG8(0x0303), 0x00 }, { CCI_REG8(0x0304), 0x00 },
	{ CCI_REG8(0x0305), 0x01 }, { CCI_REG8(0x030b), 0x06 }, { CCI_REG8(0x030c), 0x02 },
	{ CCI_REG8(0x030d), 0x88 }, { CCI_REG8(0x030e), 0x02 }, { CCI_REG8(0x0312), 0x11 },
	{ CCI_REG8(0x0313), 0x05 }, { CCI_REG8(0x3002), 0x21 }, { CCI_REG8(0x3012), 0x40 },
	{ CCI_REG8(0x3013), 0x72 }, { CCI_REG8(0x3016), 0x72 }, { CCI_REG8(0x301b), 0xd0 },
	{ CCI_REG8(0x301d), 0xf0 }, { CCI_REG8(0x301f), 0xd0 }, { CCI_REG8(0x3021), 0x23 },
	{ CCI_REG8(0x3022), 0x01 }, { CCI_REG8(0x3106), 0x15 }, { CCI_REG8(0x3107), 0x23 },
	{ CCI_REG8(0x3505), 0x83 }, { CCI_REG8(0x3600), 0x43 }, { CCI_REG8(0x3611), 0x8a },
	{ CCI_REG8(0x3613), 0x97 }, { CCI_REG8(0x3620), 0x80 }, { CCI_REG8(0x3624), 0x2c },
	{ CCI_REG8(0x3625), 0xa0 }, { CCI_REG8(0x3626), 0x00 }, { CCI_REG8(0x3631), 0x00 },
	{ CCI_REG8(0x3632), 0x01 }, { CCI_REG8(0x3641), 0x80 }, { CCI_REG8(0x3644), 0x78 },
	{ CCI_REG8(0x3645), 0xa7 }, { CCI_REG8(0x364e), 0x44 }, { CCI_REG8(0x364f), 0x44 },
	{ CCI_REG8(0x3650), 0x11 }, { CCI_REG8(0x3654), 0x00 }, { CCI_REG8(0x3657), 0x31 },
	{ CCI_REG8(0x3659), 0x0c }, { CCI_REG8(0x365f), 0x07 }, { CCI_REG8(0x3661), 0x17 },
	{ CCI_REG8(0x3662), 0x17 }, { CCI_REG8(0x3663), 0x17 }, { CCI_REG8(0x3664), 0x17 },
	{ CCI_REG8(0x3680), 0x00 }, { CCI_REG8(0x3765), 0x20 }, { CCI_REG8(0x3767), 0x00 },
	{ CCI_REG8(0x37a1), 0x3e }, { CCI_REG8(0x37a8), 0x4d }, { CCI_REG8(0x37ab), 0x2c },
	{ CCI_REG8(0x37d8), 0x03 }, { CCI_REG8(0x37e0), 0x00 }, { CCI_REG8(0x37e1), 0x0a },
	{ CCI_REG8(0x37e2), 0x14 }, { CCI_REG8(0x37e5), 0x03 }, { CCI_REG8(0x380c), 0x04 },
	{ CCI_REG8(0x380d), 0x28 }, { CCI_REG8(0x3815), 0x01 }, { CCI_REG8(0x3817), 0x01 },
	{ CCI_REG8(0x3821), 0x00 }, { CCI_REG8(0x3822), 0x81 }, { CCI_REG8(0x3823), 0x18 },
	{ CCI_REG8(0x3826), 0x00 }, { CCI_REG8(0x3827), 0x00 }, { CCI_REG8(0x3829), 0x03 },
	{ CCI_REG8(0x3832), 0x08 }, { CCI_REG8(0x3833), 0x30 }, { CCI_REG8(0x3c80), 0x00 },
	{ CCI_REG8(0x3c87), 0x01 }, { CCI_REG8(0x3c8c), 0x1a }, { CCI_REG8(0x3c8d), 0x68 },
	{ CCI_REG8(0x3c97), 0x02 }, { CCI_REG8(0x3cc0), 0x40 }, { CCI_REG8(0x3cc1), 0x54 },
	{ CCI_REG8(0x3cc2), 0x34 }, { CCI_REG8(0x3cc3), 0x04 }, { CCI_REG8(0x3cc4), 0x00 },
	{ CCI_REG8(0x3cc5), 0x00 }, { CCI_REG8(0x3cc6), 0x00 }, { CCI_REG8(0x3cc7), 0x00 },
	{ CCI_REG8(0x3cc8), 0x00 }, { CCI_REG8(0x3cc9), 0x00 }, { CCI_REG8(0x3d8c), 0x73 },
	{ CCI_REG8(0x3d8d), 0xc0 }, { CCI_REG8(0x4001), 0x2b }, { CCI_REG8(0x4008), 0x02 },
	{ CCI_REG8(0x4011), 0xff }, { CCI_REG8(0x4013), 0x08 }, { CCI_REG8(0x4014), 0x08 },
	{ CCI_REG8(0x4015), 0x08 }, { CCI_REG8(0x4017), 0x08 }, { CCI_REG8(0x401a), 0x58 },
	{ CCI_REG8(0x405e), 0x20 }, { CCI_REG8(0x4503), 0x00 }, { CCI_REG8(0x450a), 0x04 },
	{ CCI_REG8(0x4601), 0x30 }, { CCI_REG8(0x4800), 0x00 }, { CCI_REG8(0x481f), 0x30 },
	{ CCI_REG8(0x4837), 0x0e }, { CCI_REG8(0x483c), 0x0f }, { CCI_REG8(0x484b), 0x01 },
	{ CCI_REG8(0x4d00), 0x05 }, { CCI_REG8(0x4d01), 0x19 }, { CCI_REG8(0x4d02), 0xfd },
	{ CCI_REG8(0x4d03), 0xd1 }, { CCI_REG8(0x4d04), 0xff }, { CCI_REG8(0x4d05), 0xff },
	{ CCI_REG8(0x5000), 0x09 }, { CCI_REG8(0x5001), 0x42 }, { CCI_REG8(0x5005), 0x00 },
	{ CCI_REG8(0x5081), 0x04 }, { CCI_REG8(0x5180), 0x00 }, { CCI_REG8(0x5181), 0x10 },
	{ CCI_REG8(0x5182), 0x02 }, { CCI_REG8(0x5183), 0x0f }, { CCI_REG8(0x5185), 0x6c },
	{ CCI_REG8(0x5200), 0x03 }, { CCI_REG8(0x520b), 0x07 }, { CCI_REG8(0x520c), 0x0f },
};

static const struct cci_reg_sequence ov12a10_4096x3072_regs[] = {
	{ CCI_REG8(0x3642), 0x12 }, { CCI_REG8(0x3666), 0x08 }, { CCI_REG8(0x366b), 0x20 },
	{ CCI_REG8(0x366c), 0xa4 }, { CCI_REG8(0x366d), 0x20 }, { CCI_REG8(0x366e), 0xa4 },
	{ CCI_REG8(0x3714), 0x24 }, { CCI_REG8(0x371a), 0x3e }, { CCI_REG8(0x3737), 0x04 },
	{ CCI_REG8(0x3739), 0x12 }, { CCI_REG8(0x37c2), 0x04 }, { CCI_REG8(0x37d9), 0x0c },
	{ CCI_REG8(0x37e3), 0x04 }, { CCI_REG8(0x37e4), 0x2a }, { CCI_REG8(0x37e6), 0x04 },
	{ CCI_REG8(0x3800), 0x00 }, { CCI_REG8(0x3801), 0x00 }, { CCI_REG8(0x3802), 0x00 },
	{ CCI_REG8(0x3803), 0x00 }, { CCI_REG8(0x3804), 0x10 }, { CCI_REG8(0x3805), 0x0f },
	{ CCI_REG8(0x3806), 0x0c }, { CCI_REG8(0x3807), 0x0f }, { CCI_REG8(0x3808), 0x10 },
	{ CCI_REG8(0x3809), 0x00 }, { CCI_REG8(0x380a), 0x0c }, { CCI_REG8(0x380b), 0x00 },
	{ CCI_REG8(0x3810), 0x00 }, { CCI_REG8(0x3811), 0x0a }, { CCI_REG8(0x3813), 0x08 },
	{ CCI_REG8(0x3814), 0x01 }, { CCI_REG8(0x3816), 0x01 }, { CCI_REG8(0x3820), 0xa8 },
	{ CCI_REG8(0x4009), 0x0f }, { CCI_REG8(0x4050), 0x04 }, { CCI_REG8(0x4051), 0x0b },
	{ CCI_REG8(0x4501), 0x00 }, { CCI_REG8(0x5002), 0x45 },
};

static const struct cci_reg_sequence ov12a10_4096x2304_regs[] = {
	{ CCI_REG8(0x3642), 0x12 }, { CCI_REG8(0x3666), 0x08 }, { CCI_REG8(0x366b), 0x20 },
	{ CCI_REG8(0x366c), 0xa4 }, { CCI_REG8(0x366d), 0x20 }, { CCI_REG8(0x366e), 0xa4 },
	{ CCI_REG8(0x3714), 0x24 }, { CCI_REG8(0x371a), 0x3e }, { CCI_REG8(0x3737), 0x04 },
	{ CCI_REG8(0x3739), 0x12 }, { CCI_REG8(0x37c2), 0x04 }, { CCI_REG8(0x37d9), 0x0c },
	{ CCI_REG8(0x37e3), 0x04 }, { CCI_REG8(0x37e4), 0x2a }, { CCI_REG8(0x37e6), 0x04 },
	{ CCI_REG8(0x3800), 0x00 }, { CCI_REG8(0x3801), 0x00 }, { CCI_REG8(0x3802), 0x01 },
	{ CCI_REG8(0x3803), 0x78 }, { CCI_REG8(0x3804), 0x10 }, { CCI_REG8(0x3805), 0x0f },
	{ CCI_REG8(0x3806), 0x0a }, { CCI_REG8(0x3807), 0x97 }, { CCI_REG8(0x3808), 0x10 },
	{ CCI_REG8(0x3809), 0x00 }, { CCI_REG8(0x380a), 0x09 }, { CCI_REG8(0x380b), 0x00 },
	{ CCI_REG8(0x3810), 0x00 }, { CCI_REG8(0x3811), 0x0a }, { CCI_REG8(0x3813), 0x10 },
	{ CCI_REG8(0x3814), 0x01 }, { CCI_REG8(0x3816), 0x01 }, { CCI_REG8(0x3820), 0xa8 },
	{ CCI_REG8(0x4009), 0x0f }, { CCI_REG8(0x4050), 0x04 }, { CCI_REG8(0x4051), 0x0b },
	{ CCI_REG8(0x4501), 0x00 }, { CCI_REG8(0x5002), 0x45 },
};

static const struct cci_reg_sequence ov12a10_2048x1536_regs[] = {
	{ CCI_REG8(0x3642), 0x10 }, { CCI_REG8(0x3666), 0x08 }, { CCI_REG8(0x366b), 0x20 },
	{ CCI_REG8(0x366c), 0xa4 }, { CCI_REG8(0x366d), 0x20 }, { CCI_REG8(0x366e), 0xa4 },
	{ CCI_REG8(0x3714), 0x28 }, { CCI_REG8(0x371a), 0x3e }, { CCI_REG8(0x3737), 0x08 },
	{ CCI_REG8(0x3739), 0x20 }, { CCI_REG8(0x37c2), 0x14 }, { CCI_REG8(0x37d9), 0x0c },
	{ CCI_REG8(0x37e3), 0x08 }, { CCI_REG8(0x37e4), 0x36 }, { CCI_REG8(0x37e6), 0x08 },
	{ CCI_REG8(0x3800), 0x00 }, { CCI_REG8(0x3801), 0x00 }, { CCI_REG8(0x3802), 0x00 },
	{ CCI_REG8(0x3803), 0x00 }, { CCI_REG8(0x3804), 0x10 }, { CCI_REG8(0x3805), 0x1f },
	{ CCI_REG8(0x3806), 0x0c }, { CCI_REG8(0x3807), 0x0f }, { CCI_REG8(0x3808), 0x08 },
	{ CCI_REG8(0x3809), 0x00 }, { CCI_REG8(0x380a), 0x06 }, { CCI_REG8(0x380b), 0x00 },
	{ CCI_REG8(0x3810), 0x00 }, { CCI_REG8(0x3811), 0x04 }, { CCI_REG8(0x3813), 0x04 },
	{ CCI_REG8(0x3814), 0x03 }, { CCI_REG8(0x3816), 0x03 }, { CCI_REG8(0x3820), 0xab },
	{ CCI_REG8(0x4009), 0x0d }, { CCI_REG8(0x4050), 0x04 }, { CCI_REG8(0x4051), 0x0b },
	{ CCI_REG8(0x4501), 0x00 }, { CCI_REG8(0x5002), 0x45 },
};

static const struct cci_reg_sequence ov12a10_1920x1080_regs[] = {
	{ CCI_REG8(0x3642), 0x10 }, { CCI_REG8(0x3666), 0x00 }, { CCI_REG8(0x366b), 0xa4 },
	{ CCI_REG8(0x366c), 0x20 }, { CCI_REG8(0x366d), 0xa4 }, { CCI_REG8(0x366e), 0x20 },
	{ CCI_REG8(0x3714), 0x28 }, { CCI_REG8(0x371a), 0x3e }, { CCI_REG8(0x3737), 0x08 },
	{ CCI_REG8(0x3739), 0x20 }, { CCI_REG8(0x37c2), 0x14 }, { CCI_REG8(0x37d9), 0x0c },
	{ CCI_REG8(0x37e3), 0x08 }, { CCI_REG8(0x37e4), 0x36 }, { CCI_REG8(0x37e6), 0x08 },
	{ CCI_REG8(0x3800), 0x00 }, { CCI_REG8(0x3801), 0x00 }, { CCI_REG8(0x3802), 0x02 },
	{ CCI_REG8(0x3803), 0x48 }, { CCI_REG8(0x3804), 0x0f }, { CCI_REG8(0x3805), 0xff },
	{ CCI_REG8(0x3806), 0x0a }, { CCI_REG8(0x3807), 0xc7 }, { CCI_REG8(0x3808), 0x07 },
	{ CCI_REG8(0x3809), 0x80 }, { CCI_REG8(0x380a), 0x04 }, { CCI_REG8(0x380b), 0x38 },
	{ CCI_REG8(0x3810), 0x00 }, { CCI_REG8(0x3811), 0x44 }, { CCI_REG8(0x3813), 0x04 },
	{ CCI_REG8(0x3814), 0x03 }, { CCI_REG8(0x3816), 0x03 }, { CCI_REG8(0x3820), 0xab },
	{ CCI_REG8(0x4009), 0x0d }, { CCI_REG8(0x4050), 0x04 }, { CCI_REG8(0x4051), 0x0b },
	{ CCI_REG8(0x4501), 0x00 }, { CCI_REG8(0x5002), 0x45 },
};

static const struct cci_reg_sequence ov12a10_1280x720_regs[] = {
	{ CCI_REG8(0x3642), 0x10 }, { CCI_REG8(0x3666), 0x00 }, { CCI_REG8(0x366b), 0xa4 },
	{ CCI_REG8(0x366c), 0x20 }, { CCI_REG8(0x366d), 0xa4 }, { CCI_REG8(0x366e), 0x20 },
	{ CCI_REG8(0x3714), 0x28 }, { CCI_REG8(0x371a), 0x3e }, { CCI_REG8(0x3737), 0x08 },
	{ CCI_REG8(0x3739), 0x20 }, { CCI_REG8(0x37c2), 0x14 }, { CCI_REG8(0x37d9), 0x0c },
	{ CCI_REG8(0x37e3), 0x08 }, { CCI_REG8(0x37e4), 0x36 }, { CCI_REG8(0x37e6), 0x08 },
	{ CCI_REG8(0x3800), 0x00 }, { CCI_REG8(0x3801), 0x00 }, { CCI_REG8(0x3802), 0x03 },
	{ CCI_REG8(0x3803), 0x68 }, { CCI_REG8(0x3804), 0x0f }, { CCI_REG8(0x3805), 0xff },
	{ CCI_REG8(0x3806), 0x09 }, { CCI_REG8(0x3807), 0x27 }, { CCI_REG8(0x3808), 0x05 },
	{ CCI_REG8(0x3809), 0x00 }, { CCI_REG8(0x380a), 0x02 }, { CCI_REG8(0x380b), 0xd0 },
	{ CCI_REG8(0x3810), 0x01 }, { CCI_REG8(0x3811), 0x84 }, { CCI_REG8(0x3813), 0x08 },
	{ CCI_REG8(0x3814), 0x03 }, { CCI_REG8(0x3816), 0x03 }, { CCI_REG8(0x3820), 0xab },
	{ CCI_REG8(0x4009), 0x0d }, { CCI_REG8(0x4050), 0x04 }, { CCI_REG8(0x4051), 0x0b },
	{ CCI_REG8(0x4501), 0x00 }, { CCI_REG8(0x5002), 0x45 },
};

/*
 * vts is the default frame length, vts_min the shortest one the vendor stack
 * uses with these settings. crop is the part of the pixel array that is read
 * out, before binning.
 */
struct ov12a10_mode {
	u32 width;
	u32 height;
	u32 vts;
	u32 vts_min;
	struct v4l2_rect crop;
	const struct cci_reg_sequence *regs;
	unsigned int num_regs;
};

static const struct ov12a10_mode ov12a10_modes[] = {
	{	/* 30 fps */
		.width = 4096, .height = 3072, .vts = 3346, .vts_min = 3346,
		.crop = { 10, 8, 4096, 3072 },
		.regs = ov12a10_4096x3072_regs,
		.num_regs = ARRAY_SIZE(ov12a10_4096x3072_regs),
	}, {	/* 30 fps, 16:9 */
		.width = 4096, .height = 2304, .vts = 3346, .vts_min = 3346,
		.crop = { 10, 392, 4096, 2304 },
		.regs = ov12a10_4096x2304_regs,
		.num_regs = ARRAY_SIZE(ov12a10_4096x2304_regs),
	}, {	/* 2x2 binned, 30 fps, up to 60 */
		.width = 2048, .height = 1536, .vts = 3346, .vts_min = 1690,
		.crop = { 8, 8, 4096, 3072 },
		.regs = ov12a10_2048x1536_regs,
		.num_regs = ARRAY_SIZE(ov12a10_2048x1536_regs),
	}, {	/* 2x2 binned, 90 fps */
		.width = 1920, .height = 1080, .vts = 1128, .vts_min = 1128,
		.crop = { 136, 592, 3840, 2160 },
		.regs = ov12a10_1920x1080_regs,
		.num_regs = ARRAY_SIZE(ov12a10_1920x1080_regs),
	}, {	/* 2x2 binned, 120 fps */
		.width = 1280, .height = 720, .vts = 844, .vts_min = 844,
		.crop = { 776, 888, 2560, 1440 },
		.regs = ov12a10_1280x720_regs,
		.num_regs = ARRAY_SIZE(ov12a10_1280x720_regs),
	},
};

static const s64 ov12a10_link_freqs[] = { OV12A10_LINK_FREQ };

/* Power-up order: DOVDD must be up before DVDD. Powered off in reverse. */
static const char * const ov12a10_supply_names[] = { "avdd", "dovdd", "dvdd" };

static const struct v4l2_rect ov12a10_native = { 0, 0, 4112, 3088 };
static const struct v4l2_rect ov12a10_active = { 8, 8, 4096, 3072 };

struct ov12a10 {
	struct device *dev;
	struct regmap *cci;
	struct v4l2_subdev sd;
	struct media_pad pad;
	struct clk *xclk;
	struct gpio_desc *reset;
	struct gpio_desc *powerdown;
	struct regulator_bulk_data supplies[ARRAY_SIZE(ov12a10_supply_names)];
	struct v4l2_ctrl_handler ctrls;
	struct v4l2_ctrl *exposure;
	struct v4l2_ctrl *hblank;
	struct v4l2_ctrl *vblank;
};

static inline struct ov12a10 *to_ov12a10(struct v4l2_subdev *sd)
{
	return container_of(sd, struct ov12a10, sd);
}

static const struct ov12a10_mode *ov12a10_find_mode(u32 width, u32 height)
{
	return v4l2_find_nearest_size(ov12a10_modes, ARRAY_SIZE(ov12a10_modes),
				      width, height, width, height);
}

static const char * const ov12a10_test_pattern_menu[] = {
	"Disabled",
	"Color Bars",
	"Color Bars, Darker to the Left",
	"Color Bars, Darker to the Top",
};

/* Bits 1:0 select the pattern; 0 and 1 give the same plain colour bars */
static const u8 ov12a10_test_pattern_val[] = {
	0,
	OV12A10_TEST_PATTERN_ENABLE,
	OV12A10_TEST_PATTERN_ENABLE | 2,
	OV12A10_TEST_PATTERN_ENABLE | 3,
};

static int ov12a10_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct ov12a10 *ov = container_of(ctrl->handler, struct ov12a10, ctrls);
	struct v4l2_subdev_state *state = v4l2_subdev_get_locked_active_state(&ov->sd);
	const struct v4l2_mbus_framefmt *fmt = v4l2_subdev_state_get_format(state, 0);
	int ret = 0;

	if (ctrl->id == V4L2_CID_VBLANK) {
		s64 max = fmt->height + ctrl->val - OV12A10_EXPOSURE_MARGIN;

		ret = __v4l2_ctrl_modify_range(ov->exposure, OV12A10_EXPOSURE_MIN,
					       max, 1, max);
		if (ret)
			return ret;
	}

	if (!pm_runtime_get_if_in_use(ov->dev))
		return 0;

	switch (ctrl->id) {
	case V4L2_CID_EXPOSURE:
		cci_write(ov->cci, OV12A10_REG_EXPOSURE, ctrl->val << 4, &ret);
		break;
	case V4L2_CID_ANALOGUE_GAIN:
		cci_write(ov->cci, OV12A10_REG_GAIN, ctrl->val, &ret);
		break;
	case V4L2_CID_VBLANK:
		cci_write(ov->cci, OV12A10_REG_VTS, fmt->height + ctrl->val, &ret);
		break;
	case V4L2_CID_TEST_PATTERN:
		cci_write(ov->cci, OV12A10_REG_TEST_PATTERN,
			  ov12a10_test_pattern_val[ctrl->val], &ret);
		break;
	default:
		ret = -EINVAL;
		break;
	}

	pm_runtime_put(ov->dev);
	return ret;
}

static const struct v4l2_ctrl_ops ov12a10_ctrl_ops = { .s_ctrl = ov12a10_set_ctrl };

static int ov12a10_init_controls(struct ov12a10 *ov)
{
	const struct ov12a10_mode *mode = &ov12a10_modes[0];
	struct v4l2_ctrl_handler *hdl = &ov->ctrls;
	struct v4l2_fwnode_device_properties props;
	struct v4l2_ctrl *link;
	u32 vblank = mode->vts - mode->height;
	u32 vblank_min = mode->vts_min - mode->height;
	u32 hblank = OV12A10_HTS - mode->width;
	u32 exp = mode->vts - OV12A10_EXPOSURE_MARGIN;
	int ret;

	v4l2_ctrl_handler_init(hdl, 10);

	v4l2_ctrl_new_std(hdl, NULL, V4L2_CID_PIXEL_RATE, OV12A10_PIXEL_RATE,
			  OV12A10_PIXEL_RATE, 1, OV12A10_PIXEL_RATE);
	link = v4l2_ctrl_new_int_menu(hdl, NULL, V4L2_CID_LINK_FREQ, 0, 0,
				      ov12a10_link_freqs);
	if (link)
		link->flags |= V4L2_CTRL_FLAG_READ_ONLY;
	ov->hblank = v4l2_ctrl_new_std(hdl, NULL, V4L2_CID_HBLANK,
				       hblank, hblank, 1, hblank);
	if (ov->hblank)
		ov->hblank->flags |= V4L2_CTRL_FLAG_READ_ONLY;
	ov->vblank = v4l2_ctrl_new_std(hdl, &ov12a10_ctrl_ops, V4L2_CID_VBLANK,
				       vblank_min, OV12A10_VTS_MAX - mode->height, 1, vblank);
	ov->exposure = v4l2_ctrl_new_std(hdl, &ov12a10_ctrl_ops, V4L2_CID_EXPOSURE,
					 OV12A10_EXPOSURE_MIN, exp, 1, exp);
	v4l2_ctrl_new_std(hdl, &ov12a10_ctrl_ops, V4L2_CID_ANALOGUE_GAIN,
			  OV12A10_GAIN_MIN, OV12A10_GAIN_MAX, 1, OV12A10_GAIN_MIN);
	v4l2_ctrl_new_std_menu_items(hdl, &ov12a10_ctrl_ops, V4L2_CID_TEST_PATTERN,
				     ARRAY_SIZE(ov12a10_test_pattern_menu) - 1, 0, 0,
				     ov12a10_test_pattern_menu);

	ret = v4l2_fwnode_device_parse(ov->dev, &props);
	if (!ret)
		ret = v4l2_ctrl_new_fwnode_properties(hdl, &ov12a10_ctrl_ops, &props);
	if (!ret)
		ret = hdl->error;
	if (ret) {
		v4l2_ctrl_handler_free(hdl);
		return dev_err_probe(ov->dev, ret, "failed to init controls\n");
	}

	ov->sd.ctrl_handler = hdl;
	return 0;
}

static int ov12a10_enable_streams(struct v4l2_subdev *sd, struct v4l2_subdev_state *state,
				  u32 pad, u64 streams_mask)
{
	const struct v4l2_mbus_framefmt *fmt = v4l2_subdev_state_get_format(state, 0);
	const struct ov12a10_mode *mode = ov12a10_find_mode(fmt->width, fmt->height);
	struct ov12a10 *ov = to_ov12a10(sd);
	int ret;

	ret = pm_runtime_resume_and_get(ov->dev);
	if (ret)
		return ret;

	cci_write(ov->cci, OV12A10_REG_SOFT_RESET, 1, &ret);
	fsleep(5 * USEC_PER_MSEC);
	cci_multi_reg_write(ov->cci, ov12a10_common_regs,
			    ARRAY_SIZE(ov12a10_common_regs), &ret);
	cci_multi_reg_write(ov->cci, mode->regs, mode->num_regs, &ret);
	if (!ret)
		ret = __v4l2_ctrl_handler_setup(sd->ctrl_handler);
	cci_write(ov->cci, OV12A10_REG_MODE_SELECT, 1, &ret);
	if (ret) {
		dev_err(ov->dev, "failed to start streaming: %d\n", ret);
		pm_runtime_put(ov->dev);
	}

	return ret;
}

static int ov12a10_disable_streams(struct v4l2_subdev *sd, struct v4l2_subdev_state *state,
				   u32 pad, u64 streams_mask)
{
	struct ov12a10 *ov = to_ov12a10(sd);
	int ret = cci_write(ov->cci, OV12A10_REG_MODE_SELECT, 0, NULL);

	if (ret)
		dev_err(ov->dev, "failed to stop streaming: %d\n", ret);
	pm_runtime_put(ov->dev);
	return 0;
}

static int ov12a10_enum_mbus_code(struct v4l2_subdev *sd, struct v4l2_subdev_state *state,
				  struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index)
		return -EINVAL;
	code->code = OV12A10_MBUS_CODE;
	return 0;
}

static int ov12a10_enum_frame_size(struct v4l2_subdev *sd, struct v4l2_subdev_state *state,
				   struct v4l2_subdev_frame_size_enum *fse)
{
	if (fse->index >= ARRAY_SIZE(ov12a10_modes) || fse->code != OV12A10_MBUS_CODE)
		return -EINVAL;
	fse->min_width = ov12a10_modes[fse->index].width;
	fse->max_width = ov12a10_modes[fse->index].width;
	fse->min_height = ov12a10_modes[fse->index].height;
	fse->max_height = ov12a10_modes[fse->index].height;
	return 0;
}

/*
 * Set the blanking limits for a mode, then vblank, then the exposure range.
 * The exposure range is set last, from the final vblank, so that exposure is
 * never checked against the new height with the old vblank, a frame length
 * that neither mode has, and clamped below a value valid in both.
 */
static int ov12a10_set_ctrl_limits(struct ov12a10 *ov, const struct ov12a10_mode *mode,
				   u32 vblank)
{
	u32 hblank = OV12A10_HTS - mode->width;
	u32 exp_max;
	int ret;

	ret = __v4l2_ctrl_modify_range(ov->hblank, hblank, hblank, 1, hblank);
	if (ret)
		return ret;
	ret = __v4l2_ctrl_modify_range(ov->vblank, mode->vts_min - mode->height,
				       OV12A10_VTS_MAX - mode->height, 1,
				       mode->vts - mode->height);
	if (ret)
		return ret;
	ret = __v4l2_ctrl_s_ctrl(ov->vblank, vblank);
	if (ret)
		return ret;

	/*
	 * s_ctrl() does not run if vblank kept its value, so set the exposure
	 * range here as well, as it must follow the new height.
	 */
	exp_max = mode->height + ov->vblank->cur.val - OV12A10_EXPOSURE_MARGIN;
	return __v4l2_ctrl_modify_range(ov->exposure, OV12A10_EXPOSURE_MIN,
					exp_max, 1, exp_max);
}

static int ov12a10_set_fmt(struct v4l2_subdev *sd, const struct v4l2_subdev_client_info *ci,
			   struct v4l2_subdev_state *state,
			   struct v4l2_subdev_format *fmt)
{
	const struct ov12a10_mode *mode = ov12a10_find_mode(fmt->format.width,
							    fmt->format.height);
	struct v4l2_mbus_framefmt *format = v4l2_subdev_state_get_format(state, 0);
	struct v4l2_rect *crop = v4l2_subdev_state_get_crop(state, 0);
	struct ov12a10 *ov = to_ov12a10(sd);
	struct v4l2_mbus_framefmt old_format = *format;
	struct v4l2_rect old_crop = *crop;
	u32 old_vblank = ov->vblank->cur.val;
	int ret;

	if (fmt->which == V4L2_SUBDEV_FORMAT_ACTIVE && v4l2_subdev_is_streaming(sd))
		return -EBUSY;

	fmt->format.code = OV12A10_MBUS_CODE;
	fmt->format.width = mode->width;
	fmt->format.height = mode->height;
	fmt->format.field = V4L2_FIELD_NONE;
	fmt->format.colorspace = V4L2_COLORSPACE_RAW;
	fmt->format.ycbcr_enc = V4L2_YCBCR_ENC_601;
	fmt->format.quantization = V4L2_QUANTIZATION_FULL_RANGE;
	fmt->format.xfer_func = V4L2_XFER_FUNC_NONE;
	*format = fmt->format;
	*crop = mode->crop;

	if (fmt->which != V4L2_SUBDEV_FORMAT_ACTIVE)
		return 0;

	ret = ov12a10_set_ctrl_limits(ov, mode, mode->vts - mode->height);
	if (ret) {
		/*
		 * A register write failed. The control it was for kept its
		 * value, which fits the old mode, so put the old format,
		 * limits and vblank back.
		 */
		*format = old_format;
		*crop = old_crop;
		ov12a10_set_ctrl_limits(ov, ov12a10_find_mode(old_format.width,
							      old_format.height),
					old_vblank);
	}

	return ret;
}

static int ov12a10_get_selection(struct v4l2_subdev *sd, const struct v4l2_subdev_client_info *ci,
				 struct v4l2_subdev_state *state,
				 struct v4l2_subdev_selection *sel)
{
	switch (sel->target) {
	case V4L2_SEL_TGT_CROP:
		sel->r = *v4l2_subdev_state_get_crop(state, 0);
		return 0;
	case V4L2_SEL_TGT_CROP_DEFAULT:
		sel->r = ov12a10_active;
		return 0;
	case V4L2_SEL_TGT_CROP_BOUNDS:
	case V4L2_SEL_TGT_NATIVE_SIZE:
		sel->r = ov12a10_native;
		return 0;
	default:
		return -EINVAL;
	}
}

static int ov12a10_init_state(struct v4l2_subdev *sd, struct v4l2_subdev_state *state)
{
	struct v4l2_subdev_format fmt = {
		.which = V4L2_SUBDEV_FORMAT_TRY,
		.format = { .width = 4096, .height = 3072 },
	};

	return ov12a10_set_fmt(sd, NULL, state, &fmt);
}

static const struct v4l2_subdev_video_ops ov12a10_video_ops = {
	.s_stream = v4l2_subdev_s_stream_helper,
};

static const struct v4l2_subdev_pad_ops ov12a10_pad_ops = {
	.enum_mbus_code = ov12a10_enum_mbus_code,
	.enum_frame_size = ov12a10_enum_frame_size,
	.get_fmt = v4l2_subdev_get_fmt,
	.set_fmt = ov12a10_set_fmt,
	.get_selection = ov12a10_get_selection,
	.enable_streams = ov12a10_enable_streams,
	.disable_streams = ov12a10_disable_streams,
};

static const struct v4l2_subdev_ops ov12a10_subdev_ops = {
	.video = &ov12a10_video_ops,
	.pad = &ov12a10_pad_ops,
};

static const struct v4l2_subdev_internal_ops ov12a10_internal_ops = {
	.init_state = ov12a10_init_state,
};

static int ov12a10_power_on(struct device *dev)
{
	struct ov12a10 *ov = to_ov12a10(dev_get_drvdata(dev));
	unsigned int i;
	int ret;

	gpiod_set_value_cansleep(ov->powerdown, 1);
	gpiod_set_value_cansleep(ov->reset, 1);
	fsleep(1 * USEC_PER_MSEC);

	/* regulator_bulk_enable() does not keep the order, so go one by one */
	for (i = 0; i < ARRAY_SIZE(ov->supplies); i++) {
		ret = regulator_enable(ov->supplies[i].consumer);
		if (ret)
			goto err_supplies;
		fsleep(1 * USEC_PER_MSEC);
	}

	ret = clk_prepare_enable(ov->xclk);
	if (ret)
		goto err_supplies;
	fsleep(1 * USEC_PER_MSEC);

	gpiod_set_value_cansleep(ov->powerdown, 0);
	gpiod_set_value_cansleep(ov->reset, 0);
	fsleep(20 * USEC_PER_MSEC);
	return 0;

err_supplies:
	while (i--)
		regulator_disable(ov->supplies[i].consumer);
	return ret;
}

static int ov12a10_power_off(struct device *dev)
{
	struct ov12a10 *ov = to_ov12a10(dev_get_drvdata(dev));
	unsigned int i = ARRAY_SIZE(ov->supplies);

	gpiod_set_value_cansleep(ov->reset, 1);
	gpiod_set_value_cansleep(ov->powerdown, 1);
	clk_disable_unprepare(ov->xclk);
	while (i--)
		regulator_disable(ov->supplies[i].consumer);
	return 0;
}

static int ov12a10_check_endpoint(struct ov12a10 *ov)
{
	struct v4l2_fwnode_endpoint cfg = { .bus_type = V4L2_MBUS_CSI2_DPHY };
	struct fwnode_handle *ep;
	unsigned long bitmap;
	int ret;

	ep = fwnode_graph_get_next_endpoint(dev_fwnode(ov->dev), NULL);
	if (!ep)
		return dev_err_probe(ov->dev, -ENXIO, "no endpoint\n");
	ret = v4l2_fwnode_endpoint_alloc_parse(ep, &cfg);
	fwnode_handle_put(ep);
	if (ret)
		return dev_err_probe(ov->dev, ret, "bad endpoint\n");

	if (cfg.bus.mipi_csi2.num_data_lanes != OV12A10_LANES)
		ret = dev_err_probe(ov->dev, -EINVAL, "only 4 data lanes supported\n");
	else
		ret = v4l2_link_freq_to_bitmap(ov->dev, cfg.link_frequencies,
					       cfg.nr_of_link_frequencies,
					       ov12a10_link_freqs,
					       ARRAY_SIZE(ov12a10_link_freqs), &bitmap);
	v4l2_fwnode_endpoint_free(&cfg);
	return ret;
}

static int ov12a10_identify(struct ov12a10 *ov)
{
	u64 id;
	int ret = cci_read(ov->cci, OV12A10_REG_CHIP_ID, &id, NULL);

	if (ret)
		return dev_err_probe(ov->dev, ret, "failed to read chip id\n");
	if (id != OV12A10_CHIP_ID)
		return dev_err_probe(ov->dev, -ENODEV, "unexpected chip id 0x%06llx\n", id);
	dev_dbg(ov->dev, "found OV12A10, chip id 0x%06llx\n", id);
	return 0;
}

static int ov12a10_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct ov12a10 *ov;
	unsigned long rate;
	unsigned int i;
	int ret;

	ov = devm_kzalloc(dev, sizeof(*ov), GFP_KERNEL);
	if (!ov)
		return -ENOMEM;
	ov->dev = dev;

	v4l2_i2c_subdev_init(&ov->sd, client, &ov12a10_subdev_ops);
	ov->sd.internal_ops = &ov12a10_internal_ops;

	ov->cci = devm_cci_regmap_init_i2c(client, 16);
	if (IS_ERR(ov->cci))
		return dev_err_probe(dev, PTR_ERR(ov->cci), "failed to init CCI\n");

	ov->xclk = devm_v4l2_sensor_clk_get(dev, NULL);
	if (IS_ERR(ov->xclk))
		return dev_err_probe(dev, PTR_ERR(ov->xclk), "failed to get clock\n");
	rate = clk_get_rate(ov->xclk);
	if (rate != OV12A10_XCLK_FREQ)
		return dev_err_probe(dev, -EINVAL, "unsupported clock rate %lu\n", rate);

	for (i = 0; i < ARRAY_SIZE(ov->supplies); i++)
		ov->supplies[i].supply = ov12a10_supply_names[i];
	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(ov->supplies), ov->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "failed to get supplies\n");

	ov->reset = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ov->reset))
		return dev_err_probe(dev, PTR_ERR(ov->reset), "failed to get reset gpio\n");
	ov->powerdown = devm_gpiod_get_optional(dev, "powerdown", GPIOD_OUT_HIGH);
	if (IS_ERR(ov->powerdown))
		return dev_err_probe(dev, PTR_ERR(ov->powerdown),
				     "failed to get powerdown gpio\n");

	ret = ov12a10_check_endpoint(ov);
	if (ret)
		return ret;

	ret = ov12a10_power_on(dev);
	if (ret)
		return dev_err_probe(dev, ret, "failed to power on\n");

	ret = ov12a10_identify(ov);
	if (ret)
		goto err_power;

	ret = ov12a10_init_controls(ov);
	if (ret)
		goto err_power;

	ov->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	ov->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;
	ov->pad.flags = MEDIA_PAD_FL_SOURCE;
	ret = media_entity_pads_init(&ov->sd.entity, 1, &ov->pad);
	if (ret)
		goto err_ctrls;

	ov->sd.state_lock = ov->ctrls.lock;
	ret = v4l2_subdev_init_finalize(&ov->sd);
	if (ret)
		goto err_entity;

	/* Hold a reference so the sensor cannot be suspended until probe ends */
	pm_runtime_set_active(dev);
	pm_runtime_get_noresume(dev);
	pm_runtime_enable(dev);

	ret = v4l2_async_register_subdev_sensor(&ov->sd);
	if (ret) {
		dev_err_probe(dev, ret, "failed to register subdev\n");
		goto err_pm;
	}

	pm_runtime_put(dev);
	return 0;

err_pm:
	pm_runtime_disable(dev);
	pm_runtime_set_suspended(dev);
	pm_runtime_put_noidle(dev);
	v4l2_subdev_cleanup(&ov->sd);
err_entity:
	media_entity_cleanup(&ov->sd.entity);
err_ctrls:
	v4l2_ctrl_handler_free(&ov->ctrls);
err_power:
	ov12a10_power_off(dev);
	return ret;
}

static void ov12a10_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct ov12a10 *ov = to_ov12a10(sd);

	v4l2_async_unregister_subdev(sd);
	v4l2_subdev_cleanup(sd);
	media_entity_cleanup(&sd->entity);
	v4l2_ctrl_handler_free(&ov->ctrls);
	pm_runtime_disable(ov->dev);
	if (!pm_runtime_status_suspended(ov->dev))
		ov12a10_power_off(ov->dev);
	pm_runtime_set_suspended(ov->dev);
}

static const struct dev_pm_ops ov12a10_pm_ops = {
	RUNTIME_PM_OPS(ov12a10_power_off, ov12a10_power_on, NULL)
};

static const struct of_device_id ov12a10_of_match[] = {
	{ .compatible = "ovti,ov12a10" },
	{ }
};
MODULE_DEVICE_TABLE(of, ov12a10_of_match);

static struct i2c_driver ov12a10_driver = {
	.driver = {
		.name = "ov12a10",
		.pm = pm_ptr(&ov12a10_pm_ops),
		.of_match_table = ov12a10_of_match,
	},
	.probe = ov12a10_probe,
	.remove = ov12a10_remove,
};
module_i2c_driver(ov12a10_driver);

MODULE_AUTHOR("Franco Biasin <franconbiasin@gmail.com>");
MODULE_DESCRIPTION("OmniVision OV12A10 camera sensor driver");
MODULE_LICENSE("GPL");
