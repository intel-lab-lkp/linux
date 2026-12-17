// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright 2015 Samsung Electronics Co., Ltd
 * Copyright 2020 Google LLC
 * Copyright 2026 Linaro Ltd.
 * Author: André Draszik <andre.draszik@linaro.org>
 *
 * Samsung S2MPG10/S2MPG11 PMIC power meter driver
 */

#include <linux/align.h>
#include <linux/array_size.h>
#include <linux/bitfield.h>
#include <linux/bitops.h>
#include <linux/bits.h>
#include <linux/build_bug.h>
#include <linux/cleanup.h>
#include <linux/compiler.h>
#include <linux/container_of.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/device-id/of.h>
#include <linux/devm-helpers.h>
#include <linux/errno.h>
#include <linux/irqreturn.h>
#include <linux/jiffies.h>
#include <linux/limits.h>
#include <linux/lockdep.h>
#include <linux/math64.h>
#include <linux/mfd/samsung/s2mpg10.h>
#include <linux/mfd/samsung/s2mpg11.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/time64.h>
#include <linux/timekeeping.h>
#include <linux/types.h>
#include <linux/unaligned.h>
#include <linux/units.h>
#include <linux/workqueue.h>

#include <asm/byteorder.h>

#include <linux/iio/buffer.h>
#include <linux/iio/iio.h>
#include <linux/iio/trigger_consumer.h>
#include <linux/iio/triggered_buffer.h>

#include <dt-bindings/iio/adc/samsung,s2mpg10-meter.h>

/* METER_CTRL1 */
#define S2MPG10_METER_CTRL1_INT_SAMP_RATE	GENMASK(4, 2)
#define S2MPG10_METER_CTRL1_EXT_METER_EN	BIT(1)
#define S2MPG10_METER_CTRL1_METER_EN		BIT(0)

/* METER_CTRL2 */
#define S2MPG10_METER_CTRL2_ASYNC_RD		BIT(7)
#define S2MPG10_METER_CTRL2_EXT_CH_EN		GENMASK(5, 3)
#define S2MPG10_METER_CTRL2_EXT_SAMP_RATE	GENMASK(2, 0)

#define S2MPG10_METER_LPF_C0_BYPASS		0x80

#define S2MPG10_METER_NUM_SLOTS			8
#define S2MPG10_METER_ACC_BYTES			6
#define S2MPG10_METER_ACC_MASK			GENMASK_ULL(40, 0)
#define S2MPG10_METER_ACC_COUNT_MASK		GENMASK(19, 0)
#define S2MPG10_METER_ACC_COUNT_BYTES		3
#define S2MPG10_METER_LPF_BYTES			3
#define S2MPG10_METER_LPF_MASK			GENMASK(20, 0)
/*
 * The LPF registers are not latched, and the regmap bus transfers at most 8
 * bytes at a time. Read whole samples per transfer, so that none is split.
 */
#define S2MPG10_METER_LPF_SLOTS_PER_READ	2

/* Hardware MUXSEL register values */
#define S2MPG10_METER_MUXSEL_BUCK_FIRST		0x01
#define S2MPG10_METER_MUXSEL_BUCK_LAST		0x0d
#define S2MPG10_METER_MUXSEL_VSENP_FIRST	0x1c
#define S2MPG10_METER_MUXSEL_VBAT		0x1f
#define S2MPG10_METER_MUXSEL_EXT_FIRST		0x5c
#define S2MPG10_METER_MUXSEL_EXT_LAST		0x5e
#define S2MPG10_METER_NUM_EXT			3
#define S2MPG10_METER_EXT_CH_ALL		GENMASK(S2MPG10_METER_NUM_EXT - 1, 0)
/* VSEN_P of each external rail, and VBAT */
#define S2MPG10_METER_MAX_VOLTS			(S2MPG10_METER_NUM_EXT + 1)

#define S2MPG10_METER_ASYNC_RD_US		320
#define S2MPG10_METER_ASYNC_RD_TIMEOUT_US	(10 * USEC_PER_MSEC)

#define S2MPG10_METER_INT_RATE_DEFAULT		3	/* 62.5 Hz */
#define S2MPG10_METER_EXT_RATE_DEFAULT		3	/* 61.025 Hz */
#define S2MPG10_METER_INT_RATE_MAX		7	/* 1000 Hz */
#define S2MPG10_METER_INT_SETTLE_PERIODS	2UL
#define S2MPG10_METER_INT_RATE_INC_SETTLE_US	(140UL * USEC_PER_MSEC)
#define S2MPG10_METER_EXT_SETTLE_BASE_US	(150UL * USEC_PER_MSEC)
#define S2MPG10_METER_EXT_SETTLE_PERIODS	6UL

/*
 * External rails: the datasheet gives a VSENP resolution of 5.4 V / 4095 and a
 * maximum measurable shunt voltage of at least 30 mV, but prints no shunt or
 * external power LSB. The shunt LSB of 32.5 mV / 4095 is about 0.01 % above
 * the downstream driver's and fits measurements against the battery fuel
 * gauge better than a 30 mV full scale. The power register holds the 24-bit
 * I*V product shifted right by 3 bits (measured).
 *
 * The S2MPG10 datasheet also specifies an input-referred shunt offset voltage
 * of up to 100 uV RMS (about 13 LSB) and a shunt gain error of up to 3 %,
 * based on simulation, so readings of small currents are not meaningful.
 */
#define S2MPG10_METER_ADC_MAX			4095
#define S2MPG10_METER_VSHUNT_FS_UV		32500
#define S2MPG10_METER_VBUS_FS_UV		5400000
#define S2MPG10_METER_EXT_POWER_SHIFT		3

/*
 * Voltage inputs report the ADC code when their slot is in current mode. In
 * power mode, VSEN_P inputs read zero, while VBAT reads the same code. The
 * datasheet gives a VSENP resolution of 5.4 V / 4095 and no VBAT LSB; VBAT
 * uses the VSENP LSB here.
 */
#define S2MPG10_METER_VOLTAGE_FS_MV		(S2MPG10_METER_VBUS_FS_UV / MILLI)

/*
 * S2MPG10 DSM offset trim: an 8-bit signed value split across
 * S2MPG10_METER_DSM_TRIM_OFFSET[5:0] and S2MPG10_METER_BUCK_METER_TRIM3[7:6].
 * The downstream driver adds 28 (saturated at 127) as an S2MPG10 power-meter
 * offset workaround; on oriole and raven each step shifts non-zero S2MPG10
 * external shunt current by about 1 LSB without affecting voltages or internal
 * rails.
 */
#define S2MPG10_METER_DSM_TRIM_LOW		GENMASK(5, 0)
#define S2MPG10_METER_DSM_TRIM_HIGH		GENMASK(7, 6)
#define S2MPG10_METER_DSM_TRIM_OFFSET_WA	28

/* Registers shared at identical addresses between S2MPG10 and S2MPG11 */
static_assert((int)S2MPG10_METER_CTRL1 == (int)S2MPG11_METER_CTRL1);
static_assert((int)S2MPG10_METER_CTRL2 == (int)S2MPG11_METER_CTRL2);
static_assert((int)S2MPG10_METER_ACC_DATA_CH0_1 ==
	      (int)S2MPG11_METER_ACC_DATA_CH0_1);
static_assert((int)S2MPG10_METER_ACC_COUNT_1 ==
	      (int)S2MPG11_METER_ACC_COUNT_1);
static_assert((int)S2MPG10_METER_LPF_DATA_CH0_1 ==
	      (int)S2MPG11_METER_LPF_DATA_CH0_1);

struct s2mpg10_meter_input {
	u8 id;
	u8 muxsel;
	const char *name;
	u32 current_lsb_pa;
	u32 power_lsb_pw;
};

struct s2mpg10_meter_info {
	const char *name;
	const struct s2mpg10_meter_input *inputs;
	unsigned int num_inputs;
	const char * const *ext_names;
	u8 reg_acc_mode;
	u8 reg_lpf_mode;
	u8 reg_bucken;
	u8 reg_muxsel;
	u8 reg_lpf_coeff;
	u8 dsm_trim_offset;
};

struct s2mpg10_meter_rail {
	const char *label;
	u64 current_lsb_pa;
	u64 power_lsb_pw;
	u8 id;
	u8 muxsel;
	s8 slot;
};

struct s2mpg10_meter_volt {
	const char *label;
	u8 muxsel;
	u8 channel;
	s8 slot;
};

struct s2mpg10_meter_slot {
	u8 muxsel;
	/* Index into s2mpg10_meter::volts if @volt, else into ::rails */
	u8 idx;
	bool volt;
	bool lpf_current;
};

struct s2mpg10_meter {
	struct device *dev;
	struct regmap *regmap;
	const struct s2mpg10_meter_info *info;
	struct s2mpg10_meter_rail *rails;
	unsigned int num_rails;
	struct s2mpg10_meter_volt volts[S2MPG10_METER_MAX_VOLTS];
	unsigned int num_volts;
	struct delayed_work refresh_work;
	struct delayed_work resume_work;
	/*
	 * Protects the hardware sequences and all members below.
	 * Lock order vs IIO core: info_exist_lock -> mlock -> st->lock.
	 */
	struct mutex lock;
	/*
	 * Slots [0, num_energy_slots) accumulate energy, slots
	 * [first_lpf_slot, num_slots) are sampled.
	 */
	struct s2mpg10_meter_slot slots[S2MPG10_METER_NUM_SLOTS];
	unsigned int num_energy_slots;
	unsigned int first_lpf_slot;
	unsigned int num_slots;
	u64 energy[S2MPG10_METER_NUM_SLOTS];
	/* Time of the last accumulator snapshot */
	u64 latch_ns;
	bool buffered;
	bool running;	/* Written under @lock; read via READ_ONCE() */
	bool hw_enabled;
	bool needs_hw_init;
	bool shutdown;
	bool dsm_trim_applied;
	u8 dsm_trim_orig;
	u8 dsm_trim_adjusted;
	u8 int_rate;	/* Written under @lock; read via READ_ONCE() */
	u8 ext_rate;	/* Written under @lock; read via READ_ONCE() */
	u8 hw_int_rate;
	/* Record layout: see s2mpg10_meter_cur_base() */
	IIO_DECLARE_BUFFER_WITH_TS(u32, scan, 3 * S2MPG10_METER_NUM_SLOTS);
};

#define S2MPG10_METER_CMS_BUCK \
	.current_lsb_pa = 976800977, .power_lsb_pw = 6105006
#define S2MPG10_METER_CMD_BUCK \
	.current_lsb_pa = 1953601954, .power_lsb_pw = 12210012
#define S2MPG10_METER_CMT_BUCK \
	.current_lsb_pa = 2930402930U, .power_lsb_pw = 18315018
#define S2MPG10_METER_VM_BUCK \
	.current_lsb_pa = 976800977, .power_lsb_pw = 12210012
#define S2MPG10_METER_BB \
	.current_lsb_pa = 879120879, .power_lsb_pw = 10989011
#define S2MPG10_METER_150MA_DVS_NLDO \
	.current_lsb_pa = 36630037, .power_lsb_pw = 228938
#define S2MPG10_METER_150MA_NLDO \
	.current_lsb_pa = 36630037, .power_lsb_pw = 457875
#define S2MPG10_METER_150MA_PLDO \
	.current_lsb_pa = 36630037, .power_lsb_pw = 915751
#define S2MPG10_METER_300MA_NLDO \
	.current_lsb_pa = 73260073, .power_lsb_pw = 915751
#define S2MPG10_METER_300MA_PLDO \
	.current_lsb_pa = 73260073, .power_lsb_pw = 1831502
#define S2MPG10_METER_450MA_DVS_NLDO \
	.current_lsb_pa = 109890110, .power_lsb_pw = 686813
#define S2MPG10_METER_450MA_NLDO \
	.current_lsb_pa = 109890110, .power_lsb_pw = 1373626
#define S2MPG10_METER_800MA_DVS_NLDO \
	.current_lsb_pa = 195360195, .power_lsb_pw = 1221001
#define S2MPG10_METER_800MA_NLDO \
	.current_lsb_pa = 195360195, .power_lsb_pw = 2442002
#define S2MPG10_METER_800MA_PLDO \
	.current_lsb_pa = 195360195, .power_lsb_pw = 4884005
/* From datasheet and downstream driver (not 1000 mA * 5.8 mV / 4095) */
#define S2MPG10_METER_1000MA_NLDO \
	.current_lsb_pa = 244200244, .power_lsb_pw = 1418251

#define S2MPG10_METER_INPUT(_id, _mux, _name, _res) \
	{ .id = S2MPG10_METER_##_id, .muxsel = _mux, .name = _name, _res }

static const struct s2mpg10_meter_input s2mpg10_meter_inputs[] = {
	S2MPG10_METER_INPUT(BUCK1, 0x01, "buck1m", S2MPG10_METER_CMS_BUCK),
	S2MPG10_METER_INPUT(BUCK2, 0x02, "buck2m", S2MPG10_METER_CMT_BUCK),
	S2MPG10_METER_INPUT(BUCK3, 0x03, "buck3m", S2MPG10_METER_CMD_BUCK),
	S2MPG10_METER_INPUT(BUCK4, 0x04, "buck4m", S2MPG10_METER_CMS_BUCK),
	S2MPG10_METER_INPUT(BUCK5, 0x05, "buck5m", S2MPG10_METER_CMT_BUCK),
	S2MPG10_METER_INPUT(BUCK6, 0x06, "buck6m", S2MPG10_METER_CMS_BUCK),
	S2MPG10_METER_INPUT(BUCK7, 0x07, "buck7m", S2MPG10_METER_CMS_BUCK),
	S2MPG10_METER_INPUT(BUCK8, 0x08, "buck8m", S2MPG10_METER_CMS_BUCK),
	S2MPG10_METER_INPUT(BUCK9, 0x09, "buck9m", S2MPG10_METER_CMS_BUCK),
	S2MPG10_METER_INPUT(BUCK10, 0x0a, "buck10m", S2MPG10_METER_CMT_BUCK),
	S2MPG10_METER_INPUT(LDO1, 0x21, "ldo1m", S2MPG10_METER_150MA_DVS_NLDO),
	S2MPG10_METER_INPUT(LDO2, 0x22, "ldo2m", S2MPG10_METER_800MA_PLDO),
	S2MPG10_METER_INPUT(LDO3, 0x23, "ldo3m", S2MPG10_METER_800MA_NLDO),
	S2MPG10_METER_INPUT(LDO4, 0x24, "ldo4m", S2MPG10_METER_150MA_PLDO),
	S2MPG10_METER_INPUT(LDO5, 0x25, "ldo5m", S2MPG10_METER_150MA_NLDO),
	S2MPG10_METER_INPUT(LDO6, 0x26, "ldo6m", S2MPG10_METER_150MA_NLDO),
	S2MPG10_METER_INPUT(LDO7, 0x27, "ldo7m", S2MPG10_METER_450MA_DVS_NLDO),
	S2MPG10_METER_INPUT(LDO8, 0x28, "ldo8m", S2MPG10_METER_300MA_NLDO),
	S2MPG10_METER_INPUT(LDO9, 0x29, "ldo9m", S2MPG10_METER_150MA_PLDO),
	S2MPG10_METER_INPUT(LDO10, 0x2a, "ldo10m", S2MPG10_METER_150MA_PLDO),
	S2MPG10_METER_INPUT(LDO11, 0x2b, "ldo11m", S2MPG10_METER_150MA_DVS_NLDO),
	S2MPG10_METER_INPUT(LDO12, 0x2c, "ldo12m", S2MPG10_METER_800MA_DVS_NLDO),
	S2MPG10_METER_INPUT(LDO13, 0x2d, "ldo13m", S2MPG10_METER_800MA_DVS_NLDO),
	S2MPG10_METER_INPUT(LDO14, 0x2e, "ldo14m", S2MPG10_METER_150MA_PLDO),
	S2MPG10_METER_INPUT(LDO15, 0x2f, "ldo15m", S2MPG10_METER_800MA_DVS_NLDO),
	S2MPG10_METER_INPUT(LDO16, 0x30, "ldo16m", S2MPG10_METER_800MA_NLDO),
	S2MPG10_METER_INPUT(LDO17, 0x31, "ldo17m", S2MPG10_METER_800MA_NLDO),
	S2MPG10_METER_INPUT(LDO18, 0x32, "ldo18m", S2MPG10_METER_150MA_PLDO),
	S2MPG10_METER_INPUT(LDO19, 0x33, "ldo19m", S2MPG10_METER_150MA_PLDO),
	S2MPG10_METER_INPUT(LDO20, 0x34, "ldo20m", S2MPG10_METER_150MA_PLDO),
	S2MPG10_METER_INPUT(LDO21, 0x35, "ldo21m", S2MPG10_METER_300MA_PLDO),
	S2MPG10_METER_INPUT(LDO22, 0x36, "ldo22m", S2MPG10_METER_150MA_PLDO),
	S2MPG10_METER_INPUT(LDO23, 0x37, "ldo23m", S2MPG10_METER_300MA_PLDO),
	S2MPG10_METER_INPUT(LDO24, 0x38, "ldo24m", S2MPG10_METER_150MA_NLDO),
	S2MPG10_METER_INPUT(LDO25, 0x39, "ldo25m", S2MPG10_METER_150MA_PLDO),
	S2MPG10_METER_INPUT(LDO26, 0x3a, "ldo26m", S2MPG10_METER_150MA_PLDO),
	S2MPG10_METER_INPUT(LDO27, 0x3b, "ldo27m", S2MPG10_METER_150MA_PLDO),
	S2MPG10_METER_INPUT(LDO28, 0x3c, "ldo28m", S2MPG10_METER_300MA_NLDO),
	S2MPG10_METER_INPUT(LDO29, 0x3d, "ldo29m", S2MPG10_METER_150MA_PLDO),
	S2MPG10_METER_INPUT(LDO30, 0x3e, "ldo30m", S2MPG10_METER_150MA_PLDO),
	S2MPG10_METER_INPUT(LDO31, 0x3f, "ldo31m", S2MPG10_METER_300MA_PLDO),
};

/* s2mpg10_meter_parse_dt() tracks the inputs in a u64 */
static_assert(ARRAY_SIZE(s2mpg10_meter_inputs) <= 64);

static const char * const s2mpg10_meter_ext_names[] = {
	"vsen1", "vsen2", "vsen3",
};

static const struct s2mpg10_meter_info s2mpg10_meter_info = {
	.name = "s2mpg10",
	.inputs = s2mpg10_meter_inputs,
	.num_inputs = ARRAY_SIZE(s2mpg10_meter_inputs),
	.ext_names = s2mpg10_meter_ext_names,
	.reg_acc_mode = S2MPG10_METER_CTRL3,
	.reg_lpf_mode = S2MPG10_METER_CTRL4,
	.reg_bucken = S2MPG10_METER_BUCKEN1,
	.reg_muxsel = S2MPG10_METER_MUXSEL0,
	.reg_lpf_coeff = S2MPG10_METER_LPF_C0_0,
	.dsm_trim_offset = S2MPG10_METER_DSM_TRIM_OFFSET_WA,
};

static const struct s2mpg10_meter_input s2mpg11_meter_inputs[] = {
	S2MPG10_METER_INPUT(BUCK1, 0x01, "buck1s", S2MPG10_METER_CMD_BUCK),
	S2MPG10_METER_INPUT(BUCK2, 0x02, "buck2s", S2MPG10_METER_CMT_BUCK),
	S2MPG10_METER_INPUT(BUCK3, 0x03, "buck3s", S2MPG10_METER_CMS_BUCK),
	S2MPG10_METER_INPUT(BUCK4, 0x04, "buck4s", S2MPG10_METER_CMS_BUCK),
	S2MPG10_METER_INPUT(BUCK5, 0x05, "buck5s", S2MPG10_METER_CMS_BUCK),
	S2MPG10_METER_INPUT(BUCK6, 0x06, "buck6s", S2MPG10_METER_CMS_BUCK),
	S2MPG10_METER_INPUT(BUCK7, 0x07, "buck7s", S2MPG10_METER_VM_BUCK),
	S2MPG10_METER_INPUT(BUCK8, 0x08, "buck8s", S2MPG10_METER_CMS_BUCK),
	S2MPG10_METER_INPUT(BUCK9, 0x09, "buck9s", S2MPG10_METER_CMS_BUCK),
	S2MPG10_METER_INPUT(BUCK10, 0x0a, "buck10s", S2MPG10_METER_CMS_BUCK),
	S2MPG10_METER_INPUT(BUCKD, 0x0b, "buckd", S2MPG10_METER_VM_BUCK),
	S2MPG10_METER_INPUT(BUCKA, 0x0c, "bucka", S2MPG10_METER_VM_BUCK),
	S2MPG10_METER_INPUT(BUCKBOOST, 0x0d, "buckboost", S2MPG10_METER_BB),
	S2MPG10_METER_INPUT(LDO1, 0x21, "ldo1s", S2MPG10_METER_800MA_DVS_NLDO),
	S2MPG10_METER_INPUT(LDO2, 0x22, "ldo2s", S2MPG10_METER_150MA_DVS_NLDO),
	S2MPG10_METER_INPUT(LDO3, 0x23, "ldo3s", S2MPG10_METER_150MA_PLDO),
	S2MPG10_METER_INPUT(LDO4, 0x24, "ldo4s", S2MPG10_METER_150MA_PLDO),
	S2MPG10_METER_INPUT(LDO5, 0x25, "ldo5s", S2MPG10_METER_450MA_NLDO),
	S2MPG10_METER_INPUT(LDO6, 0x26, "ldo6s", S2MPG10_METER_300MA_PLDO),
	S2MPG10_METER_INPUT(LDO7, 0x27, "ldo7s", S2MPG10_METER_150MA_PLDO),
	S2MPG10_METER_INPUT(LDO8, 0x28, "ldo8s", S2MPG10_METER_1000MA_NLDO),
	S2MPG10_METER_INPUT(LDO9, 0x29, "ldo9s", S2MPG10_METER_150MA_NLDO),
	S2MPG10_METER_INPUT(LDO10, 0x2a, "ldo10s", S2MPG10_METER_300MA_PLDO),
	S2MPG10_METER_INPUT(LDO11, 0x2b, "ldo11s", S2MPG10_METER_150MA_PLDO),
	S2MPG10_METER_INPUT(LDO12, 0x2c, "ldo12s", S2MPG10_METER_300MA_PLDO),
	S2MPG10_METER_INPUT(LDO13, 0x2d, "ldo13s", S2MPG10_METER_150MA_PLDO),
	S2MPG10_METER_INPUT(LDO14, 0x2e, "ldo14s", S2MPG10_METER_300MA_PLDO),
	S2MPG10_METER_INPUT(LDO15, 0x2f, "ldo15s", S2MPG10_METER_150MA_PLDO),
};

/* s2mpg10_meter_parse_dt() tracks the inputs in a u64 */
static_assert(ARRAY_SIZE(s2mpg11_meter_inputs) <= 64);

static const char * const s2mpg11_meter_ext_names[] = {
	"vsen4", "vsen5", "vsen6",
};

static const struct s2mpg10_meter_info s2mpg11_meter_info = {
	.name = "s2mpg11",
	.inputs = s2mpg11_meter_inputs,
	.num_inputs = ARRAY_SIZE(s2mpg11_meter_inputs),
	.ext_names = s2mpg11_meter_ext_names,
	.reg_acc_mode = S2MPG11_METER_CTRL4,
	.reg_lpf_mode = S2MPG11_METER_CTRL5,
	.reg_bucken = S2MPG11_METER_BUCKEN1,
	.reg_muxsel = S2MPG11_METER_MUXSEL0,
	.reg_lpf_coeff = S2MPG11_METER_LPF_C0_0,
};

static const int s2mpg10_meter_int_freqs[][2] = {
	{ 7, 812500 }, { 15, 625000 }, { 31, 250000 }, { 62, 500000 },
	{ 125, 0 }, { 250, 0 }, { 500, 0 }, { 1000, 0 },
};

static const int s2mpg10_meter_ext_freqs[][2] = {
	{ 7, 628125 }, { 15, 256250 }, { 30, 512500 }, { 61, 25000 },
	{ 122, 50000 },
};

static bool s2mpg10_meter_is_ext_rail(const struct iio_chan_spec *chan)
{
	return chan->channel >= S2MPG10_METER_EXT1 &&
	       chan->channel <= S2MPG10_METER_EXT3;
}

static bool s2mpg10_meter_is_ext_current(const struct iio_chan_spec *chan)
{
	return chan->type == IIO_CURRENT && s2mpg10_meter_is_ext_rail(chan);
}

static bool s2mpg10_meter_is_ext_power(const struct iio_chan_spec *chan)
{
	return chan->type == IIO_POWER && s2mpg10_meter_is_ext_rail(chan);
}

static u64 s2mpg10_meter_freq_uhz(const int freq[2])
{
	return (u64)freq[0] * MICRO + freq[1];
}

static unsigned int s2mpg10_meter_period_us(const int freq[2])
{
	return DIV64_U64_ROUND_UP(PICO, s2mpg10_meter_freq_uhz(freq));
}

static unsigned long s2mpg10_meter_refresh_delay(const struct s2mpg10_meter *st)
{
	unsigned int shift = S2MPG10_METER_INT_RATE_MAX - READ_ONCE(st->int_rate);

	/* Latch halfway through the 20-bit sample counter to prevent overflow */
	return msecs_to_jiffies(((S2MPG10_METER_ACC_COUNT_MASK + 1UL) / 2) << shift);
}

static int s2mpg10_meter_latch(struct s2mpg10_meter *st, bool discard)
{
	u8 acc_buf[S2MPG10_METER_NUM_SLOTS * S2MPG10_METER_ACC_BYTES];
	u8 cnt[S2MPG10_METER_ACC_COUNT_BYTES];
	u64 elapsed_ns, now;
	unsigned int val;
	u32 count;
	int ret;

	lockdep_assert_held(&st->lock);

	ret = regmap_set_bits(st->regmap, S2MPG10_METER_CTRL2,
			      S2MPG10_METER_CTRL2_ASYNC_RD);
	if (ret)
		return ret;

	now = ktime_get_ns();
	fsleep(S2MPG10_METER_ASYNC_RD_US);

	ret = regmap_read_poll_timeout(st->regmap, S2MPG10_METER_CTRL2, val,
				       !(val & S2MPG10_METER_CTRL2_ASYNC_RD),
				       100, S2MPG10_METER_ASYNC_RD_TIMEOUT_US);
	if (!ret && !discard)
		ret = regmap_bulk_read(st->regmap, S2MPG10_METER_ACC_COUNT_1,
				       cnt, sizeof(cnt));
	if (ret || discard) {
		/* ASYNC_RD has already cleared the hardware accumulators */
		st->latch_ns = now;
		return ret;
	}

	/*
	 * The PMIC sample clock can be several percent off the nominal
	 * sampling frequency, so take the sample period from the elapsed time
	 * and sample count since the previous non-zero snapshot. After a
	 * closely spaced snapshot the count can be 0; leave latch_ns unchanged
	 * so that interval is included in the next snapshot.
	 */
	count = get_unaligned_le24(cnt) & S2MPG10_METER_ACC_COUNT_MASK;
	if (!count)
		return 0;

	elapsed_ns = now - st->latch_ns;
	st->latch_ns = now;

	ret = regmap_bulk_read(st->regmap, S2MPG10_METER_ACC_DATA_CH0_1, acc_buf,
			       st->num_energy_slots * S2MPG10_METER_ACC_BYTES);
	if (ret)
		return ret;

	for (unsigned int i = 0; i < st->num_energy_slots; i++) {
		const u8 *p = &acc_buf[i * S2MPG10_METER_ACC_BYTES];
		u64 acc = (get_unaligned_le32(p) |
			   (u64)get_unaligned_le16(p + 4) << 32) &
			  S2MPG10_METER_ACC_MASK;

		/* Energy in units of the power LSB times 1 ms */
		st->energy[i] += mul_u64_u64_div_u64(acc, elapsed_ns,
						     (u64)count *
						     NSEC_PER_MSEC);
	}

	return 0;
}

static int s2mpg10_meter_stop(struct s2mpg10_meter *st)
{
	static const u8 zero[2];
	int ret, r;

	lockdep_assert_held(&st->lock);

	st->hw_enabled = false;

	ret = regmap_clear_bits(st->regmap, S2MPG10_METER_CTRL1,
				S2MPG10_METER_CTRL1_METER_EN |
				S2MPG10_METER_CTRL1_EXT_METER_EN);

	r = regmap_clear_bits(st->regmap, S2MPG10_METER_CTRL2,
			      S2MPG10_METER_CTRL2_ASYNC_RD |
			      S2MPG10_METER_CTRL2_EXT_CH_EN);
	if (!ret)
		ret = r;

	r = regmap_bulk_write(st->regmap, st->info->reg_bucken, zero,
			      sizeof(zero));
	if (!ret)
		ret = r;

	return ret;
}

static int s2mpg10_meter_enable_hw(struct s2mpg10_meter *st,
				   const struct s2mpg10_meter_slot *slots,
				   unsigned int num_slots,
				   unsigned long *settle_us)
{
	const int *int_freq = s2mpg10_meter_int_freqs[st->int_rate];
	u8 mux[S2MPG10_METER_NUM_SLOTS] = { };
	u8 lpf_mode = 0, ext_en = 0;
	unsigned int ctrl1;
	__le16 bucken_le;
	u16 bucken = 0;
	int ret;

	lockdep_assert_held(&st->lock);

	/*
	 * With only one EXT_CH_EN bit set, an external rail reads differently
	 * than with all three bits set, and only the latter followed load
	 * steps measured by the battery fuel gauge. So whenever an external
	 * rail is measured, enable all three external channels.
	 */
	for (unsigned int s = 0; s < num_slots; s++) {
		u8 muxsel = slots[s].muxsel;

		mux[s] = muxsel;
		if (slots[s].lpf_current)
			lpf_mode |= BIT(s);

		if (muxsel >= S2MPG10_METER_MUXSEL_BUCK_FIRST &&
		    muxsel <= S2MPG10_METER_MUXSEL_BUCK_LAST)
			bucken |= BIT(muxsel - S2MPG10_METER_MUXSEL_BUCK_FIRST);
		else if (muxsel >= S2MPG10_METER_MUXSEL_EXT_FIRST &&
			 muxsel <= S2MPG10_METER_MUXSEL_EXT_LAST)
			ext_en = S2MPG10_METER_EXT_CH_ALL;
	}

	ret = regmap_bulk_write(st->regmap, st->info->reg_muxsel, mux,
				sizeof(mux));
	if (ret)
		goto err_stop;

	ret = regmap_write(st->regmap, st->info->reg_lpf_mode, lpf_mode);
	if (ret)
		goto err_stop;

	bucken_le = cpu_to_le16(bucken);
	ret = regmap_bulk_write(st->regmap, st->info->reg_bucken,
				&bucken_le, sizeof(bucken_le));
	if (ret)
		goto err_stop;

	/* Never write CTRL1/CTRL2 whole: preserve NTC_SAMP_RATE / trigger bits */
	ret = regmap_update_bits(st->regmap, S2MPG10_METER_CTRL2,
				 S2MPG10_METER_CTRL2_ASYNC_RD |
				 S2MPG10_METER_CTRL2_EXT_CH_EN |
				 S2MPG10_METER_CTRL2_EXT_SAMP_RATE,
				 FIELD_PREP(S2MPG10_METER_CTRL2_EXT_CH_EN,
					    ext_en) |
				 FIELD_PREP(S2MPG10_METER_CTRL2_EXT_SAMP_RATE,
					    st->ext_rate));
	if (ret)
		goto err_stop;

	ctrl1 = FIELD_PREP(S2MPG10_METER_CTRL1_INT_SAMP_RATE, st->int_rate) |
		S2MPG10_METER_CTRL1_METER_EN;
	if (ext_en)
		ctrl1 |= S2MPG10_METER_CTRL1_EXT_METER_EN;

	ret = regmap_update_bits(st->regmap, S2MPG10_METER_CTRL1,
				 S2MPG10_METER_CTRL1_INT_SAMP_RATE |
				 S2MPG10_METER_CTRL1_EXT_METER_EN |
				 S2MPG10_METER_CTRL1_METER_EN, ctrl1);
	if (ret)
		goto err_stop;

	/*
	 * Measured: after an increase of the internal sampling rate the meter
	 * reads zero for a while (less than 134 ms on 500 -> 1000 Hz), also
	 * when INT_SAMP_RATE is written before METER_EN is set. Wait 2 sample
	 * periods, plus 140 ms after a rate increase. For the external rails,
	 * 150 ms + 6 periods cover startup and rate increases.
	 */
	*settle_us = S2MPG10_METER_INT_SETTLE_PERIODS *
		     s2mpg10_meter_period_us(int_freq);
	if (st->int_rate > st->hw_int_rate)
		*settle_us += S2MPG10_METER_INT_RATE_INC_SETTLE_US;
	if (ext_en) {
		const int *ext_freq = s2mpg10_meter_ext_freqs[st->ext_rate];

		*settle_us = max(*settle_us,
				 S2MPG10_METER_EXT_SETTLE_BASE_US +
				 S2MPG10_METER_EXT_SETTLE_PERIODS *
				 s2mpg10_meter_period_us(ext_freq));
	}
	if (st->int_rate < st->hw_int_rate)
		st->hw_int_rate = st->int_rate;

	st->hw_enabled = true;
	return 0;

err_stop:
	s2mpg10_meter_stop(st);
	return ret;
}

static int s2mpg10_meter_start(struct s2mpg10_meter *st,
			       const struct s2mpg10_meter_slot *slots,
			       unsigned int num_slots)
{
	unsigned long settle_us;
	int ret;

	ret = s2mpg10_meter_enable_hw(st, slots, num_slots, &settle_us);
	if (ret)
		return ret;

	fsleep(settle_us);
	st->hw_int_rate = st->int_rate;
	return 0;
}

static int s2mpg10_meter_dsm_trim_write(struct s2mpg10_meter *st, u8 val,
					u8 rollback)
{
	int ret;

	lockdep_assert_held(&st->lock);

	ret = regmap_update_bits(st->regmap, S2MPG10_METER_DSM_TRIM_OFFSET,
				 S2MPG10_METER_DSM_TRIM_LOW, val);
	if (ret)
		return ret;

	ret = regmap_update_bits(st->regmap, S2MPG10_METER_BUCK_METER_TRIM3,
				 S2MPG10_METER_DSM_TRIM_HIGH, val);
	if (ret) {
		regmap_update_bits(st->regmap, S2MPG10_METER_DSM_TRIM_OFFSET,
				   S2MPG10_METER_DSM_TRIM_LOW, rollback);
		return ret;
	}

	return 0;
}

static int s2mpg10_meter_dsm_trim_init(struct s2mpg10_meter *st)
{
	unsigned int lo, hi;
	u8 orig, adjusted;
	s8 trim;
	int ret;

	lockdep_assert_held(&st->lock);

	if (!st->info->dsm_trim_offset || st->dsm_trim_applied)
		return 0;

	ret = regmap_read(st->regmap, S2MPG10_METER_DSM_TRIM_OFFSET, &lo);
	if (ret)
		return ret;

	ret = regmap_read(st->regmap, S2MPG10_METER_BUCK_METER_TRIM3, &hi);
	if (ret)
		return ret;

	orig = (hi & S2MPG10_METER_DSM_TRIM_HIGH) |
	       (lo & S2MPG10_METER_DSM_TRIM_LOW);
	trim = orig;
	adjusted = min(trim + st->info->dsm_trim_offset, S8_MAX);

	ret = s2mpg10_meter_dsm_trim_write(st, adjusted, orig);
	if (ret)
		return ret;

	st->dsm_trim_orig = orig;
	st->dsm_trim_adjusted = adjusted;
	st->dsm_trim_applied = true;
	return 0;
}

static int s2mpg10_meter_dsm_trim_restore(struct s2mpg10_meter *st)
{
	int ret;

	lockdep_assert_held(&st->lock);

	if (!st->dsm_trim_applied)
		return 0;

	ret = s2mpg10_meter_dsm_trim_write(st, st->dsm_trim_orig,
					   st->dsm_trim_adjusted);
	if (ret)
		return ret;

	st->dsm_trim_applied = false;
	return 0;
}

static void s2mpg10_meter_stop_action(void *data)
{
	struct s2mpg10_meter *st = data;

	guard(mutex)(&st->lock);

	s2mpg10_meter_stop(st);
	s2mpg10_meter_dsm_trim_restore(st);
}

static int s2mpg10_meter_hw_init(struct s2mpg10_meter *st)
{
	u8 lpf_coeff[S2MPG10_METER_NUM_SLOTS];
	unsigned int val;
	int ret;

	lockdep_assert_held(&st->lock);

	ret = s2mpg10_meter_stop(st);
	if (ret)
		return ret;

	ret = regmap_read(st->regmap, S2MPG10_METER_CTRL1, &val);
	if (ret)
		return ret;
	st->hw_int_rate = FIELD_GET(S2MPG10_METER_CTRL1_INT_SAMP_RATE, val);

	memset(lpf_coeff, S2MPG10_METER_LPF_C0_BYPASS, sizeof(lpf_coeff));
	ret = regmap_bulk_write(st->regmap, st->info->reg_lpf_coeff,
				lpf_coeff, sizeof(lpf_coeff));
	if (ret)
		return ret;

	/* Accumulate power on all slots */
	ret = regmap_write(st->regmap, st->info->reg_acc_mode, 0);
	if (ret)
		return ret;

	return s2mpg10_meter_dsm_trim_init(st);
}

static int s2mpg10_meter_ensure_hw_init(struct s2mpg10_meter *st)
{
	int max_reg, ret;

	lockdep_assert_held(&st->lock);

	if (!st->needs_hw_init)
		return 0;

	max_reg = regmap_get_max_register(st->regmap);
	if (max_reg >= 0) {
		ret = regcache_drop_region(st->regmap, 0, max_reg);
		if (ret)
			return ret;
	}

	ret = s2mpg10_meter_hw_init(st);
	if (ret)
		return ret;

	st->needs_hw_init = false;
	return 0;
}

static void s2mpg10_meter_refresh_work(struct work_struct *work)
{
	struct s2mpg10_meter *st = container_of(work, struct s2mpg10_meter,
						refresh_work.work);
	unsigned long delay;
	int ret;

	guard(mutex)(&st->lock);

	if (!st->running || !st->num_energy_slots)
		return;

	ret = s2mpg10_meter_latch(st, false);
	if (ret) {
		dev_err_ratelimited(st->dev,
				    "failed to latch accumulators: %d\n", ret);
		/* Retry quickly before the 20-bit sample counter can wrap */
		delay = HZ;
	} else {
		delay = s2mpg10_meter_refresh_delay(st);
	}

	schedule_delayed_work(&st->refresh_work, delay);
}

static void s2mpg10_meter_resume_work(struct work_struct *work)
{
	struct s2mpg10_meter *st = container_of(work, struct s2mpg10_meter,
						resume_work.work);
	unsigned long settle_us;
	int ret;

	guard(mutex)(&st->lock);

	if (!st->buffered || st->shutdown)
		return;

	if (!st->hw_enabled) {
		ret = s2mpg10_meter_ensure_hw_init(st);
		if (!ret)
			ret = s2mpg10_meter_enable_hw(st, st->slots,
						      st->num_slots,
						      &settle_us);
		if (ret) {
			dev_err_ratelimited(st->dev,
					    "failed to restart meter: %d\n",
					    ret);
			schedule_delayed_work(&st->resume_work, HZ);
			return;
		}

		schedule_delayed_work(&st->resume_work,
				      usecs_to_jiffies(settle_us) + 1);
		return;
	}

	if (st->num_energy_slots) {
		ret = s2mpg10_meter_latch(st, true);
		if (ret) {
			s2mpg10_meter_stop(st);
			dev_err_ratelimited(st->dev,
					    "failed to latch meter on resume: %d\n",
					    ret);
			schedule_delayed_work(&st->resume_work, HZ);
			return;
		}
	}

	st->hw_int_rate = st->int_rate;
	WRITE_ONCE(st->running, true);

	if (st->num_energy_slots)
		schedule_delayed_work(&st->refresh_work,
				      s2mpg10_meter_refresh_delay(st));
}

static int s2mpg10_meter_read_single(struct s2mpg10_meter *st,
				     struct iio_chan_spec const *chan, int *val)
{
	struct s2mpg10_meter_slot slot = {
		.muxsel = chan->type == IIO_VOLTAGE ?
			  st->volts[chan->address].muxsel :
			  st->rails[chan->address].muxsel,
		.lpf_current = chan->type != IIO_POWER,
	};
	u8 buf[S2MPG10_METER_LPF_BYTES];
	int ret, stop_ret;

	guard(mutex)(&st->lock);

	if (st->shutdown)
		return -ESHUTDOWN;

	ret = s2mpg10_meter_ensure_hw_init(st);
	if (ret)
		return ret;

	ret = s2mpg10_meter_start(st, &slot, 1);
	if (ret)
		return ret;

	ret = regmap_bulk_read(st->regmap, S2MPG10_METER_LPF_DATA_CH0_1,
			       buf, sizeof(buf));
	if (!ret)
		*val = get_unaligned_le24(buf) & S2MPG10_METER_LPF_MASK;

	stop_ret = s2mpg10_meter_stop(st);

	return ret ?: stop_ret;
}

static int s2mpg10_meter_read_raw(struct iio_dev *indio_dev,
				  struct iio_chan_spec const *chan,
				  int *val, int *val2, long mask)
{
	struct s2mpg10_meter *st = iio_priv(indio_dev);
	const struct s2mpg10_meter_rail *r;
	u32 rem;
	int ret;

	switch (mask) {
	case IIO_CHAN_INFO_RAW: {
		if (chan->type == IIO_ENERGY)
			return -EINVAL;

		IIO_DEV_ACQUIRE_DIRECT_MODE(indio_dev, claim);
		if (IIO_DEV_ACQUIRE_FAILED(claim))
			return -EBUSY;

		ret = s2mpg10_meter_read_single(st, chan, val);
		return ret ?: IIO_VAL_INT;
	}
	case IIO_CHAN_INFO_SCALE:
		switch (chan->type) {
		case IIO_VOLTAGE:
			*val = S2MPG10_METER_VOLTAGE_FS_MV;
			*val2 = S2MPG10_METER_ADC_MAX;
			return IIO_VAL_FRACTIONAL;
		case IIO_POWER:
			r = &st->rails[chan->address];
			*val = div_u64_rem(r->power_lsb_pw, NANO, &rem);
			*val2 = rem;
			return IIO_VAL_INT_PLUS_NANO;
		case IIO_CURRENT:
			r = &st->rails[chan->address];
			*val = div_u64_rem(r->current_lsb_pa, NANO, &rem);
			*val2 = rem;
			return IIO_VAL_INT_PLUS_NANO;
		case IIO_ENERGY:
			r = &st->rails[chan->address];
			iio_val_s64_decompose(r->power_lsb_pw, val, val2);
			return IIO_VAL_DECIMAL64_FEMTO;
		default:
			return -EINVAL;
		}
	case IIO_CHAN_INFO_SAMP_FREQ: {
		const int *freq;

		if (chan->type == IIO_ENERGY)
			return -EINVAL;

		if (s2mpg10_meter_is_ext_power(chan)) {
			const int *int_freq =
				s2mpg10_meter_int_freqs[READ_ONCE(st->int_rate)];
			const int *ext_freq =
				s2mpg10_meter_ext_freqs[READ_ONCE(st->ext_rate)];

			freq = s2mpg10_meter_freq_uhz(int_freq) <=
			       s2mpg10_meter_freq_uhz(ext_freq) ?
			       int_freq : ext_freq;
		} else if (s2mpg10_meter_is_ext_current(chan)) {
			freq = s2mpg10_meter_ext_freqs[READ_ONCE(st->ext_rate)];
		} else {
			freq = s2mpg10_meter_int_freqs[READ_ONCE(st->int_rate)];
		}

		*val = freq[0];
		*val2 = freq[1];
		return IIO_VAL_INT_PLUS_MICRO;
	}
	default:
		return -EINVAL;
	}
}

static int s2mpg10_meter_find_freq(const int table[][2], size_t n,
				   int val, int val2)
{
	for (size_t i = 0; i < n; i++) {
		if (table[i][0] == val && table[i][1] == val2)
			return i;
	}

	return -EINVAL;
}

static int s2mpg10_meter_write_raw(struct iio_dev *indio_dev,
				   struct iio_chan_spec const *chan,
				   int val, int val2, long mask)
{
	struct s2mpg10_meter *st = iio_priv(indio_dev);
	bool ext = s2mpg10_meter_is_ext_current(chan);
	int idx;

	if (mask != IIO_CHAN_INFO_SAMP_FREQ || chan->type == IIO_ENERGY ||
	    s2mpg10_meter_is_ext_power(chan))
		return -EINVAL;

	if (ext)
		idx = s2mpg10_meter_find_freq(s2mpg10_meter_ext_freqs,
					      ARRAY_SIZE(s2mpg10_meter_ext_freqs),
					      val, val2);
	else
		idx = s2mpg10_meter_find_freq(s2mpg10_meter_int_freqs,
					      ARRAY_SIZE(s2mpg10_meter_int_freqs),
					      val, val2);
	if (idx < 0)
		return idx;

	IIO_DEV_ACQUIRE_DIRECT_MODE(indio_dev, claim);
	if (IIO_DEV_ACQUIRE_FAILED(claim))
		return -EBUSY;

	guard(mutex)(&st->lock);

	if (ext)
		WRITE_ONCE(st->ext_rate, idx);
	else
		WRITE_ONCE(st->int_rate, idx);

	return 0;
}

static int s2mpg10_meter_write_raw_get_fmt(struct iio_dev *indio_dev,
					   struct iio_chan_spec const *chan,
					   long mask)
{
	if (mask != IIO_CHAN_INFO_SAMP_FREQ)
		return -EINVAL;

	return IIO_VAL_INT_PLUS_MICRO;
}

static int s2mpg10_meter_read_avail(struct iio_dev *indio_dev,
				    struct iio_chan_spec const *chan,
				    const int **vals, int *type, int *length,
				    long mask)
{
	if (mask != IIO_CHAN_INFO_SAMP_FREQ || chan->type == IIO_ENERGY ||
	    s2mpg10_meter_is_ext_power(chan))
		return -EINVAL;

	if (s2mpg10_meter_is_ext_current(chan)) {
		*vals = (const int *)s2mpg10_meter_ext_freqs;
		*length = 2 * ARRAY_SIZE(s2mpg10_meter_ext_freqs);
	} else {
		*vals = (const int *)s2mpg10_meter_int_freqs;
		*length = 2 * ARRAY_SIZE(s2mpg10_meter_int_freqs);
	}

	*type = IIO_VAL_INT_PLUS_MICRO;
	return IIO_AVAIL_LIST;
}

static int s2mpg10_meter_read_label(struct iio_dev *indio_dev,
				    struct iio_chan_spec const *chan,
				    char *label)
{
	struct s2mpg10_meter *st = iio_priv(indio_dev);

	if (chan->type == IIO_VOLTAGE)
		return sysfs_emit(label, "%s\n",
				  st->volts[chan->address].label);

	return sysfs_emit(label, "%s\n", st->rails[chan->address].label);
}

/*
 * Scan layout, scan_index == channel array index: power of all rails, current
 * of all rails, all voltages, energy of all rails, timestamp. Each element of
 * a buffer record is aligned to its own size. With all 32-bit elements before
 * the 64-bit energy elements, a record has at most one 4-byte gap, before the
 * first energy, and up to eight 32-bit values and eight energies fit into
 * s2mpg10_meter::scan.
 */
static unsigned int s2mpg10_meter_cur_base(const struct s2mpg10_meter *st)
{
	return st->num_rails;
}

static unsigned int s2mpg10_meter_volt_base(const struct s2mpg10_meter *st)
{
	return 2 * st->num_rails;
}

static unsigned int s2mpg10_meter_energy_base(const struct s2mpg10_meter *st)
{
	return 2 * st->num_rails + st->num_volts;
}

/*
 * Adds a slot for each rail in @mask that has energy selected or not
 * (@energy), and power or current selected or not (@sampled). Returns the new
 * number of slots, or -EINVAL.
 */
static int s2mpg10_meter_assign_rails(const struct s2mpg10_meter *st,
				      const unsigned long *mask, bool energy,
				      bool sampled,
				      struct s2mpg10_meter_slot *slots,
				      unsigned int num)
{
	unsigned int ebase = s2mpg10_meter_energy_base(st);
	unsigned int cbase = s2mpg10_meter_cur_base(st);

	for (unsigned int rail = 0; rail < st->num_rails; rail++) {
		bool cur = test_bit(cbase + rail, mask);
		bool power = test_bit(rail, mask);

		if (test_bit(ebase + rail, mask) != energy ||
		    (power || cur) != sampled)
			continue;

		/* One slot reports either the power or the current of a rail */
		if (power && cur)
			return -EINVAL;

		if (num == S2MPG10_METER_NUM_SLOTS)
			return -EINVAL;

		if (slots)
			slots[num] = (struct s2mpg10_meter_slot) {
				.muxsel = st->rails[rail].muxsel,
				.idx = rail,
				.lpf_current = cur,
			};
		num++;
	}

	return num;
}

/*
 * Returns the number of slots needed, or -EINVAL. @slots, @first_lpf and
 * @num_energy may be NULL. Slot order: rails with energy only, rails with
 * energy and power or current, rails with power or current only, voltages.
 * The accumulators to read are then in slots [0, *num_energy), and the
 * samples in slots [*first_lpf, number of slots).
 */
static int s2mpg10_meter_assign_slots(const struct s2mpg10_meter *st,
				      const unsigned long *mask,
				      struct s2mpg10_meter_slot *slots,
				      unsigned int *first_lpf,
				      unsigned int *num_energy)
{
	unsigned int vbase = s2mpg10_meter_volt_base(st);
	int num;

	num = s2mpg10_meter_assign_rails(st, mask, true, false, slots, 0);
	if (num < 0)
		return num;

	if (first_lpf)
		*first_lpf = num;

	num = s2mpg10_meter_assign_rails(st, mask, true, true, slots, num);
	if (num < 0)
		return num;

	if (num_energy)
		*num_energy = num;

	num = s2mpg10_meter_assign_rails(st, mask, false, true, slots, num);
	if (num < 0)
		return num;

	for (unsigned int v = 0; v < st->num_volts; v++) {
		if (!test_bit(vbase + v, mask))
			continue;

		if (num == S2MPG10_METER_NUM_SLOTS)
			return -EINVAL;

		if (slots)
			slots[num] = (struct s2mpg10_meter_slot) {
				.muxsel = st->volts[v].muxsel,
				.idx = v,
				.volt = true,
				.lpf_current = true,
			};
		num++;
	}

	return num;
}

static bool s2mpg10_meter_validate_scan_mask(struct iio_dev *indio_dev,
					     const unsigned long *mask)
{
	struct s2mpg10_meter *st = iio_priv(indio_dev);

	return s2mpg10_meter_assign_slots(st, mask, NULL, NULL, NULL) >= 0;
}

static int s2mpg10_meter_update_scan_mode(struct iio_dev *indio_dev,
					  const unsigned long *scan_mask)
{
	struct s2mpg10_meter_slot slots[S2MPG10_METER_NUM_SLOTS];
	struct s2mpg10_meter *st = iio_priv(indio_dev);
	unsigned int first_lpf, num_energy;
	int num;

	/* The IIO core does not call validate_scan_mask on compound masks */
	num = s2mpg10_meter_assign_slots(st, scan_mask, slots, &first_lpf,
					 &num_energy);
	if (num < 0)
		return num;

	guard(mutex)(&st->lock);

	memcpy(st->slots, slots, num * sizeof(*slots));
	st->num_energy_slots = num_energy;
	st->first_lpf_slot = first_lpf;
	st->num_slots = num;

	for (unsigned int i = 0; i < st->num_rails; i++)
		st->rails[i].slot = -1;

	for (unsigned int v = 0; v < st->num_volts; v++)
		st->volts[v].slot = -1;

	for (unsigned int s = 0; s < st->num_slots; s++) {
		const struct s2mpg10_meter_slot *slot = &st->slots[s];

		if (slot->volt)
			st->volts[slot->idx].slot = s;
		else
			st->rails[slot->idx].slot = s;
	}

	return 0;
}

static int s2mpg10_meter_fwnode_xlate(struct iio_dev *indio_dev,
				      const struct fwnode_reference_args *iiospec)
{
	enum iio_chan_type type;

	if (iiospec->nargs != 2)
		return -EINVAL;

	switch (iiospec->args[0]) {
	case S2MPG10_METER_POWER:
		type = IIO_POWER;
		break;
	case S2MPG10_METER_CURRENT:
		type = IIO_CURRENT;
		break;
	case S2MPG10_METER_ENERGY:
		type = IIO_ENERGY;
		break;
	case S2MPG10_METER_VOLTAGE:
		type = IIO_VOLTAGE;
		break;
	default:
		return -EINVAL;
	}

	for (unsigned int i = 0; i < indio_dev->num_channels; i++) {
		const struct iio_chan_spec *chan = &indio_dev->channels[i];

		if (chan->type == type && chan->channel >= 0 &&
		    (u64)chan->channel == iiospec->args[1])
			return i;
	}

	return -EINVAL;
}

static const struct iio_info s2mpg10_meter_iio_info = {
	.read_raw = s2mpg10_meter_read_raw,
	.write_raw = s2mpg10_meter_write_raw,
	.write_raw_get_fmt = s2mpg10_meter_write_raw_get_fmt,
	.read_avail = s2mpg10_meter_read_avail,
	.read_label = s2mpg10_meter_read_label,
	.update_scan_mode = s2mpg10_meter_update_scan_mode,
	.fwnode_xlate = s2mpg10_meter_fwnode_xlate,
};

static int s2mpg10_meter_postenable(struct iio_dev *indio_dev)
{
	struct s2mpg10_meter *st = iio_priv(indio_dev);
	int ret;

	guard(mutex)(&st->lock);

	if (st->shutdown)
		return -ESHUTDOWN;

	ret = s2mpg10_meter_ensure_hw_init(st);
	if (ret)
		return ret;

	ret = s2mpg10_meter_start(st, st->slots, st->num_slots);
	if (ret)
		return ret;

	if (st->num_energy_slots) {
		ret = s2mpg10_meter_latch(st, true);
		if (ret) {
			s2mpg10_meter_stop(st);
			return ret;
		}

		memset(st->energy, 0, sizeof(st->energy));
	}

	st->buffered = true;
	WRITE_ONCE(st->running, true);

	if (st->num_energy_slots)
		schedule_delayed_work(&st->refresh_work,
				      s2mpg10_meter_refresh_delay(st));
	return 0;
}

static int s2mpg10_meter_predisable(struct iio_dev *indio_dev)
{
	struct s2mpg10_meter *st = iio_priv(indio_dev);

	cancel_delayed_work_sync(&st->resume_work);
	cancel_delayed_work_sync(&st->refresh_work);

	guard(mutex)(&st->lock);

	if (st->shutdown)
		return 0;

	st->buffered = false;
	WRITE_ONCE(st->running, false);
	return s2mpg10_meter_stop(st);
}

static const struct iio_buffer_setup_ops s2mpg10_meter_buffer_ops = {
	.postenable = s2mpg10_meter_postenable,
	.predisable = s2mpg10_meter_predisable,
	.validate_scan_mask = s2mpg10_meter_validate_scan_mask,
};

static void s2mpg10_meter_capture_sample(struct s2mpg10_meter *st,
					 struct iio_dev *indio_dev)
{
	u8 lpf[S2MPG10_METER_NUM_SLOTS * S2MPG10_METER_LPF_BYTES];
	unsigned int bit, w = 0;
	int ret;
	s64 ts;

	guard(mutex)(&st->lock);

	if (!st->running)
		return;

	/*
	 * Capture right before ASYNC_RD/LPF reads so the timestamp aligns
	 * with the accumulator latch without fsleep/bus-read jitter.
	 */
	ts = iio_get_time_ns(indio_dev);

	if (st->num_energy_slots) {
		ret = s2mpg10_meter_latch(st, false);
		if (ret) {
			dev_err_ratelimited(st->dev,
					    "failed to latch accumulators: %d\n",
					    ret);
			return;
		}
	}

	for (unsigned int slot = st->first_lpf_slot; slot < st->num_slots;
	     slot += S2MPG10_METER_LPF_SLOTS_PER_READ) {
		unsigned int n = min(st->num_slots - slot,
				     S2MPG10_METER_LPF_SLOTS_PER_READ);

		ret = regmap_bulk_read(st->regmap,
				       S2MPG10_METER_LPF_DATA_CH0_1 +
				       slot * S2MPG10_METER_LPF_BYTES,
				       &lpf[slot * S2MPG10_METER_LPF_BYTES],
				       n * S2MPG10_METER_LPF_BYTES);
		if (ret) {
			dev_err_ratelimited(st->dev,
					    "failed to read slot %u: %d\n",
					    slot, ret);
			return;
		}
	}

	memset(st->scan, 0, sizeof(st->scan));
	iio_for_each_active_channel(indio_dev, bit) {
		/* Array index == scan_index, see build_channels() */
		const struct iio_chan_spec *chan = &indio_dev->channels[bit];
		unsigned int slot = chan->type == IIO_VOLTAGE ?
				    st->volts[chan->address].slot :
				    st->rails[chan->address].slot;

		if (chan->type == IIO_ENERGY) {
			w = ALIGN(w, sizeof(u64) / sizeof(u32));
			memcpy(&st->scan[w], &st->energy[slot], sizeof(u64));
			w += sizeof(u64) / sizeof(u32);
		} else {
			const u8 *p = &lpf[slot * S2MPG10_METER_LPF_BYTES];

			st->scan[w++] = get_unaligned_le24(p) &
					S2MPG10_METER_LPF_MASK;
		}
	}

	iio_push_to_buffers_with_ts(indio_dev, st->scan, sizeof(st->scan), ts);
}

static irqreturn_t s2mpg10_meter_trigger_handler(int irq, void *p)
{
	struct iio_poll_func *pf = p;
	struct iio_dev *indio_dev = pf->indio_dev;
	struct s2mpg10_meter *st = iio_priv(indio_dev);

	/*
	 * Skip triggers during asynchronous post-resume settling rather than
	 * blocking here and stalling shared triggers or task freezing.
	 */
	if (READ_ONCE(st->running))
		s2mpg10_meter_capture_sample(st, indio_dev);

	iio_trigger_notify_done(indio_dev->trig);
	return IRQ_HANDLED;
}

static int s2mpg10_meter_find_input_idx(const struct s2mpg10_meter_info *info,
					u32 reg)
{
	for (unsigned int i = 0; i < info->num_inputs; i++) {
		if (info->inputs[i].id == reg)
			return i;
	}

	return -EINVAL;
}

static int s2mpg10_meter_init_ext_rail(struct s2mpg10_meter *st,
				       struct fwnode_handle *child,
				       struct s2mpg10_meter_rail *r, u32 reg)
{
	unsigned int idx = reg - S2MPG10_METER_EXT1;
	u64 num_i, num_p, den;
	u32 shunt;
	int ret;

	ret = fwnode_property_read_u32(child, "shunt-resistor-micro-ohms",
				       &shunt);
	if (ret || !shunt)
		return dev_err_probe(st->dev, ret ?: -EINVAL,
				     "invalid shunt for channel %#x\n", reg);

	num_i = (u64)S2MPG10_METER_VSHUNT_FS_UV * PICO;
	r->current_lsb_pa = DIV64_U64_ROUND_CLOSEST(num_i,
						    (u64)S2MPG10_METER_ADC_MAX *
						    shunt);

	num_p = ((u64)S2MPG10_METER_VSHUNT_FS_UV * S2MPG10_METER_VBUS_FS_UV *
		 MICRO) << S2MPG10_METER_EXT_POWER_SHIFT;
	den = (u64)S2MPG10_METER_ADC_MAX * S2MPG10_METER_ADC_MAX * shunt;
	r->power_lsb_pw = DIV64_U64_ROUND_CLOSEST(num_p, den);

	r->id = reg;
	r->muxsel = S2MPG10_METER_MUXSEL_EXT_FIRST + idx;
	r->slot = -1;
	r->label = st->info->ext_names[idx];

	return 0;
}

static int s2mpg10_meter_parse_dt(struct s2mpg10_meter *st)
{
	struct s2mpg10_meter_rail ext[S2MPG10_METER_NUM_EXT] = { };
	struct device *dev = st->dev;
	u64 seen_int = 0;

	st->rails = devm_kzalloc_objs(dev, *st->rails,
				      st->info->num_inputs + S2MPG10_METER_NUM_EXT);
	if (!st->rails)
		return -ENOMEM;

	for (unsigned int i = 0; i < st->info->num_inputs; i++) {
		st->rails[i] = (struct s2mpg10_meter_rail) {
			.label = st->info->inputs[i].name,
			.current_lsb_pa = st->info->inputs[i].current_lsb_pa,
			.power_lsb_pw = st->info->inputs[i].power_lsb_pw,
			.id = st->info->inputs[i].id,
			.muxsel = st->info->inputs[i].muxsel,
			.slot = -1,
		};
	}
	st->num_rails = st->info->num_inputs;

	device_for_each_child_node_scoped(dev, child) {
		struct s2mpg10_meter_rail *r;
		u32 reg;
		int ret;

		ret = fwnode_property_read_u32(child, "reg", &reg);
		if (ret)
			return dev_err_probe(dev, ret,
					     "failed to read channel reg\n");

		if (reg >= S2MPG10_METER_EXT1 &&
		    reg <= S2MPG10_METER_EXT3) {
			unsigned int idx = reg - S2MPG10_METER_EXT1;

			r = &ext[idx];
			if (r->muxsel)
				return dev_err_probe(dev, -EINVAL,
						     "duplicate channel %#x\n",
						     reg);

			ret = s2mpg10_meter_init_ext_rail(st, child, r, reg);
			if (ret)
				return ret;
		} else {
			int idx = s2mpg10_meter_find_input_idx(st->info, reg);

			if (idx < 0)
				return dev_err_probe(dev, -EINVAL,
						     "invalid input %#x\n",
						     reg);

			if (seen_int & BIT_ULL(idx))
				return dev_err_probe(dev, -EINVAL,
						     "duplicate channel %#x\n",
						     reg);
			seen_int |= BIT_ULL(idx);

			r = &st->rails[idx];
		}

		if (fwnode_property_present(child, "label")) {
			ret = fwnode_property_read_string(child, "label",
							  &r->label);
			if (ret)
				return dev_err_probe(dev, ret,
						     "invalid label for channel %#x\n",
						     reg);
		}
	}

	st->volts[st->num_volts++] = (struct s2mpg10_meter_volt) {
		.label = "vbat",
		.muxsel = S2MPG10_METER_MUXSEL_VBAT,
		.channel = S2MPG10_METER_VBAT,
		.slot = -1,
	};

	for (unsigned int i = 0; i < S2MPG10_METER_NUM_EXT; i++) {
		if (!ext[i].muxsel)
			continue;

		/* VSEN_P is only meaningful with a shunt connected */
		st->volts[st->num_volts++] = (struct s2mpg10_meter_volt) {
			.label = ext[i].label,
			.muxsel = S2MPG10_METER_MUXSEL_VSENP_FIRST + i,
			.channel = ext[i].id,
			.slot = -1,
		};
		st->rails[st->num_rails++] = ext[i];
	}

	return 0;
}

static int s2mpg10_meter_build_channels(struct s2mpg10_meter *st,
					struct iio_dev *indio_dev)
{
	long lpf_sep = BIT(IIO_CHAN_INFO_RAW) | BIT(IIO_CHAN_INFO_SCALE) |
		       BIT(IIO_CHAN_INFO_SAMP_FREQ);
	unsigned int ebase = s2mpg10_meter_energy_base(st);
	unsigned int vbase = s2mpg10_meter_volt_base(st);
	unsigned int cbase = s2mpg10_meter_cur_base(st);
	long freq_avail = BIT(IIO_CHAN_INFO_SAMP_FREQ);
	struct iio_chan_spec *chans;
	unsigned int num_chans;

	num_chans = ebase + st->num_rails + 1;
	chans = devm_kzalloc_objs(st->dev, *chans, num_chans);
	if (!chans)
		return -ENOMEM;

	/* See s2mpg10_meter_cur_base() for the layout */
	for (unsigned int i = 0; i < st->num_rails; i++) {
		const struct s2mpg10_meter_rail *r = &st->rails[i];
		bool ext = r->muxsel >= S2MPG10_METER_MUXSEL_EXT_FIRST;

		chans[i] = (struct iio_chan_spec) {
			.type = IIO_POWER,
			.indexed = 1,
			.channel = r->id,
			.address = i,
			.scan_index = i,
			.scan_type = {
				.sign = 'u',
				.realbits = 21,
				.storagebits = 32,
				.endianness = IIO_CPU,
			},
			.info_mask_separate = lpf_sep,
			.info_mask_separate_available = ext ? 0 : freq_avail,
		};

		chans[cbase + i] = (struct iio_chan_spec) {
			.type = IIO_CURRENT,
			.indexed = 1,
			.channel = r->id,
			.address = i,
			.scan_index = cbase + i,
			.scan_type = {
				.sign = 'u',
				.realbits = 12,
				.storagebits = 32,
				.endianness = IIO_CPU,
			},
			.info_mask_separate = lpf_sep,
			.info_mask_separate_available = freq_avail,
		};

		chans[ebase + i] = (struct iio_chan_spec) {
			.type = IIO_ENERGY,
			.indexed = 1,
			.channel = r->id,
			.address = i,
			.scan_index = ebase + i,
			.scan_type = {
				.sign = 'u',
				.realbits = 64,
				.storagebits = 64,
				.endianness = IIO_CPU,
			},
			.info_mask_separate = BIT(IIO_CHAN_INFO_SCALE),
		};
	}

	for (unsigned int v = 0; v < st->num_volts; v++) {
		chans[vbase + v] = (struct iio_chan_spec) {
			.type = IIO_VOLTAGE,
			.indexed = 1,
			.channel = st->volts[v].channel,
			.address = v,
			.scan_index = vbase + v,
			.scan_type = {
				.sign = 'u',
				.realbits = 12,
				.storagebits = 32,
				.endianness = IIO_CPU,
			},
			.info_mask_separate = lpf_sep,
			.info_mask_separate_available = freq_avail,
		};
	}

	chans[num_chans - 1] = IIO_CHAN_SOFT_TIMESTAMP(num_chans - 1);

	indio_dev->channels = chans;
	indio_dev->num_channels = num_chans;

	return 0;
}

static int s2mpg10_meter_probe(struct platform_device *pdev)
{
	const struct s2mpg10_meter_info *info;
	struct device *dev = &pdev->dev;
	struct iio_dev *indio_dev;
	struct s2mpg10_meter *st;
	struct regmap *regmap;
	int ret;

	info = device_get_match_data(dev);
	if (!info) {
		const struct platform_device_id *id = platform_get_device_id(pdev);

		if (id)
			info = (const struct s2mpg10_meter_info *)id->driver_data;
	}
	if (!info)
		return -ENODEV;

	regmap = dev_get_regmap(dev->parent, "meter");
	if (!regmap)
		return dev_err_probe(dev, -ENODEV,
				     "failed to get meter regmap\n");

	indio_dev = devm_iio_device_alloc(dev, sizeof(*st));
	if (!indio_dev)
		return -ENOMEM;

	st = iio_priv(indio_dev);
	st->dev = dev;
	st->regmap = regmap;
	st->info = info;
	st->int_rate = S2MPG10_METER_INT_RATE_DEFAULT;
	st->ext_rate = S2MPG10_METER_EXT_RATE_DEFAULT;

	ret = devm_mutex_init(dev, &st->lock);
	if (ret)
		return ret;

	ret = s2mpg10_meter_parse_dt(st);
	if (ret)
		return ret;

	ret = devm_add_action_or_reset(dev, s2mpg10_meter_stop_action, st);
	if (ret)
		return ret;

	scoped_guard(mutex, &st->lock) {
		ret = s2mpg10_meter_hw_init(st);
		if (ret)
			return dev_err_probe(dev, ret,
					     "failed to initialize meter\n");
	}

	ret = devm_delayed_work_autocancel(dev, &st->refresh_work,
					   s2mpg10_meter_refresh_work);
	if (ret)
		return ret;

	ret = devm_delayed_work_autocancel(dev, &st->resume_work,
					   s2mpg10_meter_resume_work);
	if (ret)
		return ret;

	ret = s2mpg10_meter_build_channels(st, indio_dev);
	if (ret)
		return ret;

	indio_dev->name = info->name;
	indio_dev->info = &s2mpg10_meter_iio_info;
	indio_dev->modes = INDIO_DIRECT_MODE;

	ret = devm_iio_triggered_buffer_setup(dev, indio_dev, NULL,
					      s2mpg10_meter_trigger_handler,
					      &s2mpg10_meter_buffer_ops);
	if (ret)
		return ret;

	platform_set_drvdata(pdev, st);

	return devm_iio_device_register(dev, indio_dev);
}

static int s2mpg10_meter_restart_async(struct s2mpg10_meter *st)
{
	unsigned long settle_us;
	int ret;

	lockdep_assert_held(&st->lock);

	ret = s2mpg10_meter_ensure_hw_init(st);
	if (!ret)
		ret = s2mpg10_meter_enable_hw(st, st->slots, st->num_slots,
					      &settle_us);
	if (ret) {
		/* Retry until the bus recovers so the buffer does not stall */
		schedule_delayed_work(&st->resume_work, HZ);
		return ret;
	}

	schedule_delayed_work(&st->resume_work,
			      usecs_to_jiffies(settle_us) + 1);
	return 0;
}

static int s2mpg10_meter_suspend(struct device *dev)
{
	struct s2mpg10_meter *st = dev_get_drvdata(dev);
	int ret, restart_ret;

	cancel_delayed_work_sync(&st->resume_work);
	cancel_delayed_work_sync(&st->refresh_work);

	guard(mutex)(&st->lock);

	if (!st->buffered)
		return 0;

	if (st->running) {
		if (st->num_energy_slots) {
			ret = s2mpg10_meter_latch(st, false);
			if (ret)
				dev_warn(dev,
					 "failed to latch accumulators on suspend: %d\n",
					 ret);
		}

		WRITE_ONCE(st->running, false);
	}

	ret = s2mpg10_meter_stop(st);
	if (ret) {
		/*
		 * s2mpg10_meter_stop() may have cleared METER_EN before
		 * failing; restart the meter if the bus recovers.
		 */
		restart_ret = s2mpg10_meter_restart_async(st);
		if (restart_ret)
			dev_err(dev,
				"failed to restart meter after suspend error: %d\n",
				restart_ret);
		return ret;
	}

	return 0;
}

static int s2mpg10_meter_resume(struct device *dev)
{
	struct s2mpg10_meter *st = dev_get_drvdata(dev);
	int ret;

	guard(mutex)(&st->lock);

	if (!st->buffered)
		return 0;

	ret = s2mpg10_meter_restart_async(st);
	if (ret) {
		dev_err(dev, "failed to restart meter on resume: %d\n", ret);
		return ret;
	}

	return 0;
}

static int s2mpg10_meter_poweroff(struct device *dev)
{
	struct s2mpg10_meter *st = dev_get_drvdata(dev);
	int ret, restart_ret;

	ret = s2mpg10_meter_suspend(dev);
	if (ret)
		return ret;

	guard(mutex)(&st->lock);

	ret = s2mpg10_meter_dsm_trim_restore(st);
	if (ret) {
		dev_err(dev, "failed to restore DSM trim on poweroff: %d\n",
			ret);
		if (st->buffered) {
			restart_ret = s2mpg10_meter_restart_async(st);
			if (restart_ret)
				dev_err(dev,
					"failed to restart meter after poweroff error: %d\n",
					restart_ret);
		}
		return ret;
	}

	return 0;
}

static int s2mpg10_meter_restore(struct device *dev)
{
	struct s2mpg10_meter *st = dev_get_drvdata(dev);
	int ret;

	guard(mutex)(&st->lock);

	/*
	 * The boot kernel or a power-off cycle may have changed or reset the
	 * PMIC registers; clear dsm_trim_applied so hw_init() reads fresh.
	 */
	st->dsm_trim_applied = false;
	st->needs_hw_init = true;
	ret = s2mpg10_meter_ensure_hw_init(st);
	if (ret) {
		dev_err(dev, "failed to reinitialize meter on restore: %d\n",
			ret);
		if (st->buffered)
			schedule_delayed_work(&st->resume_work, HZ);
		return ret;
	}

	if (!st->buffered)
		return 0;

	ret = s2mpg10_meter_restart_async(st);
	if (ret) {
		dev_err(dev, "failed to restart meter on restore: %d\n", ret);
		return ret;
	}

	return 0;
}

static void s2mpg10_meter_shutdown(struct platform_device *pdev)
{
	struct s2mpg10_meter *st = platform_get_drvdata(pdev);

	scoped_guard(mutex, &st->lock) {
		st->shutdown = true;
		st->buffered = false;
		WRITE_ONCE(st->running, false);
		s2mpg10_meter_stop(st);
		s2mpg10_meter_dsm_trim_restore(st);
	}

	disable_delayed_work_sync(&st->resume_work);
	disable_delayed_work_sync(&st->refresh_work);
}

static const struct dev_pm_ops s2mpg10_meter_pm_ops = {
	.suspend = s2mpg10_meter_suspend,
	.resume = s2mpg10_meter_resume,
	.freeze = s2mpg10_meter_poweroff,
	.thaw = s2mpg10_meter_restore,
	.poweroff = s2mpg10_meter_poweroff,
	.restore = s2mpg10_meter_restore,
};

static const struct of_device_id s2mpg10_meter_of_match[] = {
	{ .compatible = "samsung,s2mpg10-meter", .data = &s2mpg10_meter_info },
	{ .compatible = "samsung,s2mpg11-meter", .data = &s2mpg11_meter_info },
	{ }
};
MODULE_DEVICE_TABLE(of, s2mpg10_meter_of_match);

static const struct platform_device_id s2mpg10_meter_id[] = {
	{ "s2mpg10-meter", (kernel_ulong_t)&s2mpg10_meter_info },
	{ "s2mpg11-meter", (kernel_ulong_t)&s2mpg11_meter_info },
	{ }
};
MODULE_DEVICE_TABLE(platform, s2mpg10_meter_id);

static struct platform_driver s2mpg10_meter_driver = {
	.driver = {
		.name = "s2mpg10-meter",
		.of_match_table = s2mpg10_meter_of_match,
		.pm = pm_sleep_ptr(&s2mpg10_meter_pm_ops),
	},
	.probe = s2mpg10_meter_probe,
	.shutdown = s2mpg10_meter_shutdown,
	.id_table = s2mpg10_meter_id,
};
module_platform_driver(s2mpg10_meter_driver);

MODULE_AUTHOR("André Draszik <andre.draszik@linaro.org>");
MODULE_DESCRIPTION("Samsung S2MPG10/S2MPG11 PMIC power meter driver");
MODULE_LICENSE("GPL");
