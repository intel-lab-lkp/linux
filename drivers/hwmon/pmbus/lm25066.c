// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Hardware monitoring driver for LM25056 / LM25066 / LM5064 / LM5066 /
 * LM5066H1 / LM5066H2
 *
 * Copyright (c) 2011 Ericsson AB.
 * Copyright (c) 2013 Guenter Roeck
 */

#include <linux/bitfield.h>
#include <linux/bitops.h>
#include <linux/debugfs.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/init.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/slab.h>
#include <linux/i2c.h>
#include <linux/log2.h>
#include <linux/math.h>
#include <linux/of.h>
#include "pmbus.h"

enum chips { lm25056, lm25066, lm5064, lm5066, lm5066i, lm5066h };

#define LM25066_READ_VAUX		0xd0
#define LM25066_MFR_READ_IIN		0xd1
#define LM25066_MFR_READ_PIN		0xd2
#define LM25066_MFR_IIN_OC_WARN_LIMIT	0xd3
#define LM25066_MFR_PIN_OP_WARN_LIMIT	0xd4
#define LM25066_READ_PIN_PEAK		0xd5
#define LM25066_CLEAR_PIN_PEAK		0xd6
#define LM25066_DEVICE_SETUP		0xd9
#define LM25066_READ_AVG_VIN		0xdc
#define LM25066_SAMPLES_FOR_AVG		0xdb
#define LM25066_READ_AVG_VOUT		0xdd
#define LM25066_READ_AVG_IIN		0xde
#define LM25066_READ_AVG_PIN		0xdf

#define LM25066_DEV_SETUP_CL		BIT(4)	/* Current limit */
#define LM25066_DEV_SETUP_CL_CFG	BIT(2)	/* Current limit configuration */

#define LM25066_SAMPLES_FOR_AVG_MAX	4096

/* LM25056 only */

#define LM25056_VAUX_OV_WARN_LIMIT	0xe3
#define LM25056_VAUX_UV_WARN_LIMIT	0xe4

#define LM25056_MFR_STS_VAUX_OV_WARN	BIT(1)
#define LM25056_MFR_STS_VAUX_UV_WARN	BIT(0)

/* LM5066Hx only */

#define LM5066H_RESTORE_FACTORY_DEFAULTS	0x12
#define LM5066H_STORE_USER_ALL		0x15
#define LM5066H_RESTORE_USER_ALL	0x16
#define LM5066H_READ_VIN_MIN		0xa0
#define LM5066H_READ_VIN_PEAK		0xa1
#define LM5066H_READ_IIN_PEAK		0xa2
#define LM5066H_READ_PIN_PEAK		0xa3
#define LM5066H_READ_VOUT_MIN		0xa4
#define LM5066H_USER_DATA		0xbc
#define LM5066H_READ_TEMP_AVG		0xc7
#define LM5066H_READ_TEMP_PEAK		0xc8
#define LM5066H_POWER_CYCLE		0xca
#define LM5066H_DEVICE_SETUP1		0xcc
#define LM5066H_DEVICE_SETUP4		0xcd
#define LM5066H_DEVICE_SETUP5		0xce
#define LM5066H_GATE_MASK		0xd7
#define LM5066H_ALERT_MASK		0xd8
#define LM5066H_READ_VAUX_AVG		0xd9
#define LM5066H_BB_CLEAR		0xe0
#define LM5066H_DIAGNOSTIC_WORD		0xe1
#define LM5066H_BB_ERASE		0xe3
#define LM5066H_BB_CONFIG		0xe4
#define LM5066H_OC_BLANKING_TIMERS	0xe5
#define LM5066H_DELAY_CONFIG		0xe7
#define LM5066H_WD_PLB_TIMER		0xe8
#define LM5066H_PK_MIN_AVG		0xe9
#define LM5066H_P2T_TIMER		0xea
#define LM5066H_FETCH_BB_EEPROM		0xeb
#define LM5066H_READ_BB_RAM		0xec
#define LM5066H_ADC_CONFIG_1		0xed
#define LM5066H_ADC_CONFIG_2		0xee
#define LM5066H_DEVICE_SETUP2		0xef
#define LM5066H_DEVICE_SETUP3		0xf0
#define LM5066H_IIN_OFFSET_CAL		0xf2
#define LM5066H_STATUS_MFR_SPECIFIC_2	0xf3
#define LM5066H_READ_BB_EEPROM		0xf4
#define LM5066H_BB_TIMER		0xf6
#define LM5066H_PMBUS_ADDR		0xf7

/*
 * DEVICE_SETUP1 uses the same current limit setting and current limit
 * configuration bits as LM25066_DEVICE_SETUP, DEVICE_SETUP2 extends the
 * setting from two to eight thresholds.
 */
#define LM5066H_DEV_SETUP2_CL		GENMASK(5, 3)

#define LM5066H_ADC_CONFIG_2_FSR_2X	BIT(6)

#define LM5066H_PK_MIN_AVG_RESET_PEAK	BIT(7)
#define LM5066H_PK_MIN_AVG_RESET_AVG	BIT(6)
#define LM5066H_PK_MIN_AVG_RESET_MIN	BIT(5)

/* Current limit thresholds, in the order of the DEVICE_SETUP2 encoding */
enum lm5066h_cl {
	LM5066H_CL_10MV,
	LM5066H_CL_12MV5,
	LM5066H_CL_15MV,
	LM5066H_CL_17MV5,
	LM5066H_CL_20MV,
	LM5066H_CL_22MV5,
	LM5066H_CL_25MV,
	LM5066H_CL_50MV,
	LM5066H_CL_COUNT
};

static const u32 lm5066h_cl_microvolt[LM5066H_CL_COUNT] = {
	[LM5066H_CL_10MV]  = 10000,
	[LM5066H_CL_12MV5] = 12500,
	[LM5066H_CL_15MV]  = 15000,
	[LM5066H_CL_17MV5] = 17500,
	[LM5066H_CL_20MV]  = 20000,
	[LM5066H_CL_22MV5] = 22500,
	[LM5066H_CL_25MV]  = 25000,
	[LM5066H_CL_50MV]  = 50000,
};

struct __coeff {
	short m, b, R;
};

/*
 * Alternate coefficient slots, selected by bit 4 of DEVICE_SETUP. The _L
 * suffix is historical and does not stand for a low range, see the comment
 * on lm25066_alt_coeff().
 */
#define PSC_CURRENT_IN_L	(PSC_NUM_CLASSES)
#define PSC_POWER_L		(PSC_NUM_CLASSES + 1)
#define PSC_VAUX		(PSC_NUM_CLASSES + 2)

static const struct __coeff lm25066_coeff[][PSC_NUM_CLASSES + 3] = {
	[lm25056] = {
		[PSC_VOLTAGE_IN] = {
			.m = 16296,
			.b = 1343,
			.R = -2,
		},
		[PSC_CURRENT_IN] = {
			.m = 13797,
			.b = -1833,
			.R = -2,
		},
		[PSC_CURRENT_IN_L] = {
			.m = 6726,
			.b = -537,
			.R = -2,
		},
		[PSC_POWER] = {
			.m = 5501,
			.b = -2908,
			.R = -3,
		},
		[PSC_POWER_L] = {
			.m = 26882,
			.b = -5646,
			.R = -4,
		},
		[PSC_TEMPERATURE] = {
			.m = 1580,
			.b = -14500,
			.R = -2,
		},
		[PSC_VAUX] = {
			.m = 3416,
			.b = -4,
		},
	},
	[lm25066] = {
		[PSC_VOLTAGE_IN] = {
			.m = 22070,
			.b = -1800,
			.R = -2,
		},
		[PSC_VOLTAGE_OUT] = {
			.m = 22070,
			.b = -1800,
			.R = -2,
		},
		[PSC_CURRENT_IN] = {
			.m = 13661,
			.b = -5200,
			.R = -2,
		},
		[PSC_CURRENT_IN_L] = {
			.m = 6854,
			.b = -3100,
			.R = -2,
		},
		[PSC_POWER] = {
			.m = 736,
			.b = -3300,
			.R = -2,
		},
		[PSC_POWER_L] = {
			.m = 369,
			.b = -1900,
			.R = -2,
		},
		[PSC_TEMPERATURE] = {
			.m = 16,
		},
		[PSC_VAUX] = {
			.m = 3546,
			.b = -3,
		},
	},
	[lm5064] = {
		[PSC_VOLTAGE_IN] = {
			.m = 4611,
			.b = -642,
			.R = -2,
		},
		[PSC_VOLTAGE_OUT] = {
			.m = 4621,
			.b = 423,
			.R = -2,
		},
		[PSC_CURRENT_IN] = {
			.m = 5456,
			.b = 2118,
			.R = -2,
		},
		[PSC_CURRENT_IN_L] = {
			.m = 10742,
			.b = 1552,
			.R = -2,
		},
		[PSC_POWER] = {
			.m = 612,
			.b = 11202,
			.R = -3,
		},
		[PSC_POWER_L] = {
			.m = 1204,
			.b = 8524,
			.R = -3,
		},
		[PSC_TEMPERATURE] = {
			.m = 16,
		},
		[PSC_VAUX] = {
			.m = 13808,
			.R = -1,
		},
	},
	[lm5066] = {
		[PSC_VOLTAGE_IN] = {
			.m = 4587,
			.b = -1200,
			.R = -2,
		},
		[PSC_VOLTAGE_OUT] = {
			.m = 4587,
			.b = -2400,
			.R = -2,
		},
		[PSC_CURRENT_IN] = {
			.m = 5405,
			.b = -600,
			.R = -2,
		},
		[PSC_CURRENT_IN_L] = {
			.m = 10753,
			.b = -1200,
			.R = -2,
		},
		[PSC_POWER] = {
			.m = 605,
			.b = -8000,
			.R = -3,
		},
		[PSC_POWER_L] = {
			.m = 1204,
			.b = -6000,
			.R = -3,
		},
		[PSC_TEMPERATURE] = {
			.m = 16,
		},
		[PSC_VAUX] = {
			.m = 13793,
			.R = -1,
		},
	},
	[lm5066i] = {
		[PSC_VOLTAGE_IN] = {
			.m = 4617,
			.b = -140,
			.R = -2,
		},
		[PSC_VOLTAGE_OUT] = {
			.m = 4602,
			.b = 500,
			.R = -2,
		},
		[PSC_CURRENT_IN] = {
			.m = 7645,
			.b = 100,
			.R = -2,
		},
		[PSC_CURRENT_IN_L] = {
			.m = 15076,
			.b = -504,
			.R = -2,
		},
		[PSC_POWER] = {
			.m = 861,
			.b = -965,
			.R = -3,
		},
		[PSC_POWER_L] = {
			.m = 1701,
			.b = -4000,
			.R = -3,
		},
		[PSC_TEMPERATURE] = {
			.m = 16,
		},
		[PSC_VAUX] = {
			.m = 13774,
			.b = 73,
			.R = -1,
		},
	},
	/*
	 * The current and power coefficients of the LM5066Hx depend on the
	 * current limit threshold and on the ADC full scale range, see
	 * the lm5066h_*_coeff tables below.
	 */
	[lm5066h] = {
		[PSC_VOLTAGE_IN] = {
			.m = 4596,
			.b = 255,
			.R = -2,
		},
		[PSC_VOLTAGE_OUT] = {
			.m = 4596,
			.b = 455,
			.R = -2,
		},
		/*
		 * The datasheet is ambiguous about the temperature offset:
		 * the conversion coefficient table gives -264.37 degrees C
		 * for a raw value of 0, the register descriptions give
		 * -256 degrees C. Follow the coefficient table, which is
		 * the one the datasheet tells to use.
		 */
		[PSC_TEMPERATURE] = {
			.m = 100,
			.b = 26437,
			.R = -2,
		},
		[PSC_VAUX] = {
			.m = 13788,
			.b = 23,
			.R = -1,
		},
	},
};

/*
 * Current and power conversion coefficients of the LM5066Hx, rounded to the
 * nearest integer from the datasheet values, which are normalized for a 1mOhm
 * sense resistor. READ_POUT shares its coefficients with READ_PIN.
 *
 * The datasheet lists slightly different offsets for the averaging registers
 * READ_VIN_AVG, READ_VOUT_AVG, READ_IIN_AVG and READ_PIN_AVG. Their slope and
 * exponent are the same, so the difference is a constant offset of at most
 * 0.85 counts of the 12 bit register, which is below the non-linearity of the
 * ADC itself. The averages are therefore reported with the coefficients of
 * the corresponding instantaneous register, and no second set is kept.
 */
/* Input current, indexed by ADC full scale range and current limit */
static const struct __coeff lm5066h_iin_coeff[2][LM5066H_CL_COUNT] = {
	/* ADC full scale range = 1 x VCL */
	{
		[LM5066H_CL_10MV]  = { .m =  3792, .b =   10, .R = -1 },
		[LM5066H_CL_12MV5] = { .m = 30333, .b =  396, .R = -2 },
		[LM5066H_CL_15MV]  = { .m = 25278, .b = -209, .R = -2 },
		[LM5066H_CL_17MV5] = { .m = 21667, .b =    4, .R = -2 },
		[LM5066H_CL_20MV]  = { .m = 18958, .b = -246, .R = -2 },
		[LM5066H_CL_22MV5] = { .m = 16852, .b =  -55, .R = -2 },
		[LM5066H_CL_25MV]  = { .m = 15167, .b =   64, .R = -2 },
		[LM5066H_CL_50MV]  = { .m =  7583, .b =  237, .R = -2 },
	},
	/* ADC full scale range = 2 x VCL */
	{
		[LM5066H_CL_10MV]  = { .m = 18958, .b =  461, .R = -2 },
		[LM5066H_CL_12MV5] = { .m = 15167, .b =  622, .R = -2 },
		[LM5066H_CL_15MV]  = { .m = 12639, .b =  121, .R = -2 },
		[LM5066H_CL_17MV5] = { .m = 10833, .b =  251, .R = -2 },
		[LM5066H_CL_20MV]  = { .m =  9479, .b =   58, .R = -2 },
		[LM5066H_CL_22MV5] = { .m =  8426, .b =  194, .R = -2 },
		[LM5066H_CL_25MV]  = { .m =  7583, .b =  282, .R = -2 },
		[LM5066H_CL_50MV]  = { .m =  3792, .b =  415, .R = -2 },
	},
};

/* Output current, indexed by ADC full scale range and current limit */
static const struct __coeff lm5066h_iout_coeff[2][LM5066H_CL_COUNT] = {
	/* ADC full scale range = 1 x VCL */
	{
		[LM5066H_CL_10MV]  = { .m =  3792, .b =   19, .R = -1 },
		[LM5066H_CL_12MV5] = { .m = 30333, .b =  442, .R = -2 },
		[LM5066H_CL_15MV]  = { .m = 25278, .b = -150, .R = -2 },
		[LM5066H_CL_17MV5] = { .m = 21667, .b =   28, .R = -2 },
		[LM5066H_CL_20MV]  = { .m = 18958, .b = -240, .R = -2 },
		[LM5066H_CL_22MV5] = { .m = 16852, .b =  -51, .R = -2 },
		[LM5066H_CL_25MV]  = { .m = 15167, .b =   58, .R = -2 },
		[LM5066H_CL_50MV]  = { .m =  7583, .b =  221, .R = -2 },
	},
	/* ADC full scale range = 2 x VCL */
	{
		[LM5066H_CL_10MV]  = { .m = 18958, .b =  458, .R = -2 },
		[LM5066H_CL_12MV5] = { .m = 15167, .b =  614, .R = -2 },
		[LM5066H_CL_15MV]  = { .m = 12639, .b =  104, .R = -2 },
		[LM5066H_CL_17MV5] = { .m = 10833, .b =  260, .R = -2 },
		[LM5066H_CL_20MV]  = { .m =  9479, .b =   53, .R = -2 },
		[LM5066H_CL_22MV5] = { .m =  8426, .b =  178, .R = -2 },
		[LM5066H_CL_25MV]  = { .m =  7583, .b =  334, .R = -2 },
		[LM5066H_CL_50MV]  = { .m =  3792, .b =  402, .R = -2 },
	},
};

/* Input and output power, indexed by ADC full scale range and current limit */
static const struct __coeff lm5066h_pin_coeff[2][LM5066H_CL_COUNT] = {
	/* ADC full scale range = 1 x VCL */
	{
		[LM5066H_CL_10MV]  = { .m =  4256, .b = 6690, .R = -3 },
		[LM5066H_CL_12MV5] = { .m =  3404, .b = 8003, .R = -3 },
		[LM5066H_CL_15MV]  = { .m = 28370, .b = 4699, .R = -4 },
		[LM5066H_CL_17MV5] = { .m = 24317, .b = 5764, .R = -4 },
		[LM5066H_CL_20MV]  = { .m = 21278, .b = 4422, .R = -4 },
		[LM5066H_CL_22MV5] = { .m = 18913, .b = 5378, .R = -4 },
		[LM5066H_CL_25MV]  = { .m = 17022, .b = 6005, .R = -4 },
		[LM5066H_CL_50MV]  = { .m =  8511, .b = 6868, .R = -4 },
	},
	/* ADC full scale range = 2 x VCL */
	{
		[LM5066H_CL_10MV]  = { .m = 22980, .b = 6692, .R = -4 },
		[LM5066H_CL_12MV5] = { .m = 18384, .b = 7998, .R = -4 },
		[LM5066H_CL_15MV]  = { .m = 15320, .b = 4711, .R = -4 },
		[LM5066H_CL_17MV5] = { .m = 13131, .b = 5779, .R = -4 },
		[LM5066H_CL_20MV]  = { .m = 11490, .b = 4418, .R = -4 },
		[LM5066H_CL_22MV5] = { .m = 10213, .b = 5387, .R = -4 },
		[LM5066H_CL_25MV]  = { .m =  9192, .b = 6026, .R = -4 },
		[LM5066H_CL_50MV]  = { .m =  4596, .b = 6871, .R = -4 },
	},
};

struct lm25066_data {
	int id;
	u16 rlimit;			/* Maximum register value */
	struct pmbus_driver_info info;
};

#define to_lm25066_data(x)  container_of(x, struct lm25066_data, info)

/*
 * The VAUX input is reported through the vmon channel, but the PMBus core
 * converts that channel with the VIN coefficients. Translate a raw VAUX
 * value into the raw VIN value representing the same voltage:
 *
 *	voltage = (vaux * 10^-Rx - bx) / mx
 *	vin     = (voltage * mi + bi) * 10^Ri
 *
 * with (mx, bx, Rx) the VAUX and (mi, bi, Ri) the VIN coefficients. Both
 * exponents are negative or zero, and both results are unsigned, so a
 * negative intermediate result simply saturates at zero.
 */
static int lm25066_vaux_to_vin(const struct __coeff *coeff, int word)
{
	const struct __coeff *vaux = &coeff[PSC_VAUX];
	const struct __coeff *vin = &coeff[PSC_VOLTAGE_IN];
	s64 vaux_scale = int_pow(10, -vaux->R);
	s64 vin_scale = int_pow(10, -vin->R);
	s64 num, den;

	num = (s64)vin->m * ((s64)word * vaux_scale - vaux->b) +
	      (s64)vin->b * vaux->m;
	den = (s64)vaux->m * vin_scale;

	if (num <= 0)
		return 0;

	return DIV_ROUND_CLOSEST_ULL(num, den);
}

/* Translate a raw VIN value into the raw VAUX value for the same voltage */
static int lm25066_vin_to_vaux(const struct __coeff *coeff, int word)
{
	const struct __coeff *vaux = &coeff[PSC_VAUX];
	const struct __coeff *vin = &coeff[PSC_VOLTAGE_IN];
	s64 vaux_scale = int_pow(10, -vaux->R);
	s64 vin_scale = int_pow(10, -vin->R);
	s64 num, den;

	num = (s64)vaux->m * ((s64)word * vin_scale - vin->b) +
	      (s64)vaux->b * vin->m;
	den = (s64)vin->m * vaux_scale;

	if (num <= 0)
		return 0;

	return DIV_ROUND_CLOSEST_ULL(num, den);
}

static int lm25066_read_word_data(struct i2c_client *client, int page,
				  int phase, int reg)
{
	const struct pmbus_driver_info *info = pmbus_get_driver_info(client);
	const struct lm25066_data *data = to_lm25066_data(info);
	int ret;

	switch (reg) {
	case PMBUS_VIRT_READ_VMON:
		ret = pmbus_read_word_data(client, 0, 0xff, LM25066_READ_VAUX);
		if (ret < 0)
			break;
		/* Adjust returned value to match VIN coefficients */
		ret = lm25066_vaux_to_vin(&lm25066_coeff[data->id][0], ret);
		break;
	case PMBUS_READ_IIN:
		ret = pmbus_read_word_data(client, 0, 0xff,
					   LM25066_MFR_READ_IIN);
		break;
	case PMBUS_READ_PIN:
		ret = pmbus_read_word_data(client, 0, 0xff,
					   LM25066_MFR_READ_PIN);
		break;
	case PMBUS_IIN_OC_WARN_LIMIT:
		ret = pmbus_read_word_data(client, 0, 0xff,
					   LM25066_MFR_IIN_OC_WARN_LIMIT);
		break;
	case PMBUS_PIN_OP_WARN_LIMIT:
		ret = pmbus_read_word_data(client, 0, 0xff,
					   LM25066_MFR_PIN_OP_WARN_LIMIT);
		break;
	case PMBUS_VIRT_READ_VIN_AVG:
		ret = pmbus_read_word_data(client, 0, 0xff,
					   LM25066_READ_AVG_VIN);
		break;
	case PMBUS_VIRT_READ_VOUT_AVG:
		ret = pmbus_read_word_data(client, 0, 0xff,
					   LM25066_READ_AVG_VOUT);
		break;
	case PMBUS_VIRT_READ_IIN_AVG:
		ret = pmbus_read_word_data(client, 0, 0xff,
					   LM25066_READ_AVG_IIN);
		break;
	case PMBUS_VIRT_READ_PIN_AVG:
		ret = pmbus_read_word_data(client, 0, 0xff,
					   LM25066_READ_AVG_PIN);
		break;
	case PMBUS_VIRT_READ_PIN_MAX:
		ret = pmbus_read_word_data(client, 0, 0xff,
					   LM25066_READ_PIN_PEAK);
		break;
	case PMBUS_VIRT_RESET_PIN_HISTORY:
		ret = 0;
		break;
	case PMBUS_VIRT_SAMPLES:
		ret = pmbus_read_byte_data(client, 0, LM25066_SAMPLES_FOR_AVG);
		if (ret < 0)
			break;
		ret = 1 << ret;
		break;
	default:
		ret = -ENODATA;
		break;
	}
	return ret;
}

static int lm25056_read_word_data(struct i2c_client *client, int page,
				  int phase, int reg)
{
	const struct __coeff *coeff = &lm25066_coeff[lm25056][0];
	int ret;

	switch (reg) {
	case PMBUS_VIRT_VMON_UV_WARN_LIMIT:
		ret = pmbus_read_word_data(client, 0, 0xff,
					   LM25056_VAUX_UV_WARN_LIMIT);
		if (ret < 0)
			break;
		/* Adjust returned value to match VIN coefficients */
		ret = lm25066_vaux_to_vin(coeff, ret);
		break;
	case PMBUS_VIRT_VMON_OV_WARN_LIMIT:
		ret = pmbus_read_word_data(client, 0, 0xff,
					   LM25056_VAUX_OV_WARN_LIMIT);
		if (ret < 0)
			break;
		/* Adjust returned value to match VIN coefficients */
		ret = lm25066_vaux_to_vin(coeff, ret);
		break;
	default:
		ret = lm25066_read_word_data(client, page, phase, reg);
		break;
	}
	return ret;
}

static int lm25056_read_byte_data(struct i2c_client *client, int page, int reg)
{
	int ret, s;

	switch (reg) {
	case PMBUS_VIRT_STATUS_VMON:
		ret = pmbus_read_byte_data(client, 0,
					   PMBUS_STATUS_MFR_SPECIFIC);
		if (ret < 0)
			break;
		s = 0;
		if (ret & LM25056_MFR_STS_VAUX_UV_WARN)
			s |= PB_VOLTAGE_UV_WARNING;
		if (ret & LM25056_MFR_STS_VAUX_OV_WARN)
			s |= PB_VOLTAGE_OV_WARNING;
		ret = s;
		break;
	default:
		ret = -ENODATA;
		break;
	}
	return ret;
}

static int lm25066_write_word_data(struct i2c_client *client, int page, int reg,
				   u16 word)
{
	const struct pmbus_driver_info *info = pmbus_get_driver_info(client);
	const struct lm25066_data *data = to_lm25066_data(info);
	int ret;

	switch (reg) {
	case PMBUS_POUT_OP_FAULT_LIMIT:
	case PMBUS_POUT_OP_WARN_LIMIT:
	case PMBUS_VOUT_UV_WARN_LIMIT:
	case PMBUS_OT_FAULT_LIMIT:
	case PMBUS_OT_WARN_LIMIT:
	case PMBUS_IIN_OC_FAULT_LIMIT:
	case PMBUS_VIN_UV_WARN_LIMIT:
	case PMBUS_VIN_UV_FAULT_LIMIT:
	case PMBUS_VIN_OV_FAULT_LIMIT:
	case PMBUS_VIN_OV_WARN_LIMIT:
		word = ((s16)word < 0) ? 0 : clamp_val(word, 0, data->rlimit);
		ret = pmbus_write_word_data(client, 0, reg, word);
		break;
	case PMBUS_IIN_OC_WARN_LIMIT:
		word = ((s16)word < 0) ? 0 : clamp_val(word, 0, data->rlimit);
		ret = pmbus_write_word_data(client, 0,
					    LM25066_MFR_IIN_OC_WARN_LIMIT,
					    word);
		break;
	case PMBUS_PIN_OP_WARN_LIMIT:
		word = ((s16)word < 0) ? 0 : clamp_val(word, 0, data->rlimit);
		ret = pmbus_write_word_data(client, 0,
					    LM25066_MFR_PIN_OP_WARN_LIMIT,
					    word);
		break;
	case PMBUS_VIRT_VMON_UV_WARN_LIMIT:
		/* Adjust from VIN coefficients (for LM25056) */
		word = ((s16)word < 0) ? 0 :
			lm25066_vin_to_vaux(&lm25066_coeff[data->id][0], word);
		word = clamp_val(word, 0, data->rlimit);
		ret = pmbus_write_word_data(client, 0,
					    LM25056_VAUX_UV_WARN_LIMIT, word);
		break;
	case PMBUS_VIRT_VMON_OV_WARN_LIMIT:
		/* Adjust from VIN coefficients (for LM25056) */
		word = ((s16)word < 0) ? 0 :
			lm25066_vin_to_vaux(&lm25066_coeff[data->id][0], word);
		word = clamp_val(word, 0, data->rlimit);
		ret = pmbus_write_word_data(client, 0,
					    LM25056_VAUX_OV_WARN_LIMIT, word);
		break;
	case PMBUS_VIRT_RESET_PIN_HISTORY:
		ret = pmbus_write_byte(client, 0, LM25066_CLEAR_PIN_PEAK);
		break;
	case PMBUS_VIRT_SAMPLES:
		word = clamp_val(word, 1, LM25066_SAMPLES_FOR_AVG_MAX);
		ret = pmbus_write_byte_data(client, 0, LM25066_SAMPLES_FOR_AVG,
					    ilog2(word));
		break;
	default:
		ret = -ENODATA;
		break;
	}
	return ret;
}

static int lm5066h_read_word_data(struct i2c_client *client, int page,
				  int phase, int reg)
{
	const struct pmbus_driver_info *info = pmbus_get_driver_info(client);
	const struct lm25066_data *data = to_lm25066_data(info);
	int ret;

	switch (reg) {
	case PMBUS_VIRT_READ_VMON_AVG:
		ret = pmbus_read_word_data(client, 0, 0xff,
					   LM5066H_READ_VAUX_AVG);
		if (ret < 0)
			break;
		/* Adjust returned value to match VIN coefficients */
		ret = lm25066_vaux_to_vin(&lm25066_coeff[data->id][0], ret);
		break;
	case PMBUS_VIRT_READ_VIN_MIN:
		ret = pmbus_read_word_data(client, 0, 0xff,
					   LM5066H_READ_VIN_MIN);
		break;
	case PMBUS_VIRT_READ_VIN_MAX:
		ret = pmbus_read_word_data(client, 0, 0xff,
					   LM5066H_READ_VIN_PEAK);
		break;
	case PMBUS_VIRT_READ_VOUT_MIN:
		ret = pmbus_read_word_data(client, 0, 0xff,
					   LM5066H_READ_VOUT_MIN);
		break;
	case PMBUS_VIRT_READ_IIN_MAX:
		ret = pmbus_read_word_data(client, 0, 0xff,
					   LM5066H_READ_IIN_PEAK);
		break;
	case PMBUS_VIRT_READ_PIN_MAX:
		/* The LM5066Hx has READ_PIN_PEAK at another address */
		ret = pmbus_read_word_data(client, 0, 0xff,
					   LM5066H_READ_PIN_PEAK);
		break;
	case PMBUS_VIRT_READ_TEMP_AVG:
		ret = pmbus_read_word_data(client, 0, 0xff,
					   LM5066H_READ_TEMP_AVG);
		break;
	case PMBUS_VIRT_READ_TEMP_MAX:
		ret = pmbus_read_word_data(client, 0, 0xff,
					   LM5066H_READ_TEMP_PEAK);
		break;
	case PMBUS_VIRT_RESET_VIN_HISTORY:
	case PMBUS_VIRT_RESET_VOUT_HISTORY:
	case PMBUS_VIRT_RESET_IIN_HISTORY:
	case PMBUS_VIRT_RESET_TEMP_HISTORY:
		ret = 0;
		break;
	default:
		ret = lm25066_read_word_data(client, page, phase, reg);
		break;
	}
	return ret;
}

static int lm5066h_write_word_data(struct i2c_client *client, int page, int reg,
				   u16 word)
{
	switch (reg) {
	case PMBUS_VIRT_RESET_VIN_HISTORY:
	case PMBUS_VIRT_RESET_VOUT_HISTORY:
	case PMBUS_VIRT_RESET_IIN_HISTORY:
	case PMBUS_VIRT_RESET_PIN_HISTORY:
	case PMBUS_VIRT_RESET_TEMP_HISTORY:
		/*
		 * PK_MIN_AVG clears the peak, minimum and average registers of
		 * every channel at once, the chip has no per channel control.
		 */
		return pmbus_write_byte_data(client, 0, LM5066H_PK_MIN_AVG,
					     LM5066H_PK_MIN_AVG_RESET_PEAK |
					     LM5066H_PK_MIN_AVG_RESET_AVG |
					     LM5066H_PK_MIN_AVG_RESET_MIN);
	default:
		return lm25066_write_word_data(client, page, reg, word);
	}
}

static int lm5066h_write_byte_data(struct i2c_client *client, int page,
				   int reg, u8 value)
{
	switch (reg) {
	case PMBUS_STATUS_BYTE:
	case PMBUS_STATUS_VOUT:
	case PMBUS_STATUS_IOUT:
	case PMBUS_STATUS_INPUT:
	case PMBUS_STATUS_TEMPERATURE:
	case PMBUS_STATUS_CML:
	case PMBUS_STATUS_OTHER:
	case PMBUS_STATUS_MFR_SPECIFIC:
		/*
		 * The LM5066Hx reports PMBus revision 1.3, but its status bits
		 * are not write-1-to-clear: they only clear with CLEAR_FAULTS.
		 */
		return pmbus_write_byte(client, 0, PMBUS_CLEAR_FAULTS);
	default:
		return -ENODATA;
	}
}

#if IS_ENABLED(CONFIG_SENSORS_LM25066_REGULATOR)
static const struct regulator_desc lm25066_reg_desc[] = {
	PMBUS_REGULATOR_ONE_NODE("vout"),
};
#endif

static const struct i2c_device_id lm25066_id[] = {
	{ .name = "lm25056", .driver_data = lm25056 },
	{ .name = "lm25066", .driver_data = lm25066 },
	{ .name = "lm5064", .driver_data = lm5064 },
	{ .name = "lm5066", .driver_data = lm5066 },
	{ .name = "lm5066i", .driver_data = lm5066i },
	{ .name = "lm5066h1", .driver_data = lm5066h },
	{ .name = "lm5066h2", .driver_data = lm5066h },
	{ }
};
MODULE_DEVICE_TABLE(i2c, lm25066_id);

static const struct of_device_id __maybe_unused lm25066_of_match[] = {
	{ .compatible = "ti,lm25056", .data = (void *)lm25056, },
	{ .compatible = "ti,lm25066", .data = (void *)lm25066, },
	{ .compatible = "ti,lm5064",  .data = (void *)lm5064,  },
	{ .compatible = "ti,lm5066",  .data = (void *)lm5066,  },
	{ .compatible = "ti,lm5066i", .data = (void *)lm5066i, },
	{ .compatible = "ti,lm5066h1", .data = (void *)lm5066h, },
	{ .compatible = "ti,lm5066h2", .data = (void *)lm5066h, },
	{ },
};
MODULE_DEVICE_TABLE(of, lm25066_of_match);

/*
 * Returns true if the alternate current and power coefficients, the ones in
 * the PSC_CURRENT_IN_L and PSC_POWER_L slots, are in effect. That is the case
 * whenever bit 4 of DEVICE_SETUP applies.
 *
 * Beware that bit 4 does not describe the same thing on every chip: it selects
 * the wider sense voltage range on the LM25056 and the LM25066, and the
 * narrower one on the LM5064, LM5066, LM5066i and LM5066Hx. Only the mapping
 * onto the coefficient slots is common to all of them, so key off the bit and
 * not off the range it stands for.
 *
 * On the LM25056 bit 4 is a plain current sense gain select which always
 * applies. On all other chips it only applies if the current limit
 * configuration bit (bit 2) puts DEVICE_SETUP in charge of the current limit.
 * Otherwise the CL pin selects the current limit and bit 4 is a don't care
 * that reads back whatever it was last programmed with, so assume the default
 * state of the CL pin, which selects the same setting as a cleared bit 4 on
 * all affected chips.
 */
static bool lm25066_alt_coeff(int id, int config)
{
	/* Every chip but the LM25056 needs bit 2 to put bit 4 in effect */
	if (id != lm25056 && !(config & LM25066_DEV_SETUP_CL_CFG))
		return false;

	return config & LM25066_DEV_SETUP_CL;
}

/* Assign one set of direct format coefficients to a sensor class */
static void lm25066_set_coeff(struct pmbus_driver_info *info,
			      int class, const struct __coeff *coeff)
{
	info->m[class] = coeff->m;
	info->b[class] = coeff->b;
	info->R[class] = coeff->R;
}

/*
 * Read DEVICE_SETUP, apply the current limit setting requested through
 * 'ti,current-range', and install the callbacks and conversion coefficients
 * of the LM25056, LM25066, LM5064, LM5066 and LM5066i.
 */
static int lm25066_setup(struct i2c_client *client, struct lm25066_data *data)
{
	struct pmbus_driver_info *info = &data->info;
	const struct __coeff *coeff = &lm25066_coeff[data->id][0];
	int config;

	config = i2c_smbus_read_byte_data(client, LM25066_DEVICE_SETUP);
	if (config < 0)
		return config;

	if (data->id != lm25056) {
		int config_new = config;
		const char *cl_setting;
		int ret;

		if (!of_property_read_string(client->dev.of_node,
					     "ti,current-range", &cl_setting)) {
			config_new |= LM25066_DEV_SETUP_CL_CFG;
			if (strcmp(cl_setting, "high") == 0) {
				if (data->id == lm25066)
					config_new |= LM25066_DEV_SETUP_CL;
				else
					config_new &= ~LM25066_DEV_SETUP_CL;
			} else if (strcmp(cl_setting, "low") == 0) {
				if (data->id == lm25066)
					config_new &= ~LM25066_DEV_SETUP_CL;
				else
					config_new |= LM25066_DEV_SETUP_CL;
			} else {
				dev_err(&client->dev,
					"invalid current-range setting: %s\n",
					cl_setting);
				return -EINVAL;
			}
		}

		if (config_new != config) {
			ret = i2c_smbus_write_byte_data(client,
							LM25066_DEVICE_SETUP,
							config_new);
			if (ret < 0)
				return ret;
			config = config_new;
		}
	}

	if (data->id == lm25056) {
		info->func[0] |= PMBUS_HAVE_STATUS_VMON;
		info->read_word_data = lm25056_read_word_data;
		info->read_byte_data = lm25056_read_byte_data;
	} else {
		info->func[0] |= PMBUS_HAVE_VOUT | PMBUS_HAVE_STATUS_VOUT;
		info->read_word_data = lm25066_read_word_data;
	}
	info->write_word_data = lm25066_write_word_data;
	data->rlimit = 0x0fff;

	lm25066_set_coeff(info, PSC_TEMPERATURE, &coeff[PSC_TEMPERATURE]);
	lm25066_set_coeff(info, PSC_VOLTAGE_IN, &coeff[PSC_VOLTAGE_IN]);
	lm25066_set_coeff(info, PSC_VOLTAGE_OUT, &coeff[PSC_VOLTAGE_OUT]);

	if (lm25066_alt_coeff(data->id, config)) {
		lm25066_set_coeff(info, PSC_CURRENT_IN, &coeff[PSC_CURRENT_IN_L]);
		lm25066_set_coeff(info, PSC_POWER, &coeff[PSC_POWER_L]);
	} else {
		lm25066_set_coeff(info, PSC_CURRENT_IN, &coeff[PSC_CURRENT_IN]);
		lm25066_set_coeff(info, PSC_POWER, &coeff[PSC_POWER]);
	}

	return 0;
}

/* Current limit threshold selected by DEVICE_SETUP1 and DEVICE_SETUP2 */
static enum lm5066h_cl lm5066h_get_current_limit(int setup1, int setup2)
{
	int sel;

	/*
	 * Without register control the CL pin selects the threshold, and the
	 * setting bits are don't cares. The pin can not be read back, so
	 * assume its default state, which selects 50 mV on the LM5066Hx.
	 */
	if (!(setup1 & LM25066_DEV_SETUP_CL_CFG))
		return LM5066H_CL_50MV;

	sel = FIELD_GET(LM5066H_DEV_SETUP2_CL, setup2);
	if (!sel)
		return (setup1 & LM25066_DEV_SETUP_CL) ? LM5066H_CL_25MV :
							 LM5066H_CL_50MV;

	/* Both 110 and 111 select 22.5 mV */
	return min(sel - 1, LM5066H_CL_22MV5);
}

static int lm5066h_set_current_limit(struct i2c_client *client,
				     enum lm5066h_cl cl, int *setup1,
				     int *setup2)
{
	int new1 = *setup1 | LM25066_DEV_SETUP_CL_CFG;
	int new2 = *setup2 & ~LM5066H_DEV_SETUP2_CL;
	int ret;

	if (cl == LM5066H_CL_25MV || cl == LM5066H_CL_50MV) {
		if (cl == LM5066H_CL_25MV)
			new1 |= LM25066_DEV_SETUP_CL;
		else
			new1 &= ~LM25066_DEV_SETUP_CL;
	} else {
		new2 |= FIELD_PREP(LM5066H_DEV_SETUP2_CL, cl + 1);
	}

	if (new2 != *setup2) {
		ret = i2c_smbus_write_byte_data(client, LM5066H_DEVICE_SETUP2,
						new2);
		if (ret < 0)
			return ret;
		*setup2 = new2;
	}

	if (new1 != *setup1) {
		ret = i2c_smbus_write_byte_data(client, LM5066H_DEVICE_SETUP1,
						new1);
		if (ret < 0)
			return ret;
		*setup1 = new1;
	}

	return 0;
}

static int lm5066h_setup(struct i2c_client *client, struct lm25066_data *data)
{
	struct pmbus_driver_info *info = &data->info;
	const struct __coeff *coeff = &lm25066_coeff[data->id][0];
	int setup1, setup2, adc2, fsr, ret;
	enum lm5066h_cl cl;
	u32 val;

	setup1 = i2c_smbus_read_byte_data(client, LM5066H_DEVICE_SETUP1);
	if (setup1 < 0)
		return setup1;

	setup2 = i2c_smbus_read_byte_data(client, LM5066H_DEVICE_SETUP2);
	if (setup2 < 0)
		return setup2;

	adc2 = i2c_smbus_read_byte_data(client, LM5066H_ADC_CONFIG_2);
	if (adc2 < 0)
		return adc2;

	if (!of_property_read_u32(client->dev.of_node,
				  "ti,current-limit-microvolt", &val)) {
		for (cl = 0; cl < LM5066H_CL_COUNT; cl++)
			if (lm5066h_cl_microvolt[cl] == val)
				break;

		if (cl == LM5066H_CL_COUNT)
			return dev_err_probe(&client->dev, -EINVAL,
					     "invalid current limit: %u uV\n",
					     val);

		ret = lm5066h_set_current_limit(client, cl, &setup1, &setup2);
		if (ret < 0)
			return ret;
	} else {
		cl = lm5066h_get_current_limit(setup1, setup2);
	}

	if (!of_property_read_u32(client->dev.of_node,
				  "ti,adc-full-scale-ratio", &val)) {
		int new2 = adc2;

		if (val == 2)
			new2 |= LM5066H_ADC_CONFIG_2_FSR_2X;
		else if (val == 1)
			new2 &= ~LM5066H_ADC_CONFIG_2_FSR_2X;
		else
			return dev_err_probe(&client->dev, -EINVAL,
					     "invalid ADC full scale ratio: %u\n",
					     val);

		if (new2 != adc2) {
			ret = i2c_smbus_write_byte_data(client,
							LM5066H_ADC_CONFIG_2,
							new2);
			if (ret < 0)
				return ret;
			adc2 = new2;
		}
	}

	fsr = !!(adc2 & LM5066H_ADC_CONFIG_2_FSR_2X);

	info->format[PSC_CURRENT_OUT] = direct;
	info->func[0] |= PMBUS_HAVE_VOUT | PMBUS_HAVE_STATUS_VOUT |
			 PMBUS_HAVE_IOUT | PMBUS_HAVE_POUT;
	info->read_word_data = lm5066h_read_word_data;
	info->write_word_data = lm5066h_write_word_data;
	info->write_byte_data = lm5066h_write_byte_data;
	data->rlimit = 0x0fff;

	lm25066_set_coeff(info, PSC_TEMPERATURE, &coeff[PSC_TEMPERATURE]);
	lm25066_set_coeff(info, PSC_VOLTAGE_IN, &coeff[PSC_VOLTAGE_IN]);
	lm25066_set_coeff(info, PSC_VOLTAGE_OUT, &coeff[PSC_VOLTAGE_OUT]);
	lm25066_set_coeff(info, PSC_CURRENT_IN, &lm5066h_iin_coeff[fsr][cl]);
	lm25066_set_coeff(info, PSC_CURRENT_OUT, &lm5066h_iout_coeff[fsr][cl]);
	lm25066_set_coeff(info, PSC_POWER, &lm5066h_pin_coeff[fsr][cl]);

	return 0;
}

struct lm5066h_debugfs_entry {
	struct i2c_client *client;
	u8 reg;
};

struct lm5066h_debugfs_reg {
	const char *name;
	u8 reg;
	umode_t mode;
	const struct file_operations *fops;
};

static int lm5066h_debugfs_get_byte(void *data, u64 *val)
{
	struct lm5066h_debugfs_entry *entry = data;
	int ret;

	scoped_guard(pmbus_lock, entry->client)
		ret = pmbus_read_byte_data(entry->client, 0, entry->reg);
	if (ret < 0)
		return ret;

	*val = ret;

	return 0;
}

static int lm5066h_debugfs_set_byte(void *data, u64 val)
{
	struct lm5066h_debugfs_entry *entry = data;

	if (val > U8_MAX)
		return -EINVAL;

	guard(pmbus_lock)(entry->client);

	return pmbus_write_byte_data(entry->client, 0, entry->reg, val);
}
DEFINE_DEBUGFS_ATTRIBUTE(lm5066h_debugfs_byte_ro_ops, lm5066h_debugfs_get_byte,
			 NULL, "0x%02llx\n");
DEFINE_DEBUGFS_ATTRIBUTE(lm5066h_debugfs_byte_ops, lm5066h_debugfs_get_byte,
			 lm5066h_debugfs_set_byte, "0x%02llx\n");

static int lm5066h_debugfs_get_word(void *data, u64 *val)
{
	struct lm5066h_debugfs_entry *entry = data;
	int ret;

	scoped_guard(pmbus_lock, entry->client)
		ret = pmbus_read_word_data(entry->client, 0, 0xff, entry->reg);
	if (ret < 0)
		return ret;

	*val = ret;

	return 0;
}

static int lm5066h_debugfs_set_word(void *data, u64 val)
{
	struct lm5066h_debugfs_entry *entry = data;

	if (val > U16_MAX)
		return -EINVAL;

	guard(pmbus_lock)(entry->client);

	return pmbus_write_word_data(entry->client, 0, entry->reg, val);
}
DEFINE_DEBUGFS_ATTRIBUTE(lm5066h_debugfs_word_ro_ops, lm5066h_debugfs_get_word,
			 NULL, "0x%04llx\n");
DEFINE_DEBUGFS_ATTRIBUTE(lm5066h_debugfs_word_ops, lm5066h_debugfs_get_word,
			 lm5066h_debugfs_set_word, "0x%04llx\n");

/* Writing any value to an action attribute executes the command */
static int lm5066h_debugfs_exec(void *data, u64 val)
{
	struct lm5066h_debugfs_entry *entry = data;

	guard(pmbus_lock)(entry->client);

	return pmbus_write_byte(entry->client, 0, entry->reg);
}
DEFINE_DEBUGFS_ATTRIBUTE(lm5066h_debugfs_action_ops, NULL,
			 lm5066h_debugfs_exec, "%llu\n");

/*
 * Block reads are dumped as hex bytes. The chip reports the block length
 * itself, so there is no need to know it up front.
 */
static ssize_t lm5066h_debugfs_block_read(struct file *file, char __user *buf,
					  size_t count, loff_t *ppos)
{
	struct lm5066h_debugfs_entry *entry = file->private_data;
	char out[3 * I2C_SMBUS_BLOCK_MAX + 1];
	char data[I2C_SMBUS_BLOCK_MAX];
	int ret, i, len = 0;

	scoped_guard(pmbus_lock, entry->client)
		ret = pmbus_read_smbus_i2c_block_data(entry->client, entry->reg,
						      data);
	if (ret < 0)
		return ret;

	for (i = 0; i < ret; i++)
		len += scnprintf(out + len, sizeof(out) - len, "%02x ",
				 (u8)data[i]);

	/* Overwrite the trailing separator, if any, with the newline */
	if (len)
		len--;
	out[len++] = '\n';

	return simple_read_from_buffer(buf, count, ppos, out, len);
}

static const struct file_operations lm5066h_debugfs_block_ops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.read = lm5066h_debugfs_block_read,
	.llseek = noop_llseek,
};

#define LM5066H_DEBUGFS_RO_BYTE(_name, _reg) \
	{ (_name), (_reg), 0444, &lm5066h_debugfs_byte_ro_ops }
#define LM5066H_DEBUGFS_RO_WORD(_name, _reg) \
	{ (_name), (_reg), 0444, &lm5066h_debugfs_word_ro_ops }
#define LM5066H_DEBUGFS_RO_BLOCK(_name, _reg) \
	{ (_name), (_reg), 0444, &lm5066h_debugfs_block_ops }
#define LM5066H_DEBUGFS_RW_WORD(_name, _reg) \
	{ (_name), (_reg), 0644, &lm5066h_debugfs_word_ops }
#define LM5066H_DEBUGFS_RW_BYTE(_name, _reg) \
	{ (_name), (_reg), 0644, &lm5066h_debugfs_byte_ops }
#define LM5066H_DEBUGFS_ACTION(_name, _reg) \
	{ (_name), (_reg), 0200, &lm5066h_debugfs_action_ops }

/*
 * Manufacturer specific status, configuration and action commands which have
 * no hwmon equivalent. STATUS_MFR_SPECIFIC is already exported by the PMBus
 * core as status0_mfr, and SAMPLES_FOR_AVG and PK_MIN_AVG are reachable
 * through the samples and reset_history attributes.
 */
static const struct lm5066h_debugfs_reg lm5066h_debugfs_regs[] = {
	/* Status */
	LM5066H_DEBUGFS_RO_WORD("diagnostic_word", LM5066H_DIAGNOSTIC_WORD),
	LM5066H_DEBUGFS_RO_WORD("status_mfr_2", LM5066H_STATUS_MFR_SPECIFIC_2),
	/* Configuration */
	LM5066H_DEBUGFS_RW_BYTE("adc_config_1", LM5066H_ADC_CONFIG_1),
	LM5066H_DEBUGFS_RW_BYTE("adc_config_2", LM5066H_ADC_CONFIG_2),
	LM5066H_DEBUGFS_RW_WORD("alert_mask", LM5066H_ALERT_MASK),
	LM5066H_DEBUGFS_RW_BYTE("bb_config", LM5066H_BB_CONFIG),
	LM5066H_DEBUGFS_RW_BYTE("delay_config", LM5066H_DELAY_CONFIG),
	LM5066H_DEBUGFS_RW_BYTE("device_setup1", LM5066H_DEVICE_SETUP1),
	LM5066H_DEBUGFS_RW_BYTE("device_setup2", LM5066H_DEVICE_SETUP2),
	LM5066H_DEBUGFS_RW_BYTE("device_setup3", LM5066H_DEVICE_SETUP3),
	LM5066H_DEBUGFS_RW_BYTE("device_setup4", LM5066H_DEVICE_SETUP4),
	LM5066H_DEBUGFS_RW_BYTE("device_setup5", LM5066H_DEVICE_SETUP5),
	LM5066H_DEBUGFS_RW_BYTE("gate_mask", LM5066H_GATE_MASK),
	LM5066H_DEBUGFS_RW_BYTE("iin_offset_calibration", LM5066H_IIN_OFFSET_CAL),
	LM5066H_DEBUGFS_RW_BYTE("oc_blanking_timers", LM5066H_OC_BLANKING_TIMERS),
	LM5066H_DEBUGFS_RW_BYTE("p2t_timer", LM5066H_P2T_TIMER),
	LM5066H_DEBUGFS_RW_BYTE("pmbus_addr", LM5066H_PMBUS_ADDR),
	LM5066H_DEBUGFS_RW_BYTE("user_data", LM5066H_USER_DATA),
	LM5066H_DEBUGFS_RW_BYTE("wd_plb_timer", LM5066H_WD_PLB_TIMER),
	/* Actions */
	LM5066H_DEBUGFS_ACTION("bb_clear", LM5066H_BB_CLEAR),
	LM5066H_DEBUGFS_ACTION("bb_erase", LM5066H_BB_ERASE),
	LM5066H_DEBUGFS_ACTION("fetch_bb_eeprom", LM5066H_FETCH_BB_EEPROM),
	LM5066H_DEBUGFS_ACTION("power_cycle", LM5066H_POWER_CYCLE),
	LM5066H_DEBUGFS_ACTION("restore_factory_defaults",
			       LM5066H_RESTORE_FACTORY_DEFAULTS),
	LM5066H_DEBUGFS_ACTION("restore_user_all", LM5066H_RESTORE_USER_ALL),
	LM5066H_DEBUGFS_ACTION("store_user_all", LM5066H_STORE_USER_ALL),
	/*
	 * Black box records. bb_eeprom returns the contents of the shadow
	 * registers, which fetch_bb_eeprom loads from the internal EEPROM.
	 */
	LM5066H_DEBUGFS_RO_BLOCK("bb_eeprom", LM5066H_READ_BB_EEPROM),
	LM5066H_DEBUGFS_RO_BLOCK("bb_ram", LM5066H_READ_BB_RAM),
	LM5066H_DEBUGFS_RO_BYTE("bb_timer", LM5066H_BB_TIMER),
};

static void lm5066h_init_debugfs(struct i2c_client *client)
{
	struct dentry *dir = pmbus_get_debugfs_dir(client);
	struct lm5066h_debugfs_entry *entries;
	int i;

	if (!dir)
		return;

	entries = devm_kzalloc_objs(&client->dev, *entries,
				    ARRAY_SIZE(lm5066h_debugfs_regs));
	if (!entries)
		return;

	for (i = 0; i < ARRAY_SIZE(lm5066h_debugfs_regs); i++) {
		const struct lm5066h_debugfs_reg *reg = &lm5066h_debugfs_regs[i];

		entries[i].client = client;
		entries[i].reg = reg->reg;
		debugfs_create_file(reg->name, reg->mode, dir, &entries[i],
				    reg->fops);
	}
}

static int lm25066_probe(struct i2c_client *client)
{
	struct pmbus_driver_info *info;
	struct lm25066_data *data;
	u32 shunt;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_SMBUS_BYTE_DATA))
		return -ENODEV;

	data = devm_kzalloc_obj(&client->dev, struct lm25066_data);
	if (!data)
		return -ENOMEM;

	data->id = (enum chips)(unsigned long)i2c_get_match_data(client);

	info = &data->info;

	info->pages = 1;
	info->format[PSC_VOLTAGE_IN] = direct;
	info->format[PSC_VOLTAGE_OUT] = direct;
	info->format[PSC_CURRENT_IN] = direct;
	info->format[PSC_TEMPERATURE] = direct;
	info->format[PSC_POWER] = direct;

	info->func[0] = PMBUS_HAVE_VIN | PMBUS_HAVE_VMON
	  | PMBUS_HAVE_PIN | PMBUS_HAVE_IIN | PMBUS_HAVE_STATUS_INPUT
	  | PMBUS_HAVE_TEMP | PMBUS_HAVE_STATUS_TEMP | PMBUS_HAVE_SAMPLES;

	if (data->id == lm5066h)
		ret = lm5066h_setup(client, data);
	else
		ret = lm25066_setup(client, data);
	if (ret)
		return ret;

	/*
	 * Values in the TI datasheets are normalized for a 1mOhm sense
	 * resistor; assume that unless DT specifies a value explicitly.
	 */
	if (of_property_read_u32(client->dev.of_node, "shunt-resistor-micro-ohms", &shunt))
		shunt = 1000;

	info->m[PSC_CURRENT_IN] = DIV_ROUND_CLOSEST_ULL((u64)info->m[PSC_CURRENT_IN] * shunt, 1000);
	info->m[PSC_CURRENT_OUT] = DIV_ROUND_CLOSEST_ULL((u64)info->m[PSC_CURRENT_OUT] * shunt,
							 1000);
	info->m[PSC_POWER] = DIV_ROUND_CLOSEST_ULL((u64)info->m[PSC_POWER] * shunt, 1000);

#if IS_ENABLED(CONFIG_SENSORS_LM25066_REGULATOR)
	/* LM25056 doesn't support OPERATION */
	if (data->id != lm25056) {
		info->num_regulators = ARRAY_SIZE(lm25066_reg_desc);
		info->reg_desc = lm25066_reg_desc;
	}
#endif

	ret = pmbus_do_probe(client, info);
	if (ret)
		return ret;

	if (data->id == lm5066h)
		lm5066h_init_debugfs(client);

	return 0;
}

/* This is the driver that will be inserted */
static struct i2c_driver lm25066_driver = {
	.driver = {
		   .name = "lm25066",
		   .of_match_table = of_match_ptr(lm25066_of_match),
	},
	.probe = lm25066_probe,
	.id_table = lm25066_id,
};

module_i2c_driver(lm25066_driver);

MODULE_AUTHOR("Guenter Roeck");
MODULE_DESCRIPTION("PMBus driver for LM25066 and compatible chips");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("PMBUS");
