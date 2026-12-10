// SPDX-License-Identifier: GPL-2.0+
/*
 * IIO driver for PAC1711 DC current/power monitor with accumulator
 *
 * Copyright (C) 2026 Microchip Technology Inc. and its subsidiaries
 *
 * Author: Ariana Lazar <ariana.lazar@microchip.com>
 *
 * Datasheet links:
 * [PAC1711]: https://ww1.microchip.com/downloads/aemDocuments/documents/MSLD/ProductDocuments/PAC1711-Data-Sheet-DS20007058.pdf
 * [PAC1721]: https://ww1.microchip.com/downloads/aemDocuments/documents/MSLD/ProductDocuments/PAC1721-Single-Channel-Power-Monitor-with-Accumulator-DS20007088.pdf
 * [PAC1811]: https://ww1.microchip.com/downloads/aemDocuments/documents/MSLD/ProductDocuments/DataSheets/PAC1811-Data-Sheet-DS20007066.pdf
 * [PAC1821]: https://ww1.microchip.com/downloads/aemDocuments/documents/MSLD/ProductDocuments/DataSheets/PAC1821-Data-Sheet-DS20007097.pdf
 */
#include <linux/array_size.h>
#include <linux/bitops.h>
#include <linux/bits.h>
#include <linux/bitfield.h>
#include <linux/cleanup.h>
#include <linux/delay.h>
#include <linux/dev_printk.h>
#include <linux/i2c.h>
#include <linux/jiffies.h>
#include <linux/limits.h>
#include <linux/module.h>
#include <linux/math64.h>
#include <linux/minmax.h>
#include <linux/mutex.h>
#include <linux/overflow.h>
#include <linux/property.h>
#include <linux/regulator/consumer.h>
#include <linux/time.h>
#include <linux/types.h>
#include <linux/unaligned.h>
#include <linux/units.h>
#include <linux/workqueue.h>

#include <linux/iio/iio.h>

/*
 * Maximum accumulation time should be 1,165 hours at 1,024 sps
 * till PAC1711 accumulation registers starts to saturate
 */
#define PAC1711_MAX_RFSH_LIMIT_MS	(60 * MSEC_PER_SEC)

/* 50msec is the timeout for validity of the cached registers */
#define PAC1711_MIN_POLLING_TIME_MS	50

/* Maximum time needed at initialization after VDD is applied. */
#define PAC1711_POWERUP_TIME_MS	20

/* VBUS full-scale ranges, expressed in millivolts. */
#define PAC1711_VBUS_FSR_mV		(42 * MILLI)
#define PAC1721_VBUS_FSR_mV		(9 * MILLI)

/* VSENSE FSR: 100mV and 50mV */
#define PAC1711_VSENSE_FSR_uV		(100 * MILLI)
#define PAC1711_VSENSE_FSR_HALF_uV	(50 * MILLI)

/* Convert the full-scale ranges to microvolts for firmware range matching. */
#define PAC1711_VBUS_FSR_uV		(PAC1711_VBUS_FSR_mV * MILLI)
#define PAC1711_VBUS_FSR_HALF_uV	((PAC1711_VBUS_FSR_mV / 2) * MILLI)
#define PAC1721_VBUS_FSR_uV		(PAC1721_VBUS_FSR_mV * MILLI)
#define PAC1721_VBUS_FSR_HALF_uV	((PAC1721_VBUS_FSR_mV / 2) * MILLI)

/*
 * Dividing this by shunt resistor defined as device tree property in micro ohms
 * gives full-scale power in mW.
 */
#define PAC1711_PWR_FSR_mW		((u64)PAC1711_VBUS_FSR_mV * PAC1711_VSENSE_FSR_uV)
#define PAC1721_PWR_FSR_mW		((u64)PAC1721_VBUS_FSR_mV * PAC1711_VSENSE_FSR_uV)

/* I2C address map */
#define PAC1711_REFRESH_REG_ADDR	0x00

/* Writable register, but needs refresh */
#define PAC1711_CTRL_REG_ADDR		0x01
#define PAC1711_CTRL_SAMPLE_MODE_MASK		GENMASK(15, 12)
#define PAC1711_CTRL_ACC_MODE_MASK		GENMASK(3, 2)
#define PAC1711_ACC_COUNT_REG_ADDR	0x02
#define PAC1711_VACC_REG_ADDR		0x03
#define PAC1711_VBUS_REG_ADDR		0x04
#define PAC1711_VSENSE_REG_ADDR		0x05
#define PAC1711_VPOWER_REG_ADDR		0x08

/* Saves the settings that were active prior to the most recent refresh (any) command */
#define PAC1711_CTRL_LAT_REG_ADDR	0x0F
#define PAC1711_NEG_PWR_FSR_REG_ADDR	0x13
#define PAC1711_NEG_PWR_FSR_VS_MASK		GENMASK(3, 2)
#define PAC1711_NEG_PWR_FSR_VB_MASK		GENMASK(1, 0)
#define PAC1711_SLOW_REG_ADDR		0x16

/* Read-only register which stores currently active settings. */
#define PAC1711_CTRL_ACT_REG_ADDR	0x17

#define PAC1711_PID_REG_ADDR		0xFD

/* Dimension of each register in bytes */
#define PAC1711_ACC_REG_LEN		4
#define PAC1711_VACC_REG_LEN		7
#define PAC1711_VBUS_SENSE_REG_LEN	2

/*
 * The sum of the measurement registers' dimensions in bytes - from ACC_COUNT to
 * VPOWER in datasheet register description.
 */
#define PAC1711_MEAS_REG_SNAPSHOT_LEN	23

#define PAC1711_PRODUCT_ID_1711		0x80
#define PAC1711_PRODUCT_ID_1721		0x81
#define PAC1711_PRODUCT_ID_1811		0x84
#define PAC1711_PRODUCT_ID_1821		0x85

enum {
	PAC1711_ACCMODE_VPOWER = 0,
	PAC1711_ACCMODE_VSENSE = 1,
};

enum {
	PAC1711_FULL_RANGE_UNIPOLAR = 0,
	PAC1711_FULL_RANGE_BIPOLAR = 1,
	PAC1711_HALF_RANGE_BIPOLAR = 2,
};

enum {
	PAC1711_VOLTAGE_RANGE_IDX = 0,
	PAC1721_VOLTAGE_RANGE_IDX = 1,
};

static const char * const pac1711_acc_sources[] = {
	[PAC1711_ACCMODE_VPOWER] = "energy",
	[PAC1711_ACCMODE_VSENSE] = "charge",
};

static const int pac1711_vbus_range_tbl[2][3][2] = {
	[PAC1711_VOLTAGE_RANGE_IDX] = {
		[PAC1711_FULL_RANGE_UNIPOLAR] = {
			0,
			PAC1711_VBUS_FSR_uV,
		},
		[PAC1711_FULL_RANGE_BIPOLAR] = {
			-(int)PAC1711_VBUS_FSR_uV,
			PAC1711_VBUS_FSR_uV,
		},
		[PAC1711_HALF_RANGE_BIPOLAR] = {
			-(int)PAC1711_VBUS_FSR_HALF_uV,
			PAC1711_VBUS_FSR_HALF_uV,
		},
	},
	[PAC1721_VOLTAGE_RANGE_IDX] = {
		[PAC1711_FULL_RANGE_UNIPOLAR] = {
			0,
			PAC1721_VBUS_FSR_uV,
		},
		[PAC1711_FULL_RANGE_BIPOLAR] = {
			-(int)PAC1721_VBUS_FSR_uV,
			PAC1721_VBUS_FSR_uV,
		},
		[PAC1711_HALF_RANGE_BIPOLAR] = {
			-(int)PAC1721_VBUS_FSR_HALF_uV,
			PAC1721_VBUS_FSR_HALF_uV,
		},
	},
};

static const int pac1711_vsense_range_tbl[3][2] = {
	[PAC1711_FULL_RANGE_UNIPOLAR] = {
		0,
		PAC1711_VSENSE_FSR_uV,
	},
	[PAC1711_FULL_RANGE_BIPOLAR] = {
		-(int)PAC1711_VSENSE_FSR_uV,
		PAC1711_VSENSE_FSR_uV,
	},
	[PAC1711_HALF_RANGE_BIPOLAR] = {
		-(int)PAC1711_VSENSE_FSR_HALF_uV,
		PAC1711_VSENSE_FSR_HALF_uV,
	},
};

/* Sampling mode encodings from the CONTROL register. */
enum {
	PAC1711_SAMP_8192SPS = 0,
	PAC1711_SAMP_4096SPS = 1,
	PAC1711_SAMP_1024SPS = 2,
	PAC1711_SAMP_256SPS = 3,
	PAC1711_SAMP_64SPS = 4,
	PAC1711_SAMP_8SPS = 5,
};

static const int pac1711_samp_rate_map_tbl[] = {
	[PAC1711_SAMP_8192SPS] = 8192,
	[PAC1711_SAMP_4096SPS] = 4096,
	[PAC1711_SAMP_1024SPS] = 1024, /* Default */
	[PAC1711_SAMP_256SPS] = 256,
	[PAC1711_SAMP_64SPS] = 64,
	[PAC1711_SAMP_8SPS] = 8,
};

/* Number of right shifts that divide VACC by the sample rate. */
static const unsigned int pac1711_shift_map_tbl[] = {
	[PAC1711_SAMP_8192SPS] = 13,
	[PAC1711_SAMP_4096SPS] = 12,
	[PAC1711_SAMP_1024SPS] = 10,
	[PAC1711_SAMP_256SPS] = 8,
	[PAC1711_SAMP_64SPS] = 6,
	[PAC1711_SAMP_8SPS] = 3,
};

/**
 * struct pac1711_features - features of a pac1711 instance
 * @power_fsr_mW_uOhm: Scale formula for displaying power measurements in mW
 * @name: chip's name
 * @voltage_millivolts_max: Scale maximum for millivolts
 * @voltage_range_idx: Voltage range based on part number
 * @has_16bit_resolution: true if device is part of the PAC18x1 family
 */
struct pac1711_features {
	u64 power_fsr_mW_uOhm;
	const char *name;
	int voltage_millivolts_max;
	u8 voltage_range_idx;
	bool has_16bit_resolution;
};

static const struct pac1711_features pac1711_chip_features = {
	.name = "pac1711",
	.has_16bit_resolution = false,
	.voltage_range_idx = PAC1711_VOLTAGE_RANGE_IDX,
	.power_fsr_mW_uOhm = PAC1711_PWR_FSR_mW,
	.voltage_millivolts_max = PAC1711_VBUS_FSR_mV,
};

static const struct pac1711_features pac1721_chip_features = {
	.name = "pac1721",
	.has_16bit_resolution = false,
	.voltage_range_idx = PAC1721_VOLTAGE_RANGE_IDX,
	.power_fsr_mW_uOhm = PAC1721_PWR_FSR_mW,
	.voltage_millivolts_max = PAC1721_VBUS_FSR_mV,
};

static const struct pac1711_features pac1811_chip_features = {
	.name = "pac1811",
	.has_16bit_resolution = true,
	.voltage_range_idx = PAC1711_VOLTAGE_RANGE_IDX,
	.power_fsr_mW_uOhm = PAC1711_PWR_FSR_mW,
	.voltage_millivolts_max = PAC1711_VBUS_FSR_mV,
};

static const struct pac1711_features pac1821_chip_features = {
	.name = "pac1821",
	.has_16bit_resolution = true,
	.voltage_range_idx = PAC1721_VOLTAGE_RANGE_IDX,
	.power_fsr_mW_uOhm = PAC1721_PWR_FSR_mW,
	.voltage_millivolts_max = PAC1721_VBUS_FSR_mV,
};

/**
 * struct pac1711_reg_data - data from the registers
 * @acc_val:		integrated energy or charge, accumulated across snapshots
 * @vpower:		vpower registers
 * @jiffies_tstamp:	timestamp
 * @vsense:		vsense registers
 * @vbus:		vbus registers
 * @ctrl_lat_reg:	the ctrl_lat register
 * @meas_regs:		snapshot of raw measurements registers
 */
struct pac1711_reg_data {
	s64		acc_val;
	s64		vpower;
	unsigned long	jiffies_tstamp;
	s32		vsense;
	s32		vbus;
	u16		ctrl_lat_reg;
	u8		meas_regs[PAC1711_MEAS_REG_SNAPSHOT_LEN];
};

/**
 * struct pac1711_chip_info - information about the chip
 * @chip_reg_data:		measurement/control/accumulator output device registers
 * @features:			device features pointer
 * @client:			the I2C client attached to the device
 * @work_chip_refresh:		work queue used for refresh commands
 * @lock:			synchronize access to driver's state members
 * @shunt:			shunt resistor value
 * @vbus_mode:			Full Scale Range (FSR) mode for VBus
 * @vsense_mode:		Full Scale Range (FSR) mode for VSense
 * @accumulation_mode:		accumulation mode for hardware accumulator
 * @sample_rate_idx:		sampling frequency index
 * @enable_acc:			true means that accumulation channel is enabled
 * @snapshot_is_read:		false while the registers latched by the last refresh were not read
 */
struct pac1711_chip_info {
	struct pac1711_reg_data		chip_reg_data;
	const struct pac1711_features	*features;
	struct i2c_client		*client;
	struct delayed_work		work_chip_refresh;
	/* Prevents concurrent writes into control, voltage measurement or accumulator registers. */
	struct mutex			lock;
	u32				shunt;
	u8				vbus_mode;
	u8				vsense_mode;
	u8				accumulation_mode;
	u8				sample_rate_idx;
	bool				enable_acc;
	bool				snapshot_is_read;
};

static u32 pac1711_compute_wait_time_us(unsigned int sample_rate)
{
	/* Return the post-refresh wait in microseconds. */
	return 1024 * USEC_PER_MSEC / sample_rate;
}

static void pac1711_update_tstamp(struct pac1711_chip_info *info)
{
	/* The next read will refresh the registers. */
	info->chip_reg_data.jiffies_tstamp =
		jiffies - msecs_to_jiffies(PAC1711_MIN_POLLING_TIME_MS) - 1;
}

static bool pac1711_is_bipolar(const struct pac1711_chip_info *info)
{
	if (info->accumulation_mode == PAC1711_ACCMODE_VPOWER)
		return info->vbus_mode != PAC1711_FULL_RANGE_UNIPOLAR ||
		       info->vsense_mode != PAC1711_FULL_RANGE_UNIPOLAR;

	return info->vsense_mode != PAC1711_FULL_RANGE_UNIPOLAR;
}

static int pac1711_update_acc(struct pac1711_chip_info *info, const u8 *p)
{
	struct device *dev = &info->client->dev;
	u16 sample_mode;
	s64 vacc, inc;

	if (!info->enable_acc)
		return 0;

	vacc = get_unaligned_be56(p);
	if (pac1711_is_bipolar(info))
		vacc = sign_extend64(vacc, 55);

	sample_mode = FIELD_GET(PAC1711_CTRL_SAMPLE_MODE_MASK, info->chip_reg_data.ctrl_lat_reg);
	if (sample_mode > PAC1711_SAMP_8SPS) {
		dev_err(dev, "invalid sample mode %u in latched control register\n", sample_mode);
		return -EINVAL;
	}

	inc = vacc >> pac1711_shift_map_tbl[sample_mode];

	/* Handle 64-bit overflow by saturating at limits. */
	if (!check_add_overflow(info->chip_reg_data.acc_val, inc,
				&info->chip_reg_data.acc_val))
		return 0;

	if (inc < 0)
		info->chip_reg_data.acc_val = S64_MIN;
	else
		info->chip_reg_data.acc_val = S64_MAX;

	dev_err(dev, "accumulator overflow, value saturated\n");

	return 0;
}

static int pac1711_read_regs(struct pac1711_chip_info *info)
{
	struct i2c_client *client = info->client;
	struct device *dev = &client->dev;
	u8 *offset_reg_data_p;
	int ret;

	ret = i2c_smbus_read_word_swapped(client, PAC1711_CTRL_LAT_REG_ADDR);
	if (ret < 0) {
		dev_err(dev, "cannot read latched control register\n");
		return ret;
	}

	info->chip_reg_data.ctrl_lat_reg = ret;

	ret = i2c_smbus_read_i2c_block_data(client, PAC1711_ACC_COUNT_REG_ADDR,
					    PAC1711_MEAS_REG_SNAPSHOT_LEN,
					    info->chip_reg_data.meas_regs);
	if (ret < 0)
		return ret;

	if (ret != PAC1711_MEAS_REG_SNAPSHOT_LEN) {
		dev_err(dev, "cannot read measurement registers\n");
		return -EIO;
	}

	offset_reg_data_p = &info->chip_reg_data.meas_regs[PAC1711_ACC_REG_LEN];

	ret = pac1711_update_acc(info, offset_reg_data_p);
	if (ret < 0)
		return ret;

	offset_reg_data_p += PAC1711_VACC_REG_LEN;

	/* VBUS */
	info->chip_reg_data.vbus = get_unaligned_be16(offset_reg_data_p);

	if (info->vbus_mode != PAC1711_FULL_RANGE_UNIPOLAR)
		info->chip_reg_data.vbus = sign_extend32(info->chip_reg_data.vbus, 15);

	offset_reg_data_p += PAC1711_VBUS_SENSE_REG_LEN;

	/* VSENSE */
	info->chip_reg_data.vsense = get_unaligned_be16(offset_reg_data_p);

	if (info->vsense_mode != PAC1711_FULL_RANGE_UNIPOLAR)
		info->chip_reg_data.vsense = sign_extend32(info->chip_reg_data.vsense, 15);

	/* Skip VBUS_AVG and VSENSE_AVG registers */
	offset_reg_data_p += PAC1711_VBUS_SENSE_REG_LEN * 3;

	/* VPOWER */
	info->chip_reg_data.vpower = get_unaligned_be32(offset_reg_data_p);

	if (info->vbus_mode != PAC1711_FULL_RANGE_UNIPOLAR ||
	    info->vsense_mode != PAC1711_FULL_RANGE_UNIPOLAR)
		info->chip_reg_data.vpower = sign_extend64(info->chip_reg_data.vpower, 31);

	/* Register data retrieval timestamp */
	info->chip_reg_data.jiffies_tstamp = jiffies;
	info->snapshot_is_read = true;

	return 0;
}

/*
 * The refresh overwrites the latched registers. If a previous snapshot was not read
 * (I2C error), read it first so that its accumulated value is not lost.
 */
static int pac1711_send_refresh(struct pac1711_chip_info *info, u32 wait_time_us)
{
	struct i2c_client *client = info->client;
	int ret;

	if (!info->snapshot_is_read) {
		ret = pac1711_read_regs(info);
		if (ret < 0)
			return ret;
	}

	ret = i2c_smbus_write_byte(client, PAC1711_REFRESH_REG_ADDR);
	if (ret < 0) {
		dev_err(&client->dev, "cannot send refresh command (0x%02X)\n",
			PAC1711_REFRESH_REG_ADDR);
		return ret;
	}

	info->snapshot_is_read = false;
	fsleep(wait_time_us);

	return 0;
}

static int pac1711_reg_snapshot(struct pac1711_chip_info *info, bool *refreshed)
{
	u32 sample_rate;
	int ret;

	if (refreshed)
		*refreshed = false;

	if (!time_after(jiffies, info->chip_reg_data.jiffies_tstamp +
					msecs_to_jiffies(PAC1711_MIN_POLLING_TIME_MS)))
		return 0;

	sample_rate = pac1711_samp_rate_map_tbl[info->sample_rate_idx];
	ret = pac1711_send_refresh(info, pac1711_compute_wait_time_us(sample_rate));
	if (ret < 0)
		return ret;

	ret = pac1711_read_regs(info);
	if (ret < 0)
		return ret;

	if (refreshed)
		*refreshed = true;

	return 0;
}

static int pac1711_retrieve_data(struct pac1711_chip_info *info)
{
	bool refreshed = false;
	int ret;

	/* Restart the periodic refresh timer after a hardware refresh. */
	ret = pac1711_reg_snapshot(info, &refreshed);
	if (ret < 0)
		return ret;

	if (refreshed)
		mod_delayed_work(system_percpu_wq, &info->work_chip_refresh,
				 msecs_to_jiffies(PAC1711_MAX_RFSH_LIMIT_MS));

	return 0;
}

static int pac1711_get_samp_rate_idx(u32 new_samp_rate)
{
	for (unsigned int cnt = 0; cnt < ARRAY_SIZE(pac1711_samp_rate_map_tbl); cnt++)
		if (new_samp_rate == pac1711_samp_rate_map_tbl[cnt])
			return cnt;

	return -EINVAL;
}

static int pac1711_reset_accumulator(struct pac1711_chip_info *info)
{
	u32 sample_rate = pac1711_samp_rate_map_tbl[info->sample_rate_idx];
	int ret;

	ret = pac1711_send_refresh(info, pac1711_compute_wait_time_us(sample_rate));
	if (ret < 0)
		return ret;

	info->snapshot_is_read = true;
	info->chip_reg_data.acc_val = 0;
	pac1711_update_tstamp(info);

	return 0;
}

static int pac1711_set_acc_enable(struct pac1711_chip_info *info, int val)
{
	struct device *dev = &info->client->dev;
	int ret;

	if (val != 0 && val != 1)
		return -EINVAL;

	guard(mutex)(&info->lock);

	if (val == info->enable_acc)
		return 0;

	/*
	 * Force a hardware refresh to zero out the internal accumulators
	 * and start a new measurement window, as the chip accumulates
	 * continuously in the background.
	 */
	if (val) {
		ret = pac1711_reset_accumulator(info);
		if (ret < 0) {
			dev_err(dev, "failed to reset accumulator: %d\n", ret);
			return ret;
		}
	} else {
		info->chip_reg_data.acc_val = 0;
	}

	info->enable_acc = val;

	return 0;
}

static ssize_t pac1711_read_shunt_resistor(struct iio_dev *indio_dev, uintptr_t private,
					   const struct iio_chan_spec *ch, char *buf)
{
	struct pac1711_chip_info *info = iio_priv(indio_dev);
	int vals[2];

	guard(mutex)(&info->lock);

	vals[0] = info->shunt;
	vals[1] = MICRO;

	return iio_format_value(buf, IIO_VAL_FRACTIONAL, ARRAY_SIZE(vals), vals);
}

static ssize_t pac1711_write_shunt_resistor(struct iio_dev *indio_dev, uintptr_t private,
					    const struct iio_chan_spec *ch, const char *buf,
					    size_t len)
{
	struct pac1711_chip_info *info = iio_priv(indio_dev);
	int ret, val, val_fract;
	u64 sh_val_uohm;

	ret = iio_str_to_fixpoint(buf, MICRO / 10, &val, &val_fract);
	if (ret < 0)
		return ret;

	if (val < 0 || val_fract < 0)
		return -EINVAL;

	sh_val_uohm = (u64)val * MICRO + val_fract;
	if (!sh_val_uohm || sh_val_uohm > INT_MAX)
		return -EINVAL;

	guard(mutex)(&info->lock);

	if (info->shunt == sh_val_uohm)
		return len;

	info->shunt = sh_val_uohm;

	return len;
}

static const struct iio_chan_spec_ext_info pac1711_ext_info[] = {
	{
		.name = "in_shunt_resistor",
		.read = pac1711_read_shunt_resistor,
		.write = pac1711_write_shunt_resistor,
		.shared = IIO_SHARED_BY_ALL,
	},
	{ }
};

#define PAC1711_VBUS_CHANNEL(_index, _address) {				\
	.type = IIO_VOLTAGE,							\
	.address = (_address),							\
	.indexed = 1,								\
	.channel = (_index),							\
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW) |				\
			      BIT(IIO_CHAN_INFO_SCALE),				\
	.info_mask_shared_by_all = BIT(IIO_CHAN_INFO_SAMP_FREQ),		\
	.info_mask_shared_by_all_available = BIT(IIO_CHAN_INFO_SAMP_FREQ),	\
	.ext_info = pac1711_ext_info,						\
}

#define PAC1711_VSENSE_CHANNEL(_index, _address) {				\
	.type = IIO_CURRENT,							\
	.address = (_address),							\
	.indexed = 1,								\
	.channel = (_index),							\
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW) |				\
			      BIT(IIO_CHAN_INFO_SCALE),				\
	.info_mask_shared_by_all = BIT(IIO_CHAN_INFO_SAMP_FREQ),		\
	.info_mask_shared_by_all_available = BIT(IIO_CHAN_INFO_SAMP_FREQ),	\
	.ext_info = pac1711_ext_info,						\
}

#define PAC1711_VPOWER_CHANNEL(_index, _address) {				\
	.type = IIO_POWER,							\
	.address = (_address),							\
	.indexed = 1,								\
	.channel = (_index),							\
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW) |				\
			      BIT(IIO_CHAN_INFO_SCALE),				\
	.info_mask_shared_by_all = BIT(IIO_CHAN_INFO_SAMP_FREQ),		\
	.info_mask_shared_by_all_available = BIT(IIO_CHAN_INFO_SAMP_FREQ),	\
	.ext_info = pac1711_ext_info,						\
}

#define PAC1711_ACC_CHANNEL(_index, _address, _type) {				\
	.type = (_type),							\
	.address = (_address),							\
	.indexed = 1,								\
	.channel = (_index),							\
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW) |				\
			      BIT(IIO_CHAN_INFO_SCALE) |			\
			      BIT(IIO_CHAN_INFO_ENABLE),			\
	.info_mask_shared_by_all = BIT(IIO_CHAN_INFO_SAMP_FREQ),		\
	.info_mask_shared_by_all_available = BIT(IIO_CHAN_INFO_SAMP_FREQ),	\
	.ext_info = pac1711_ext_info,						\
}

/*
 * Nominal scale: fsr / (divisor * 2^resolution), in mW, J or mC.
 * The resolution is 12/16 bits for charge, 24/32 for energy and 32 for
 * the left-aligned power register. Subtract sign bit for each bipolar input.
 *
 * Sysfs prints scale with nine decimals. To retain precision:
 *   scale_nano = (fsr * NANO / divisor) >> shift
 *   reported_raw = raw >> (resolution - shift)
 *
 * Shifting both values compensates: reported_raw * scale is approximately
 * raw * nominal_scale. The raw value loses its least significant bits.
 */
static int pac1711_get_nano_shift(struct pac1711_chip_info *info,
				  const struct iio_chan_spec *chan, u64 *scale,
				  unsigned int *raw_shift)
{
	u64 fsr, divisor, nano;
	int bits, shift;

	divisor = info->shunt;
	switch (chan->type) {
	case IIO_POWER:
		fsr = info->features->power_fsr_mW_uOhm;
		bits = 32;
		break;
	case IIO_ENERGY:
		fsr = info->features->power_fsr_mW_uOhm;
		divisor *= MILLI;
		bits = info->features->has_16bit_resolution ? 32 : 24;
		break;
	case IIO_CHARGE:
		fsr = PAC1711_VSENSE_FSR_uV * MILLI;
		bits = info->features->has_16bit_resolution ? 16 : 12;
		break;
	default:
		return -EINVAL;
	}

	if (info->vsense_mode == PAC1711_FULL_RANGE_BIPOLAR)
		bits--;

	if (chan->type != IIO_CHARGE && info->vbus_mode == PAC1711_FULL_RANGE_BIPOLAR)
		bits--;

	/* Retain scale precision. Split the resolution shift between the scale and raw value. */
	nano = div64_u64(fsr * NANO, divisor);
	shift = clamp(fls64(nano) - fls64(100000), 0, bits);

	*scale = nano >> shift;
	*raw_shift = bits - shift;

	return 0;
}

static int pac1711_read_value(struct pac1711_chip_info *info, const struct iio_chan_spec *chan,
			      int *val, int *val2)
{
	unsigned int raw_shift;
	u64 scale;
	s64 raw;
	int ret;

	guard(mutex)(&info->lock);

	ret = pac1711_retrieve_data(info);
	if (ret < 0)
		return ret;

	switch (chan->type) {
	case IIO_VOLTAGE:
		*val = info->chip_reg_data.vbus;
		return IIO_VAL_INT;
	case IIO_CURRENT:
		*val = info->chip_reg_data.vsense;
		return IIO_VAL_INT;
	case IIO_POWER:
	case IIO_ENERGY:
	case IIO_CHARGE:
		ret = pac1711_get_nano_shift(info, chan, &scale, &raw_shift);
		if (ret < 0)
			return ret;

		if (chan->type == IIO_POWER)
			raw = info->chip_reg_data.vpower;
		else
			raw = info->chip_reg_data.acc_val;

		iio_val_s64_decompose(raw >> raw_shift, val, val2);
		return IIO_VAL_INT_64;
	default:
		return -EINVAL;
	}
}

static int pac1711_read_scale(struct pac1711_chip_info *info, const struct iio_chan_spec *chan,
			      int *val, int *val2)
{
	unsigned int raw_shift;
	unsigned int bits;
	u64 nano;
	u32 rem;
	int ret;

	guard(mutex)(&info->lock);

	switch (chan->address) {
	case PAC1711_VBUS_REG_ADDR:
		*val = info->features->voltage_millivolts_max;
		*val2 = (info->vbus_mode == PAC1711_FULL_RANGE_BIPOLAR) ? 15 : 16;
		return IIO_VAL_FRACTIONAL_LOG2;
	case PAC1711_VSENSE_REG_ADDR:
		bits = 16;
		if (info->vsense_mode == PAC1711_FULL_RANGE_BIPOLAR)
			bits--;

		/* Scale in mA: FSR(uV) * MILLI / (shunt(uOhm) * 2^bits). */
		nano = div64_u64((u64)PAC1711_VSENSE_FSR_uV * MILLI * NANO,
				 (u64)info->shunt << bits);

		*val = div_u64_rem(nano, NANO, &rem);
		*val2 = rem;
		return IIO_VAL_INT_PLUS_NANO;
	case PAC1711_VPOWER_REG_ADDR:
	case PAC1711_VACC_REG_ADDR:
		ret = pac1711_get_nano_shift(info, chan, &nano, &raw_shift);
		if (ret < 0)
			return ret;

		*val = div_u64_rem(nano, NANO, &rem);
		*val2 = rem;
		return IIO_VAL_INT_PLUS_NANO;
	default:
		return -EINVAL;
	}
}

static int pac1711_read_raw(struct iio_dev *indio_dev, struct iio_chan_spec const *chan,
			    int *val, int *val2, long mask)
{
	struct pac1711_chip_info *info = iio_priv(indio_dev);

	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		return pac1711_read_value(info, chan, val, val2);
	case IIO_CHAN_INFO_SCALE:
		return pac1711_read_scale(info, chan, val, val2);
	case IIO_CHAN_INFO_SAMP_FREQ: {
		guard(mutex)(&info->lock);

		*val = pac1711_samp_rate_map_tbl[info->sample_rate_idx];
		return IIO_VAL_INT;
	}
	case IIO_CHAN_INFO_ENABLE: {
		guard(mutex)(&info->lock);

		*val = info->enable_acc;
		return IIO_VAL_INT;
	}
	default:
		return -EINVAL;
	}
}

static int pac1711_write_raw(struct iio_dev *indio_dev, struct iio_chan_spec const *chan,
			     int val, int val2, long mask)
{
	struct pac1711_chip_info *info = iio_priv(indio_dev);
	struct i2c_client *client = info->client;
	struct device *dev = &client->dev;

	switch (mask) {
	case IIO_CHAN_INFO_SAMP_FREQ: {
		int new_idx, ret, restore_ret;
		u16 old_ctrl, val_u16;
		u32 sample_rate;

		if (val2)
			return -EINVAL;

		new_idx = pac1711_get_samp_rate_idx(val);
		if (new_idx < 0)
			return new_idx;

		guard(mutex)(&info->lock);

		ret = i2c_smbus_read_word_swapped(client, PAC1711_CTRL_ACT_REG_ADDR);
		if (ret < 0) {
			dev_err(dev, "cannot read active CONTROL\n");
			return ret;
		}

		old_ctrl = ret;
		val_u16 = ret;
		FIELD_MODIFY(PAC1711_CTRL_SAMPLE_MODE_MASK, &val_u16, new_idx);
		ret = i2c_smbus_write_word_swapped(client, PAC1711_CTRL_REG_ADDR, val_u16);
		if (ret < 0) {
			dev_err(dev, "cannot write CONTROL for sample rate\n");
			return ret;
		}

		/* Wait for the conversion in progress, which still uses the old rate. */
		pac1711_update_tstamp(info);
		sample_rate = pac1711_samp_rate_map_tbl[info->sample_rate_idx];
		ret = pac1711_send_refresh(info, pac1711_compute_wait_time_us(sample_rate));
		if (ret < 0) {
			restore_ret = i2c_smbus_write_word_swapped(client, PAC1711_CTRL_REG_ADDR,
								   old_ctrl);
			if (restore_ret < 0)
				dev_err(dev, "cannot restore CONTROL after failed refresh: %d\n",
					restore_ret);

			return ret;
		}

		info->sample_rate_idx = new_idx;

		return pac1711_read_regs(info);
	}
	case IIO_CHAN_INFO_ENABLE:
		return pac1711_set_acc_enable(info, val);
	default:
		return -EINVAL;
	}
}

static void pac1711_work_periodic_refresh(struct work_struct *work)
{
	struct delayed_work *dwork = to_delayed_work(work);
	struct pac1711_chip_info *info = container_of(dwork, struct pac1711_chip_info,
						      work_chip_refresh);
	struct device *dev = &info->client->dev;
	int ret;

	dev_dbg(dev, "periodic refresh\n");
	scoped_guard(mutex, &info->lock)
		ret = pac1711_reg_snapshot(info, NULL);

	if (ret < 0)
		dev_err(dev, "refresh failed: %d\n", ret);

	schedule_delayed_work(&info->work_chip_refresh,
			      msecs_to_jiffies(PAC1711_MAX_RFSH_LIMIT_MS));
}

static const struct pac1711_features *pac1711_get_features_from_id(u8 id)
{
	switch (id) {
	case PAC1711_PRODUCT_ID_1711:
		return &pac1711_chip_features;
	case PAC1711_PRODUCT_ID_1721:
		return &pac1721_chip_features;
	case PAC1711_PRODUCT_ID_1811:
		return &pac1811_chip_features;
	case PAC1711_PRODUCT_ID_1821:
		return &pac1821_chip_features;
	default:
		return NULL;
	}
}

static int pac1711_chip_identify(struct pac1711_chip_info *info)
{
	struct i2c_client *client = info->client;
	struct device *dev = &client->dev;
	int ret;

	ret = i2c_smbus_read_byte_data(client, PAC1711_PID_REG_ADDR);
	if (ret < 0)
		return dev_err_probe(dev, ret, "cannot read product ID register\n");

	info->features = pac1711_get_features_from_id(ret);
	if (!info->features)
		return -ENODEV;

	return 0;
}

static int pac1711_check_range(s32 *vals, bool is_vbus, unsigned int voltage_range_idx)
{
	int num_ranges = ARRAY_SIZE(pac1711_vbus_range_tbl[PAC1711_VOLTAGE_RANGE_IDX]);
	const int (*ranges)[3][2];

	if (!is_vbus)
		ranges = &pac1711_vsense_range_tbl;
	else if (voltage_range_idx <= PAC1721_VOLTAGE_RANGE_IDX)
		ranges = &pac1711_vbus_range_tbl[voltage_range_idx];
	else
		return -EINVAL;

	for (unsigned int i = 0; i < num_ranges; i++) {
		if (vals[0] == (*ranges)[i][0] && vals[1] == (*ranges)[i][1])
			return i;
	}

	return -EINVAL;
}

static int pac1711_get_fsr_mode(struct pac1711_chip_info *info, const char *prop_name,
				bool is_vbus)
{
	struct device *dev = &info->client->dev;
	u32 raw_vals[2];
	s32 vals[2];
	int ret;

	if (!device_property_present(dev, prop_name))
		return PAC1711_FULL_RANGE_UNIPOLAR;

	ret = device_property_read_u32_array(dev, prop_name, raw_vals, ARRAY_SIZE(raw_vals));
	if (ret < 0)
		return dev_err_probe(dev, ret, "cannot read %s\n", prop_name);

	/*
	 * For bipolar FSR the lower limit is a negative number. Since firmware
	 * properties are read as u32 arrays, casting them to s32 is required to
	 * correctly handle these signed values.
	 */
	vals[0] = (s32)raw_vals[0];
	vals[1] = (s32)raw_vals[1];
	ret = pac1711_check_range(vals, is_vbus, info->features->voltage_range_idx);
	if (ret < 0)
		return dev_err_probe(dev, ret, "invalid range %d, %d for %s\n",
				     vals[0], vals[1], prop_name);

	return ret;
}

static int pac1711_init_vbus_vsense_ranges(struct pac1711_chip_info *info, bool is_vbus)
{
	const char *prop_name;
	int ret;

	if (is_vbus)
		prop_name = "microchip,vbus-input-range-microvolt";
	else
		prop_name = "microchip,vsense-input-range-microvolt";

	ret = pac1711_get_fsr_mode(info, prop_name, is_vbus);
	if (ret < 0)
		return ret;

	if (is_vbus)
		info->vbus_mode = ret;
	else
		info->vsense_mode = ret;

	return 0;
}

static int pac1711_parse_fw(struct i2c_client *client, struct pac1711_chip_info *info)
{
	struct device *dev = &client->dev;
	int ret;

	ret = device_property_read_u32(dev, "shunt-resistor-micro-ohms", &info->shunt);
	if (ret < 0)
		return dev_err_probe(dev, ret, "cannot read shunt-resistor-micro-ohms\n");

	if (!info->shunt || info->shunt > INT_MAX)
		return dev_err_probe(dev, -EINVAL, "invalid shunt resistor value\n");

	ret = pac1711_init_vbus_vsense_ranges(info, true);
	if (ret < 0)
		return ret;

	ret = pac1711_init_vbus_vsense_ranges(info, false);
	if (ret < 0)
		return ret;

	ret = PAC1711_ACCMODE_VPOWER;
	if (device_property_present(dev, "microchip,accumulation-source"))
		ret = device_property_match_property_string(dev, "microchip,accumulation-source",
							    pac1711_acc_sources,
							    ARRAY_SIZE(pac1711_acc_sources));
	if (ret < 0)
		return dev_err_probe(dev, ret, "invalid accumulation-source value\n");

	info->accumulation_mode = ret;

	dev_dbg(dev, "accumulation source: %s\n",
		pac1711_acc_sources[info->accumulation_mode]);

	return 0;
}

static void pac1711_cancel_delayed_work(void *dwork)
{
	cancel_delayed_work_sync(dwork);
}

static int pac1711_chip_configure(struct pac1711_chip_info *info)
{
	struct i2c_client *client = info->client;
	struct device *dev = &client->dev;
	unsigned int active_idx;
	u16 val_u16;
	u8 val_u8;
	int ret;

	/* The current/voltage can be measured unidirectional, bidirectional or half FSR. */
	val_u8 = FIELD_PREP(PAC1711_NEG_PWR_FSR_VS_MASK, info->vsense_mode) |
		 FIELD_PREP(PAC1711_NEG_PWR_FSR_VB_MASK, info->vbus_mode);
	ret = i2c_smbus_write_byte_data(client, PAC1711_NEG_PWR_FSR_REG_ADDR, val_u8);
	if (ret < 0)
		return dev_err_probe(dev, ret, "cannot write NEG_PWR_FSR\n");

	ret = i2c_smbus_write_byte_data(client, PAC1711_SLOW_REG_ADDR, 0);
	if (ret < 0)
		return dev_err_probe(dev, ret, "cannot write SLOW\n");

	ret = i2c_smbus_read_word_swapped(client, PAC1711_CTRL_REG_ADDR);
	if (ret < 0)
		return dev_err_probe(dev, ret, "cannot read CONTROL\n");

	val_u16 = ret;
	info->sample_rate_idx = FIELD_GET(PAC1711_CTRL_SAMPLE_MODE_MASK, val_u16);
	if (info->sample_rate_idx >= ARRAY_SIZE(pac1711_samp_rate_map_tbl)) {
		/*
		 * Use default sample rate in case the chip is configured with a sample
		 * rate unsupported by the driver.
		 */
		info->sample_rate_idx = PAC1711_SAMP_1024SPS;
		FIELD_MODIFY(PAC1711_CTRL_SAMPLE_MODE_MASK, &val_u16, info->sample_rate_idx);
	}

	FIELD_MODIFY(PAC1711_CTRL_ACC_MODE_MASK, &val_u16, info->accumulation_mode);
	ret = i2c_smbus_write_word_swapped(client, PAC1711_CTRL_REG_ADDR, val_u16);
	if (ret < 0)
		return dev_err_probe(dev, ret, "cannot write CONTROL\n");

	/* The conversion in progress still uses the active sample mode. */
	ret = i2c_smbus_read_word_swapped(client, PAC1711_CTRL_ACT_REG_ADDR);
	if (ret < 0)
		return dev_err_probe(dev, ret, "cannot read active CONTROL\n");

	active_idx = FIELD_GET(PAC1711_CTRL_SAMPLE_MODE_MASK, ret);
	if (active_idx >= ARRAY_SIZE(pac1711_samp_rate_map_tbl))
		active_idx = PAC1711_SAMP_8SPS;

	ret = i2c_smbus_write_byte(client, PAC1711_REFRESH_REG_ADDR);
	if (ret < 0)
		return dev_err_probe(dev, ret, "cannot send refresh\n");

	fsleep(pac1711_compute_wait_time_us(pac1711_samp_rate_map_tbl[active_idx]));
	info->snapshot_is_read = true;
	pac1711_update_tstamp(info);

	/*
	 * VACC and ACC_COUNT saturate instead of rolling over, so refresh
	 * periodically to avoid losing data.
	 */
	INIT_DELAYED_WORK(&info->work_chip_refresh, pac1711_work_periodic_refresh);
	schedule_delayed_work(&info->work_chip_refresh,
			      msecs_to_jiffies(PAC1711_MAX_RFSH_LIMIT_MS));

	return devm_add_action_or_reset(dev, pac1711_cancel_delayed_work,
					&info->work_chip_refresh);
}

static const struct iio_chan_spec pac1711_energy_chan_spec[] = {
	PAC1711_VBUS_CHANNEL(0, PAC1711_VBUS_REG_ADDR),
	PAC1711_VSENSE_CHANNEL(0, PAC1711_VSENSE_REG_ADDR),
	PAC1711_VPOWER_CHANNEL(0, PAC1711_VPOWER_REG_ADDR),
	PAC1711_ACC_CHANNEL(0, PAC1711_VACC_REG_ADDR, IIO_ENERGY),
};

static const struct iio_chan_spec pac1711_charge_chan_spec[] = {
	PAC1711_VBUS_CHANNEL(0, PAC1711_VBUS_REG_ADDR),
	PAC1711_VSENSE_CHANNEL(0, PAC1711_VSENSE_REG_ADDR),
	PAC1711_VPOWER_CHANNEL(0, PAC1711_VPOWER_REG_ADDR),
	PAC1711_ACC_CHANNEL(0, PAC1711_VACC_REG_ADDR, IIO_CHARGE),
};

static int pac1711_setup_channels(struct iio_dev *indio_dev, struct pac1711_chip_info *info)
{
	switch (info->accumulation_mode) {
	case PAC1711_ACCMODE_VPOWER:
		indio_dev->channels = pac1711_energy_chan_spec;
		indio_dev->num_channels = ARRAY_SIZE(pac1711_energy_chan_spec);
		return 0;
	case PAC1711_ACCMODE_VSENSE:
		indio_dev->channels = pac1711_charge_chan_spec;
		indio_dev->num_channels = ARRAY_SIZE(pac1711_charge_chan_spec);
		return 0;
	default:
		return -EINVAL;
	}
}

static int pac1711_read_avail(struct iio_dev *indio_dev, struct iio_chan_spec const *channel,
			      const int **vals, int *type, int *length, long mask)
{
	switch (mask) {
	case IIO_CHAN_INFO_SAMP_FREQ:
		*type = IIO_VAL_INT;
		*vals = pac1711_samp_rate_map_tbl;
		*length = ARRAY_SIZE(pac1711_samp_rate_map_tbl);
		return IIO_AVAIL_LIST;
	}

	return -EINVAL;
}

static const struct iio_info pac1711_info = {
	.read_raw = pac1711_read_raw,
	.write_raw = pac1711_write_raw,
	.read_avail = pac1711_read_avail,
};

static int pac1711_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct pac1711_chip_info *info;
	struct iio_dev *indio_dev;
	int ret;

	indio_dev = devm_iio_device_alloc(dev, sizeof(*info));
	if (!indio_dev)
		return -ENOMEM;

	info = iio_priv(indio_dev);
	info->client = client;

	ret = devm_regulator_get_enable(dev, "vdd");
	if (ret < 0)
		return dev_err_probe(dev, ret, "failed to enable vdd supply\n");

	msleep(PAC1711_POWERUP_TIME_MS);

	ret = pac1711_chip_identify(info);
	if (ret == -ENODEV)
		info->features = i2c_get_match_data(client);
	else if (ret < 0)
		return dev_err_probe(dev, ret, "failed to identify chip\n");

	if (!info->features)
		return dev_err_probe(dev, -EINVAL, "no device data for this chip\n");

	indio_dev->name = info->features->name;
	info->enable_acc = true;

	ret = pac1711_parse_fw(client, info);
	if (ret)
		return dev_err_probe(dev, ret, "failed to parse devicetree\n");

	ret = devm_mutex_init(dev, &info->lock);
	if (ret < 0)
		return ret;

	ret = pac1711_chip_configure(info);
	if (ret < 0)
		return ret;

	indio_dev->info = &pac1711_info;
	indio_dev->modes = INDIO_DIRECT_MODE;

	ret = pac1711_setup_channels(indio_dev, info);
	if (ret < 0)
		return dev_err_probe(dev, ret, "invalid channel configuration\n");

	ret = devm_iio_device_register(dev, indio_dev);
	if (ret < 0)
		return dev_err_probe(dev, ret, "cannot register IIO device\n");

	return 0;
}

static const struct i2c_device_id pac1711_id[] = {
	{ .name = "pac1711", .driver_data = (kernel_ulong_t)&pac1711_chip_features },
	{ .name = "pac1721", .driver_data = (kernel_ulong_t)&pac1721_chip_features },
	{ .name = "pac1811", .driver_data = (kernel_ulong_t)&pac1811_chip_features },
	{ .name = "pac1821", .driver_data = (kernel_ulong_t)&pac1821_chip_features },
	{ }
};
MODULE_DEVICE_TABLE(i2c, pac1711_id);

static const struct of_device_id pac1711_of_match[] = {
	{ .compatible = "microchip,pac1711", .data = &pac1711_chip_features },
	{ .compatible = "microchip,pac1721", .data = &pac1721_chip_features },
	{ .compatible = "microchip,pac1811", .data = &pac1811_chip_features },
	{ .compatible = "microchip,pac1821", .data = &pac1821_chip_features },
	{ }
};
MODULE_DEVICE_TABLE(of, pac1711_of_match);

static struct i2c_driver pac1711_driver = {
	.driver	 = {
		.name = "pac1711",
		.of_match_table = pac1711_of_match,
	},
	.probe = pac1711_probe,
	.id_table = pac1711_id,
};
module_i2c_driver(pac1711_driver);

MODULE_AUTHOR("Ariana Lazar <ariana.lazar@microchip.com>");
MODULE_DESCRIPTION("IIO driver for PAC1711 DC current/power monitor with accumulator");
MODULE_LICENSE("GPL");
