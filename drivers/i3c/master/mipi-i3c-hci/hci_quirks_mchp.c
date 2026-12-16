// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * I3C HCI Microchip Quirks
 *
 * Copyright (C) 2026 Microchip Technology Inc. and its subsidiaries
 *
 * Author: Manikandan Muralidharan <manikandan.m@microchip.com>
 */

#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/i3c/master.h>
#include <linux/math.h>
#include <linux/minmax.h>
#include <linux/time64.h>
#include "hci.h"

/* Clock order fixed by the binding: pclk, gclk */
#define MCHP_GCLK_IDX			1

#define SCL_I3C_TIMING_HCNT		W0_MASK(23, 16)
#define SCL_I3C_TIMING_LCNT		W0_MASK(7, 0)

/*
 * Microchip I3CC extended low-count timing (not part of the HCI standard).
 * Each SDRx mode reuses the push-pull SCL-high count and stretches only the
 * SCL-low period through its own field.
 */
#define MCHP_SCL_EXT_LCNT_TIMING	0x228
#define MCHP_EXT_LCNT_SDR4		W0_MASK(31, 24)
#define MCHP_EXT_LCNT_SDR3		W0_MASK(23, 16)
#define MCHP_EXT_LCNT_SDR2		W0_MASK(15, 8)
#define MCHP_EXT_LCNT_SDR1		W0_MASK(7, 0)

#define MCHP_BUS_FREE_TIMING		0x234
#define MCHP_BUS_I3C_MST_FREE		W0_MASK(15, 0)

/* I2C Standard-mode rate, and minimum bus free time (tBUF) per I2C mode */
#define MCHP_I2C_SM_SCL_MAX_RATE	100000
#define MCHP_I2C_SM_TBUF_MIN_NS		4700
#define MCHP_I2C_FMP_TBUF_MIN_NS	500

/* SDR1..SDR4 target SCL rates (Hz) */
#define MCHP_I3C_SDR1_SCL_RATE		8000000
#define MCHP_I3C_SDR2_SCL_RATE		6000000
#define MCHP_I3C_SDR3_SCL_RATE		4000000
#define MCHP_I3C_SDR4_SCL_RATE		2000000

#define MCHP_SCL_CNT_MIN		1
#define MCHP_SCL_CNT_MAX		0xff	/* each count field is 8 bits */

/*
 * Cycles for one half of an SCL period.
 *
 * @core_rate: I3C peripheral (generic) clock rate
 * @scl_rate:  target rate for the phase/mode being programmed
 * @base:      cycles already used by the opposite half of the period
 *
 * Returns round_up(core_rate / scl_rate) - base, clamped to a non-zero
 * 8-bit count. Shared by the PP low, OD high, and SDR1..4 extended low counts.
 */
static u8 mchp_scl_cnt(unsigned long core_rate, unsigned long scl_rate, u8 base)
{
	u32 period = DIV_ROUND_UP(core_rate, scl_rate);

	if (period <= base)
		return MCHP_SCL_CNT_MIN;

	return min(period - base, MCHP_SCL_CNT_MAX);
}

/*
 * Bus free count: the open-drain low period on a pure bus, the I2C bus free
 * time (tBUF) of the configured I2C mode on a mixed bus.
 */
static u16 mchp_bus_free_cnt(struct i3c_bus *bus, unsigned long core_rate,
			     unsigned long i2c_rate, u8 od_lcnt)
{
	unsigned int tbuf_ns;

	if (bus->mode == I3C_BUS_MODE_PURE)
		return od_lcnt;

	if (i2c_rate > I3C_BUS_I2C_FM_SCL_MAX_RATE)
		tbuf_ns = MCHP_I2C_FMP_TBUF_MIN_NS;
	else if (i2c_rate > MCHP_I2C_SM_SCL_MAX_RATE)
		tbuf_ns = I3C_BUS_TBUF_MIXED_FM_MIN_NS;
	else
		tbuf_ns = MCHP_I2C_SM_TBUF_MIN_NS;

	return min(DIV_ROUND_UP_ULL((u64)tbuf_ns * core_rate, NSEC_PER_SEC),
		   FIELD_MAX(MCHP_BUS_I3C_MST_FREE));
}

int mchp_cfg_od_pp_timing(struct i3c_hci *hci)
{
	struct i3c_bus *bus = &hci->master.bus;
	unsigned long core_rate, i2c_rate;
	u32 ext_lcnt;
	u8 hcnt, lcnt;

	/* SCL rates are only known once the bus mode has been set */
	if (!bus->scl_rate.i3c)
		return 0;

	core_rate = clk_get_rate(hci->clks[MCHP_GCLK_IDX].clk);
	if (!core_rate)
		return -EINVAL;

	/* A pure I3C bus leaves the I2C rate unset, run open-drain at FM+ */
	i2c_rate = bus->scl_rate.i2c ?: I3C_BUS_I2C_FM_PLUS_SCL_MAX_RATE;

	/*
	 * Push-pull timing. SCL-high is time-bounded (kept below the 50 ns I2C
	 * spike-filter threshold so legacy I2C targets ignore the fast I3C
	 * clock); the low half then fills the rest of the I3C SCL period.
	 */
	hcnt = clamp(DIV_ROUND_UP_ULL((u64)I3C_BUS_THIGH_MIXED_MAX_NS * core_rate,
				      NSEC_PER_SEC) - 1,
		     MCHP_SCL_CNT_MIN, MCHP_SCL_CNT_MAX);
	lcnt = mchp_scl_cnt(core_rate, bus->scl_rate.i3c, hcnt);
	reg_write(HCI_SCL_I3C_PP_TIMING,
		  FIELD_PREP(SCL_I3C_TIMING_HCNT, hcnt) |
		  FIELD_PREP(SCL_I3C_TIMING_LCNT, lcnt));

	/*
	 * SDR1..SDR4 extended low counts. The SCL-high count is reused
	 * unchanged; EXT_LCNT_x is the total SDRx low count, so that
	 * period = PP_HCNT + EXT_LCNT_x.
	 */
	ext_lcnt = FIELD_PREP(MCHP_EXT_LCNT_SDR4,
			      mchp_scl_cnt(core_rate, MCHP_I3C_SDR4_SCL_RATE, hcnt)) |
		   FIELD_PREP(MCHP_EXT_LCNT_SDR3,
			      mchp_scl_cnt(core_rate, MCHP_I3C_SDR3_SCL_RATE, hcnt)) |
		   FIELD_PREP(MCHP_EXT_LCNT_SDR2,
			      mchp_scl_cnt(core_rate, MCHP_I3C_SDR2_SCL_RATE, hcnt)) |
		   FIELD_PREP(MCHP_EXT_LCNT_SDR1,
			      mchp_scl_cnt(core_rate, MCHP_I3C_SDR1_SCL_RATE, hcnt));
	reg_write(MCHP_SCL_EXT_LCNT_TIMING, ext_lcnt);

	/* Open-drain timing, ~50% duty derived from the I2C SCL rate */
	lcnt = mchp_scl_cnt(core_rate, 2 * i2c_rate, 0);
	hcnt = mchp_scl_cnt(core_rate, i2c_rate, lcnt);
	reg_write(HCI_SCL_I3C_OD_TIMING,
		  FIELD_PREP(SCL_I3C_TIMING_HCNT, hcnt) |
		  FIELD_PREP(SCL_I3C_TIMING_LCNT, lcnt));

	reg_write(MCHP_BUS_FREE_TIMING,
		  FIELD_PREP(MCHP_BUS_I3C_MST_FREE,
			     mchp_bus_free_cnt(bus, core_rate, i2c_rate, lcnt)));

	return 0;
}
