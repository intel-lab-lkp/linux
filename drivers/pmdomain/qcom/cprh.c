// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2013-2020, The Linux Foundation. All rights reserved.
 * Copyright (c) 2019 Linaro Limited
 * Copyright (c) 2021, AngeloGioacchino Del Regno
 *                     <angelogioacchino.delregno@somainline.org>
 */

#include <linux/bitfield.h>
#include <linux/bitops.h>
#include <linux/clk.h>
#include <linux/debugfs.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/nvmem-consumer.h>
#include <linux/of_device.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_opp.h>
#include <linux/slab.h>
#include <linux/soc/qcom/smem.h>
#include <linux/soc/qcom/socinfo.h>
#include <linux/string.h>
#include <linux/units.h>
#include <soc/qcom/cpr.h>

#include "cpr-common.h"
#include "cpr3-regs.h"

#define CPRH_CPR_VERSION_4P5			0x40050000
#define CPRH_DELTA_QUOT_STEP_FACTOR		4

/* CPR4 controller specific registers and bit definitions */
#define CPR4_REG_CPR_TIMER_CLAMP			0x10
#define CPR4_CPR_TIMER_CLAMP_THREAD_AGGREGATION_EN	BIT(27)

#define CPR4_REG_MISC				0x700
#define CPR4_MISC_RESET_STEP_QUOT_LOOP_EN	BIT(2)
#define CPR4_MISC_THREAD_HAS_ALWAYS_VOTE_EN	BIT(3)

#define CPR4_REG_SAW_ERROR_STEP_LIMIT		0x7A4
#define CPR4_SAW_ERROR_STEP_LIMIT_UP_MASK	GENMASK(4, 0)
#define CPR4_SAW_ERROR_STEP_LIMIT_UP_SHIFT	0
#define CPR4_SAW_ERROR_STEP_LIMIT_DN_MASK	GENMASK(9, 5)
#define CPR4_SAW_ERROR_STEP_LIMIT_DN_SHIFT	5

#define CPR4_REG_MARGIN_TEMP_CORE_TIMERS			0x7A8
#define CPR4_MARGIN_TEMP_CORE_TIMERS_SETTLE_VOLTAGE_COUNT_MASK	GENMASK(28, 18)
#define CPR4_MARGIN_TEMP_CORE_TIMERS_SETTLE_VOLTAGE_COUNT_SHFT	18

#define CPR4_REG_MARGIN_ADJ_CTL				0x7F8
#define CPR4_MARGIN_ADJ_HW_CLOSED_LOOP_EN		BIT(4)
#define CPR4_MARGIN_ADJ_PER_RO_KV_MARGIN_EN		BIT(7)
#define CPR4_MARGIN_ADJ_PMIC_STEP_SIZE_MASK		GENMASK(16, 12)
#define CPR4_MARGIN_ADJ_PMIC_STEP_SIZE_SHIFT		12

/* CPRh controller specific registers and bit definitions */
#define __CPRH_REG_CORNER(rbase, tbase, tid, cnum) ((rbase) + (tbase) * (tid) + 0x4 * (cnum))
#define CPRH_REG_CORNER(d, t, c) __CPRH_REG_CORNER((d)->reg_corner, (d)->reg_corner_tid, t, c)

#define CPRH_CTL_OSM_ENABLED			BIT(0)
#define CPRH_CTL_BASE_VOLTAGE_MASK		GENMASK(10, 1)
#define CPRH_CTL_BASE_VOLTAGE_SHIFT		1
#define CPRH_CTL_MODE_SWITCH_DELAY_MASK		GENMASK(24, 17)
#define CPRH_CTL_MODE_SWITCH_DELAY_SHIFT	17
#define CPRH_CTL_VOLTAGE_MULTIPLIER_MASK	GENMASK(28, 25)
#define CPRH_CTL_VOLTAGE_MULTIPLIER_SHIFT	25

#define CPRH_CORNER_INIT_VOLTAGE_MASK		GENMASK(7, 0)
#define CPRH_CORNER_FLOOR_VOLTAGE_MASK		GENMASK(15, 8)
#define CPRH_CORNER_QUOT_DELTA_MASK		GENMASK(24, 16)
#define CPRH_CORNER_RO_SEL_MASK			GENMASK(28, 25)
#define CPRH_CORNER_CPR_CL_DISABLE		BIT(29)

#define CPRH_CORNER_INIT_VOLTAGE_MAX_VALUE	255
#define CPRH_CORNER_FLOOR_VOLTAGE_MAX_VALUE	255
#define CPRH_CORNER_QUOT_DELTA_MAX_VALUE	511

#define CPRH_MAX_FUSE_CORNERS			5

/**
 * struct cprh_vadj - speed bin specific adjustment of a corner
 * @bins:  speed bins using the adjustment
 * @level: level of the corner
 * @oloop: open-loop voltage adjustment
 * @cloop: closed-loop voltage adjustment
 */
struct cprh_vadj {
	u8 bins;
	u8 level;
	int oloop;
	int cloop;
};

/**
 * struct cprh_vlimit - speed bin specific voltage limits of a corner
 * @bins:    speed bins using the limits
 * @level:   level of the corner
 * @ceiling: highest voltage
 * @floor:   lowest voltage
 * @range:   largest floor to ceiling distance
 */
struct cprh_vlimit {
	u8 bins;
	u8 level;
	int ceiling;
	int floor;
	int range;
};

/**
 * struct cprh_speed_bin - speed bin specific fuse corner parameters
 * @bins:      speed bins using the parameters
 * @fmax_khz:  frequency of the highest corner of each fuse corner
 * @ref_uV:    reference voltage of each fuse corner, 0 for the default one
 */
struct cprh_speed_bin {
	u8 bins;
	u32 fmax_khz[CPRH_MAX_FUSE_CORNERS];
	int ref_uV[CPRH_MAX_FUSE_CORNERS];
};

/*
 * struct cpr_thread_desc - CPR Thread-specific parameters
 *
 * @controller_id:      Identifier of the CPR controller expected by the HW
 * @hw_tid:             Identifier of the CPR thread expected by the HW
 * @ro_scaling_factor:  Scaling factor for each ring oscillator entry
 * @ro_scaling_factor_common: Whether the ro_scaling_factor value is common for all fuses
 * @init_voltage_step:  Voltage in uV for number of steps read from fuse array
 * @init_voltage_width: Bit-width of the voltage read from the fuse array
 * @sensor_range_start: First sensor ID used by a thread
 * @sensor_range_end:   Last sensor ID used by a thread
 * @step_quot_init_min: Minimum achievable step quotient for this corner
 * @step_quot_init_max: Maximum achievable step quotient for this corner
 * @num_fuse_corners:   Number of valid entries in fuse_corner_data
 * @fuse_corner_data:   Parameters for calculation of each fuse corner
 * @oloop_vadj:         Per corner open-loop voltage adjustment
 * @cloop_vadj:         Per corner closed-loop voltage adjustment
 * @num_vadj:           Number of entries in @oloop_vadj and @cloop_vadj
 * @bin_vadj:           Speed bin specific exceptions to the adjustments
 * @num_bin_vadj:       Number of entries in @bin_vadj
 * @level_fuse_corner:  Fuse corner of each performance level, starting from 1
 * @num_levels:         Number of entries in @level_fuse_corner
 * @ceiling_uV:         Per level highest voltage
 * @floor_uV:           Per level lowest voltage
 * @range_uV:           Per level largest floor to ceiling distance
 * @bin_vlimit:         Speed bin specific exceptions to the voltage limits
 * @num_bin_vlimit:     Number of entries in @bin_vlimit
 * @speed_bins:         Fuse corner parameters of the supported speed bins
 * @num_speed_bins:     Number of entries in @speed_bins
 */
struct cpr_thread_desc {
	u8		controller_id;
	u8		hw_tid;
	const int	(*ro_scaling_factor)[CPR3_RO_COUNT];
	bool		ro_scaling_factor_common;
	int		init_voltage_step;
	int		init_voltage_width;
	u8		sensor_range_start;
	u8		sensor_range_end;
	u8		step_quot_init_min;
	u8		step_quot_init_max;
	unsigned int	num_fuse_corners;
	struct fuse_corner_data *fuse_corner_data;
	const int	*oloop_vadj;
	const int	*cloop_vadj;
	unsigned int	num_vadj;
	const struct cprh_vadj *bin_vadj;
	unsigned int	num_bin_vadj;
	const u8	*level_fuse_corner;
	unsigned int	num_levels;
	const int	*ceiling_uV;
	const int	*floor_uV;
	const int	*range_uV;
	const struct cprh_vlimit *bin_vlimit;
	unsigned int	num_bin_vlimit;
	const struct cprh_speed_bin *speed_bins;
	unsigned int	num_speed_bins;
};

/*
 * struct cpr_desc - Driver instance-wide CPR parameters
 *
 * @min_soc_version:       Lowest SoC version the parameters apply to, 0 for any
 * @num_threads:           Max. number of threads supported by this controller
 * @timer_delay_us:        Loop delay time in uS
 * @timer_cons_up:         Wait between consecutive up requests in uS
 * @timer_cons_down:       Wait between consecutive down requests in uS
 * @up_threshold:          Generic corner up threshold
 * @down_threshold:        Generic corner down threshold
 * @idle_clocks:           CPR Sensor: idle timer in cpr clocks unit
 * @count_mode:            CPR Sensor: counting mode
 * @count_repeat:          CPR Sensor: number of times to repeat reading
 * @gcnt_us:               CPR measurement interval in uS
 * @vreg_step:             Regulator voltage per step
 * @vreg_step_up_limit:    Num. of steps up at once before re-measuring sensors
 * @vreg_step_down_limit:  Num. of steps dn at once before re-measuring sensors
 * @vdd_settle_time_us:    Settling timer to account for one VDD supply step
 * @corner_settle_time_us: Settle time for corner switch request
 * @mem_acc_threshold:     Memory Accelerator (MEM-ACC) voltage threshold
 * @apm_threshold:         Array Power Mux (APM) voltage threshold
 * @apm_crossover:         Array Power Mux (APM) corner crossover voltage
 * @apm_hysteresis:        Hysteresis for APM V-threshold related calculations
 * @cpr_base_voltage:      Base voltage (uV) of the CPRh voltage steps
 * @threads:               Array containing "CPR Thread" specific parameters
 * @reset_step_quot_loop_en: Reset the step quotient loop on every measurement
 */
struct cpr_desc {
	u32			min_soc_version;
	unsigned int		num_threads;
	unsigned int		timer_delay_us;
	u8			timer_cons_up;
	u8			timer_cons_down;
	u8			up_threshold;
	u8			down_threshold;
	u8			idle_clocks;
	u8			count_mode;
	u8			count_repeat;
	u8			gcnt_us;
	u16			vreg_step;
	u8			vreg_step_up_limit;
	u8			vreg_step_down_limit;
	u8			vdd_settle_time_us;
	u8			corner_settle_time_us;
	int			mem_acc_threshold;
	int			apm_threshold;
	int			apm_crossover;
	int			apm_hysteresis;
	u32			cpr_base_voltage;

	const struct cpr_thread_desc **threads;
	bool reset_step_quot_loop_en;
};

struct cpr_drv;
struct cpr_thread {
	int			num_corners;
	int			id;
	void __iomem		*base;
	struct corner		*corners;
	struct fuse_corner	*fuse_corners;
	int			*fused_quots;
	struct cpr_drv		*drv;
	struct cpr_ext_data	ext_data;
	struct generic_pm_domain pd;
	struct device		*attached_cpu_dev;
	struct device		*pd_dev;

	const struct cpr_fuse	*cpr_fuses;
	const struct cpr_thread_desc *desc;
	const struct cprh_speed_bin *speed_bin;
};

struct cpr_drv {
	unsigned int		ref_clk_khz;
	struct device		*dev;
	struct mutex		lock; /* domain attach, corner setup and loop enable */
	u32			gcnt;
	u32			speed_bin;
	u32			fusing_rev;
	u32			force_highest_corner;
	u32			cpr_hw_rev;
	u32			reg_corner;
	u32			reg_corner_tid;
	u32			reg_ctl;
	u32			reg_status;
	int			extra_corners;
	unsigned int		vreg_step;

	struct cpr_thread	*threads;
	struct genpd_onecell_data cell_data;

	const struct cpr_desc	*desc;
	struct dentry		*debugfs;
};

static void cprh_corner_vadj(struct cpr_thread *thread, unsigned int level,
			     int *oloop, int *cloop)
{
	const struct cpr_thread_desc *tdesc = thread->desc;
	u32 bin = thread->drv->speed_bin;
	unsigned int i;

	*oloop = level <= tdesc->num_vadj ? tdesc->oloop_vadj[level - 1] : 0;
	*cloop = level <= tdesc->num_vadj ? tdesc->cloop_vadj[level - 1] : 0;

	for (i = 0; i < tdesc->num_bin_vadj; i++) {
		const struct cprh_vadj *v = &tdesc->bin_vadj[i];

		if (v->level == level && bin < 8 && (v->bins & BIT(bin))) {
			*oloop = v->oloop;
			*cloop = v->cloop;
		}
	}
}

static void cprh_corner_vlimit(struct cpr_thread *thread, unsigned int level,
			       int *ceiling, int *floor, int *range)
{
	const struct cpr_thread_desc *tdesc = thread->desc;
	u32 bin = thread->drv->speed_bin;
	unsigned int i;

	*ceiling = tdesc->ceiling_uV[level - 1];
	*floor = tdesc->floor_uV[level - 1];
	*range = tdesc->range_uV[level - 1];

	for (i = 0; i < tdesc->num_bin_vlimit; i++) {
		const struct cprh_vlimit *l = &tdesc->bin_vlimit[i];

		if (l->level == level && bin < 8 && (l->bins & BIT(bin))) {
			*ceiling = l->ceiling;
			*floor = l->floor;
			*range = l->range;
		}
	}
}

static const struct cprh_speed_bin *cprh_find_speed_bin(struct cpr_thread *thread)
{
	const struct cpr_thread_desc *tdesc = thread->desc;
	u32 bin = thread->drv->speed_bin;
	unsigned int i;

	for (i = 0; i < tdesc->num_speed_bins; i++)
		if (bin < 8 && (tdesc->speed_bins[i].bins & BIT(bin)))
			return &tdesc->speed_bins[i];

	return NULL;
}

static void cpr_write(struct cpr_thread *thread, u32 offset, u32 value)
{
	writel(value, thread->base + offset);
}

static u32 cpr_read(struct cpr_thread *thread, u32 offset)
{
	return readl(thread->base + offset);
}

static void
cpr_masked_write(struct cpr_thread *thread, u32 offset, u32 mask, u32 value)
{
	u32 val;

	val = readl(thread->base + offset);
	val &= ~mask;
	val |= value & mask;
	writel(val, thread->base + offset);
}

/**
 * cpr_configure() - Configure main HW parameters
 * @thread: Structure holding CPR thread-specific parameters
 *
 * This function configures the main CPR hardware parameters, such as
 * internal timers (and delays), sensor ownerships, activates and/or
 * deactivates cpr-threads and others, as one sequence for all of the
 * versions supported in this driver. By design, the function may
 * return a success earlier if the sequence for "a previous version"
 * has ended.
 *
 * Context: The CPR must be clocked before calling this function!
 *
 * Return: Zero for success or negative number on errors.
 */
static int cpr_configure(struct cpr_thread *thread)
{
	const struct cpr_thread_desc *tdesc = thread->desc;
	struct cpr_drv *drv = thread->drv;
	const struct cpr_desc *desc = drv->desc;
	u32 val;
	int i;

	/* Disable CPR */
	cpr_write(thread, CPR3_REG_CPR_CTL, 0);

	/* Init and save gcnt */
	drv->gcnt = drv->ref_clk_khz * desc->gcnt_us / 1000;

	/* Program the delay count for the timer */
	val = drv->ref_clk_khz * desc->timer_delay_us / 1000;

	cpr_write(thread, CPR3_REG_CPR_TIMER_AUTO_CONT, val);

	dev_dbg(drv->dev, "Timer count: %#0x (for %d us)\n", val,
		desc->timer_delay_us);

	/* Program the control register */
	val = FIELD_PREP(CPR3_CPR_CTL_IDLE_CLOCKS, desc->idle_clocks) |
	      FIELD_PREP(CPR3_CPR_CTL_COUNT_MODE, desc->count_mode) |
	      FIELD_PREP(CPR3_CPR_CTL_COUNT_REPEAT, desc->count_repeat);
	cpr_write(thread, CPR3_REG_CPR_CTL, val);

	/* Configure CPR default step quotients */
	val = FIELD_PREP(CPR3_CPR_STEP_QUOT_MIN, tdesc->step_quot_init_min) |
	      FIELD_PREP(CPR3_CPR_STEP_QUOT_MAX, tdesc->step_quot_init_max);

	cpr_write(thread, CPR3_REG_CPR_STEP_QUOT, val);

	/* Configure the CPR sensor ownership (always on thread 0) */
	for (i = tdesc->sensor_range_start; i < tdesc->sensor_range_end; i++)
		cpr_write(thread, CPR3_REG_SENSOR_OWNER(i), 0);

	/* Program Consecutive Up & Down */
	val = FIELD_PREP(CPR3_THRESH_CONS_DOWN, desc->timer_cons_down) |
	      FIELD_PREP(CPR3_THRESH_CONS_UP, desc->timer_cons_up) |
	      FIELD_PREP(CPR3_THRESH_DOWN_THRESH, desc->down_threshold) |
	      FIELD_PREP(CPR3_THRESH_UP_THRESH, desc->up_threshold);
	cpr_write(thread, CPR3_REG_THRESH(tdesc->hw_tid), val);

	/* Mask all ring oscillators for all threads initially */
	cpr_write(thread, CPR3_REG_RO_MASK(tdesc->hw_tid), CPR3_RO_MASK);

	/* HW Closed-loop control */
	cpr_masked_write(thread, CPR4_REG_MARGIN_ADJ_CTL,
			 CPR4_MARGIN_ADJ_HW_CLOSED_LOOP_EN,
			 CPR4_MARGIN_ADJ_HW_CLOSED_LOOP_EN);

	if (tdesc->hw_tid > 0)
		cpr_masked_write(thread, CPR4_REG_MISC,
				 CPR4_MISC_RESET_STEP_QUOT_LOOP_EN |
				 CPR4_MISC_THREAD_HAS_ALWAYS_VOTE_EN,
				 CPR4_MISC_RESET_STEP_QUOT_LOOP_EN |
				 CPR4_MISC_THREAD_HAS_ALWAYS_VOTE_EN);
	else if (desc->reset_step_quot_loop_en)
		cpr_masked_write(thread, CPR4_REG_MISC,
				 CPR4_MISC_RESET_STEP_QUOT_LOOP_EN,
				 CPR4_MISC_RESET_STEP_QUOT_LOOP_EN);

	val = drv->vreg_step / 1000;
	cpr_masked_write(thread, CPR4_REG_MARGIN_ADJ_CTL,
			 CPR4_MARGIN_ADJ_PMIC_STEP_SIZE_MASK,
			 val << CPR4_MARGIN_ADJ_PMIC_STEP_SIZE_SHIFT);

	cpr_masked_write(thread, CPR4_REG_SAW_ERROR_STEP_LIMIT,
			 CPR4_SAW_ERROR_STEP_LIMIT_DN_MASK,
			 desc->vreg_step_down_limit <<
			 CPR4_SAW_ERROR_STEP_LIMIT_DN_SHIFT);

	cpr_masked_write(thread, CPR4_REG_SAW_ERROR_STEP_LIMIT,
			 CPR4_SAW_ERROR_STEP_LIMIT_UP_MASK,
			 desc->vreg_step_up_limit <<
			 CPR4_SAW_ERROR_STEP_LIMIT_UP_SHIFT);

	cpr_masked_write(thread, CPR4_REG_MARGIN_ADJ_CTL,
			 CPR4_MARGIN_ADJ_PER_RO_KV_MARGIN_EN,
			 CPR4_MARGIN_ADJ_PER_RO_KV_MARGIN_EN);

	if (tdesc->hw_tid > 0)
		cpr_masked_write(thread, CPR4_REG_CPR_TIMER_CLAMP,
				 CPR4_CPR_TIMER_CLAMP_THREAD_AGGREGATION_EN,
				 CPR4_CPR_TIMER_CLAMP_THREAD_AGGREGATION_EN);

	/* Settling timer to account for one VDD supply step */
	if (desc->vdd_settle_time_us > 0) {
		u32 m = CPR4_MARGIN_TEMP_CORE_TIMERS_SETTLE_VOLTAGE_COUNT_MASK;
		u32 s = CPR4_MARGIN_TEMP_CORE_TIMERS_SETTLE_VOLTAGE_COUNT_SHFT;

		cpr_masked_write(thread, CPR4_REG_MARGIN_TEMP_CORE_TIMERS,
				 m, desc->vdd_settle_time_us << s);
	}

	/* Settling timer to account for one corner-switch request */
	if (desc->corner_settle_time_us > 0)
		cpr_masked_write(thread, drv->reg_ctl,
				 CPRH_CTL_MODE_SWITCH_DELAY_MASK,
				 desc->corner_settle_time_us <<
				 CPRH_CTL_MODE_SWITCH_DELAY_SHIFT);

	/* Base voltage and multiplier values for CPRh internal calculations */
	cpr_masked_write(thread, drv->reg_ctl,
			 CPRH_CTL_BASE_VOLTAGE_MASK,
			 (DIV_ROUND_UP(desc->cpr_base_voltage,
				       drv->vreg_step) <<
			  CPRH_CTL_BASE_VOLTAGE_SHIFT));

	cpr_masked_write(thread, drv->reg_ctl,
			 CPRH_CTL_VOLTAGE_MULTIPLIER_MASK,
			 DIV_ROUND_UP(drv->vreg_step, 1000) <<
			 CPRH_CTL_VOLTAGE_MULTIPLIER_SHIFT);

	return 0;
}

static int cprh_dummy_set_performance_state(struct generic_pm_domain *domain,
					    unsigned int state)
{
	return 0;
}

/**
 * cpr_fuse_corner_init() - Calculate fuse corner table
 * @thread: Structure holding CPR thread-specific parameters
 *
 * This function populates the fuse corners table by reading the
 * values from the fuses and adjusting them with a fixed per-corner
 * offset.
 *
 * Return: Zero for success, negative number on error
 */
static int cpr_fuse_corner_init(struct cpr_thread *thread)
{
	struct cpr_drv *drv = thread->drv;
	const struct cpr_thread_desc *desc = thread->desc;
	const struct cpr_fuse *cpr_fuse = thread->cpr_fuses;
	struct fuse_corner_data *fdata;
	struct fuse_corner *fuse, *prev_fuse, *end;
	int i, ret;

	/* Populate fuse_corner members */
	fuse = thread->fuse_corners;
	prev_fuse = &fuse[0];
	end = &fuse[desc->num_fuse_corners - 1];
	fdata = desc->fuse_corner_data;

	for (i = 0; fuse <= end; fuse++, cpr_fuse++, i++, fdata++) {
		struct fuse_corner_data fd = *fdata;

		if (thread->speed_bin->ref_uV[i])
			fd.ref_uV = thread->speed_bin->ref_uV[i];

		ret = cpr_populate_fuse_common(drv->dev, &fd, cpr_fuse,
					       fuse, drv->vreg_step,
					       desc->init_voltage_width,
					       desc->init_voltage_step);
		if (ret)
			return ret;

		fuse->max_freq = (u64)thread->speed_bin->fmax_khz[i] * HZ_PER_KHZ;

		if (fuse->uV < prev_fuse->uV)
			fuse->uV = prev_fuse->uV;
		if (fuse->fused_uV < prev_fuse->fused_uV)
			fuse->fused_uV = prev_fuse->fused_uV;
		thread->fused_quots[i] = fuse->quot;
		prev_fuse = fuse;
		dev_dbg(drv->dev, "fuse corner %d: [%d %d %d] RO%u quot %d\n",
			i, fuse->min_uV, fuse->uV, fuse->max_uV,
			fuse->ring_osc_idx, fuse->quot);

		/* Check if constraints are valid */
		if (fuse->uV < fuse->min_uV || fuse->uV > fuse->max_uV) {
			dev_err(drv->dev, "fuse corner %d: Bad voltage range.\n", i);
			return -EINVAL;
		}
	}

	return 0;
}

/*
 * cprh_corner_adjust_opps() - Set voltage on each CPU OPP table entry
 *
 * The OSM driver programs the corner voltages into the OSM as well.
 *
 * Return: Zero for success, negative number for error.
 */
static int cprh_corner_adjust_opps(struct cpr_thread *thread)
{
	struct corner *corner = thread->corners;
	struct cpr_drv *drv = thread->drv;
	int i, ret;

	for (i = 0; i < thread->num_corners; i++) {
		struct dev_pm_opp *opp;

		/*
		 * The consumer only holds the operating points of its speed
		 * bin, while the corners describe every bin, so a corner
		 * which no operating point requires is unused on this part.
		 */
		opp = dev_pm_opp_find_freq_exact(thread->attached_cpu_dev,
						 corner[i].freq, true);
		if (IS_ERR(opp)) {
			dev_dbg(drv->dev, "corner %d (%llu Hz) is unused\n",
				i, corner[i].freq);
			continue;
		}
		dev_pm_opp_put(opp);

		ret = dev_pm_opp_adjust_voltage(thread->attached_cpu_dev,
						corner[i].freq,
						corner[i].uV,
						corner[i].min_uV,
						corner[i].max_uV);
		if (ret)
			return ret;

		dev_dbg(drv->dev, "OPP voltage adjusted for %llu Hz, %d uV\n",
			corner[i].freq, corner[i].uV);
	}

	return 0;
}

static int cprh_ro_factor(const struct cpr_thread_desc *tdesc,
			  unsigned int fnum, unsigned int ro)
{
	int sf_idx = tdesc->ro_scaling_factor_common ? 0 : fnum;

	return tdesc->ro_scaling_factor[sf_idx][ro];
}

/*
 * Each fuse corner above the lowest one spans a quotient range: it ends at
 * the fused quotient and starts at the top of the fuse corner below when both
 * use the same RO, or at the fused quotient minus the fused offset otherwise.
 * The closed-loop adjustment of each end is the one of its own fuse corner.
 */
static int cprh_fuse_corner_quots(struct cpr_thread *thread,
				  int *quot_low, int *quot_high)
{
	const struct cpr_thread_desc *tdesc = thread->desc;
	struct fuse_corner *fuse = thread->fuse_corners;
	struct cpr_drv *drv = thread->drv;
	int i, ro_fac, ret;
	u32 offset;

	ro_fac = cprh_ro_factor(tdesc, 0, fuse[0].ring_osc_idx);
	quot_low[0] = thread->fused_quots[0] +
		cpr_quot_adjustment(ro_fac,
				    tdesc->fuse_corner_data[0].volt_cloop_adjust);
	quot_high[0] = quot_low[0];

	for (i = 1; i < tdesc->num_fuse_corners; i++) {
		const char *name = thread->cpr_fuses[i].quotient_offset;

		quot_high[i] = thread->fused_quots[i];
		if (fuse[i].ring_osc_idx == fuse[i - 1].ring_osc_idx) {
			quot_low[i] = quot_high[i - 1];
		} else {
			if (!name)
				return -EINVAL;

			ret = cpr_read_quot_offset(drv->dev, name,
						   &tdesc->fuse_corner_data[i],
						   &offset);
			if (ret)
				return ret;

			quot_low[i] = quot_high[i] - offset;
		}
		quot_high[i] = max(quot_high[i], quot_low[i]);
	}

	for (i = 1; i < tdesc->num_fuse_corners; i++) {
		ro_fac = cprh_ro_factor(tdesc, i, fuse[i].ring_osc_idx);
		quot_high[i] += cpr_quot_adjustment(ro_fac,
						    tdesc->fuse_corner_data[i].volt_cloop_adjust);

		if (fuse[i].ring_osc_idx == fuse[i - 1].ring_osc_idx)
			quot_low[i] = quot_high[i - 1];
		else
			quot_low[i] += cpr_quot_adjustment(ro_fac,
				tdesc->fuse_corner_data[i - 1].volt_cloop_adjust);

		quot_high[i] = max(quot_high[i], quot_low[i]);
	}

	for (i = 0; i < tdesc->num_fuse_corners; i++) {
		fuse[i].quot = quot_high[i];
		dev_dbg(drv->dev, "fuse corner %d: RO%u quot %d..%d\n", i,
			fuse[i].ring_osc_idx, quot_low[i], quot_high[i]);
	}

	return 0;
}

/**
 * cprh_corner_init() - Calculate and set-up corners for the CPR HW
 * @thread: Structure holding CPR thread-specific parameters
 *
 * This function calculates all the corner parameters by comparing
 * and interpolating the values read from the various set-points
 * read from the fuses (also called "fuse corners") to generate and
 * program to the CPR a lookup table that describes each voltage
 * step, mapped to a performance level (or corner number).
 *
 * It also programs other essential parameters on the CPR and enables
 * the internal interface between the Operating State Manager (OSM) and
 * the CPRh in order to achieve CPU DVFS.
 *
 * Return: Zero for success, negative number on error
 */
static int cprh_corner_init(struct cpr_thread *thread)
{
	struct cpr_drv *drv = thread->drv;
	const struct cpr_desc *desc = drv->desc;
	const struct cpr_thread_desc *tdesc = thread->desc;
	int i, ret, total_corners, extra_corners, level;
	int prev_uV = 0, prev_quot = 0;
	unsigned int fnum;
	struct fuse_corner *fuse, *prev_fuse;
	struct corner *corner, *prev_corner, *end;
	struct corner_data *cdata;
	struct dev_pm_opp *opp;
	u32 ring_osc_mask = CPR3_RO_MASK, base_quot[CPR3_RO_COUNT];
	u64 freq;

	int *quot_low __free(kfree) = kcalloc(tdesc->num_fuse_corners,
					      sizeof(*quot_low), GFP_KERNEL);
	int *quot_high __free(kfree) = kcalloc(tdesc->num_fuse_corners,
					       sizeof(*quot_high), GFP_KERNEL);

	if (!quot_low || !quot_high)
		return -ENOMEM;

	for (i = 0; i < CPR3_RO_COUNT; i++)
		base_quot[i] = U32_MAX;

	corner = thread->corners;
	prev_corner = &thread->corners[0];
	end = &corner[thread->num_corners - 1];

	cdata = devm_kcalloc(drv->dev, thread->num_corners + drv->extra_corners,
			     sizeof(struct corner_data), GFP_KERNEL);
	if (!cdata)
		return -ENOMEM;

	for (level = 1; level <= thread->num_corners; level++) {
		opp = dev_pm_opp_find_level_exact(&thread->pd.dev, level);
		if (IS_ERR(opp))
			return -EINVAL;

		freq = cpr_get_opp_hz_for_req(opp, thread->attached_cpu_dev);
		if (!freq) {
			thread->num_corners = max(level - 1, 0);
			end = &thread->corners[thread->num_corners - 1];
			dev_pm_opp_put(opp);
			break;
		}

		if (level > tdesc->num_levels) {
			dev_err(drv->dev, "no fuse corner for level %d\n", level);
			dev_pm_opp_put(opp);
			return -EINVAL;
		}
		fnum = tdesc->level_fuse_corner[level - 1];

		cprh_corner_vadj(thread, level, &cdata[level - 1].oloop_vadj,
				 &cdata[level - 1].cloop_vadj);

		cdata[level - 1].fuse_corner = fnum;
		cdata[level - 1].freq = freq;

		dev_dbg(drv->dev, "freq: %llu level: %u fuse level: %u\n",
			freq, dev_pm_opp_get_level(opp) - 1, fnum);
		dev_pm_opp_put(opp);

		/*
		 * Make sure that the frequencies in the table are in ascending
		 * order, as this is critical for the algorithm to work.
		 */
		if (level > 1 && cdata[level - 2].freq > freq) {
			dev_err(drv->dev, "Frequency table not in ascending order.\n");
			return -EINVAL;
		}
	}

	if (thread->num_corners < 2) {
		dev_err(drv->dev, "need at least 2 OPPs to use CPR\n");
		return -EINVAL;
	}

	ret = cprh_fuse_corner_quots(thread, quot_low, quot_high);
	if (ret)
		return ret;

	/*
	 * Interpolate the open-loop voltage and the target quotient of each
	 * corner between the fmax corners of its fuse corner and the one
	 * below, then apply the per-corner adjustments and limits.
	 */
	for (i = 0; corner <= end; corner++, i++) {
		int uV, quot, ro_fac, ceiling, floor, range;
		int step = drv->vreg_step;

		fnum = cdata[i].fuse_corner;
		fuse = &thread->fuse_corners[fnum];
		ring_osc_mask &= (u16)(~BIT(fuse->ring_osc_idx));

		corner->fuse_corner = fuse;
		corner->freq = cdata[i].freq;

		if (fnum) {
			prev_fuse = fuse - 1;
			uV = cpr_interpolate_linear(prev_fuse->max_freq,
						    prev_fuse->fused_uV,
						    fuse->max_freq, fuse->fused_uV,
						    corner->freq);
			quot = cpr_interpolate_linear(prev_fuse->max_freq,
						      quot_low[fnum],
						      fuse->max_freq, quot_high[fnum],
						      corner->freq);
		} else {
			uV = fuse->fused_uV;
			quot = quot_high[0];
		}

		ro_fac = cprh_ro_factor(tdesc, fnum, fuse->ring_osc_idx);
		quot += cpr_quot_adjustment(ro_fac, cdata[i].cloop_vadj);
		if (i && prev_corner->fuse_corner->ring_osc_idx ==
			 fuse->ring_osc_idx)
			quot = max(quot, prev_quot);
		if (quot <= 0)
			return -EINVAL;

		corner->quot_adjust = fuse->quot - quot;
		base_quot[fuse->ring_osc_idx] =
			min_t(u32, base_quot[fuse->ring_osc_idx], quot);

		uV += cdata[i].oloop_vadj;
		if (i)
			uV = max(uV, prev_uV);
		prev_uV = uV;
		prev_quot = quot;

		cprh_corner_vlimit(thread, i + 1, &ceiling, &floor, &range);
		corner->max_uV = roundup(ceiling, step);
		corner->min_uV = roundup(floor, step);
		corner->uV = clamp(roundup(uV, step), corner->min_uV,
				   corner->max_uV);

		/*
		 * Adjust per-corner floor and ceiling voltages so that
		 * they do not overlap the memory Array Power Mux (APM)
		 * nor the Memory Accelerator (MEM-ACC) threshold voltages.
		 */
		if (desc->apm_threshold)
			cpr_restrict_corner(corner, desc->apm_threshold,
					    desc->apm_hysteresis,
					    drv->vreg_step);
		if (desc->mem_acc_threshold)
			cpr_restrict_corner(corner, desc->mem_acc_threshold,
					    0, drv->vreg_step);

		/* The open-loop voltage is the ceiling */
		corner->max_uV = corner->uV;

		corner->min_uV = max(corner->min_uV,
				     roundup(corner->max_uV - range, step));
		if (i)
			corner->min_uV = max(corner->min_uV,
					     prev_corner->min_uV);
		corner->uV = max(corner->uV, corner->min_uV);
		corner->max_uV = max(corner->max_uV, corner->min_uV);

		prev_corner = corner;
		dev_dbg(drv->dev, "corner %d: [%d %d %d] RO%u quot %d\n", i,
			corner->min_uV, corner->uV, corner->max_uV,
			fuse->ring_osc_idx, quot);
	}

	/*
	 * Partially binned parts are only qualified at the highest corner:
	 * every corner keeps its frequency but runs with its parameters.
	 */
	if (drv->force_highest_corner) {
		struct corner *top = &thread->corners[thread->num_corners - 1];

		for (corner = thread->corners; corner < top; corner++) {
			u64 freq = corner->freq;

			*corner = *top;
			corner->freq = freq;
		}
	}

	/* If the OPPs can't be adjusted, programming the CPRh is useless */
	ret = cprh_corner_adjust_opps(thread);
	if (ret) {
		dev_err(drv->dev, "Cannot adjust CPU OPP voltages: %d\n", ret);
		return ret;
	}

	total_corners = thread->num_corners;
	extra_corners = drv->extra_corners;

	/* If the APM extra corner exists, add it now. */
	if (desc->apm_crossover && desc->apm_threshold && extra_corners) {
		/* Program the APM crossover corner on the CPR-Hardened */
		thread->corners[total_corners].uV = desc->apm_crossover;
		thread->corners[total_corners].min_uV = desc->apm_crossover;
		thread->corners[total_corners].max_uV = desc->apm_crossover;
		thread->corners[total_corners].is_open_loop = true;

		/* Only the threshold is exported, the crossover stays here */
		thread->ext_data.apm_threshold_uV = desc->apm_threshold;

		dev_dbg(drv->dev, "corner %d (APM): [%d %d %d] Open-Loop\n",
			total_corners, desc->apm_crossover,
			desc->apm_crossover, desc->apm_crossover);

		total_corners++;
		extra_corners--;
	}

	if (desc->mem_acc_threshold && extra_corners) {
		/* Program the Memory Accelerator threshold corner to CPRh */
		thread->corners[total_corners].uV = desc->mem_acc_threshold;
		thread->corners[total_corners].min_uV = desc->mem_acc_threshold;
		thread->corners[total_corners].max_uV = desc->mem_acc_threshold;
		thread->corners[total_corners].is_open_loop = true;

		thread->ext_data.mem_acc_threshold_uV = desc->mem_acc_threshold;

		dev_dbg(drv->dev, "corner %d (MEMACC): [%d %d %d] Open-Loop\n",
			total_corners, desc->mem_acc_threshold,
			desc->mem_acc_threshold, desc->mem_acc_threshold);

		total_corners++;
		extra_corners--;
	}

	/* A table with an unfilled crossover corner hangs the CPUs */
	if (unlikely(extra_corners)) {
		dev_err(drv->dev, "APM/MEM-ACC corners: bad parameters.\n");
		return -EINVAL;
	}
	/* Reassign extra_corners, as we have to exclude delta_quot for them */
	extra_corners = drv->extra_corners;

	/* Disable the interface between OSM and CPRh */
	cpr_masked_write(thread, drv->reg_ctl,
			 CPRH_CTL_OSM_ENABLED, 0);

	/* Program the GCNT before unmasking ring oscillator(s) */
	for (i = 0; i < CPR3_RO_COUNT; i++) {
		if (!(ring_osc_mask & BIT(i))) {
			cpr_write(thread, CPR3_REG_GCNT(i), drv->gcnt);
			dev_vdbg(drv->dev, "RO%d gcnt=%d\n", i, drv->gcnt);
		}
	}

	/* The ROs must be unmasked before the rest of the configuration */
	dev_dbg(drv->dev, "Unmasking ring oscillators with mask 0x%x\n", ring_osc_mask);
	cpr_write(thread, CPR3_REG_RO_MASK(tdesc->hw_tid), ring_osc_mask);

	/* Each RO counts from the lowest target quotient of its corners */
	for (i = 0; i < CPR3_RO_COUNT; i++) {
		u32 tgt_quot_reg = CPR3_REG_TARGET_QUOT(tdesc->hw_tid, i);
		u32 tgt_quot_val = 0;

		if (!(ring_osc_mask & BIT(i)))
			tgt_quot_val = base_quot[i];

		cpr_write(thread, tgt_quot_reg, tgt_quot_val);
		dev_vdbg(drv->dev, "Programmed min quotient %u for Ring Oscillator %d\n",
			 tgt_quot_val, tgt_quot_reg);
	}

	for (i = 0; i < total_corners; i++) {
		int volt_oloop_steps, volt_floor_steps, delta_quot_steps;
		int ring_osc;
		u32 val;

		val = thread->corners[i].uV - desc->cpr_base_voltage;
		volt_oloop_steps = DIV_ROUND_UP(val, drv->vreg_step);

		val = thread->corners[i].min_uV - desc->cpr_base_voltage;
		volt_floor_steps = DIV_ROUND_UP(val, drv->vreg_step);

		/*
		 * If we are accessing corners that are not used as
		 * an active DCVS set-point, then always select RO 0
		 * and zero out the delta quotient.
		 */
		if (i >= thread->num_corners) {
			ring_osc = 0;
			delta_quot_steps = 0;
		} else {
			fuse = thread->corners[i].fuse_corner;
			ring_osc = fuse->ring_osc_idx;
			val = fuse->quot - thread->corners[i].quot_adjust;
			val -= base_quot[ring_osc];
			delta_quot_steps = DIV_ROUND_UP(val,
							CPRH_DELTA_QUOT_STEP_FACTOR);
		}

		if (volt_oloop_steps > CPRH_CORNER_INIT_VOLTAGE_MAX_VALUE  ||
		    volt_floor_steps > CPRH_CORNER_FLOOR_VOLTAGE_MAX_VALUE ||
		    delta_quot_steps > CPRH_CORNER_QUOT_DELTA_MAX_VALUE) {
			dev_err(drv->dev, "Invalid cfg: oloop=%d, floor=%d, delta=%d\n",
				volt_oloop_steps, volt_floor_steps,
				delta_quot_steps);
			return -EINVAL;
		}

		/* Set number of open-loop steps */
		val = FIELD_PREP(CPRH_CORNER_INIT_VOLTAGE_MASK, volt_oloop_steps);

		/* Set number of floor voltage steps */
		val |= FIELD_PREP(CPRH_CORNER_FLOOR_VOLTAGE_MASK, volt_floor_steps);

		/* Set number of target quotient delta steps */
		val |= FIELD_PREP(CPRH_CORNER_QUOT_DELTA_MASK, delta_quot_steps);

		/* Select ring oscillator for this corner */
		val |= FIELD_PREP(CPRH_CORNER_RO_SEL_MASK, ring_osc);

		/* Open loop corner is usually APM/ACC crossover */
		if (thread->corners[i].is_open_loop) {
			dev_dbg(drv->dev, "Disabling Closed-Loop on corner %d\n", i);
			val |= CPRH_CORNER_CPR_CL_DISABLE;
		}
		cpr_write(thread, CPRH_REG_CORNER(drv, tdesc->hw_tid, i), val);

		dev_dbg(drv->dev, "steps [%d]: open-loop %d, floor %d, delta_quot %d\n",
			i, volt_oloop_steps, volt_floor_steps,
			delta_quot_steps);
	}

	/* Start the loop */
	cpr_masked_write(thread, CPR3_REG_CPR_CTL,
			 CPR3_CPR_CTL_LOOP_EN,
			 CPR3_CPR_CTL_LOOP_EN);

	/* Hand the controller over to the OSM */
	cpr_masked_write(thread, drv->reg_ctl,
			 CPRH_CTL_OSM_ENABLED,
			 CPRH_CTL_OSM_ENABLED);

	/* On success, free cdata manually */
	devm_kfree(drv->dev, cdata);

	return 0;
}

/**
 * cprh_init_parameters() - Initialize CPR global parameters
 * @drv: Main driver structure
 *
 * Initial "integrity" checks and setup for the thread-independent parameters.
 *
 * Return: Zero for success, negative number on error
 */
static int cprh_init_parameters(struct cpr_drv *drv)
{
	const struct cpr_desc *desc = drv->desc;
	struct clk *clk;

	clk = devm_clk_get_enabled(drv->dev, NULL);
	if (IS_ERR(clk)) {
		dev_err(drv->dev, "Couldn't get the reference clock: %ld\n", PTR_ERR(clk));
		return PTR_ERR(clk);
	}

	drv->ref_clk_khz = clk_get_rate(clk) / 1000;

	/* All the controllers of a domain have the same version */
	drv->cpr_hw_rev = cpr_read(&drv->threads[0], CPR3_REG_CPR_VERSION);
	dev_dbg(drv->dev, "CPR hardware revision: 0x%x\n", drv->cpr_hw_rev);

	if (drv->cpr_hw_rev >= CPRH_CPR_VERSION_4P5) {
		drv->reg_corner = 0x3500;
		drv->reg_corner_tid = 0xa0;
		drv->reg_ctl = 0x3a80;
		drv->reg_status = 0x3a84;
	} else {
		drv->reg_corner = 0x3a00;
		drv->reg_corner_tid = 0;
		drv->reg_ctl = 0x3aa0;
		drv->reg_status = 0x3aa4;
	}

	dev_dbg(drv->dev, "up threshold = %u, down threshold = %u\n",
		desc->up_threshold, desc->down_threshold);

	return 0;
}

static const int msm8998_gold_scaling_factor[][CPR3_RO_COUNT] = {
	[0] = {
		2857, 3057, 2828, 2952, 2699, 2798, 2446, 2631,
		2629, 2578, 2244, 3344, 3289, 3137, 3164, 2655
	},
	[1] = {
		2857, 3057, 2828, 2952, 2699, 2798, 2446, 2631,
		2629, 2578, 2244, 3344, 3289, 3137, 3164, 2655
	},
	[2] = {
		2603, 2755, 2676, 2777, 2573, 2685, 2465, 2610,
		2312, 2423, 2243, 3104, 3022, 3036, 2740, 2303
	},
	[3] = {
		1901, 2016, 2096, 2228, 2034, 2161, 2077, 2188,
		1565, 1870, 1925, 2235, 2205, 2413, 1762, 1478
	}
};

static const int msm8998_silver_scaling_factor[][CPR3_RO_COUNT] = {
	[0] = {
		2595, 2794, 2577, 2762, 2471, 2674, 2199, 2553,
		3189, 3255, 3192, 2962, 3054, 2982, 2042, 2945
	},
	[1] = {
		2595, 2794, 2577, 2762, 2471, 2674, 2199, 2553,
		3189, 3255, 3192, 2962, 3054, 2982, 2042, 2945
	},
	[2] = {
		2391, 2550, 2483, 2638, 2382, 2564, 2259, 2555,
		2766, 3041, 2988, 2935, 2873, 2688, 2013, 2784
	},
	[3] = {
		2066, 2153, 2300, 2434, 2220, 2386, 2288, 2465,
		2028, 2511, 2487, 2734, 2554, 2117, 1892, 2377
	}
};

static const int msm8998_gold_oloop_vadj[] = {
	0, 0, 0, 0, 0, 0, 0, 0,
	0, 0, 0, -8000, -12000, -12000, -12000, -12000,
	-12000, -12000, -16000, -16000, -20000, -16000, -16000, -16000,
	-12000, -28000, -28000, -28000, -28000, -28000, -28000, -28000,
};

static const int msm8998_gold_cloop_vadj[] = {
	0, 0, 0, 0, 0, 0, 0, 0,
	0, 0, 0, -10000, -10000, -11000, -12000, -12000,
	-13000, -14000, -14000, -15000, -16000, -16000, -17000, -15000,
	-13000, -26000, -26000, -27000, -27000, -28000, -28000, -28000,
};

static const struct cprh_vadj msm8998_gold_bin_vadj[] = {
	{ .bins = BIT(1), .level = 24, .oloop = -16000, .cloop = -16000 },
	{ .bins = BIT(1), .level = 25, .oloop = -16000, .cloop = -15000 },
	{ .bins = BIT(2) | BIT(3), .level = 25, .oloop = -12000, .cloop = -14000 },
	{ .bins = BIT(1), .level = 26, .oloop = -28000, .cloop = -28000 },
	{ .bins = BIT(2), .level = 26, .oloop = -28000, .cloop = -27000 },
	{ .bins = BIT(2) | BIT(3), .level = 27, .oloop = -28000, .cloop = -27000 },
	{ .bins = BIT(2), .level = 28, .oloop = -28000, .cloop = -28000 },
	{ .bins = BIT(2) | BIT(3), .level = 29, .oloop = -28000, .cloop = -28000 },
};

static const int msm8998_silver_oloop_vadj[] = {
	0, 0, 0, 0, 0, 0, 0, 0,
	0, 0, 0, -12000, -12000, -12000, -12000, -12000,
	-16000, -16000, -20000, -24000, -28000, -28000,
};

static const int msm8998_silver_cloop_vadj[] = {
	0, 0, 0, 0, 0, 0, 0, 0,
	0, 0, 0, -10000, -11000, -12000, -13000, -14000,
	-14000, -15000, -21000, -24000, -26000, -28000,
};

static const u8 msm8998_gold_level_fuse_corner[] = {
	0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
	2, 2, 2, 2, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
};

static const int msm8998_gold_ceiling_uV[] = {
	828000, 828000, 828000, 828000, 828000, 828000, 828000, 828000,
	828000, 828000, 828000, 828000, 900000, 900000, 900000, 900000,
	900000, 900000, 900000, 900000, 952000, 952000, 952000, 1136000,
	1136000, 1136000, 1136000, 1136000, 1136000, 1136000, 1136000, 1136000,
};

static const int msm8998_gold_floor_uV[] = {
	568000, 568000, 568000, 568000, 568000, 568000, 568000, 568000,
	568000, 568000, 568000, 568000, 632000, 632000, 632000, 632000,
	632000, 632000, 632000, 632000, 712000, 712000, 712000, 772000,
	772000, 772000, 772000, 772000, 772000, 772000, 772000, 772000,
};

static const int msm8998_gold_range_uV[] = {
	32000, 32000, 32000, 32000, 32000, 32000, 32000, 32000,
	32000, 32000, 32000, 32000, 32000, 32000, 32000, 32000,
	32000, 32000, 32000, 32000, 40000, 40000, 40000, 40000,
	40000, 40000, 40000, 40000, 40000, 40000, 40000, 40000,
};

static const struct cprh_speed_bin msm8998_gold_speed_bins[] = {
	{ .bins = BIT(0), .fmax_khz = { 806400, 1132800, 1728000, 2496000 } },
	{ .bins = BIT(1), .fmax_khz = { 806400, 1132800, 1728000, 2208000 } },
	{ .bins = BIT(2), .fmax_khz = { 806400, 1132800, 1728000, 2361600 } },
	{ .bins = BIT(3), .fmax_khz = { 806400, 1132800, 1728000, 2457600 } },
};

static const struct cpr_thread_desc msm8998_thread_gold = {
	.level_fuse_corner = msm8998_gold_level_fuse_corner,
	.num_levels = ARRAY_SIZE(msm8998_gold_level_fuse_corner),
	.ceiling_uV = msm8998_gold_ceiling_uV,
	.floor_uV = msm8998_gold_floor_uV,
	.range_uV = msm8998_gold_range_uV,
	.speed_bins = msm8998_gold_speed_bins,
	.num_speed_bins = ARRAY_SIZE(msm8998_gold_speed_bins),
	.controller_id = 1,
	.oloop_vadj = msm8998_gold_oloop_vadj,
	.cloop_vadj = msm8998_gold_cloop_vadj,
	.num_vadj = ARRAY_SIZE(msm8998_gold_oloop_vadj),
	.bin_vadj = msm8998_gold_bin_vadj,
	.num_bin_vadj = ARRAY_SIZE(msm8998_gold_bin_vadj),
	.hw_tid = 0,
	.ro_scaling_factor = msm8998_gold_scaling_factor,
	.sensor_range_start = 0,
	.sensor_range_end = 9,
	.init_voltage_step = 10000,
	.init_voltage_width = 6,
	.step_quot_init_min = 9,
	.step_quot_init_max = 14,
	.num_fuse_corners = 4,
	.fuse_corner_data = (struct fuse_corner_data[]){
		[0] = {
			.ref_uV = 756000,
			.max_uV = 828000,
			.min_uV = 568000,
			.volt_cloop_adjust = 0,
			.volt_oloop_adjust = 8000,
			.quot_offset = 0,
			.quot_scale = 1,
			.quot_adjust = 0,
			.quot_offset_scale = 5,
			.quot_offset_adjust = 0,
		},
		[1] = {
			.ref_uV = 756000,
			.max_uV = 828000,
			.min_uV = 568000,
			.volt_cloop_adjust = 0,
			.volt_oloop_adjust = 0,
			.quot_offset = 0,
			.quot_scale = 1,
			.quot_adjust = 0,
			.quot_offset_scale = 5,
			.quot_offset_adjust = 0,
			.quot_offset_lsb_bits = 3,
		},
		[2] = {
			.ref_uV = 828000,
			.max_uV = 900000,
			.min_uV = 632000,
			.volt_cloop_adjust = 12000,
			.volt_oloop_adjust = 12000,
			.quot_offset = 0,
			.quot_scale = 1,
			.quot_adjust = 0,
			.quot_offset_scale = 5,
			.quot_offset_adjust = 0,
		},
		[3] = {
			.ref_uV = 1056000,
			.max_uV = 1136000,
			.min_uV = 772000,
			.volt_cloop_adjust = 50000,
			.volt_oloop_adjust = 52000,
			.quot_offset = 0,
			.quot_scale = 1,
			.quot_adjust = 0,
			.quot_offset_scale = 5,
			.quot_offset_adjust = 0,
		},
	},
};

static const u8 msm8998_silver_level_fuse_corner[] = {
	0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 2, 2, 2, 2, 2,
	2, 2, 3, 3, 3, 3,
};

static const int msm8998_silver_ceiling_uV[] = {
	828000, 828000, 828000, 828000, 828000, 828000, 828000, 828000,
	828000, 828000, 828000, 900000, 900000, 900000, 900000, 900000,
	900000, 900000, 952000, 952000, 1056000, 1056000,
};

static const int msm8998_silver_floor_uV[] = {
	568000, 568000, 568000, 568000, 568000, 568000, 568000, 568000,
	568000, 568000, 568000, 632000, 632000, 632000, 632000, 632000,
	632000, 632000, 712000, 712000, 772000, 772000,
};

static const int msm8998_silver_range_uV[] = {
	32000, 32000, 32000, 32000, 32000, 32000, 32000, 32000,
	32000, 32000, 32000, 32000, 32000, 32000, 32000, 32000,
	32000, 32000, 40000, 40000, 40000, 40000,
};

static const struct cprh_speed_bin msm8998_silver_speed_bins[] = {
	{ .bins = GENMASK(3, 0), .fmax_khz = { 825600, 1036800, 1555200, 1900800 } },
};

static const struct cpr_thread_desc msm8998_thread_silver = {
	.level_fuse_corner = msm8998_silver_level_fuse_corner,
	.num_levels = ARRAY_SIZE(msm8998_silver_level_fuse_corner),
	.ceiling_uV = msm8998_silver_ceiling_uV,
	.floor_uV = msm8998_silver_floor_uV,
	.range_uV = msm8998_silver_range_uV,
	.speed_bins = msm8998_silver_speed_bins,
	.num_speed_bins = ARRAY_SIZE(msm8998_silver_speed_bins),
	.controller_id = 0,
	.oloop_vadj = msm8998_silver_oloop_vadj,
	.cloop_vadj = msm8998_silver_cloop_vadj,
	.num_vadj = ARRAY_SIZE(msm8998_silver_oloop_vadj),
	.hw_tid = 0,
	.ro_scaling_factor = msm8998_silver_scaling_factor,
	.sensor_range_start = 0,
	.sensor_range_end = 6,
	.init_voltage_step = 10000,
	.init_voltage_width = 6,
	.step_quot_init_min = 11,
	.step_quot_init_max = 12,
	.num_fuse_corners = 4,
	.fuse_corner_data = (struct fuse_corner_data[]){
		[0] = {
			.ref_uV = 688000,
			.max_uV = 828000,
			.min_uV = 568000,
			.volt_cloop_adjust = 20000,
			.volt_oloop_adjust = 40000,
			.quot_offset = 0,
			.quot_scale = 1,
			.quot_adjust = 0,
			.quot_offset_scale = 5,
			.quot_offset_adjust = 0,
		},
		[1] = {
			.ref_uV = 756000,
			.max_uV = 828000,
			.min_uV = 568000,
			.volt_cloop_adjust = 26000,
			.volt_oloop_adjust = 24000,
			.quot_offset = 0,
			.quot_scale = 1,
			.quot_adjust = 0,
			.quot_offset_scale = 5,
			.quot_offset_adjust = 0,
		},
		[2] = {
			.ref_uV = 828000,
			.max_uV = 900000,
			.min_uV = 632000,
			.volt_cloop_adjust = 12000,
			.volt_oloop_adjust = 12000,
			.quot_offset = 0,
			.quot_scale = 1,
			.quot_adjust = 0,
			.quot_offset_scale = 5,
			.quot_offset_adjust = 0,
		},
		[3] = {
			.ref_uV = 1056000,
			.max_uV = 1056000,
			.min_uV = 772000,
			.volt_cloop_adjust = 30000,
			.volt_oloop_adjust = 30000,
			.quot_offset = 0,
			.quot_scale = 1,
			.quot_adjust = 0,
			.quot_offset_scale = 5,
			.quot_offset_adjust = 0,
		},
	},
};

static const struct cpr_desc msm8998_cpr_desc = {
	.min_soc_version = SOCINFO_VERSION(2, 0),
	.num_threads = 2,
	.mem_acc_threshold = 852000,
	.apm_threshold = 800000,
	.apm_crossover = 880000,
	.apm_hysteresis = 0,
	.cpr_base_voltage = 352000,
	.timer_delay_us = 5000,
	.timer_cons_up = 0,
	.timer_cons_down = 2,
	.up_threshold = 2,
	.down_threshold = 2,
	.idle_clocks = 15,
	.count_mode = CPR3_CPR_CTL_COUNT_MODE_ALL_AT_ONCE_MIN,
	.count_repeat = 1,
	.gcnt_us = 1,
	.vreg_step = 4000,
	.vreg_step_up_limit = 1,
	.vreg_step_down_limit = 1,
	.vdd_settle_time_us = 33,
	.corner_settle_time_us = 5,
	.threads = (const struct cpr_thread_desc *[]) {
		&msm8998_thread_silver,
		&msm8998_thread_gold,
	},
};

static const int sdm630_gold_scaling_factor[][CPR3_RO_COUNT] = {
	/* Same RO factors for all fuse corners */
	{
		4040, 4230,    0, 2210, 2560, 2450, 2230, 2220,
		2410, 2300, 2560, 2470, 1600, 3120, 2620, 2280
	}
};

static const int sdm630_silver_scaling_factor[][CPR3_RO_COUNT] = {
	/* Same RO factors for all fuse corners */
	{
		3600, 3600, 3830, 2430, 2520, 2700, 1790, 1760,
		1970, 1880, 2110, 2010, 2510, 4900, 4370, 4780,
	}
};

static const u8 sdm630_gold_level_fuse_corner[] = {
	0, 0, 1, 1, 2, 2, 3, 3, 3, 4, 4,
};

static const int sdm630_gold_ceiling_uV[] = {
	724000, 724000, 724000, 788000, 868000, 868000, 988000, 988000,
	988000, 1068000, 1140000,
};

static const int sdm630_gold_floor_uV[] = {
	588000, 588000, 596000, 652000, 712000, 712000, 744000, 784000,
	784000, 844000, 900000,
};

static const int sdm630_gold_range_uV[] = {
	40000, 40000, 40000, 40000, 40000, 40000, 40000, 66000,
	66000, 40000, 40000,
};

static const struct cprh_vlimit sdm630_gold_bin_vlimit[] = {
	{ .bins = BIT(2), .level = 10, .ceiling = 1140000, .floor = 844000, .range = 40000 },
};

static const struct cprh_speed_bin sdm630_gold_speed_bins[] = {
	{
		.bins = BIT(0),
		.fmax_khz = { 787200, 1344000, 1670400, 2150400, 2380800 },
	}, {
		.bins = BIT(1) | BIT(3),
		.fmax_khz = { 787200, 1344000, 1670400, 2150400, 2208000 },
	}, {
		.bins = BIT(2),
		.fmax_khz = { 787200, 1344000, 1670400, 2150400, 2515200 },
		.ref_uV = { [4] = 1140000 },
	},
};

static const struct cpr_thread_desc sdm630_thread_gold = {
	.level_fuse_corner = sdm630_gold_level_fuse_corner,
	.num_levels = ARRAY_SIZE(sdm630_gold_level_fuse_corner),
	.ceiling_uV = sdm630_gold_ceiling_uV,
	.floor_uV = sdm630_gold_floor_uV,
	.range_uV = sdm630_gold_range_uV,
	.bin_vlimit = sdm630_gold_bin_vlimit,
	.num_bin_vlimit = ARRAY_SIZE(sdm630_gold_bin_vlimit),
	.speed_bins = sdm630_gold_speed_bins,
	.num_speed_bins = ARRAY_SIZE(sdm630_gold_speed_bins),
	.controller_id = 0,
	.hw_tid = 0,
	.ro_scaling_factor = sdm630_gold_scaling_factor,
	.ro_scaling_factor_common = true,
	.sensor_range_start = 0,
	.sensor_range_end = 6,
	.init_voltage_step = 10000,
	.init_voltage_width = 6,
	.step_quot_init_min = 12,
	.step_quot_init_max = 14,
	.num_fuse_corners = 5,
	.fuse_corner_data = (struct fuse_corner_data[]){
		[0] = {
			.ref_uV = 644000,
			.max_uV = 724000,
			.min_uV = 588000,
			.volt_cloop_adjust = -30000,
			.volt_oloop_adjust = 15000,
			.quot_offset = 0,
			.quot_scale = 1,
			.quot_adjust = 0,
			.quot_offset_scale = 5,
			.quot_offset_adjust = 0,
		},
		[1] = {
			.ref_uV = 788000,
			.max_uV = 788000,
			.min_uV = 652000,
			.volt_cloop_adjust = -30000,
			.volt_oloop_adjust = 5000,
			.quot_offset = 0,
			.quot_scale = 1,
			.quot_adjust = 0,
			.quot_offset_scale = 5,
			.quot_offset_adjust = 0,
		},
		[2] = {
			.ref_uV = 868000,
			.max_uV = 868000,
			.min_uV = 712000,
			.volt_cloop_adjust = -30000,
			.volt_oloop_adjust = 5000,
			.quot_offset = 0,
			.quot_scale = 1,
			.quot_adjust = 0,
			.quot_offset_scale = 5,
			.quot_offset_adjust = 0,
		},
		[3] = {
			.ref_uV = 988000,
			.max_uV = 988000,
			.min_uV = 784000,
			.volt_cloop_adjust = -30000,
			.volt_oloop_adjust = 0,
			.quot_offset = 0,
			.quot_scale = 1,
			.quot_adjust = 0,
			.quot_offset_scale = 5,
			.quot_offset_adjust = 0,
		},
		[4] = {
			.ref_uV = 1068000,
			.max_uV = 1068000,
			.min_uV = 844000,
			.volt_cloop_adjust = -30000,
			.volt_oloop_adjust = 0,
			.quot_offset = 0,
			.quot_scale = 1,
			.quot_adjust = 0,
			.quot_offset_scale = 5,
			.quot_offset_adjust = 0,
		},
	},
};

static const u8 sdm630_silver_level_fuse_corner[] = {
	0, 0, 1, 1, 2, 2, 2, 2,
};

static const int sdm630_silver_ceiling_uV[] = {
	724000, 724000, 788000, 788000, 1068000, 1068000, 1068000, 1068000,
};

static const int sdm630_silver_floor_uV[] = {
	588000, 588000, 596000, 652000, 712000, 744000, 784000, 844000,
};

static const int sdm630_silver_range_uV[] = {
	32000, 32000, 32000, 40000, 44000, 40000, 40000, 40000,
};

static const struct cprh_speed_bin sdm630_silver_speed_bins[] = {
	{ .bins = GENMASK(3, 0), .fmax_khz = { 614400, 1094400, 1843200 } },
};

static const struct cpr_thread_desc sdm630_thread_silver = {
	.level_fuse_corner = sdm630_silver_level_fuse_corner,
	.num_levels = ARRAY_SIZE(sdm630_silver_level_fuse_corner),
	.ceiling_uV = sdm630_silver_ceiling_uV,
	.floor_uV = sdm630_silver_floor_uV,
	.range_uV = sdm630_silver_range_uV,
	.speed_bins = sdm630_silver_speed_bins,
	.num_speed_bins = ARRAY_SIZE(sdm630_silver_speed_bins),
	.controller_id = 1,
	.hw_tid = 0,
	.ro_scaling_factor = sdm630_silver_scaling_factor,
	.ro_scaling_factor_common = true,
	.sensor_range_start = 0,
	.sensor_range_end = 6,
	.init_voltage_step = 10000,
	.init_voltage_width = 6,
	.step_quot_init_min = 12,
	.step_quot_init_max = 14,
	.num_fuse_corners = 3,
	.fuse_corner_data = (struct fuse_corner_data[]){
		[0] = {
			.ref_uV = 644000,
			.max_uV = 724000,
			.min_uV = 588000,
			.volt_cloop_adjust = -30000,
			.volt_oloop_adjust = 0,
			.quot_offset = 0,
			.quot_scale = 1,
			.quot_adjust = 0,
			.quot_offset_scale = 5,
			.quot_offset_adjust = 0,
		},
		[1] = {
			.ref_uV = 788000,
			.max_uV = 788000,
			.min_uV = 652000,
			.volt_cloop_adjust = -30000,
			.volt_oloop_adjust = 0,
			.quot_offset = 0,
			.quot_scale = 1,
			.quot_adjust = 0,
			.quot_offset_scale = 5,
			.quot_offset_adjust = 0,
		},
		[2] = {
			.ref_uV = 1068000,
			.max_uV = 1068000,
			.min_uV = 844000,
			.volt_cloop_adjust = -30000,
			.volt_oloop_adjust = 0,
			.quot_offset = 0,
			.quot_scale = 1,
			.quot_adjust = 0,
			.quot_offset_scale = 5,
			.quot_offset_adjust = 0,
		},
	},
};

static const struct cpr_desc sdm630_cpr_desc = {
	.num_threads = 2,
	.apm_threshold = 872000,
	.apm_crossover = 872000,
	.apm_hysteresis = 20000,
	.cpr_base_voltage = 400000,
	.timer_delay_us = 5000,
	.timer_cons_up = 0,
	.timer_cons_down = 2,
	.up_threshold = 2,
	.down_threshold = 2,
	.idle_clocks = 15,
	.count_mode = CPR3_CPR_CTL_COUNT_MODE_ALL_AT_ONCE_MIN,
	.count_repeat = 14,
	.gcnt_us = 1,
	.vreg_step = 4000,
	.vreg_step_up_limit = 1,
	.vreg_step_down_limit = 1,
	.vdd_settle_time_us = 33,
	.corner_settle_time_us = 5,
	.reset_step_quot_loop_en = true,
	.threads = (const struct cpr_thread_desc *[]) {
		&sdm630_thread_gold,
		&sdm630_thread_silver,
	},
};

static const u8 sdm660_gold_level_fuse_corner[] = {
	0, 0, 1, 2, 3, 3, 4,
};

static const int sdm660_gold_ceiling_uV[] = {
	724000, 724000, 788000, 868000, 988000, 988000, 1068000,
};

static const int sdm660_gold_floor_uV[] = {
	588000, 596000, 652000, 712000, 744000, 784000, 844000,
};

static const int sdm660_gold_range_uV[] = {
	40000, 40000, 40000, 40000, 66000, 66000, 40000,
};

static const struct cprh_speed_bin sdm660_gold_speed_bins[] = {
	{
		.bins = BIT(0),
		.fmax_khz = { 1113600, 1401600, 1747200, 2150400, 2457600 },
	}, {
		.bins = BIT(1) | BIT(3) | BIT(4),
		.fmax_khz = { 1113600, 1401600, 1747200, 2150400, 2208000 },
	},
};

static const struct cpr_thread_desc sdm660_thread_gold = {
	.level_fuse_corner = sdm660_gold_level_fuse_corner,
	.num_levels = ARRAY_SIZE(sdm660_gold_level_fuse_corner),
	.ceiling_uV = sdm660_gold_ceiling_uV,
	.floor_uV = sdm660_gold_floor_uV,
	.range_uV = sdm660_gold_range_uV,
	.speed_bins = sdm660_gold_speed_bins,
	.num_speed_bins = ARRAY_SIZE(sdm660_gold_speed_bins),
	.controller_id = 0,
	.hw_tid = 0,
	.ro_scaling_factor = sdm630_gold_scaling_factor,
	.ro_scaling_factor_common = true,
	.sensor_range_start = 0,
	.sensor_range_end = 9,
	.init_voltage_step = 10000,
	.init_voltage_width = 6,
	.step_quot_init_min = 12,
	.step_quot_init_max = 14,
	.num_fuse_corners = 5,
	.fuse_corner_data = (struct fuse_corner_data[]){
		{
			.ref_uV = 724000,
			.max_uV = 724000,
			.min_uV = 596000,
			.volt_cloop_adjust = -22000,
			.volt_oloop_adjust = 16000,
			.quot_offset = 0,
			.quot_scale = 1,
			.quot_adjust = 0,
			.quot_offset_scale = 5,
			.quot_offset_adjust = 0,
		},
		{
			.ref_uV = 788000,
			.max_uV = 788000,
			.min_uV = 652000,
			.volt_cloop_adjust = -9000,
			.volt_oloop_adjust = 27000,
			.quot_offset = 0,
			.quot_scale = 1,
			.quot_adjust = 0,
			.quot_offset_scale = 5,
			.quot_offset_adjust = 0,
		},
		{
			.ref_uV = 868000,
			.max_uV = 868000,
			.min_uV = 712000,
			.volt_cloop_adjust = -7000,
			.volt_oloop_adjust = 39000,
			.quot_offset = 0,
			.quot_scale = 1,
			.quot_adjust = 0,
			.quot_offset_scale = 5,
			.quot_offset_adjust = 0,
		},
		{
			.ref_uV = 988000,
			.max_uV = 988000,
			.min_uV = 784000,
			.volt_cloop_adjust = -2000,
			.volt_oloop_adjust = 39000,
			.quot_offset = 0,
			.quot_scale = 1,
			.quot_adjust = 0,
			.quot_offset_scale = 5,
			.quot_offset_adjust = 0,
		},
		{
			.ref_uV = 1068000,
			.max_uV = 1068000,
			.min_uV = 844000,
			.volt_cloop_adjust = 11000,
			.volt_oloop_adjust = 20000,
			.quot_offset = 0,
			.quot_scale = 1,
			.quot_adjust = 0,
			.quot_offset_scale = 5,
			.quot_offset_adjust = 0,
		},
	},
};

static const u8 sdm660_silver_level_fuse_corner[] = {
	0, 0, 1, 2, 3, 4, 4, 4,
};

static const int sdm660_silver_ceiling_uV[] = {
	724000, 724000, 724000, 788000, 868000, 1068000, 1068000, 1068000,
};

static const int sdm660_silver_floor_uV[] = {
	588000, 588000, 596000, 652000, 712000, 744000, 784000, 844000,
};

static const int sdm660_silver_range_uV[] = {
	32000, 32000, 32000, 40000, 44000, 40000, 40000, 40000,
};

static const struct cprh_speed_bin sdm660_silver_speed_bins[] = {
	{
		.bins = BIT(0) | BIT(1) | BIT(3) | BIT(4),
		.fmax_khz = { 633600, 902400, 1113600, 1401600, 1843200 },
	},
};

static const struct cpr_thread_desc sdm660_thread_silver = {
	.level_fuse_corner = sdm660_silver_level_fuse_corner,
	.num_levels = ARRAY_SIZE(sdm660_silver_level_fuse_corner),
	.ceiling_uV = sdm660_silver_ceiling_uV,
	.floor_uV = sdm660_silver_floor_uV,
	.range_uV = sdm660_silver_range_uV,
	.speed_bins = sdm660_silver_speed_bins,
	.num_speed_bins = ARRAY_SIZE(sdm660_silver_speed_bins),
	.controller_id = 1,
	.hw_tid = 0,
	.ro_scaling_factor = sdm630_silver_scaling_factor,
	.ro_scaling_factor_common = true,
	.sensor_range_start = 0,
	.sensor_range_end = 6,
	.init_voltage_step = 10000,
	.init_voltage_width = 6,
	.step_quot_init_min = 12,
	.step_quot_init_max = 14,
	.num_fuse_corners = 5,
	.fuse_corner_data = (struct fuse_corner_data[]){
		{
			.ref_uV = 644000,
			.max_uV = 724000,
			.min_uV = 588000,
			.volt_cloop_adjust = -32000,
			.volt_oloop_adjust = -4000,
			.quot_offset = 0,
			.quot_scale = 1,
			.quot_adjust = 0,
			.quot_offset_scale = 5,
			.quot_offset_adjust = 0,
		},
		{
			.ref_uV = 724000,
			.max_uV = 724000,
			.min_uV = 596000,
			.volt_cloop_adjust = -30000,
			.volt_oloop_adjust = 4000,
			.quot_offset = 0,
			.quot_scale = 1,
			.quot_adjust = 0,
			.quot_offset_scale = 5,
			.quot_offset_adjust = 0,
		},
		{
			.ref_uV = 788000,
			.max_uV = 788000,
			.min_uV = 652000,
			.volt_cloop_adjust = -29000,
			.volt_oloop_adjust = 7000,
			.quot_offset = 0,
			.quot_scale = 1,
			.quot_adjust = 0,
			.quot_offset_scale = 5,
			.quot_offset_adjust = 0,
		},
		{
			.ref_uV = 868000,
			.max_uV = 868000,
			.min_uV = 712000,
			.volt_cloop_adjust = -23000,
			.volt_oloop_adjust = 19000,
			.quot_offset = 0,
			.quot_scale = 1,
			.quot_adjust = 0,
			.quot_offset_scale = 5,
			.quot_offset_adjust = 0,
		},
		{
			.ref_uV = 1068000,
			.max_uV = 1068000,
			.min_uV = 844000,
			.volt_cloop_adjust = -21000,
			.volt_oloop_adjust = -8000,
			.quot_offset = 0,
			.quot_scale = 1,
			.quot_adjust = 0,
			.quot_offset_scale = 5,
			.quot_offset_adjust = 0,
		},
	},
};

static const struct cpr_desc sdm660_cpr_desc = {
	.num_threads = 2,
	.apm_threshold = 872000,
	.apm_crossover = 872000,
	.apm_hysteresis = 20000,
	.cpr_base_voltage = 400000,
	.timer_delay_us = 5000,
	.timer_cons_up = 0,
	.timer_cons_down = 2,
	.up_threshold = 2,
	.down_threshold = 2,
	.idle_clocks = 15,
	.count_mode = CPR3_CPR_CTL_COUNT_MODE_ALL_AT_ONCE_MIN,
	.count_repeat = 14,
	.gcnt_us = 1,
	.vreg_step = 4000,
	.vreg_step_up_limit = 1,
	.vreg_step_down_limit = 1,
	.vdd_settle_time_us = 33,
	.corner_settle_time_us = 5,
	.reset_step_quot_loop_en = true,
	.threads = (const struct cpr_thread_desc *[]) {
		&sdm660_thread_gold,
		&sdm660_thread_silver,
	},
};

static void cpr_pd_detach_dev(struct generic_pm_domain *domain,
			      struct device *dev)
{
	struct cpr_thread *thread = container_of(domain, struct cpr_thread, pd);
	struct cpr_drv *drv = thread->drv;

	guard(mutex)(&drv->lock);

	dev_dbg(drv->dev, "detach callback for: %s\n", dev_name(dev));
	thread->attached_cpu_dev = NULL;
	thread->pd_dev = NULL;
}

static int cpr_pd_attach_dev(struct generic_pm_domain *domain,
			     struct device *dev,
			     const struct of_phandle_args *genpdspec);

/**
 * cprh_init_corners() - Initialise the corners of an attached CPRh thread
 * @pd_dev:   Device the power domain was attached to
 * @cpu_dev:  Device owning the operating points to adjust
 * @ext_data: Filled in with the thresholds of the thread
 *
 * The corner voltages are computed from the fuses and written into the
 * operating points of @cpu_dev, so this can only run once that table has
 * been populated.
 *
 * Returns: Zero for success, otherwise negative value on errors.
 */
int cprh_init_corners(struct device *pd_dev, struct device *cpu_dev,
		      struct cpr_ext_data *ext_data)
{
	struct generic_pm_domain *genpd;
	struct cpr_thread *thread;
	struct cpr_drv *drv;
	int ret;

	if (!pd_dev->pm_domain)
		return -ENODEV;

	genpd = container_of(pd_dev->pm_domain, struct generic_pm_domain,
			     domain);
	if (genpd->attach_dev != cpr_pd_attach_dev)
		return -ENODEV;

	thread = container_of(genpd, struct cpr_thread, pd);
	drv = thread->drv;

	guard(mutex)(&drv->lock);

	if (thread->attached_cpu_dev) {
		*ext_data = thread->ext_data;
		return 0;
	}

	thread->attached_cpu_dev = cpu_dev;

	ret = cprh_corner_init(thread);
	if (ret) {
		thread->attached_cpu_dev = NULL;
		return dev_err_probe(drv->dev, ret,
				     "Couldn't initialize corners\n");
	}

	dev_info(drv->dev, "thread %d initialized with %u OPPs\n",
		 thread->id, thread->num_corners);

	*ext_data = thread->ext_data;

	return 0;
}
EXPORT_SYMBOL_GPL(cprh_init_corners);

static int cpr_pd_attach_dev(struct generic_pm_domain *domain,
			     struct device *dev,
			     const struct of_phandle_args *genpdspec)
{
	struct cpr_thread *thread = container_of(domain, struct cpr_thread, pd);
	struct cpr_drv *drv = thread->drv;
	int ret;

	guard(mutex)(&drv->lock);

	dev_dbg(drv->dev, "attach callback for: %s\n", dev_name(dev));

	/* All the CPUs of the cluster share the thread */
	if (thread->pd_dev)
		return 0;

	thread->pd_dev = dev;

	/* Not every SoC has an APM or MEM-ACC threshold */
	thread->ext_data.apm_threshold_uV = -1;
	thread->ext_data.mem_acc_threshold_uV = -1;

	dev_dbg(drv->dev, "attached to: %s\n", dev_name(dev));

	ret = dev_pm_opp_get_opp_count(&thread->pd.dev);
	if (ret < 0) {
		dev_err(drv->dev, "could not get OPP count\n");
		thread->pd_dev = NULL;
		return ret;
	}
	thread->num_corners = ret;

	if (!thread->corners)
		thread->corners = devm_kcalloc(drv->dev,
					       thread->num_corners +
					       drv->extra_corners,
					       sizeof(*thread->corners),
					       GFP_KERNEL);
	if (!thread->corners) {
		thread->pd_dev = NULL;
		return -ENOMEM;
	}

	/*
	 * The corners are initialized from the operating points of the
	 * consumer, which cannot be populated before the power domain has
	 * been attached. The consumer calls cprh_init_corners()
	 * once it has added them.
	 */
	return 0;
}

static int cprh_debug_info_show(struct seq_file *s, void *unused)
{
	struct cpr_thread *thread = s->private;
	struct fuse_corner *fuse = thread->fuse_corners;
	struct corner *corner = thread->corners;
	u32 tid = thread->desc->hw_tid;
	u32 ctl, reg;
	unsigned int i;

	guard(mutex)(&thread->drv->lock);

	ctl = cpr_read(thread, CPR3_REG_CPR_CTL);
	seq_printf(s, "cpr_ctl = 0x%x\n", ctl);

	seq_printf(s, "thread %d - hw tid: %u:\n",
		   thread->id, thread->desc->hw_tid);
	seq_printf(s, "%d corners, derived from %d fuse corners\n",
		   thread->num_corners, thread->desc->num_fuse_corners);

	if (!thread->attached_cpu_dev)
		return 0;

	for (i = 0; i < thread->num_corners; i++, corner++)
		seq_printf(s, "corner %d - uV=[%d %d %d] quot=%d freq=%llu\n",
			   i, corner->min_uV, corner->uV, corner->max_uV,
			   corner->fuse_corner->quot - corner->quot_adjust,
			   corner->freq);

	for (i = 0; i < thread->desc->num_fuse_corners; i++, fuse++)
		seq_printf(s, "fuse %d - uV=[%d %d %d] quot=%d freq=%llu\n",
			   i, fuse->min_uV, fuse->uV, fuse->max_uV,
			   fuse->quot, fuse->max_freq);

	reg = cpr_read(thread, CPR3_REG_RESULT0(tid));
	seq_printf(s, "cpr_result_0 = 0x%x\n  [", reg);
	seq_printf(s, "busy = %lu, ", FIELD_GET(CPR3_RESULT0_BUSY, reg));
	seq_printf(s, "step_dn = %lu, ", FIELD_GET(CPR3_RESULT0_STEP_DN, reg));
	seq_printf(s, "step_up = %lu, ", FIELD_GET(CPR3_RESULT0_STEP_UP, reg));
	seq_printf(s, "error_steps = %lu, ", FIELD_GET(CPR3_RESULT0_ERROR_STEPS, reg));
	seq_printf(s, "error = %lu, ", FIELD_GET(CPR3_RESULT0_ERROR, reg));
	seq_printf(s, "negative = %lu", FIELD_GET(CPR3_RESULT0_NEG, reg));
	seq_puts(s, "]\n");

	reg = cpr_read(thread, CPR3_REG_RESULT1(tid));
	seq_printf(s, "cpr_result_1 = 0x%x\n  [", reg);
	seq_printf(s, "quot_min = %lu, ", FIELD_GET(CPR3_RESULT1_QUOT_MIN, reg));
	seq_printf(s, "quot_max = %lu, ", FIELD_GET(CPR3_RESULT1_QUOT_MAX, reg));
	seq_printf(s, "ro_min = %lu, ", FIELD_GET(CPR3_RESULT1_RO_MIN, reg));
	seq_printf(s, "ro_max = %lu", FIELD_GET(CPR3_RESULT1_RO_MAX, reg));
	seq_puts(s, "]\n");

	reg = cpr_read(thread, CPR3_REG_RESULT2(tid));
	seq_printf(s, "cpr_result_2 = 0x%x\n  [", reg);
	seq_printf(s, "qout_step_min = %lu, ", FIELD_GET(CPR3_RESULT2_STEP_QUOT_MIN, reg));
	seq_printf(s, "qout_step_max = %lu, ", FIELD_GET(CPR3_RESULT2_STEP_QUOT_MAX, reg));
	seq_printf(s, "sensor_min = %lu, ", FIELD_GET(CPR3_RESULT2_SENSOR_MIN, reg));
	seq_printf(s, "sensor_max = %lu", FIELD_GET(CPR3_RESULT2_SENSOR_MAX, reg));
	seq_puts(s, "]\n");

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(cprh_debug_info);

static void cprh_debugfs_init(struct cpr_drv *drv)
{
	int i;

	drv->debugfs = debugfs_create_dir("qcom_cprh", NULL);

	for (i = 0; i < drv->desc->num_threads; i++) {
		char buf[50];

		snprintf(buf, sizeof(buf), "thread%d", i);

		debugfs_create_file(buf, 0444, drv->debugfs, &drv->threads[i],
				    &cprh_debug_info_fops);
	}
}

/**
 * cpr_thread_init() - Initialize CPR thread related parameters
 * @drv: Main driver structure
 * @tid: Thread ID
 *
 * Return: Zero for success, negative number on error
 */
static int cpr_thread_init(struct cpr_drv *drv, int tid)
{
	const struct cpr_desc *desc = drv->desc;
	const struct cpr_thread_desc *tdesc = desc->threads[tid];
	struct cpr_thread *thread = &drv->threads[tid];
	int ret;

	thread->id = tid;
	thread->drv = drv;
	thread->desc = tdesc;

	thread->speed_bin = cprh_find_speed_bin(thread);
	if (!thread->speed_bin) {
		dev_err(drv->dev, "unsupported speed bin %u\n", drv->speed_bin);
		return -ENODEV;
	}

	thread->fuse_corners = devm_kcalloc(drv->dev,
					    tdesc->num_fuse_corners +
					    drv->extra_corners,
					    sizeof(*thread->fuse_corners),
					    GFP_KERNEL);
	if (!thread->fuse_corners)
		return -ENOMEM;

	thread->fused_quots = devm_kcalloc(drv->dev, tdesc->num_fuse_corners,
					   sizeof(*thread->fused_quots),
					   GFP_KERNEL);
	if (!thread->fused_quots)
		return -ENOMEM;

	thread->cpr_fuses = cpr_get_fuses(drv->dev, tid,
					  tdesc->num_fuse_corners);
	if (IS_ERR(thread->cpr_fuses))
		return PTR_ERR(thread->cpr_fuses);

	ret = cpr_populate_ring_osc_idx(thread->drv->dev, thread->fuse_corners,
					thread->cpr_fuses,
					tdesc->num_fuse_corners);
	if (ret)
		return ret;

	ret = cpr_fuse_corner_init(thread);
	if (ret)
		return ret;

	thread->pd.name = devm_kasprintf(drv->dev, GFP_KERNEL,
					 "%s_thread%d",
					 drv->dev->of_node->full_name,
					 thread->id);
	if (!thread->pd.name)
		return -EINVAL;

	thread->pd.attach_dev = cpr_pd_attach_dev;
	thread->pd.detach_dev = cpr_pd_detach_dev;
	/* The performance states are applied by the OSM */
	thread->pd.set_performance_state = cprh_dummy_set_performance_state;
	thread->pd.flags = GENPD_FLAG_ALWAYS_ON;

	drv->cell_data.domains[tid] = &thread->pd;

	return pm_genpd_init(&thread->pd, NULL, false);
}

/**
 * cprh_resources_init() - Initialize resources used by this driver
 * @pdev: Platform device
 * @drv:  Main driver structure
 *
 * Return: Zero for success, negative number on error
 */
static int cprh_resources_init(struct platform_device *pdev,
			       struct cpr_drv *drv)
{
	const struct cpr_desc *desc = drv->desc;
	struct cpr_thread *threads = drv->threads;
	unsigned int i;
	u8 cid_mask = 0;

	/*
	 * Each controller has its own register space, shared by its threads,
	 * which are listed together: C0-T0..C0-Tn, C1-T0..C1-Tn.
	 */
	for (i = 0; i < desc->num_threads; i++) {
		u8 cid = desc->threads[i]->controller_id;

		if (cid_mask & BIT(cid)) {
			if (desc->threads[i - 1]->controller_id != cid) {
				dev_err(drv->dev, "Bad threads order. Please fix!\n");
				return -EINVAL;
			}
			threads[i].base = threads[i - 1].base;
			continue;
		}
		threads[i].base = devm_platform_ioremap_resource(pdev, cid);
		if (IS_ERR(threads[i].base))
			return PTR_ERR(threads[i].base);
		cid_mask |= BIT(cid);
	}
	return 0;
}

static int cprh_check_soc_version(struct device *dev, u32 min_version)
{
	u32 version;
	int ret;

	if (!min_version)
		return 0;

	ret = qcom_smem_get_soc_version(&version);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read the SoC version\n");

	if (version < min_version)
		return dev_err_probe(dev, -ENODEV, "unsupported SoC version %u.%u\n",
				     SOCINFO_MAJOR(version), SOCINFO_MINOR(version));

	return 0;
}

static int cpr_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct cpr_drv *drv;
	const struct cpr_desc *desc;
	unsigned int i, t;
	int ret;

	desc = of_device_get_match_data(dev);
	if (!desc)
		return dev_err_probe(dev, -EINVAL, "Couldn't get match data\n");

	ret = cprh_check_soc_version(dev, desc->min_soc_version);
	if (ret)
		return ret;

	drv = devm_kzalloc(dev, sizeof(*drv), GFP_KERNEL);
	if (!drv)
		return -ENOMEM;

	drv->dev = dev;
	drv->desc = desc;
	drv->threads = devm_kcalloc(dev, desc->num_threads,
				    sizeof(*drv->threads), GFP_KERNEL);
	if (!drv->threads)
		return -ENOMEM;

	drv->cell_data.num_domains = desc->num_threads;
	drv->cell_data.domains = devm_kcalloc(drv->dev,
					      drv->cell_data.num_domains,
					      sizeof(*drv->cell_data.domains),
					      GFP_KERNEL);
	if (!drv->cell_data.domains)
		return -ENOMEM;

	mutex_init(&drv->lock);

	ret = cprh_resources_init(pdev, drv);
	if (ret)
		return dev_err_probe(dev, ret, "Couldn't initialize CPR resources\n");

	drv->vreg_step = desc->vreg_step;

	ret = nvmem_cell_read_variable_le_u32(dev, "cpr_fuse_revision", &drv->fusing_rev);
	if (ret)
		return dev_err_probe(dev, ret, "Couldn't get revision fuse\n");

	ret = nvmem_cell_read_variable_le_u32(dev, "cpr_force_highest_corner",
					      &drv->force_highest_corner);
	if (ret && ret != -ENOENT)
		return dev_err_probe(dev, ret, "Couldn't get force highest corner fuse\n");

	ret = nvmem_cell_read_variable_le_u32(dev, "cpr_speed_bin", &drv->speed_bin);
	if (ret)
		return dev_err_probe(dev, ret, "Couldn't get speedbin fuse\n");

	/* The APM and MEM-ACC switches each need a crossover corner */
	if (desc->apm_crossover && desc->apm_hysteresis >= 0)
		drv->extra_corners++;

	if (desc->mem_acc_threshold)
		drv->extra_corners++;

	/* Initialize all threads */
	for (i = 0; i < desc->num_threads; i++) {
		ret = cpr_thread_init(drv, i);
		if (ret)
			goto unreg_genpd;
	}

	/* Initialize global parameters */
	ret = cprh_init_parameters(drv);
	if (ret)
		goto unreg_genpd;

	/* Write initial configuration on all threads */
	for (t = 0; t < desc->num_threads; t++) {
		ret = cpr_configure(&drv->threads[t]);
		if (ret)
			goto unreg_genpd;
	}

	ret = of_genpd_add_provider_onecell(dev->of_node, &drv->cell_data);
	if (ret)
		goto unreg_genpd;

	platform_set_drvdata(pdev, drv);
	cprh_debugfs_init(drv);

	return 0;

unreg_genpd:
	while (i--)
		pm_genpd_remove(&drv->threads[i].pd);

	return dev_err_probe(dev, ret, "Error initializing CPR\n");
}

static void cprh_set_loop(struct cpr_drv *drv, bool enable)
{
	int i;

	mutex_lock(&drv->lock);
	for (i = 0; i < drv->desc->num_threads; i++) {
		struct cpr_thread *thread = &drv->threads[i];

		if (thread->attached_cpu_dev)
			cpr_masked_write(thread, CPR3_REG_CPR_CTL,
					 CPR3_CPR_CTL_LOOP_EN,
					 enable ? CPR3_CPR_CTL_LOOP_EN : 0);
	}
	mutex_unlock(&drv->lock);
}

static int cpr_suspend(struct device *dev)
{
	cprh_set_loop(dev_get_drvdata(dev), false);

	return 0;
}

static int cpr_resume(struct device *dev)
{
	cprh_set_loop(dev_get_drvdata(dev), true);

	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(cprh_pm_ops, cpr_suspend, cpr_resume);

static const struct of_device_id cprh_match_table[] = {
	{ .compatible = "qcom,msm8998-cprh", .data = &msm8998_cpr_desc },
	{ .compatible = "qcom,sdm630-cprh", .data = &sdm630_cpr_desc },
	{ .compatible = "qcom,sdm660-cprh", .data = &sdm660_cpr_desc },
	{ }
};
MODULE_DEVICE_TABLE(of, cprh_match_table);

static struct platform_driver cprh_driver = {
	.probe		= cpr_probe,
	.driver		= {
		.name	= "qcom-cprh",
		.of_match_table = cprh_match_table,
		.pm	= pm_sleep_ptr(&cprh_pm_ops),
		.suppress_bind_attrs = true,
	},
};

static int __init cprh_init(void)
{
	return platform_driver_register(&cprh_driver);
}
module_init(cprh_init);

MODULE_DESCRIPTION("Core Power Reduction Hardened (CPRh) driver");
MODULE_LICENSE("GPL");
