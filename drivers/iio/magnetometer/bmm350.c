// SPDX-License-Identifier: GPL-2.0-only OR BSD-3-Clause
/*
 * Bosch BMM350 three-axis magnetometer driver
 *
 * Aspects of the maths and the OTP layout are based on the Bosch BMM350
 * SensorAPI v1.10.0.
 * Copyright (c) 2025 Bosch Sensortec GmbH. All rights reserved.
 *
 * Copyright (c) 2026 Jakkapong Saksrisuwan
 */

#include <linux/array_size.h>
#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/i2c.h>
#include <linux/iio/iio.h>
#include <linux/limits.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/unaligned.h>

#define BMM350_REG_CHIP_ID			0x00
#define   BMM350_CHIP_ID			0x33

#define BMM350_REG_PMU_CMD_AGGR_SET		0x04
#define   BMM350_AVG_MASK			GENMASK(5, 4)
#define     BMM350_AVG_NONE			0x00
#define     BMM350_AVG_2			0x01
#define     BMM350_AVG_4			0x02
#define     BMM350_AVG_8			0x03
#define   BMM350_ODR_MASK			GENMASK(3, 0)
/* The ODR codes (0x02 to 0x0a) are in bmm350_odrs[]. */

#define BMM350_REG_PMU_CMD_AXIS_EN		0x05
#define   BMM350_AXIS_EN_ALL			GENMASK(2, 0)

#define BMM350_REG_PMU_CMD			0x06
#define   BMM350_PMU_CMD_SUS			0x00
#define   BMM350_PMU_CMD_NM			0x01
#define   BMM350_PMU_CMD_UPD_OAE		0x02
#define   BMM350_PMU_CMD_FM			0x03
#define   BMM350_PMU_CMD_FM_FAST		0x04
#define   BMM350_PMU_CMD_FGR			0x05
#define   BMM350_PMU_CMD_FGR_FAST		0x06
#define   BMM350_PMU_CMD_BR			0x07
#define   BMM350_PMU_CMD_BR_FAST		0x08

#define BMM350_REG_PMU_CMD_STATUS_0		0x07
#define   BMM350_PMU_STATUS_NORMAL		BIT(3)
/* Bits 7:5 report the last PMU command (pmu_cmd_val in the register map). */
#define   BMM350_PMU_STATUS_CMD_MASK		GENMASK(7, 5)

#define BMM350_REG_MAG_X_XLSB			0x31

#define BMM350_REG_OTP_CMD_REG			0x50
#define   BMM350_OTP_WORD_ADDR_MASK		GENMASK(4, 0)
#define   BMM350_OTP_CMD_DIR_READ		0x20
#define   BMM350_OTP_CMD_PWR_OFF_OTP		0x80

/* 16-bit OTP word, MSB first: 0x52 holds the high byte, 0x53 the low byte. */
#define BMM350_REG_OTP_DATA			0x52

#define BMM350_REG_OTP_STATUS_REG		0x55
#define   BMM350_OTP_STATUS_ERROR_MASK		GENMASK(7, 5)
#define   BMM350_OTP_STATUS_CMD_DONE		BIT(0)

#define BMM350_REG_CMD				0x7e
#define   BMM350_CMD_SOFTRESET			0xb6

#define BMM350_DUMMY_BYTES		2
#define BMM350_MAX_DATA_LEN		12
#define BMM350_OTP_DATA_LENGTH		32

#define BMM350_Q16_ONE			((s64)BIT_ULL(16))

/*
 * Raw sample to Q16 factors. They are stored x4, as in the Bosch fixed-point
 * API, so the product is shifted right by 2 afterwards.
 */
#define BMM350_Q16_XY_X4		0x073d
#define BMM350_Q16_Z_X4			0x0759
#define BMM350_Q16_TEMP_X4		0x0101

/* OTP coefficient scales, as Q16 reciprocals (1/n). */
#define BMM350_Q16_RECIP_5		0x3333
#define BMM350_Q16_RECIP_32		0x0800
#define BMM350_Q16_RECIP_256		0x0100
#define BMM350_Q16_RECIP_512		0x0080
#define BMM350_Q16_RECIP_800		0x0052
#define BMM350_Q16_RECIP_16384		0x0004

/* 25.49 degrees C, subtracted from the converted temperature. */
#define BMM350_Q16_TEMP_BIAS		0x197d70
/* Base of the reference temperature T0, in degrees C. */
#define BMM350_T0_BASE			23
#define BMM350_UT_TO_NT			1000

/*
 * OTP layout, from the Bosch SensorAPI v1.10.0 (the datasheet does not
 * document it). The OTP is an array of 16-bit words. Most hold two 8-bit
 * coefficients; the magnetic offsets are 12 bits wide and split over words.
 */
#define BMM350_OTP_WORD_TEMP			0x0d
#define   BMM350_OTP_TEMP_OFFSET_MASK		GENMASK(7, 0)
#define   BMM350_OTP_TEMP_SENS_MASK		GENMASK(15, 8)
#define BMM350_OTP_WORD_OFFSET_X_Y		0x0e
#define   BMM350_OTP_OFFSET_X_MASK		GENMASK(11, 0)
#define   BMM350_OTP_OFFSET_Y_MSB_MASK		GENMASK(15, 12)
#define BMM350_OTP_WORD_OFFSET_Y_Z		0x0f
#define   BMM350_OTP_OFFSET_Y_LSB_MASK		GENMASK(7, 0)
#define   BMM350_OTP_OFFSET_Z_MSB_MASK		GENMASK(11, 8)
#define BMM350_OTP_WORD_OFFSET_Z_SX		0x10
#define   BMM350_OTP_OFFSET_Z_LSB_MASK		GENMASK(7, 0)
#define   BMM350_OTP_SENS_X_MASK		GENMASK(15, 8)
#define BMM350_OTP_WORD_SENS_Y_Z		0x11
#define   BMM350_OTP_SENS_Y_MASK		GENMASK(7, 0)
#define   BMM350_OTP_SENS_Z_MASK		GENMASK(15, 8)
/* The next three words (X, Y, Z) have the same layout. */
#define BMM350_OTP_WORD_TCO_TCS_X		0x12
#define BMM350_OTP_WORD_TCO_TCS_Y		0x13
#define BMM350_OTP_WORD_TCO_TCS_Z		0x14
#define   BMM350_OTP_TCO_MASK			GENMASK(7, 0)
#define   BMM350_OTP_TCS_MASK			GENMASK(15, 8)
#define BMM350_OTP_WORD_CROSS_XY_YX		0x15
#define   BMM350_OTP_CROSS_XY_MASK		GENMASK(7, 0)
#define   BMM350_OTP_CROSS_YX_MASK		GENMASK(15, 8)
#define BMM350_OTP_WORD_CROSS_ZX_ZY		0x16
#define   BMM350_OTP_CROSS_ZX_MASK		GENMASK(7, 0)
#define   BMM350_OTP_CROSS_ZY_MASK		GENMASK(15, 8)
#define BMM350_OTP_WORD_T0			0x18

#define BMM350_OTP_POLL_COUNT		100
#define BMM350_OTP_POLL_US		300

/*
 * Delays, in microseconds. The datasheet gives upper bounds
 * (normal mode: 70 ms, magnetic reset: 8 ms); the others follow the Bosch
 * SensorAPI.
 */
#define BMM350_POR_DELAY_US		3000
#define BMM350_SOFTRESET_DELAY_US	24000
#define BMM350_SUSPEND_DELAY_US		6000
#define BMM350_BR_DELAY_US		20000
#define BMM350_FGR_DELAY_US		25000
#define BMM350_NORMAL_DELAY_US		100000

struct bmm350_comp {
	s64 offset[3];
	s64 sens[3];
	s64 tco[3];
	s64 tcs[3];
	s64 cross[4];	/* X<-Y, Y<-X, Z<-X, Z<-Y */
	s64 t_off;
	s64 t_sens;
	s64 t0;
};

struct bmm350_data {
	struct i2c_client *client;
	struct regmap *regmap;
	/* Protects chip access and power-mode changes. */
	struct mutex lock;
	struct bmm350_comp comp;
	/* Buffer for I2C reads. */
	u8 rx_buf[BMM350_MAX_DATA_LEN + BMM350_DUMMY_BYTES];
};

static const char * const bmm350_supplies[] = { "vdd", "vddio" };

/* Index into bmm350_odrs[]. */
enum bmm350_odr_idx {
	ODR_400HZ,
	ODR_200HZ,
	ODR_100HZ,
	ODR_50HZ,
	ODR_25HZ,
	ODR_12_5HZ,
	ODR_6_25HZ,
	ODR_3_125HZ,
	ODR_1_5625HZ,
};

struct bmm350_odr {
	int val;	/* Hz, integer part */
	int val2;	/* Hz, fraction in millionths */
	u8 reg;		/* odr code */
};

static const struct bmm350_odr bmm350_odrs[] = {
	[ODR_400HZ]	= { 400, 0, 0x02 },
	[ODR_200HZ]	= { 200, 0, 0x03 },
	[ODR_100HZ]	= { 100, 0, 0x04 },
	[ODR_50HZ]	= { 50, 0, 0x05 },
	[ODR_25HZ]	= { 25, 0, 0x06 },
	[ODR_12_5HZ]	= { 12, 500000, 0x07 },
	[ODR_6_25HZ]	= { 6, 250000, 0x08 },
	[ODR_3_125HZ]	= { 3, 125000, 0x09 },
	[ODR_1_5625HZ]	= { 1, 562500, 0x0a },
};

/* Each I2C read returns two dummy bytes before the payload. */
static int bmm350_regmap_i2c_read(void *context, const void *reg_buf,
				  size_t reg_size, void *val_buf, size_t val_size)
{
	struct bmm350_data *data = context;
	struct i2c_client *client = data->client;
	struct i2c_msg msgs[2];
	int ret;

	if (val_size > BMM350_MAX_DATA_LEN)
		return -EINVAL;

	msgs[0].addr = client->addr;
	msgs[0].flags = 0;
	msgs[0].len = reg_size;
	msgs[0].buf = (u8 *)reg_buf;
	msgs[1].addr = client->addr;
	msgs[1].flags = I2C_M_RD;
	msgs[1].len = val_size + BMM350_DUMMY_BYTES;
	msgs[1].buf = data->rx_buf;

	ret = i2c_transfer(client->adapter, msgs, ARRAY_SIZE(msgs));
	if (ret < 0)
		return ret;
	if (ret != ARRAY_SIZE(msgs))
		return -EIO;

	memcpy(val_buf, data->rx_buf + BMM350_DUMMY_BYTES, val_size);
	return 0;
}

static int bmm350_regmap_i2c_write(void *context, const void *buf, size_t count)
{
	struct bmm350_data *data = context;
	int ret;

	ret = i2c_master_send(data->client, buf, count);
	if (ret < 0)
		return ret;
	if ((size_t)ret != count)
		return -EIO;

	return 0;
}

static const struct regmap_bus bmm350_regmap_bus = {
	.read = bmm350_regmap_i2c_read,
	.write = bmm350_regmap_i2c_write,
	.max_raw_read = BMM350_MAX_DATA_LEN,
};

static const struct regmap_config bmm350_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = BMM350_REG_CMD,
};

static s64 bmm350_q16_from_int(s64 value)
{
	return value * BMM350_Q16_ONE;
}

/* Signed Q16.16 multiplication using the kernel's 64x64 helper. */
static s64 bmm350_q16_mul(s64 a, s64 b)
{
	s64 result = mul_s64_u64_shr(a, abs(b), 16);

	if (b < 0)
		return -result;

	return result;
}

static int bmm350_q16_div(s64 numerator, s64 denominator, s64 *result)
{
	if (!denominator)
		return -ERANGE;

	if (numerator > S64_MAX / BMM350_Q16_ONE ||
	    numerator < S64_MIN / BMM350_Q16_ONE)
		return -ERANGE;

	*result = div64_s64(numerator * BMM350_Q16_ONE, denominator);
	return 0;
}

static int bmm350_read_otp_word(struct bmm350_data *data, u8 word_addr, u16 *word)
{
	struct regmap *regmap = data->regmap;
	u8 command = BMM350_OTP_CMD_DIR_READ |
		(word_addr & BMM350_OTP_WORD_ADDR_MASK);
	unsigned int status = 0;
	u8 buf[2];
	int ret;

	ret = regmap_write(regmap, BMM350_REG_OTP_CMD_REG, command);
	if (ret)
		return ret;

	for (unsigned int i = 0; i < BMM350_OTP_POLL_COUNT; i++) {
		ret = regmap_read(regmap, BMM350_REG_OTP_STATUS_REG, &status);
		if (ret)
			return ret;
		if (status & BMM350_OTP_STATUS_ERROR_MASK)
			return -EIO;
		if (status & BMM350_OTP_STATUS_CMD_DONE)
			break;
		if (i < BMM350_OTP_POLL_COUNT - 1)
			/* sleep only if it's not last try*/
			fsleep(BMM350_OTP_POLL_US);
	}

	if (!(status & BMM350_OTP_STATUS_CMD_DONE))
		return -ETIMEDOUT;

	ret = regmap_bulk_read(regmap, BMM350_REG_OTP_DATA, buf, sizeof(buf));
	if (ret)
		return ret;

	*word = get_unaligned_be16(buf);
	return 0;
}

/* One 8-bit OTP coefficient: sign-extend it and scale it to Q16. */
static s64 bmm350_otp_coeff(u8 field, s64 scale)
{
	s64 value = bmm350_q16_from_int(sign_extend32(field, 7));

	return bmm350_q16_mul(value, scale);
}

/* The three 12-bit magnetic offsets are split over three OTP words. */
static void bmm350_update_offsets(struct bmm350_comp *comp, const u16 *otp)
{
	u16 word_x_y = otp[BMM350_OTP_WORD_OFFSET_X_Y];		/* have X, Y bits 11:8 */
	u16 word_y_z = otp[BMM350_OTP_WORD_OFFSET_Y_Z];		/* Y bits 7:0, Z bits 11:8 */
	u16 word_z_sx = otp[BMM350_OTP_WORD_OFFSET_Z_SX];	/* Z bits 7:0, sens X */
	u16 x, y, z;

	x = FIELD_GET(BMM350_OTP_OFFSET_X_MASK, word_x_y);
	y = (FIELD_GET(BMM350_OTP_OFFSET_Y_MSB_MASK, word_x_y) << 8) +
	    FIELD_GET(BMM350_OTP_OFFSET_Y_LSB_MASK, word_y_z);
	z = (FIELD_GET(BMM350_OTP_OFFSET_Z_MSB_MASK, word_y_z) << 8) +
	    FIELD_GET(BMM350_OTP_OFFSET_Z_LSB_MASK, word_z_sx);

	comp->offset[0] = bmm350_q16_from_int(sign_extend32(x, 11));
	comp->offset[1] = bmm350_q16_from_int(sign_extend32(y, 11));
	comp->offset[2] = bmm350_q16_from_int(sign_extend32(z, 11));
}

static void bmm350_update_comp(struct bmm350_data *data, const u16 *otp)
{
	static const u8 tc_words[3] = {
		BMM350_OTP_WORD_TCO_TCS_X,
		BMM350_OTP_WORD_TCO_TCS_Y,
		BMM350_OTP_WORD_TCO_TCS_Z,
	};
	u16 word_temp = otp[BMM350_OTP_WORD_TEMP];
	u16 word_z_sx = otp[BMM350_OTP_WORD_OFFSET_Z_SX];
	u16 word_sens_y_z = otp[BMM350_OTP_WORD_SENS_Y_Z];
	u16 word_cross_xy_yx = otp[BMM350_OTP_WORD_CROSS_XY_YX];
	u16 word_cross_zx_zy = otp[BMM350_OTP_WORD_CROSS_ZX_ZY];

	u8 temp_off = FIELD_GET(BMM350_OTP_TEMP_OFFSET_MASK, word_temp);
	u8 temp_sens = FIELD_GET(BMM350_OTP_TEMP_SENS_MASK, word_temp);
	u8 sens_x = FIELD_GET(BMM350_OTP_SENS_X_MASK, word_z_sx);
	u8 sens_y = FIELD_GET(BMM350_OTP_SENS_Y_MASK, word_sens_y_z);
	u8 sens_z = FIELD_GET(BMM350_OTP_SENS_Z_MASK, word_sens_y_z);
	u8 cross_xy = FIELD_GET(BMM350_OTP_CROSS_XY_MASK, word_cross_xy_yx);
	u8 cross_yx = FIELD_GET(BMM350_OTP_CROSS_YX_MASK, word_cross_xy_yx);
	u8 cross_zx = FIELD_GET(BMM350_OTP_CROSS_ZX_MASK, word_cross_zx_zy);
	u8 cross_zy = FIELD_GET(BMM350_OTP_CROSS_ZY_MASK, word_cross_zx_zy);
	s32 t0_raw;
	s64 t0_offset;
	struct bmm350_comp *comp = &data->comp;

	bmm350_update_offsets(comp, otp);

	comp->t_off = bmm350_otp_coeff(temp_off, BMM350_Q16_RECIP_5);
	comp->t_sens = bmm350_otp_coeff(temp_sens, BMM350_Q16_RECIP_512);

	/* T0 = 23 degrees C + signed 16-bit OTP word / 512 */
	t0_raw = sign_extend32(otp[BMM350_OTP_WORD_T0], 15);
	t0_offset = bmm350_q16_mul(bmm350_q16_from_int(t0_raw), BMM350_Q16_RECIP_512);
	comp->t0 = bmm350_q16_from_int(BMM350_T0_BASE) + t0_offset;

	comp->sens[0] = bmm350_otp_coeff(sens_x, BMM350_Q16_RECIP_256);
	comp->sens[1] = bmm350_otp_coeff(sens_y, BMM350_Q16_RECIP_256);
	comp->sens[2] = bmm350_otp_coeff(sens_z, BMM350_Q16_RECIP_256);

	for (unsigned int i = 0; i < 3; i++) {
		u8 tco = FIELD_GET(BMM350_OTP_TCO_MASK, otp[tc_words[i]]);
		u8 tcs = FIELD_GET(BMM350_OTP_TCS_MASK, otp[tc_words[i]]);

		comp->tco[i] = bmm350_otp_coeff(tco, BMM350_Q16_RECIP_32);
		comp->tcs[i] = bmm350_otp_coeff(tcs, BMM350_Q16_RECIP_16384);
	}

	comp->cross[0] = bmm350_otp_coeff(cross_xy, BMM350_Q16_RECIP_800);
	comp->cross[1] = bmm350_otp_coeff(cross_yx, BMM350_Q16_RECIP_800);
	comp->cross[2] = bmm350_otp_coeff(cross_zx, BMM350_Q16_RECIP_800);
	comp->cross[3] = bmm350_otp_coeff(cross_zy, BMM350_Q16_RECIP_800);
}

static int bmm350_load_otp(struct bmm350_data *data)
{
	u16 otp[BMM350_OTP_DATA_LENGTH];
	int ret;

	for (unsigned int i = 0; i < BMM350_OTP_DATA_LENGTH; i++) {
		ret = bmm350_read_otp_word(data, i, &otp[i]);
		if (ret)
			return ret;
	}

	bmm350_update_comp(data, otp);

	/* The boot phase ends by writing PWR_OFF_OTP (datasheet, OTP chapter). */
	return regmap_write(data->regmap, BMM350_REG_OTP_CMD_REG,
			    BMM350_OTP_CMD_PWR_OFF_OTP);
}

/* Send a PMU command, wait, and check that the chip reports it back. */
static int bmm350_pmu_cmd(struct bmm350_data *data, unsigned int cmd,
			  unsigned int delay_us)
{
	unsigned int status;
	int ret;

	ret = regmap_write(data->regmap, BMM350_REG_PMU_CMD, cmd);
	if (ret)
		return ret;

	fsleep(delay_us);
	ret = regmap_read(data->regmap, BMM350_REG_PMU_CMD_STATUS_0, &status);
	if (ret)
		return ret;

	if (FIELD_GET(BMM350_PMU_STATUS_CMD_MASK, status) != cmd)
		return -EIO;

	return 0;
}

static int bmm350_set_suspend(struct bmm350_data *data)
{
	int ret;

	ret = regmap_write(data->regmap, BMM350_REG_PMU_CMD, BMM350_PMU_CMD_SUS);
	if (ret)
		return ret;

	fsleep(BMM350_SUSPEND_DELAY_US);
	return 0;
}

static int bmm350_set_normal(struct bmm350_data *data)
{
	unsigned int status;
	int ret;

	ret = regmap_write(data->regmap, BMM350_REG_PMU_CMD, BMM350_PMU_CMD_NM);
	if (ret)
		return ret;

	fsleep(BMM350_NORMAL_DELAY_US);
	ret = regmap_read(data->regmap, BMM350_REG_PMU_CMD_STATUS_0, &status);
	if (ret)
		return ret;

	if (!(status & BMM350_PMU_STATUS_NORMAL))
		return -EIO;

	return 0;
}

/* Bit reset, then flux-guide reset, from suspend mode. */
static int bmm350_magnetic_reset(struct bmm350_data *data)
{
	unsigned int status;
	int ret;

	ret = regmap_read(data->regmap, BMM350_REG_PMU_CMD_STATUS_0, &status);
	if (ret)
		return ret;

	if (status & BMM350_PMU_STATUS_NORMAL) {
		ret = bmm350_set_suspend(data);
		if (ret)
			return ret;
	}

	ret = bmm350_pmu_cmd(data, BMM350_PMU_CMD_BR, BMM350_BR_DELAY_US);
	if (ret)
		return ret;

	return bmm350_pmu_cmd(data, BMM350_PMU_CMD_FGR, BMM350_FGR_DELAY_US);
}

static int bmm350_soft_reset(struct bmm350_data *data)
{
	int ret;

	/* The vendor API waits 3 ms after POR before soft resetting. */
	fsleep(BMM350_POR_DELAY_US);

	/* A soft reset makes OTP accessible again after a previous probe. */
	ret = regmap_write(data->regmap, BMM350_REG_CMD, BMM350_CMD_SOFTRESET);
	if (ret)
		return ret;

	fsleep(BMM350_SOFTRESET_DELAY_US);

	return 0;
}

/* 100 Hz, two-sample averaging, and all three axes. */
static int bmm350_configure(struct bmm350_data *data)
{
	int ret;

	ret = regmap_write(data->regmap, BMM350_REG_PMU_CMD_AGGR_SET,
			   FIELD_PREP(BMM350_AVG_MASK, BMM350_AVG_2) |
			   FIELD_PREP(BMM350_ODR_MASK, bmm350_odrs[ODR_100HZ].reg));
	if (ret)
		return ret;

	return regmap_write(data->regmap, BMM350_REG_PMU_CMD_AXIS_EN,
			    BMM350_AXIS_EN_ALL);
}

static int bmm350_init(struct bmm350_data *data)
{
	int ret;

	ret = bmm350_soft_reset(data);
	if (ret)
		return ret;

	ret = bmm350_load_otp(data);
	if (ret)
		return ret;

	ret = bmm350_magnetic_reset(data);
	if (ret)
		return ret;

	ret = bmm350_configure(data);
	if (ret)
		return ret;

	return bmm350_set_normal(data);
}

/* Raw sample to Q16 (uT or degrees C); the factors are stored x4. */
static s64 bmm350_raw_to_q16(s32 raw, s64 factor)
{
	return bmm350_q16_mul(bmm350_q16_from_int(raw), factor) >> 2;
}

/* Temperature in degrees C, Q16. */
static s64 bmm350_comp_temp(const struct bmm350_comp *comp, s32 raw)
{
	s64 temp = bmm350_raw_to_q16(raw, BMM350_Q16_TEMP_X4) - BMM350_Q16_TEMP_BIAS;

	return bmm350_q16_mul(BMM350_Q16_ONE + comp->t_sens, temp) + comp->t_off;
}

/*
 * Sensitivity, offset and temperature compensation of one axis:
 *   out = (in * (1 + sens) + offset + tco * dT) / (1 + tcs * dT)
 * where dT is the temperature minus T0. All values are Q16 uT.
 */
static int bmm350_comp_axis(const struct bmm350_comp *comp, int axis,
			    s64 in, s64 temp, s64 *out)
{
	s64 delta_t = temp - comp->t0;
	s64 val, denominator;

	val = bmm350_q16_mul(in, BMM350_Q16_ONE + comp->sens[axis]) +
	      comp->offset[axis];
	val += bmm350_q16_mul(comp->tco[axis], delta_t);
	denominator = BMM350_Q16_ONE + bmm350_q16_mul(comp->tcs[axis], delta_t);

	return bmm350_q16_div(val, denominator, out);
}

/*
 * Remove the coupling between the axes (c = comp->cross, in the order X<-Y,
 * Y<-X, Z<-X, Z<-Y), with d = 1 - c[1] * c[0]:
 *   x = (in[0] - c[0] * in[1]) / d
 *   y = (in[1] - c[1] * in[0]) / d
 *   z = (in[0] * (c[1] * c[3] - c[2]) - in[1] * (c[3] - c[0] * c[2])) / d + in[2]
 */
static int bmm350_comp_cross(const struct bmm350_comp *comp, const s64 in[3],
			     s64 out[3])
{
	const s64 *c = comp->cross;
	s64 denominator, numerator;
	int ret;

	denominator = BMM350_Q16_ONE - bmm350_q16_mul(c[1], c[0]);

	ret = bmm350_q16_div(in[0] - bmm350_q16_mul(c[0], in[1]),
			     denominator, &out[0]);
	if (ret)
		return ret;
	ret = bmm350_q16_div(in[1] - bmm350_q16_mul(c[1], in[0]),
			     denominator, &out[1]);
	if (ret)
		return ret;

	numerator = bmm350_q16_mul(in[0], bmm350_q16_mul(c[1], c[3]) - c[2]) -
		    bmm350_q16_mul(in[1], c[3] - bmm350_q16_mul(c[0], c[2]));
	ret = bmm350_q16_div(numerator, denominator, &out[2]);
	if (ret)
		return ret;
	out[2] += in[2];

	return 0;
}

/* Three little-endian signed 24-bit values each for X, Y, Z and temperature. */
/* Q16 uT to integer nT. */
static int bmm350_to_nanotesla(const s64 xyz[3], s32 values[3])
{
	for (unsigned int i = 0; i < 3; i++) {
		s64 nanotesla = div64_s64(xyz[i] * BMM350_UT_TO_NT, BMM350_Q16_ONE);

		if (nanotesla > S32_MAX || nanotesla < S32_MIN)
			return -ERANGE;
		values[i] = nanotesla;
	}

	return 0;
}

/* Read one compensated X, Y, Z sample in nT. */
static int bmm350_read_xyz(struct bmm350_data *data, s32 values[3])
{
	static const s64 factor[3] = {
		BMM350_Q16_XY_X4, BMM350_Q16_XY_X4, BMM350_Q16_Z_X4,
	};
	const struct bmm350_comp *comp = &data->comp;
	u8 buf[BMM350_MAX_DATA_LEN];
	s64 axis[3], xyz[3], temp;
	s32 raw[4];
	int ret;

	ret = regmap_bulk_read(data->regmap, BMM350_REG_MAG_X_XLSB, buf, sizeof(buf));
	if (ret)
		return ret;

	/* Four signed 24-bit little-endian values: X, Y, Z and temperature. */
	for (unsigned int i = 0; i < 4; i++)
		raw[i] = sign_extend32(get_unaligned_le24(&buf[i * 3]), 23);

	temp = bmm350_comp_temp(comp, raw[3]);
	for (unsigned int i = 0; i < 3; i++) {
		ret = bmm350_comp_axis(comp, i,
				       bmm350_raw_to_q16(raw[i], factor[i]),
				       temp, &axis[i]);
		if (ret)
			return ret;
	}

	ret = bmm350_comp_cross(comp, axis, xyz);
	if (ret)
		return ret;

	return bmm350_to_nanotesla(xyz, values);
}

static int bmm350_read_config(struct bmm350_data *data, u8 *odr, u8 *avg)
{
	unsigned int reg;
	int ret;

	ret = regmap_read(data->regmap, BMM350_REG_PMU_CMD_AGGR_SET, &reg);
	if (ret)
		return ret;

	*odr = FIELD_GET(BMM350_ODR_MASK, reg);
	*avg = FIELD_GET(BMM350_AVG_MASK, reg);

	return 0;
}

static int bmm350_read_odr(struct bmm350_data *data, int *val, int *val2)
{
	u8 odr, avg;
	int ret;

	guard(mutex)(&data->lock);

	ret = bmm350_read_config(data, &odr, &avg);
	if (ret)
		return ret;

	for (unsigned int i = 0; i < ARRAY_SIZE(bmm350_odrs); i++) {
		if (bmm350_odrs[i].reg == odr) {
			*val = bmm350_odrs[i].val;
			*val2 = bmm350_odrs[i].val2;
			return 0;
		}
	}

	return -EIO;
}

static int bmm350_read_raw(struct iio_dev *indio_dev,
			   const struct iio_chan_spec *chan, int *val,
			   int *val2, long mask)
{
	struct bmm350_data *data = iio_priv(indio_dev);
	int ret;

	switch (mask) {
	case IIO_CHAN_INFO_RAW: {
		s32 values[3];

		guard(mutex)(&data->lock);

		ret = bmm350_read_xyz(data, values);
		if (ret)
			return ret;

		*val = values[chan->address];

		return IIO_VAL_INT;
	}
	case IIO_CHAN_INFO_SCALE:
		/* Raw values are nT; the IIO ABI scales them to gauss. */
		*val = 0;
		*val2 = 10;
		return IIO_VAL_INT_PLUS_MICRO;
	case IIO_CHAN_INFO_SAMP_FREQ:
		ret = bmm350_read_odr(data, val, val2);
		if (ret)
			return ret;

		return IIO_VAL_INT_PLUS_MICRO;
	case IIO_CHAN_INFO_OVERSAMPLING_RATIO: {
		u8 odr, avg;

		guard(mutex)(&data->lock);

		ret = bmm350_read_config(data, &odr, &avg);
		if (ret)
			return ret;

		*val = 1 << avg;

		return IIO_VAL_INT;
	}
	default:
		return -EINVAL;
	}
}

#define BMM350_CHANNEL(_axis) { \
	.type = IIO_MAGN, \
	.modified = 1, \
	.channel2 = IIO_MOD_##_axis, \
	.address = BMM350_AXIS_##_axis, \
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW), \
	.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SAMP_FREQ) | \
				    BIT(IIO_CHAN_INFO_SCALE) | \
				    BIT(IIO_CHAN_INFO_OVERSAMPLING_RATIO), \
}

enum bmm350_axis {
	BMM350_AXIS_X,
	BMM350_AXIS_Y,
	BMM350_AXIS_Z,
};

static const struct iio_chan_spec bmm350_channels[] = {
	BMM350_CHANNEL(X),
	BMM350_CHANNEL(Y),
	BMM350_CHANNEL(Z),
};

static const struct iio_info bmm350_info = {
	.read_raw = bmm350_read_raw,
};

static void bmm350_suspend_action(void *data)
{
	struct bmm350_data *d = data;

	guard(mutex)(&d->lock);

	bmm350_set_suspend(d);
}

static int bmm350_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct bmm350_data *data;
	struct iio_dev *indio_dev;
	int ret;

	indio_dev = devm_iio_device_alloc(dev, sizeof(*data));
	if (!indio_dev)
		return -ENOMEM;

	data = iio_priv(indio_dev);
	data->client = client;
	ret = devm_mutex_init(dev, &data->lock);
	if (ret)
		return ret;

	data->regmap = devm_regmap_init(dev, &bmm350_regmap_bus, data,
					&bmm350_regmap_config);
	if (IS_ERR(data->regmap))
		return dev_err_probe(dev, PTR_ERR(data->regmap),
				     "Failed to initialize regmap\n");

	ret = devm_regulator_bulk_get_enable(dev, ARRAY_SIZE(bmm350_supplies),
					     bmm350_supplies);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to enable supplies\n");

	ret = bmm350_init(data);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to initialize device\n");

	ret = devm_add_action_or_reset(dev, bmm350_suspend_action, data);
	if (ret)
		return ret;

	dev_set_drvdata(dev, indio_dev);

	indio_dev->info = &bmm350_info;
	indio_dev->name = "bmm350";
	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->channels = bmm350_channels;
	indio_dev->num_channels = ARRAY_SIZE(bmm350_channels);

	return devm_iio_device_register(dev, indio_dev);
}

static int bmm350_suspend(struct device *dev)
{
	struct iio_dev *indio_dev = dev_get_drvdata(dev);
	struct bmm350_data *data = iio_priv(indio_dev);

	guard(mutex)(&data->lock);

	return bmm350_set_suspend(data);
}

static int bmm350_resume(struct device *dev)
{
	struct iio_dev *indio_dev = dev_get_drvdata(dev);
	struct bmm350_data *data = iio_priv(indio_dev);

	guard(mutex)(&data->lock);

	return bmm350_set_normal(data);
}

static DEFINE_SIMPLE_DEV_PM_OPS(bmm350_pm_ops, bmm350_suspend, bmm350_resume);

static const struct i2c_device_id bmm350_id[] = {
	{ .name = "bmm350" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, bmm350_id);

static const struct of_device_id bmm350_of_match[] = {
	{ .compatible = "bosch,bmm350" },
	{ }
};
MODULE_DEVICE_TABLE(of, bmm350_of_match);

static struct i2c_driver bmm350_driver = {
	.driver = {
		.name = "bmm350",
		.of_match_table = bmm350_of_match,
		.pm = pm_sleep_ptr(&bmm350_pm_ops),
	},
	.probe = bmm350_probe,
	.id_table = bmm350_id,
};
module_i2c_driver(bmm350_driver);

MODULE_AUTHOR("Jakkapong Saksrisuwan <me@jakkapong.dev>");
MODULE_DESCRIPTION("Bosch BMM350 magnetometer driver");
MODULE_LICENSE("Dual BSD/GPL");
