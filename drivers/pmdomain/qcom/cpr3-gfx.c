// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2013-2020, The Linux Foundation. All rights reserved.
 * Copyright (c) 2019 Linaro Limited
 * Copyright (c) 2021, AngeloGioacchino Del Regno
 *                     <angelogioacchino.delregno@somainline.org>
 * Copyright (c) 2022, Linaro Limited
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/module.h>
#include <linux/err.h>
#include <linux/string.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/bitops.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/slab.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_opp.h>
#include <linux/regmap.h>
#include <linux/mfd/syscon.h>
#include <linux/regulator/consumer.h>
#include <linux/clk.h>
#include <linux/nvmem-consumer.h>
#include <linux/soc/qcom/smem.h>
#include <linux/soc/qcom/socinfo.h>
#include "cpr-common.h"
#include "cpr3-regs.h"

struct gfx_fuse_corner_data {
	struct fuse_corner_data fcd;
};

struct cpr_corner {
	struct corner corner;
	int last_uV;
	int cl_floor_uV;
	u32 ro_mask;
	u16 quot[CPR3_RO_COUNT];
};

/**
 * struct cpr_thread_desc - per-thread CPR parameters
 * @init_voltage_step:  voltage in uV per step of the fused initial voltage
 * @init_voltage_width: bit-width of the fused initial voltage values
 * @num_fuse_corners:   number of entries in @fuse_corner_data
 * @fuse_corner_data:   per fuse corner reference data
 * @level_fuse_corner:  fuse corner of each performance level, starting from 1
 * @num_levels:         number of entries in @level_fuse_corner
 */
struct cpr_thread_desc {
	int		init_voltage_step;
	int		init_voltage_width;
	unsigned int	num_fuse_corners;
	struct gfx_fuse_corner_data *fuse_corner_data;
	const u8	*level_fuse_corner;
	unsigned int	num_levels;
};

#define CPR_GFX_NUM_FUSE_CORNERS	4
#define CPR_GFX_NUM_FUSE_REVS		8

#define CPR_GFX_LIMITATION_UNSUPPORTED		2
#define CPR_GFX_LIMITATION_NO_CPR		3

#define CPR_GFX_OFFSET_FUSE_STEP		10000

#define CPR_GFX_BINNING_NEXT_CORNER		0xf
#define CPR_GFX_BINNING_SAFE_CORNER		0xe
#define CPR_GFX_BINNING_MAX_FUSE_CORNER		1

#define CPR_GFX_AGING_TRIES			5

struct cpr_cl_corner_data {
	u16 quot[CPR3_RO_COUNT];
};

/**
 * struct cpr_cl_desc - closed-loop operation parameters
 * @loop:              loop parameters
 * @corners:           per corner target quotients
 * @num_corners:       number of entries in @corners
 * @ro_scale:          per-RO scaling factors in quotient per volt
 * @volt_adjust:       per rev-group, per corner closed-loop adjustments
 * @rev_group:         fusing revision to @volt_adjust row
 * @floor_range:       per corner maximum floor to ceiling distance in uV
 * @offset_map:        per corner fused closed-loop offset (1-based), 0 for none
 * @offset_width:      per fuse corner bit-width of the offset fuse, 0 for none
 * @offset_min_rev:    lowest fusing revision applying the offsets
 */
struct cpr_cl_desc {
	const struct cpr3_loop_desc *loop;
	const struct cpr_cl_corner_data *corners;
	unsigned int num_corners;
	const int *ro_scale;
	const int *volt_adjust;
	const u8 *rev_group;
	const int *floor_range;
	const u8 *offset_map;
	u8 offset_width[CPR_GFX_NUM_FUSE_CORNERS];
	u8 offset_min_rev;
};

/**
 * struct cpr_gfx_aging_desc - silicon aging compensation parameters
 * @sensor:      aging sensor parameters
 * @min_rev:     lowest fusing revision compensating aging
 * @level:       highest corner level the aging sensor is measured at
 * @ref_uV:      rail voltage of the aging measurement
 * @max_uV:      largest aging margin, 0 for no aging compensation
 * @ro_scale:    aging sensor RO scaling factor in quotient per V
 * @diff_step:   quotient per step of the fused initial aging difference
 * @diff_width:  bit-width of the fused initial aging difference
 * @oloop:       the aging margin also raises the open-loop voltages
 */
struct cpr_gfx_aging_desc {
	struct cpr3_aging_desc sensor;
	u8 min_rev;
	u8 level;
	int ref_uV;
	int max_uV;
	int ro_scale;
	int diff_step;
	int diff_width;
	bool oloop;
};

/**
 * struct cpr_desc - CPR controller description
 * @min_soc_version:      lowest SoC version the parameters apply to, 0 for any
 * @num_threads:          number of threads (power domains) on the controller
 * @cpr_base_voltage:     lowest voltage in uV this rail may use
 * @cpr_max_voltage:      highest voltage in uV this rail may use
 * @vreg_step_fixed:      regulator step in uV when it cannot be queried
 * @threads:              per-thread parameters
 * @oloop_adjust:         per fusing-revision-group open-loop adjustments
 * @ref_uV:               per fusing-revision-group fuse reference voltages,
 *                        NULL to use the ones of the thread
 * @rev_group:            fusing revision to @oloop_adjust, @ref_uV and
 *                        @ceiling row
 * @num_corners:          number of corners in @ceiling and @floor
 * @ceiling:              per rev-group, per corner ceiling voltages, NULL to
 *                        use the fuse corner maximum
 * @floor:                per corner floor voltages, NULL to use the fuse
 *                        corner minimum
 * @interpolate:          interpolate the open-loop voltages between fuse
 *                        corners
 * @partial_binning:      the lowest init voltage fuses flag partially binned
 *                        parts
 * @cl:                   closed-loop parameters, NULL for open-loop only
 * @aging:                silicon aging compensation parameters
 */
struct cpr_desc {
	u32			min_soc_version;
	unsigned int		num_threads;
	const int		(*oloop_adjust)[CPR_GFX_NUM_FUSE_CORNERS];
	const int		(*ref_uV)[CPR_GFX_NUM_FUSE_CORNERS];
	u8			rev_group[CPR_GFX_NUM_FUSE_REVS];
	unsigned int		num_corners;
	const int		*ceiling;
	const int		*floor;
	u32			cpr_base_voltage;
	u32			cpr_max_voltage;
	u16			vreg_step_fixed;
	const struct cpr_thread_desc **threads;
	const struct cpr_cl_desc *cl;
	struct cpr_gfx_aging_desc aging;
	bool			interpolate;
	bool			partial_binning;
};

struct cpr_drv;
struct cpr_thread {
	int			num_corners;
	int			id;
	struct cpr_corner		*corner;
	struct cpr_corner		*corners;
	struct fuse_corner	*fuse_corners;
	struct cpr_drv		*drv;
	struct gfx_fuse_corner_data *fdata;
	struct generic_pm_domain pd;
	struct device		*attached_gpu_dev;

	const struct cpr_fuse	*cpr_fuses;
	const struct cpr_thread_desc *desc;
};

struct cpr_drv {
	struct device		*dev;
	struct mutex		lock; /* protects voltage/corner state */
	struct regulator	*vreg;
	struct regmap		*tcsr;
	u32			fusing_rev;
	u32			limitation;
	u32			force_highest_corner;
	u32			init_fuse[CPR_GFX_NUM_FUSE_CORNERS];
	int			offset_uV[CPR_GFX_NUM_FUSE_CORNERS];
	u32			last_uV;
	int			fuse_level_set;
	unsigned int		vreg_step;

	struct cpr3_loop	loop;
	struct clk_bulk_data	clks[3];
	int			irq;
	bool			cloop;
	bool			aging_pending;
	int			aging_uV;
	int			aging_init_diff;

	struct cpr_thread	*threads;

	const struct cpr_desc	*desc;
	const struct acc_desc	*acc_desc;
};

/**
 * cpr_set_acc() - Set fuse level to the mem-acc
 * @drv: Main driver structure
 * @f:   Fuse level
 */
static void cpr_set_acc(struct cpr_drv *drv, int f)
{
	const struct acc_desc *desc = drv->acc_desc;
	const struct reg_sequence *s = desc->settings;
	int n = desc->num_regs_per_fuse;

	if (!s || f == drv->fuse_level_set)
		return;

	regmap_multi_reg_write(drv->tcsr, s + (n * f), n);
	drv->fuse_level_set = f;
}

/*
 * The settled voltage starts at the open-loop voltage, which is also the
 * ceiling, so only the down interrupt is armed.
 */
static void cpr_cl_start(struct cpr_thread *thread)
{
	struct cpr_drv *drv = thread->drv;
	struct cpr_corner *corner = thread->corner;
	u32 quot[CPR3_RO_COUNT];
	int i;

	if (corner->ro_mask == CPR3_RO_MASK)
		return;

	for (i = 0; i < CPR3_RO_COUNT; i++)
		quot[i] = corner->quot[i];

	cpr3_loop_set_targets(&drv->loop, thread->id, corner->ro_mask, quot);
	cpr3_loop_arm(&drv->loop, corner->last_uV < corner->corner.uV,
		      corner->last_uV > corner->cl_floor_uV);
	cpr3_loop_enable(&drv->loop, true);
}

static int cpr_pre_voltage(struct cpr_thread *thread,
			   enum voltage_change_dir dir,
			   int fuse_level)
{
	struct cpr_drv *drv = thread->drv;

	if (drv->tcsr && dir == DOWN)
		cpr_set_acc(drv, fuse_level);

	return 0;
}

static int cpr_post_voltage(struct cpr_thread *thread,
			    enum voltage_change_dir dir,
			    int fuse_level)
{
	struct cpr_drv *drv = thread->drv;

	if (drv->tcsr && dir == UP)
		cpr_set_acc(drv, fuse_level);

	return 0;
}

static int cpr_gfx_set_vdd(struct cpr_thread *thread, int new_uV,
			   int fuse_level)
{
	struct cpr_drv *drv = thread->drv;
	enum voltage_change_dir dir;
	int ret;

	if (new_uV == drv->last_uV && fuse_level == drv->fuse_level_set)
		return 0;

	dir = new_uV < drv->last_uV ? DOWN : UP;

	ret = cpr_pre_voltage(thread, dir, fuse_level);
	if (ret)
		return ret;

	ret = regulator_set_voltage(drv->vreg, new_uV, new_uV);
	if (ret) {
		int now_uV = regulator_get_voltage(drv->vreg);

		dev_err_ratelimited(drv->dev, "failed to set voltage %d: %d\n",
				    new_uV, ret);
		if (now_uV > 0)
			drv->last_uV = now_uV;
		return ret;
	}

	ret = cpr_post_voltage(thread, dir, fuse_level);
	if (ret)
		return ret;

	drv->last_uV = new_uV;

	return 0;
}

/**
 * cpr_commit_state() - apply the currently selected corner
 * @thread: CPR thread
 *
 * Program the mem-acc setting and the voltage for the corner the thread
 * points at: when the voltage goes down the ACC is switched before it,
 * otherwise after it.
 *
 * Return: Zero for success or negative number on errors.
 */
static int cpr_commit_state(struct cpr_thread *thread)
{
	struct cpr_drv *drv = thread->drv;
	struct cpr_corner *corner = thread->corner;
	int fuse_level, new_uV, ret;

	fuse_level = corner->corner.fuse_corner - &thread->fuse_corners[0];
	new_uV = corner->last_uV;

	dev_vdbg(drv->dev, "new uV: %d, last uV: %d\n", new_uV, drv->last_uV);

	/*
	 * Safety measure: if the voltage is out of the globally allowed
	 * range, then go out and warn the user. This should never happen.
	 */
	if (new_uV > drv->desc->cpr_max_voltage ||
	    new_uV < drv->desc->cpr_base_voltage) {
		dev_warn(drv->dev, "voltage (%d uV) out of range\n", new_uV);
		return -EINVAL;
	}

	if (drv->cloop)
		cpr3_loop_enable(&drv->loop, false);

	ret = cpr_gfx_set_vdd(thread, new_uV, fuse_level);
	if (ret)
		return ret;

	if (drv->cloop)
		cpr_cl_start(thread);

	return 0;
}

static int cpr3_corner_init(struct cpr_thread *thread);

/*
 * The aging sensor is measured once, at the aging reference voltage, the
 * first time the GPU runs a corner up to the aging one whose ceiling is not
 * above the reference.
 */
static bool cpr_gfx_aging_ready(struct cpr_thread *thread)
{
	struct cpr_drv *drv = thread->drv;
	const struct cpr_gfx_aging_desc *aging = &drv->desc->aging;

	return drv->aging_pending && thread->corner &&
	       thread->corner - thread->corners < aging->level &&
	       aging->level <= thread->num_corners &&
	       thread->corner->corner.uV <= aging->ref_uV;
}

static void cpr_gfx_aging(struct cpr_thread *thread)
{
	struct cpr_drv *drv = thread->drv;
	const struct cpr_gfx_aging_desc *aging = &drv->desc->aging;
	struct cpr_corner *ref = &thread->corners[aging->level - 1];
	unsigned int sensor = aging->sensor.sensor, tries, mode;
	int diff, ret;

	if (readl(drv->loop.base + CPR3_REG_SENSOR_MASK_READ(sensor / 32)) &
	    BIT(sensor % 32))
		return;

	ret = regulator_get_mode(drv->vreg);
	mode = ret;
	if (ret > 0)
		ret = regulator_set_mode(drv->vreg, REGULATOR_MODE_NORMAL);
	if (ret) {
		dev_warn(drv->dev, "cannot force PWM, keeping the full aging margin: %d\n",
			 ret);
		drv->aging_pending = false;
		return;
	}

	cpr3_loop_enable(&drv->loop, false);

	ret = cpr_gfx_set_vdd(thread, aging->ref_uV,
			      ref->corner.fuse_corner - thread->fuse_corners);
	if (ret) {
		regulator_set_mode(drv->vreg, mode);
		return;
	}

	for (tries = 0; tries < CPR_GFX_AGING_TRIES; tries++) {
		ret = cpr3_loop_measure_aging(&drv->loop, &aging->sensor, &diff);
		if (!ret || ret == -EAGAIN)
			break;
	}

	regulator_set_mode(drv->vreg, mode);

	if (ret == -EAGAIN)
		return;

	drv->aging_pending = false;
	if (ret) {
		dev_err(drv->dev, "aging measurement failed: %d\n", ret);
		return;
	}

	drv->aging_uV = max_t(s64, div_s64((s64)(diff - drv->aging_init_diff) *
					   1000000, aging->ro_scale), 0);
	dev_info(drv->dev, "aging quotient difference %d (fused %d), margin %d uV\n",
		 diff, drv->aging_init_diff, min(drv->aging_uV, aging->max_uV));

	ret = cpr3_corner_init(thread);
	if (ret)
		dev_err(drv->dev, "failed to apply the aging margin: %d\n", ret);
}

static unsigned int cpr_get_cur_perf_state(struct cpr_thread *thread)
{
	return thread->corner ? thread->corner - thread->corners + 1 : 0;
}

static int cpr_set_performance_state(struct generic_pm_domain *domain,
				     unsigned int state)
{
	struct cpr_thread *thread = container_of(domain, struct cpr_thread, pd);
	struct cpr_drv *drv = thread->drv;
	struct cpr_corner *corner, *end, *old;
	int ret = 0;

	mutex_lock(&drv->lock);
	old = thread->corner;

	dev_dbg(drv->dev, "setting perf state: %u (prev state: %u)\n",
		state, cpr_get_cur_perf_state(thread));

	if (!state) {
		if (drv->cloop && old) {
			cpr3_loop_enable(&drv->loop, false);
			clk_bulk_disable(ARRAY_SIZE(drv->clks), drv->clks);
		}
		thread->corner = NULL;
		goto unlock;
	}

	/* The lowest performance state is 1 */
	corner = thread->corners + state - 1;
	end = &thread->corners[thread->num_corners - 1];
	if (corner > end || corner < thread->corners) {
		ret = -EINVAL;
		goto unlock;
	}

	if (drv->cloop && !old) {
		ret = clk_bulk_enable(ARRAY_SIZE(drv->clks), drv->clks);
		if (ret)
			goto unlock;
	}

	thread->corner = corner;

	if (cpr_gfx_aging_ready(thread))
		cpr_gfx_aging(thread);

	ret = cpr_commit_state(thread);
	if (ret) {
		thread->corner = old;
		if (old && cpr_commit_state(thread))
			dev_err(drv->dev, "cannot restore the previous corner\n");
		if (drv->cloop && !old)
			clk_bulk_disable(ARRAY_SIZE(drv->clks), drv->clks);
	}

unlock:
	mutex_unlock(&drv->lock);

	return ret;
}

static bool cpr_gfx_partially_binned(struct cpr_drv *drv, unsigned int fnum)
{
	return drv->desc->partial_binning &&
	       fnum <= CPR_GFX_BINNING_MAX_FUSE_CORNER &&
	       (drv->init_fuse[fnum] == CPR_GFX_BINNING_NEXT_CORNER ||
		drv->init_fuse[fnum] == CPR_GFX_BINNING_SAFE_CORNER);
}

/**
 * cpr_fuse_corner_init() - Calculate fuse corner table
 * @thread: Structure holding CPR thread-specific parameters
 *
 * Populate the fuse corner table from the fused initial voltages and
 * check them against the vdd regulator constraints.
 *
 * Return: Zero for success, negative number on error
 */
static int cpr_fuse_corner_init(struct cpr_thread *thread)
{
	struct cpr_drv *drv = thread->drv;
	const struct cpr_thread_desc *desc = thread->desc;
	const struct cpr_fuse *cpr_fuse = thread->cpr_fuses;
	struct gfx_fuse_corner_data *gfx_fdata;
	struct fuse_corner_data *fdata;
	struct fuse_corner *fuse, *prev_fuse, *end;
	int i, ret;

	/* Populate fuse_corner members */
	fuse = thread->fuse_corners;
	prev_fuse = &fuse[0];
	end = &fuse[desc->num_fuse_corners - 1];
	gfx_fdata = thread->fdata;

	for (i = 0; fuse <= end; fuse++, cpr_fuse++, i++, gfx_fdata++) {
		fdata = &gfx_fdata->fcd;

		ret = cpr_populate_fuse_common(drv->dev, fdata, cpr_fuse,
					       fuse, drv->vreg_step,
					       desc->init_voltage_width,
					       desc->init_voltage_step);
		if (ret)
			return ret;

		ret = nvmem_cell_read_variable_le_u32(drv->dev,
						      cpr_fuse->init_voltage,
						      &drv->init_fuse[i]);
		if (ret)
			return ret;

		/*
		 * A partial binning flag would otherwise raise the higher fuse
		 * corners through the monotonicity below: use the lowest
		 * voltage the fuse can encode instead.
		 */
		if (cpr_gfx_partially_binned(drv, i)) {
			fuse->fused_uV = fdata->ref_uV + fdata->volt_oloop_adjust -
				(BIT(desc->init_voltage_width - 1) - 1) *
				desc->init_voltage_step;
			fuse->uV = clamp(roundup(fuse->fused_uV, (int)drv->vreg_step),
					 fuse->min_uV, fuse->max_uV);
		}

		/* Re-check if corner voltage range is supported by regulator */
		ret = cpr_check_vreg_constraints(drv->dev, drv->vreg, fuse);
		if (ret)
			return ret;

		/* Open-loop voltages must not decrease with the corner */
		if (fuse->uV < prev_fuse->uV)
			fuse->uV = prev_fuse->uV;
		if (fuse->fused_uV < prev_fuse->fused_uV)
			fuse->fused_uV = prev_fuse->fused_uV;

		prev_fuse = fuse;

		dev_dbg(drv->dev, "fuse corner %d: [%d %d %d]\n",
			i, fuse->min_uV, fuse->uV, fuse->max_uV);
	}

	return 0;
}

/*
 * Fill in the closed-loop data of corner @n: the target quotients, adjusted
 * by the fusing-revision closed-loop offset, and the voltage floor the loop
 * may settle to.
 */
static void cpr_cl_corner_init(struct cpr_drv *drv, struct cpr_corner *corner,
			       struct cpr_corner *prev_corner, unsigned int n)
{
	const struct cpr_cl_desc *cl = drv->desc->cl;
	const struct cpr_cl_corner_data *cd;
	unsigned int group, i;
	int vadj, quot;

	corner->ro_mask = CPR3_RO_MASK;
	corner->cl_floor_uV = corner->corner.uV;

	if (n >= cl->num_corners)
		return;

	cd = &cl->corners[n];
	group = cl->rev_group[min_t(u32, drv->fusing_rev,
				    CPR_GFX_NUM_FUSE_REVS - 1)];
	vadj = cl->volt_adjust[group * cl->num_corners + n];

	for (i = 0; i < CPR3_RO_COUNT; i++) {
		if (!cd->quot[i])
			continue;

		quot = cd->quot[i] + cpr_quot_adjustment(cl->ro_scale[i], vadj);

		/* Target quotients must not decrease with the corner */
		if (prev_corner->quot[i] > quot)
			quot = prev_corner->quot[i];

		corner->quot[i] = quot;
		corner->ro_mask &= ~BIT(i);
	}

	corner->cl_floor_uV = max(corner->corner.min_uV,
				  roundup(corner->corner.uV - cl->floor_range[n],
					  (int)drv->vreg_step));
	if (n)
		corner->cl_floor_uV = max(corner->cl_floor_uV,
					  prev_corner->cl_floor_uV);
	if (corner->corner.uV < corner->cl_floor_uV) {
		corner->corner.uV = corner->cl_floor_uV;
		corner->last_uV = corner->cl_floor_uV;
	}
}

/*
 * Apply the fused closed-loop offsets to the target quotients. A positive
 * offset may break the increasing order upwards, a negative one downwards.
 */
static void cpr_cl_apply_offsets(struct cpr_thread *thread)
{
	struct cpr_drv *drv = thread->drv;
	const struct cpr_cl_desc *cl = drv->desc->cl;
	struct cpr_corner *corners = thread->corners;
	bool increasing = false;
	int i, j, off;

	for (i = 0; i < thread->num_corners && i < cl->num_corners; i++) {
		if (!cl->offset_map[i])
			continue;

		off = drv->offset_uV[cl->offset_map[i] - 1];
		if (off > 0)
			increasing = true;

		for (j = 0; j < CPR3_RO_COUNT; j++)
			if (corners[i].quot[j])
				corners[i].quot[j] +=
					cpr_quot_adjustment(cl->ro_scale[j], off);
	}

	for (j = 0; j < CPR3_RO_COUNT; j++) {
		if (increasing) {
			for (i = 1; i < thread->num_corners; i++)
				if (corners[i].quot[j] &&
				    corners[i].quot[j] < corners[i - 1].quot[j])
					corners[i].quot[j] = corners[i - 1].quot[j];
		} else {
			for (i = thread->num_corners - 2; i >= 0; i--)
				if (corners[i + 1].quot[j] &&
				    corners[i].quot[j] > corners[i + 1].quot[j])
					corners[i].quot[j] = corners[i + 1].quot[j];
		}
	}
}

/*
 * Copy the voltages, target quotients and fuse corner, which selects the
 * mem-acc setting, of corner @src over corner @dst, keeping its frequency.
 */
static void cpr_gfx_copy_corner(struct cpr_corner *dst,
				const struct cpr_corner *src)
{
	dst->corner.fuse_corner = src->corner.fuse_corner;
	dst->corner.uV = src->corner.uV;
	dst->corner.min_uV = src->corner.min_uV;
	dst->corner.max_uV = src->corner.max_uV;
	dst->last_uV = src->last_uV;
	dst->cl_floor_uV = src->cl_floor_uV;
	dst->ro_mask = src->ro_mask;
	memcpy(dst->quot, src->quot, sizeof(dst->quot));
}

/*
 * Parts which cannot run at the lowest voltages either run every corner
 * with the parameters of the highest one, or flag the lowest fuse corners
 * in their init voltage fuses: NEXT takes the quotients of the next fuse
 * corner, SAFE those of the next one without a flag, and both take the
 * voltages of the latter.
 */
static void cpr_gfx_binning_override(struct cpr_thread *thread,
				     const unsigned int *fmax)
{
	struct cpr_drv *drv = thread->drv;
	struct cpr_corner *corners = thread->corners;
	unsigned int f, j, low, high, safe, src, c, max_fc;

	if (drv->force_highest_corner) {
		for (c = 0; c < thread->num_corners - 1; c++)
			cpr_gfx_copy_corner(&corners[c],
					    &corners[thread->num_corners - 1]);
		return;
	}

	if (!drv->desc->partial_binning)
		return;

	max_fc = min_t(unsigned int, CPR_GFX_BINNING_MAX_FUSE_CORNER,
		       thread->desc->num_fuse_corners - 2);

	for (f = 0; f <= max_fc; f++) {
		if (!cpr_gfx_partially_binned(drv, f))
			continue;

		for (j = f + 1; j <= max_fc; j++)
			if (!cpr_gfx_partially_binned(drv, j))
				break;
		safe = j;
		src = drv->init_fuse[f] == CPR_GFX_BINNING_NEXT_CORNER ?
		      f + 1 : safe;

		/* The OPP table stops before the corners to copy from */
		if (!fmax[f + 1] || !fmax[safe])
			break;

		low = f ? fmax[f] : 0;
		high = fmax[f + 1] - 1;

		dev_info(drv->dev, "partial binning: corners %u-%u use quotients of %u, voltages of %u\n",
			 low, high, fmax[src], fmax[safe]);

		for (c = low; c <= high; c++) {
			cpr_gfx_copy_corner(&corners[c], &corners[fmax[src]]);
			corners[c].corner.uV = corners[fmax[safe]].corner.uV;
			corners[c].corner.min_uV = corners[fmax[safe]].corner.min_uV;
			corners[c].corner.max_uV = corners[fmax[safe]].corner.max_uV;
			corners[c].last_uV = corners[fmax[safe]].last_uV;
			corners[c].cl_floor_uV = corners[fmax[safe]].cl_floor_uV;
		}
	}
}

static void cpr_gfx_corner_aging(struct cpr_thread *thread)
{
	struct cpr_drv *drv = thread->drv;
	const struct cpr_desc *desc = drv->desc;
	const struct cpr_gfx_aging_desc *aging = &desc->aging;
	int margin = min(drv->aging_uV, aging->max_uV), oloop = 0;
	unsigned int c, i;

	if (margin <= 0)
		return;

	if (aging->oloop)
		oloop = roundup(margin, (int)drv->vreg_step);

	for (c = 0; c < thread->num_corners; c++) {
		struct cpr_corner *corner = &thread->corners[c];

		for (i = 0; desc->cl && i < CPR3_RO_COUNT; i++)
			if (!(corner->ro_mask & BIT(i)))
				corner->quot[i] +=
					cpr_quot_adjustment(desc->cl->ro_scale[i],
							    margin);
		if (!oloop)
			continue;

		corner->corner.uV = min(corner->corner.uV + oloop,
					corner->corner.max_uV);
		corner->cl_floor_uV = min(corner->cl_floor_uV + oloop,
					  corner->corner.uV);
		corner->last_uV = corner->corner.uV;
	}
}

static int cpr3_corner_init(struct cpr_thread *thread)
{
	struct cpr_drv *drv = thread->drv;
	const struct cpr_desc *desc = drv->desc;
	struct fuse_corner *fuse, *prev_fuse;
	struct cpr_corner *corner, *prev_corner, *end;
	struct corner_data *cdata __free(kfree) = NULL;
	unsigned int fmax[CPR_GFX_NUM_FUSE_CORNERS] = { };
	const struct cpr_thread_desc *tdesc = thread->desc;
	struct dev_pm_opp *opp;
	unsigned long freq;
	unsigned int fnum, group;
	int i, level, prev_uV = 0;
	bool interpolate;

	corner = thread->corners;
	prev_corner = &thread->corners[0];
	end = &corner[thread->num_corners - 1];

	cdata = kcalloc(thread->num_corners, sizeof(*cdata), GFP_KERNEL);
	if (!cdata)
		return -ENOMEM;

	memset(thread->corners, 0, thread->num_corners * sizeof(*thread->corners));

	for (level = 1; level <= thread->num_corners; level++) {
		opp = dev_pm_opp_find_level_exact(&thread->pd.dev, level);
		if (IS_ERR(opp))
			return -EINVAL;

		if (level > tdesc->num_levels) {
			dev_err(drv->dev, "no fuse corner for level %d\n", level);
			dev_pm_opp_put(opp);
			return -EINVAL;
		}
		fnum = tdesc->level_fuse_corner[level - 1];

		freq = cpr_get_opp_hz_for_req(opp, thread->attached_gpu_dev);
		if (!freq) {
			thread->num_corners = max(level - 1, 0);
			end = &thread->corners[thread->num_corners - 1];
			dev_pm_opp_put(opp);
			break;
		}

		cdata[level - 1].fuse_corner = fnum;
		cdata[level - 1].freq = freq;

		fuse = &thread->fuse_corners[fnum];
		if (freq > fuse->max_freq)
			fuse->max_freq = freq;

		dev_dbg(drv->dev, "freq: %lu level: %u fuse level: %u\n",
			freq, dev_pm_opp_get_level(opp) - 1, fnum);
		dev_pm_opp_put(opp);

		/* The algorithm below needs an ascending frequency table */
		if (level > 1 && cdata[level - 2].freq > freq) {
			dev_err(drv->dev, "frequency table not in ascending order\n");
			return -EINVAL;
		}
	}

	if (thread->num_corners < 2) {
		dev_err(drv->dev, "need at least 2 OPPs to use CPR\n");
		return -EINVAL;
	}

	if (desc->num_corners && thread->num_corners > desc->num_corners) {
		dev_err(drv->dev, "%d corners, only %u described\n",
			thread->num_corners, desc->num_corners);
		return -EINVAL;
	}

	group = desc->rev_group[min_t(u32, drv->fusing_rev,
				      CPR_GFX_NUM_FUSE_REVS - 1)];
	interpolate = desc->interpolate &&
		      drv->limitation != CPR_GFX_LIMITATION_NO_CPR;

	for (i = 0; corner <= end; corner++, i++) {
		int uV, floor, ceiling;

		fnum = cdata[i].fuse_corner;
		fuse = &thread->fuse_corners[fnum];
		prev_fuse = fnum ? &thread->fuse_corners[fnum - 1] : NULL;
		fmax[fnum] = i;

		corner->corner.fuse_corner = fuse;
		corner->corner.freq = cdata[i].freq;

		if (interpolate && prev_fuse)
			uV = cpr_interpolate_linear(prev_fuse->max_freq,
						    prev_fuse->fused_uV,
						    fuse->max_freq, fuse->fused_uV,
						    corner->corner.freq);
		else
			uV = fuse->fused_uV;

		/* Open-loop voltages must not decrease with the corner */
		if (i)
			uV = max(uV, prev_uV);
		prev_uV = uV;

		floor = desc->floor ? desc->floor[i] : fuse->min_uV;
		ceiling = desc->ceiling ?
			  desc->ceiling[group * desc->num_corners + i] :
			  fuse->max_uV;

		corner->corner.min_uV = floor;
		corner->corner.max_uV = ceiling;
		corner->corner.uV = clamp(roundup(uV, (int)drv->vreg_step),
					  floor, ceiling);
		corner->last_uV = corner->corner.uV;

		if (desc->cl)
			cpr_cl_corner_init(drv, corner, prev_corner, i);

		dev_dbg(drv->dev, "corner %d: [%d %d %d] freq %llu fuse %u\n",
			i, corner->corner.min_uV, corner->corner.uV,
			corner->corner.max_uV, cdata[i].freq, fnum);

		prev_corner = corner;
	}

	if (desc->cl && desc->cl->offset_map)
		cpr_cl_apply_offsets(thread);

	cpr_gfx_binning_override(thread, fmax);
	cpr_gfx_corner_aging(thread);

	return 0;
}

/*
 * Per fuse-corner open-loop voltage adjustments, keyed by the fusing
 * revision (downstream qcom,cpr-open-loop-voltage-fuse-adjustment):
 * rows: fusing rev 0, revs 1-2, revs 3+.
 */
static const int msm8996_gfx_oloop_adjust[][CPR_GFX_NUM_FUSE_CORNERS] = {
	{      0,      0,  30000, -10000 },
	{ -30000, -30000,      0, -10000 },
	{ -70000,      0,      0,      0 },
};

/* One row per fusing revision group */
static const int msm8996_gfx_ceiling[] = {
	670000, 670000, 745000, 825000, 905000, 960000, 1015000,
	670000, 670000, 745000, 825000, 905000, 960000, 1015000,
	670000, 670000, 745000, 825000, 905000, 960000, 1015000,
};

static const int msm8996pro_gfx_ceiling[] = {
	670000, 670000, 745000, 825000, 905000, 960000, 1015000, 1065000,
};

static const int msm8996pro_gfx_oloop_adjust[][CPR_GFX_NUM_FUSE_CORNERS] = {
	{ -85000, -15000, -15000, -40000 },
};

static const u8 msm8996_gfx_level_fuse_corner[] = { 0, 1, 1, 2, 2, 3, 3 };

static const struct cpr_thread_desc msm8996_gfx_thread_gfx = {
	.level_fuse_corner = msm8996_gfx_level_fuse_corner,
	.num_levels = ARRAY_SIZE(msm8996_gfx_level_fuse_corner),
	.init_voltage_step = 10000,
	.init_voltage_width = 5,
	.num_fuse_corners = 4,
	.fuse_corner_data = (struct gfx_fuse_corner_data[]){
		/* fuse corner 0 */
		{
		.fcd = {
			.ref_uV = 670000,
			.max_uV = 670000,
			.min_uV = 520000,
			.range_uV = 70000,
			.quot_offset = 0,
			.quot_scale = 1,
			.quot_adjust = 0,
		},
		},
		/* fuse corner 1 */
		{
		.fcd = {
			.ref_uV = 745000,
			.max_uV = 745000,
			.min_uV = 520000,
			.range_uV = 75000,
			.quot_offset = 0,
			.quot_scale = 1,
			.quot_adjust = 0,
		},
		},
		/* fuse corner 2 */
		{
		.fcd = {
			.ref_uV = 905000,
			.max_uV = 905000,
			.min_uV = 520000,
			.range_uV = 90000,
			.quot_offset = 0,
			.quot_scale = 1,
			.quot_adjust = 0,
		},
		},
		/* fuse corner 3 */
		{
		.fcd = {
			.ref_uV = 1015000,
			.max_uV = 1015000,
			.min_uV = 520000,
			.range_uV = 100000,
			.quot_offset = 0,
			.quot_scale = 1,
			.quot_adjust = 0,
		},
		},
	},

};

/*
 * The GFX rail fuses no target quotients: the vendor carries them as
 * constants, on ROs 6-11. Closed-loop adjustment rows: revs 0-1, rev 2,
 * revs 3+.
 */
static const struct cpr_cl_corner_data msm8996_gfx_cl_corners[] = {
	/* 133 MHz */
	{ { [6] = 185, [7] = 179, [8] = 291, [9] = 299, [10] = 304, [11] = 319 } },
	/* 214 MHz */
	{ { [6] = 287, [7] = 273, [8] = 425, [9] = 426, [10] = 443, [11] = 453 } },
	/* 315 MHz */
	{ { [6] = 414, [7] = 392, [8] = 584, [9] = 576, [10] = 608, [11] = 612 } },
	/* 401.8 MHz */
	{ { [6] = 459, [7] = 431, [8] = 684, [9] = 644, [10] = 692, [11] = 679 } },
	/* 510 MHz */
	{ { [6] = 577, [7] = 543, [8] = 798, [9] = 768, [10] = 823, [11] = 810 } },
	/* 560 MHz */
	{ { [6] = 669, [7] = 629, [8] = 886, [9] = 864, [10] = 924, [11] = 911 } },
	/* 624 MHz */
	{ { [6] = 771, [7] = 725, [8] = 984, [9] = 970, [10] = 1036, [11] = 1024 } },
	/* 652.8 MHz, MSM8996Pro only */
	{ { [6] = 908, [7] = 868, [8] = 1118, [9] = 1106, [10] = 1179, [11] = 1174 } },
};

static const int msm8996_gfx_cl_ro_scale[CPR3_RO_COUNT] = {
	[6] = 2035, [7] = 1917, [8] = 1959,
	[9] = 2131, [10] = 2246, [11] = 2253,
};

static const int msm8996_gfx_cl_volt_adjust[] = {
	45000, -5000, 20000, 20000, 30000, 10000, -5000, -35000,
	30000, 60000, 40000, 40000, 45000, 25000, 35000, -35000,
	    0, 30000, 10000, 10000, 45000, 25000, 25000, -35000,
};

static const u8 msm8996_gfx_cl_rev_group[CPR_GFX_NUM_FUSE_REVS] = {
	0, 0, 1, 2, 2, 2, 2, 2,
};

static const int msm8996_gfx_cl_floor_range[] = {
	70000, 70000, 75000, 80000, 90000, 95000, 100000, 100000,
};

static const u8 msm8996_gfx_cl_offset_map[] = {
	2, 2, 2, 2, 0, 0, 4, 4,
};

static const struct cpr3_loop_thread_desc cpr_gfx_cl_thread = {
	.sensor_first = 0,
	.sensor_last = 34,
	.consecutive_up = 0,
	.consecutive_down = 2,
	.up_threshold = 0,
	.down_threshold = 2,
};

static const struct cpr3_loop_desc msm8996_gfx_cl_loop = {
	.clock_rate = 19200000,
	.sensor_time = 1000,
	.loop_time = 5000000,
	.idle_clocks = 15,
	.step_quot_min = 10,
	.step_quot_max = 13,
	.count_mode = CPR3_CPR_CTL_COUNT_MODE_STAGGERED,
	.num_threads = 1,
	.threads = &cpr_gfx_cl_thread,
};

static const struct cpr_cl_desc msm8996_gfx_cl_desc = {
	.loop = &msm8996_gfx_cl_loop,
	.corners = msm8996_gfx_cl_corners,
	.num_corners = ARRAY_SIZE(msm8996_gfx_cl_corners),
	.ro_scale = msm8996_gfx_cl_ro_scale,
	.volt_adjust = msm8996_gfx_cl_volt_adjust,
	.rev_group = msm8996_gfx_cl_rev_group,
	.floor_range = msm8996_gfx_cl_floor_range,
	.offset_map = msm8996_gfx_cl_offset_map,
	.offset_width = { 0, 3, 0, 4 },
	.offset_min_rev = 4,
};

static const u8 msm8996pro_gfx_cl_rev_group[CPR_GFX_NUM_FUSE_REVS] = {
	2, 2, 2, 2, 2, 2, 2, 2,
};

static const struct cpr_cl_desc msm8996pro_gfx_cl_desc = {
	.loop = &msm8996_gfx_cl_loop,
	.corners = msm8996_gfx_cl_corners,
	.num_corners = ARRAY_SIZE(msm8996_gfx_cl_corners),
	.ro_scale = msm8996_gfx_cl_ro_scale,
	.volt_adjust = msm8996_gfx_cl_volt_adjust,
	.rev_group = msm8996pro_gfx_cl_rev_group,
	.floor_range = msm8996_gfx_cl_floor_range,
	.offset_map = msm8996_gfx_cl_offset_map,
	.offset_width = { 0, 3, 0, 4 },
};

static const struct cpr_desc msm8996_gfx_cpr_desc = {
	.min_soc_version = SOCINFO_VERSION(3, 1),
	.num_threads = 1,
	.cpr_base_voltage = 400000,
	.cpr_max_voltage = 1015000,
	.vreg_step_fixed = 5000,
	.oloop_adjust = msm8996_gfx_oloop_adjust,
	.rev_group = { 0, 1, 1, 2, 2, 2, 2, 2 },
	.num_corners = ARRAY_SIZE(msm8996_gfx_level_fuse_corner),
	.ceiling = msm8996_gfx_ceiling,
	.interpolate = true,
	.cl = &msm8996_gfx_cl_desc,
	.aging = {
		.sensor = {
			.sensor = 29,
			.bypass_mask = { GENMASK(23, 0) },
			.gcnt_scale = 1500,
		},
		.min_rev = 3,
		.level = 5,
		.ref_uV = 905000,
		.max_uV = 15000,
		.ro_scale = 2950,
		.diff_step = 2,
		.diff_width = 6,
	},
	.threads = (const struct cpr_thread_desc *[]) {
		&msm8996_gfx_thread_gfx,
	},
};

/* One TCSR selector bit, set below the 745/825 mV threshold */
static const struct reg_sequence msm8996_gfx_acc_settings[] = {
	{ 0xf004, 0x1 },	/* fuse corner 0 */
	{ 0xf004, 0x1 },	/* fuse corner 1 */
	{ 0xf004, 0x0 },	/* fuse corner 2 */
	{ 0xf004, 0x0 },	/* fuse corner 3 */
};

static const struct acc_desc msm8996_gfx_acc_desc = {
	.settings = msm8996_gfx_acc_settings,
	.num_regs_per_fuse = 1,
};

static const struct cpr_acc_desc msm8996_gfx_cpr_acc_desc = {
	.cpr_desc = &msm8996_gfx_cpr_desc,
	.acc_desc = &msm8996_gfx_acc_desc,
};

static const u8 msm8996pro_gfx_level_fuse_corner[] = { 0, 1, 1, 2, 2, 3, 3, 3 };

static const struct cpr_thread_desc msm8996pro_gfx_thread_gfx = {
	.level_fuse_corner = msm8996pro_gfx_level_fuse_corner,
	.num_levels = ARRAY_SIZE(msm8996pro_gfx_level_fuse_corner),
	.init_voltage_step = 10000,
	.init_voltage_width = 5,
	.num_fuse_corners = 4,
	.fuse_corner_data = (struct gfx_fuse_corner_data[]){
		/* fuse corner 0 */
		{
		.fcd = {
			.ref_uV = 670000,
			.max_uV = 670000,
			.min_uV = 520000,
			.range_uV = 70000,
			.quot_offset = 0,
			.quot_scale = 1,
			.quot_adjust = 0,
		},
		},
		/* fuse corner 1 */
		{
		.fcd = {
			.ref_uV = 745000,
			.max_uV = 745000,
			.min_uV = 520000,
			.range_uV = 75000,
			.quot_offset = 0,
			.quot_scale = 1,
			.quot_adjust = 0,
		},
		},
		/* fuse corner 2 */
		{
		.fcd = {
			.ref_uV = 905000,
			.max_uV = 905000,
			.min_uV = 520000,
			.range_uV = 90000,
			.quot_offset = 0,
			.quot_scale = 1,
			.quot_adjust = 0,
		},
		},
		/* fuse corner 3 */
		{
		.fcd = {
			.ref_uV = 1065000,
			.max_uV = 1065000,
			.min_uV = 520000,
			.range_uV = 100000,
			.quot_offset = 0,
			.quot_scale = 1,
			.quot_adjust = 0,
		},
		},
	},
};

static const struct cpr_desc msm8996pro_gfx_cpr_desc = {
	.num_threads = 1,
	.cpr_base_voltage = 400000,
	.cpr_max_voltage = 1065000,
	.vreg_step_fixed = 5000,
	.oloop_adjust = msm8996pro_gfx_oloop_adjust,
	.num_corners = ARRAY_SIZE(msm8996pro_gfx_level_fuse_corner),
	.ceiling = msm8996pro_gfx_ceiling,
	.interpolate = true,
	.cl = &msm8996pro_gfx_cl_desc,
	.aging = {
		.sensor = {
			.sensor = 29,
			.bypass_mask = { GENMASK(23, 0) },
			.gcnt_scale = 1500,
		},
		.level = 5,
		.ref_uV = 905000,
		.max_uV = 15000,
		.ro_scale = 2950,
		.diff_step = 2,
		.diff_width = 6,
		.oloop = true,
	},
	.threads = (const struct cpr_thread_desc *[]) {
		&msm8996pro_gfx_thread_gfx,
	},
};

static const struct cpr_acc_desc msm8996pro_gfx_cpr_acc_desc = {
	.cpr_desc = &msm8996pro_gfx_cpr_desc,
	.acc_desc = &msm8996_gfx_acc_desc,
};

/* Rows: fusing rev 0, revs 1+ */
static const int msm8998_gfx_ref_uV[][CPR_GFX_NUM_FUSE_CORNERS] = {
	{ 616000, 740000, 828000, 1024000 },
	{ 516000, 628000, 752000,  924000 },
};

static const int msm8998_gfx_oloop_adjust[][CPR_GFX_NUM_FUSE_CORNERS] = {
	{ 60000, 0, 0, 0 },
	{ 60000, 0, 0, 0 },
};

static const int msm8998_gfx_ceiling[] = {
	716000, 716000, 772000, 880000, 908000, 948000, 1016000, 1088000,
	724000, 724000, 772000, 832000, 916000, 968000, 1024000, 1088000,
};

static const int msm8998_gfx_floor[] = {
	524000, 524000, 532000, 584000, 632000, 672000, 712000, 756000,
};

static const u8 msm8998_gfx_level_fuse_corner[] = { 0, 1, 1, 2, 2, 3, 3, 3 };

static const struct cpr_thread_desc msm8998_gfx_thread_gfx = {
	.level_fuse_corner = msm8998_gfx_level_fuse_corner,
	.num_levels = ARRAY_SIZE(msm8998_gfx_level_fuse_corner),
	.init_voltage_step = 10000,
	.init_voltage_width = 5,
	.num_fuse_corners = 4,
	.fuse_corner_data = (struct gfx_fuse_corner_data[]){
		{ .fcd = { .min_uV = 524000, .max_uV = 1088000, .quot_scale = 1 } },
		{ .fcd = { .min_uV = 524000, .max_uV = 1088000, .quot_scale = 1 } },
		{ .fcd = { .min_uV = 524000, .max_uV = 1088000, .quot_scale = 1 } },
		{ .fcd = { .min_uV = 524000, .max_uV = 1088000, .quot_scale = 1 } },
	},
};

static const struct cpr_cl_corner_data msm8998_gfx_cl_corners[] = {
	/* 180 MHz */
	{ { [4] = 331, [5] = 357, [14] = 115 } },
	/* 257 MHz */
	{ { [4] = 467, [5] = 500, [14] = 199 } },
	/* 342 MHz */
	{ { [4] = 628, [5] = 665, [14] = 290 } },
	/* 414 MHz */
	{ { [4] = 762, [5] = 805, [14] = 397 } },
	/* 515 MHz */
	{ { [4] = 964, [5] = 1013, [10] = 1143, [12] = 1138, [13] = 1055 } },
	/* 596 MHz */
	{ { [10] = 1306, [12] = 1289, [13] = 1168 } },
	/* 670 MHz */
	{ { [10] = 1468, [12] = 1429, [13] = 1256 } },
	/* 710 MHz */
	{ { [10] = 1627, [12] = 1578, [13] = 1353 } },
};

static const int msm8998_gfx_cl_ro_scale[CPR3_RO_COUNT] = {
	[4] = 2377, [5] = 2571, [10] = 2168, [12] = 2209, [13] = 1849, [14] = 1997,
};

static const int msm8998_gfx_cl_volt_adjust[] = {
	90000, 38000, 28000, 8000, 0, 29000, 11000, 0,
};

static const u8 msm8998_gfx_cl_rev_group[CPR_GFX_NUM_FUSE_REVS] = { };

static const int msm8998_gfx_cl_floor_range[] = {
	40000, 40000, 40000, 40000, 40000, 40000, 50000, 50000,
};

static const u8 msm8998_gfx_cl_offset_map[] = {
	0, 0, 0, 0, 1, 2, 3, 4,
};

static const struct cpr3_loop_desc msm8998_gfx_cl_loop = {
	.clock_rate = 19200000,
	.sensor_time = 1000,
	.loop_time = 5000000,
	.idle_clocks = 15,
	.step_quot_min = 8,
	.step_quot_max = 12,
	.count_mode = CPR3_CPR_CTL_COUNT_MODE_ALL_AT_ONCE_MIN,
	.count_repeat = 1,
	.num_threads = 1,
	.threads = &cpr_gfx_cl_thread,
};

static const struct cpr_cl_desc msm8998_gfx_cl_desc = {
	.loop = &msm8998_gfx_cl_loop,
	.corners = msm8998_gfx_cl_corners,
	.num_corners = ARRAY_SIZE(msm8998_gfx_cl_corners),
	.ro_scale = msm8998_gfx_cl_ro_scale,
	.volt_adjust = msm8998_gfx_cl_volt_adjust,
	.rev_group = msm8998_gfx_cl_rev_group,
	.floor_range = msm8998_gfx_cl_floor_range,
	.offset_map = msm8998_gfx_cl_offset_map,
	.offset_width = { 4, 4, 4, 4 },
};

static const struct cpr_desc msm8998_gfx_cpr_desc = {
	.min_soc_version = SOCINFO_VERSION(2, 0),
	.num_threads = 1,
	.cpr_base_voltage = 524000,
	.cpr_max_voltage = 1088000,
	.vreg_step_fixed = 4000,
	.oloop_adjust = msm8998_gfx_oloop_adjust,
	.ref_uV = msm8998_gfx_ref_uV,
	.rev_group = { 0, 1, 1, 1, 1, 1, 1, 1 },
	.num_corners = ARRAY_SIZE(msm8998_gfx_floor),
	.ceiling = msm8998_gfx_ceiling,
	.floor = msm8998_gfx_floor,
	.interpolate = true,
	.partial_binning = true,
	.cl = &msm8998_gfx_cl_desc,
	.threads = (const struct cpr_thread_desc *[]) {
		&msm8998_gfx_thread_gfx,
	},
};

/* GFX mem-acc selector bit, TCSR offset 0xf004 (0x1fcf004) */
static const struct reg_sequence msm8998_gfx_acc_settings[] = {
	{ 0xf004, 0x1 },	/* fuse corner 0 */
	{ 0xf004, 0x1 },	/* fuse corner 1 */
	{ 0xf004, 0x0 },	/* fuse corner 2 */
	{ 0xf004, 0x0 },	/* fuse corner 3 */
};

static const struct acc_desc msm8998_gfx_acc_desc = {
	.settings = msm8998_gfx_acc_settings,
	.num_regs_per_fuse = 1,
};

static const struct cpr_acc_desc msm8998_gfx_cpr_acc_desc = {
	.cpr_desc = &msm8998_gfx_cpr_desc,
	.acc_desc = &msm8998_gfx_acc_desc,
};

static void cpr_pd_detach_dev(struct generic_pm_domain *domain,
			      struct device *dev)
{
	struct cpr_thread *thread = container_of(domain, struct cpr_thread, pd);
	struct cpr_drv *drv = thread->drv;

	mutex_lock(&drv->lock);

	dev_dbg(drv->dev, "detach callback for: %s\n", dev_name(dev));
	thread->attached_gpu_dev = NULL;

	mutex_unlock(&drv->lock);
}

static int cpr_pd_attach_dev(struct generic_pm_domain *domain,
			     struct device *dev,
			     const struct of_phandle_args *genpdspec)
{
	struct cpr_thread *thread = container_of(domain, struct cpr_thread, pd);
	struct cpr_drv *drv = thread->drv;
	const struct acc_desc *acc_desc = drv->acc_desc;
	int ret = 0;

	mutex_lock(&drv->lock);

	dev_dbg(drv->dev, "attach callback for: %s\n", dev_name(dev));

	/* Corners are initialized once, on the first attach */
	if (thread->attached_gpu_dev)
		goto unlock;

	thread->attached_gpu_dev = dev;

	/*
	 * Everything related to (virtual) corners has to be initialized
	 * here, when attaching to the power domain, since the highest
	 * frequency associated with each fuse corner is only known once
	 * the consumer OPP table is available.
	 */
	ret = dev_pm_opp_get_opp_count(&thread->pd.dev);
	if (ret < 0) {
		dev_err(drv->dev, "could not get OPP count\n");
		thread->attached_gpu_dev = NULL;
		goto unlock;
	}
	thread->num_corners = ret;

	if (!thread->corners)
		thread->corners = devm_kcalloc(drv->dev, thread->num_corners,
					       sizeof(*thread->corners),
					       GFP_KERNEL);
	if (!thread->corners) {
		ret = -ENOMEM;
		thread->attached_gpu_dev = NULL;
		goto unlock;
	}

	ret = cpr3_corner_init(thread);
	if (ret) {
		thread->attached_gpu_dev = NULL;
		goto unlock;
	}

	if (acc_desc->config)
		regmap_multi_reg_write(drv->tcsr, acc_desc->config,
				       acc_desc->num_regs_per_fuse);

	/* Enable ACC if required */
	if (acc_desc->enable_mask)
		regmap_update_bits(drv->tcsr, acc_desc->enable_reg,
				   acc_desc->enable_mask,
				   acc_desc->enable_mask);

	dev_dbg(drv->dev, "initialized with %u OPPs\n", thread->num_corners);

unlock:
	mutex_unlock(&drv->lock);

	return ret;
}

/*
 * The GFX rail fuses only the per-corner initial voltages: there are no
 * ring oscillator or quotient fuses to name.
 */
static const struct cpr_fuse *cpr_get_gfx_fuses(struct device *dev,
						unsigned int num_fuse_corners)
{
	struct cpr_fuse *fuses;
	unsigned int i;

	fuses = devm_kcalloc(dev, num_fuse_corners, sizeof(*fuses),
			     GFP_KERNEL);
	if (!fuses)
		return ERR_PTR(-ENOMEM);

	for (i = 0; i < num_fuse_corners; i++) {
		fuses[i].init_voltage = devm_kasprintf(dev, GFP_KERNEL,
						       "cpr_init_voltage%d",
						       i + 1);
		if (!fuses[i].init_voltage)
			return ERR_PTR(-ENOMEM);
	}

	return fuses;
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

	struct gfx_fuse_corner_data *fdata;
	int rev_group, i;

	thread->id = tid;
	thread->drv = drv;
	thread->desc = tdesc;

	/*
	 * The open-loop voltage adjustments depend on the fusing revision;
	 * apply them to a copy of the reference data.
	 */
	fdata = devm_kmemdup(drv->dev, tdesc->fuse_corner_data,
			     tdesc->num_fuse_corners * sizeof(*fdata),
			     GFP_KERNEL);
	if (!fdata)
		return -ENOMEM;

	rev_group = desc->rev_group[min_t(u32, drv->fusing_rev,
					  CPR_GFX_NUM_FUSE_REVS - 1)];
	for (i = 0; i < tdesc->num_fuse_corners; i++) {
		fdata[i].fcd.volt_oloop_adjust =
			desc->oloop_adjust[rev_group][i];
		if (desc->ref_uV)
			fdata[i].fcd.ref_uV = desc->ref_uV[rev_group][i];
	}

	thread->fdata = fdata;
	thread->fuse_corners = devm_kcalloc(drv->dev,
					    tdesc->num_fuse_corners,
					    sizeof(*thread->fuse_corners),
					    GFP_KERNEL);
	if (!thread->fuse_corners)
		return -ENOMEM;

	thread->cpr_fuses = cpr_get_gfx_fuses(drv->dev,
					      tdesc->num_fuse_corners);
	if (IS_ERR(thread->cpr_fuses))
		return PTR_ERR(thread->cpr_fuses);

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

	thread->pd.set_performance_state = cpr_set_performance_state;
	thread->pd.flags = GENPD_FLAG_ALWAYS_ON;

	ret = pm_genpd_init(&thread->pd, NULL, false);
	if (ret)
		return ret;

	return 0;
}

/* The settled voltage is remembered per corner across corner switches */
static irqreturn_t cpr_irq_handler(int irq, void *data)
{
	struct cpr_drv *drv = data;
	struct cpr_corner *corner;
	enum cpr3_loop_request req;
	bool up, stepped = false;
	int new_uV, ret;

	guard(mutex)(&drv->lock);

	/* Without a vote the controller clocks are off */
	corner = drv->threads[0].corner;
	if (!corner)
		return IRQ_HANDLED;

	req = cpr3_loop_request(&drv->loop);
	if (req == CPR3_LOOP_NONE)
		return IRQ_HANDLED;
	up = req == CPR3_LOOP_UP;

	new_uV = corner->last_uV + (up ? (int)drv->vreg_step
				       : -(int)drv->vreg_step);
	new_uV = clamp(new_uV, corner->cl_floor_uV, corner->corner.uV);

	if (new_uV != corner->last_uV) {
		ret = regulator_set_voltage(drv->vreg, new_uV, new_uV);
		if (ret) {
			dev_err_ratelimited(drv->dev,
					    "failed to step to %d uV: %d\n",
					    new_uV, ret);
		} else {
			dev_vdbg(drv->dev, "step %s to %d uV\n",
				 up ? "up" : "down", new_uV);

			corner->last_uV = new_uV;
			drv->last_uV = new_uV;
			stepped = true;
		}
	}

	cpr3_loop_ack(&drv->loop, up, stepped,
		      corner->last_uV < corner->corner.uV,
		      corner->last_uV > corner->cl_floor_uV);

	return IRQ_HANDLED;
}

static void cpr_cl_clk_unprepare(void *data)
{
	struct cpr_drv *drv = data;

	clk_bulk_unprepare(ARRAY_SIZE(drv->clks), drv->clks);
}

static int cpr_cl_init(struct platform_device *pdev, struct cpr_drv *drv)
{
	const struct cpr_cl_desc *cl = drv->desc->cl;
	struct device *dev = &pdev->dev;
	void __iomem *base;
	u32 ro_used = 0;
	int i, ret;

	if (!cl)
		return 0;

	drv->clks[0].id = "core";
	drv->clks[1].id = "iface";
	drv->clks[2].id = "bus";
	ret = devm_clk_bulk_get_optional(dev, ARRAY_SIZE(drv->clks),
					 drv->clks);
	if (ret)
		return ret;

	if (!drv->clks[0].clk)
		return dev_err_probe(dev, -ENODEV, "no CPR core clock\n");

	drv->irq = platform_get_irq(pdev, 0);
	if (drv->irq < 0)
		return drv->irq;

	base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(base))
		return PTR_ERR(base);

	ret = clk_set_rate(drv->clks[0].clk, cl->loop->clock_rate);
	if (ret)
		return ret;

	ret = clk_bulk_prepare(ARRAY_SIZE(drv->clks), drv->clks);
	if (ret)
		return ret;

	ret = devm_add_action_or_reset(dev, cpr_cl_clk_unprepare, drv);
	if (ret)
		return ret;

	for (i = 0; i < CPR3_RO_COUNT; i++)
		if (cl->ro_scale[i])
			ro_used |= BIT(i);

	/* The controller keeps its setup while its clocks are gated */
	ret = clk_bulk_enable(ARRAY_SIZE(drv->clks), drv->clks);
	if (ret)
		return ret;

	cpr3_loop_init(&drv->loop, base, cl->loop, ro_used);
	clk_bulk_disable(ARRAY_SIZE(drv->clks), drv->clks);

	ret = devm_request_threaded_irq(dev, drv->irq, NULL, cpr_irq_handler,
					IRQF_ONESHOT, "cpr3-gfx", drv);
	if (ret)
		return ret;

	drv->cloop = true;

	return 0;
}

/*
 * Until the aging sensor is measured, the corners carry the largest aging
 * margin. Without the closed loop there is no measurement, and only the
 * open-loop part of that margin applies.
 */
static int cpr_gfx_aging_init(struct cpr_drv *drv)
{
	const struct cpr_gfx_aging_desc *aging = &drv->desc->aging;
	u32 val;
	int ret;

	if (!aging->max_uV || drv->fusing_rev < aging->min_rev)
		return 0;

	if (!drv->cloop) {
		if (aging->oloop)
			drv->aging_uV = aging->max_uV;
		return 0;
	}

	ret = nvmem_cell_read_variable_le_u32(drv->dev, "cpr_aging_quot_diff",
					      &val);
	if (ret)
		return ret;

	drv->aging_init_diff = cpr_fused_uV(val, aging->diff_width,
					    aging->diff_step, 0);
	drv->aging_uV = aging->max_uV;
	drv->aging_pending = true;

	return 0;
}

static int cpr_gfx_read_offsets(struct cpr_drv *drv)
{
	const struct cpr_cl_desc *cl = drv->desc->cl;
	int i, ret;

	for (i = 0; i < CPR_GFX_NUM_FUSE_CORNERS; i++) {
		char name[] = "cpr_offset_voltageX";
		u32 val;

		if (!cl->offset_width[i])
			continue;

		name[sizeof(name) - 2] = '1' + i;
		ret = nvmem_cell_read_variable_le_u32(drv->dev, name, &val);
		if (ret)
			return ret;

		if (drv->fusing_rev >= cl->offset_min_rev)
			drv->offset_uV[i] = cpr_fused_uV(val, cl->offset_width[i],
							 CPR_GFX_OFFSET_FUSE_STEP, 0);
	}

	return 0;
}

static int cpr_check_soc_version(struct device *dev, u32 min_version)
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
	const struct cpr_acc_desc *data;
	struct device_node *np;
	unsigned int i;
	int ret;

	data = of_device_get_match_data(dev);
	if (!data || !data->cpr_desc)
		return -EINVAL;

	desc = data->cpr_desc;

	if (!data->acc_desc)
		return -EINVAL;

	ret = cpr_check_soc_version(dev, desc->min_soc_version);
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

	drv->acc_desc = data->acc_desc;
	drv->fuse_level_set = -1;

	mutex_init(&drv->lock);

	np = of_parse_phandle(dev->of_node, "acc-syscon", 0);
	if (!np)
		return -ENODEV;

	drv->tcsr = syscon_node_to_regmap(np);
	of_node_put(np);
	if (IS_ERR(drv->tcsr))
		return PTR_ERR(drv->tcsr);

	drv->vreg = devm_regulator_get_optional(dev, "vdd");
	if (IS_ERR(drv->vreg))
		return dev_err_probe(dev, PTR_ERR(drv->vreg),
				     "failed to get the vdd supply\n");

	/* Regulators of some CPR revisions cannot report their step */
	if (desc->vreg_step_fixed)
		drv->vreg_step = desc->vreg_step_fixed;
	else
		drv->vreg_step = regulator_get_linear_step(drv->vreg);

	if (!drv->vreg_step)
		return -EINVAL;

	ret = nvmem_cell_read_variable_le_u32(dev, "cpr_fuse_revision", &drv->fusing_rev);
	if (ret)
		return ret;

	dev_dbg(dev, "Fusing revision %d\n", drv->fusing_rev);

	ret = nvmem_cell_read_variable_le_u32(dev, "cpr_limitation", &drv->limitation);
	if (ret && ret != -ENOENT)
		return ret;

	if (drv->limitation == CPR_GFX_LIMITATION_UNSUPPORTED)
		return dev_err_probe(dev, -EPERM, "unsupported part\n");

	ret = nvmem_cell_read_variable_le_u32(dev, "cpr_force_highest_corner",
					      &drv->force_highest_corner);
	if (ret && ret != -ENOENT)
		return ret;

	if (desc->cl && desc->cl->offset_map) {
		ret = cpr_gfx_read_offsets(drv);
		if (ret)
			return ret;
	}

	if (drv->limitation != CPR_GFX_LIMITATION_NO_CPR) {
		ret = cpr_cl_init(pdev, drv);
		if (ret)
			return ret;
	}

	ret = cpr_gfx_aging_init(drv);
	if (ret)
		return ret;

	/* Initialize all threads */
	for (i = 0; i < desc->num_threads; i++) {
		ret = cpr_thread_init(drv, i);
		if (ret)
			goto err_remove_genpd;
	}

	ret = of_genpd_add_provider_simple(dev->of_node, &drv->threads[0].pd);
	if (ret)
		goto err_remove_genpd;

	return 0;

err_remove_genpd:
	while (i--)
		pm_genpd_remove(&drv->threads[i].pd);

	return ret;
}

static const struct of_device_id cpr3_match_table[] = {
	{ .compatible = "qcom,msm8996-cpr3-gfx", .data = &msm8996_gfx_cpr_acc_desc },
	{ .compatible = "qcom,msm8996pro-cpr3-gfx", .data = &msm8996pro_gfx_cpr_acc_desc },
	{ .compatible = "qcom,msm8998-cpr4-gfx", .data = &msm8998_gfx_cpr_acc_desc },
	{ }
};
MODULE_DEVICE_TABLE(of, cpr3_match_table);

static struct platform_driver cpr3_driver = {
	.probe		= cpr_probe,
	.driver		= {
		.name	= "qcom-cpr3-gfx",
		.of_match_table = cpr3_match_table,
		.suppress_bind_attrs = true,
	},
};

static int __init cpr3_init(void)
{
	return platform_driver_register(&cpr3_driver);
}
arch_initcall(cpr3_init);

MODULE_DESCRIPTION("MSM8996/MSM8998 GFX Core Power Reduction (CPR3/CPR4) driver");
MODULE_LICENSE("GPL");
