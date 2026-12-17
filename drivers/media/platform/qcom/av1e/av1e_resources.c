// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

/* Clock, power domain, interconnect and reset handling */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/interconnect.h>
#include <linux/pm_domain.h>
#include <linux/pm_opp.h>
#include <linux/pm_runtime.h>
#include <linux/reset.h>

#include "av1e_core.h"
#include "av1e_resources.h"

/* Register access path vote, in kBps */
#define AV1E_CPU_CFG_KBPS			1000

/* Lowest DDR vote while the core is on, in kBps */
#define AV1E_DDR_MIN_KBPS			1000

/* @max scaled by the load, the share of soc->max_mbps it uses */
static u64 av1e_scale_by_load(struct av1e_core *core, u64 max)
{
	return min(div_u64(max * core->load_mbps, core->soc->max_mbps), max);
}

static int av1e_icc_vote(struct av1e_core *core, u32 cfg_kbps, u32 ddr_kbps)
{
	core->icc_tbl[AV1E_ICC_CPU_CFG].avg_bw = cfg_kbps;
	core->icc_tbl[AV1E_ICC_CPU_CFG].peak_bw = cfg_kbps;
	core->icc_tbl[AV1E_ICC_VIDEO_MEM].avg_bw = ddr_kbps;
	core->icc_tbl[AV1E_ICC_VIDEO_MEM].peak_bw = ddr_kbps;

	return icc_bulk_set_bw(AV1E_NUM_ICC, core->icc_tbl);
}

int av1e_set_icc_bw(struct av1e_core *core)
{
	/* DDR follows the load, at least AV1E_DDR_MIN_KBPS */
	u32 ddr_kbps = max_t(u64, av1e_scale_by_load(core, core->soc->ddr_max_kbps),
			     AV1E_DDR_MIN_KBPS);

	return av1e_icc_vote(core, AV1E_CPU_CFG_KBPS, ddr_kbps);
}

int av1e_unset_icc_bw(struct av1e_core *core)
{
	return av1e_icc_vote(core, 0, 0);
}

int av1e_prepare_enable_clocks(struct av1e_core *core)
{
	return clk_bulk_prepare_enable(core->clk_count, core->clock_tbl);
}

void av1e_disable_unprepare_clocks(struct av1e_core *core)
{
	clk_bulk_disable_unprepare(core->clk_count, core->clock_tbl);
}

/* Clock: with no load this is 0, which selects the lowest OPP */
static unsigned long av1e_core_clk_rate(struct av1e_core *core)
{
	return av1e_scale_by_load(core, core->soc->max_core_clk);
}

/*
 * The lowest OPP at or above @freq, the highest one past the table. The table
 * has a rate per clock, @freq is the one of the first (core) clock.
 */
static struct dev_pm_opp *av1e_find_opp(struct device *dev, unsigned long freq)
{
	struct dev_pm_opp *opp = dev_pm_opp_find_freq_ceil_indexed(dev, &freq, 0);

	if (PTR_ERR(opp) == -ERANGE)
		opp = dev_pm_opp_find_freq_floor_indexed(dev, &freq, 0);

	return opp;
}

static int av1e_opp_set_rate(struct device *dev, unsigned long freq)
{
	struct dev_pm_opp *opp __free(put_opp) = av1e_find_opp(dev, freq);

	if (IS_ERR(opp))
		return PTR_ERR(opp);

	return dev_pm_opp_set_opp(dev, opp);
}

/*
 * MMCX/MXC are linked to the device (PD_FLAG_DEV_LINK_ON) and on while it is
 * active, the OPP votes their level. The AV1ECC core GDSC is switched by
 * hand.
 *
 * The runtime PM core resumes MMCX/MXC before av1e_core_runtime_resume() and
 * drops them after av1e_core_runtime_suspend().
 */
int av1e_enable_power_domains(struct av1e_core *core)
{
	int ret;

	ret = av1e_opp_set_rate(core->dev, av1e_core_clk_rate(core));
	if (ret)
		return ret;

	ret = pm_runtime_resume_and_get(core->pd_dev);
	if (ret)
		av1e_opp_set_rate(core->dev, 0);

	return ret;
}

void av1e_disable_power_domains(struct av1e_core *core)
{
	av1e_opp_set_rate(core->dev, 0);
	pm_runtime_put_sync(core->pd_dev);
}

static int av1e_scale_step(struct av1e_core *core, bool bw)
{
	if (bw)
		return av1e_set_icc_bw(core);

	return av1e_opp_set_rate(core->dev, av1e_core_clk_rate(core));
}

/*
 * Move a powered core to @mbps, under core->lock. The bandwidth goes up before
 * the clock and comes down after it. On failure the old load is voted again
 * and kept in core->load_mbps.
 */
int av1e_scale_resources(struct av1e_core *core, u32 mbps)
{
	u32 old_mbps = core->load_mbps;
	bool bw_first = mbps > old_mbps;
	int ret;

	core->load_mbps = mbps;
	ret = av1e_scale_step(core, bw_first);
	if (!ret) {
		ret = av1e_scale_step(core, !bw_first);
		if (!ret)
			return 0;
	}

	/* The first step may be half done, icc_bulk_set_bw() does not undo */
	core->load_mbps = old_mbps;
	av1e_scale_step(core, bw_first);

	return ret;
}

/* AV1ECC ARES / GCC_AV1E_BCR: put the block in a known state for the next boot. */
int av1e_reset_controller(struct av1e_core *core)
{
	u32 rst_count = AV1E_NUM_RESETS;
	int ret;

	ret = reset_control_bulk_assert(rst_count, core->resets);
	if (ret)
		return ret;

	usleep_range(400, 500);

	return reset_control_bulk_deassert(rst_count, core->resets);
}
