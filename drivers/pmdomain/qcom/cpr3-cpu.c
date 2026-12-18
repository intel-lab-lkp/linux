// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/arm-smccc.h>
#include <linux/bitfield.h>
#include <linux/bitops.h>
#include <linux/clk.h>
#include <linux/cpu.h>
#include <linux/cpuhotplug.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/nvmem-consumer.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_opp.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/soc/qcom/smem.h>
#include <linux/soc/qcom/socinfo.h>

#include "cpr-common.h"
#include "cpr3-regs.h"

#define APCC_PWR_CTL_OVERRIDE			0x38
#define APCC_PWR_CTL_OVERRIDE_PGS(cluster)	(GENMASK(2, 0) << (3 * (cluster)))

#define APCC_APM_MODE				0x98
#define APCC_APM_MODE_MX			0x00
#define APCC_APM_MODE_APCC			0x10
#define APCC_APM_CTL_STS			0xa8
#define APCC_APM_CTL_STS_MASK			GENMASK(3, 0)
#define APCC_APM_CTL_STS_MX			0x0
#define APCC_APM_CTL_STS_APCC			0x3
#define APCC_APM_SWITCH_TIMEOUT_US		10

#define APCC_MEM_ACC				0xc0
#define APCC_RECAL_CPR_DLY			0xc8
#define APCC_RECAL_CPR_DLY_SETTING		0x00000000
#define APCC_RECAL_VCTL_DLY			0xd0
#define APCC_RECAL_VCTL_DLY_SETTING		0x800003ff

#define QCOM_APCC_CLK_SMC			0xc4000020
#define QCOM_APCC_CLK_ASSERT			0
#define QCOM_APCC_CLK_DEASSERT			1
#define QCOM_APCC_CLK_TOGGLE			2

#define CPR3_CPU_NUM_FUSE_CORNERS		5
#define CPR3_CPU_NUM_FUSE_REVS			8
#define CPR3_CPU_NUM_SPEED_BINS			4
#define CPR3_CPU_MAX_OFFSET_SEGMENTS		3
#define CPR3_CPU_AGING_TRIES			5

#define CPR3_CPU_LIMITATION_UNSUPPORTED		2
#define CPR3_CPU_LIMITATION_NO_CPR		3

enum {
	CPR3_CPU_FC_MINSVS,
	CPR3_CPU_FC_LOWSVS,
	CPR3_CPU_FC_SVS,
	CPR3_CPU_FC_NOM,
	CPR3_CPU_FC_TURBO,
};

/**
 * struct cpr3_cpu_fmax_map - fuse corner layout of a group of parts
 * @bins:     speed bins using the layout
 * @min_rev:  lowest fusing revision using the layout
 * @fmax:     per fuse corner level of its highest corner; levels above the
 *            last one run from the TURBO fuse corner
 * @turbo_hz: frequency of the TURBO fmax corner on parts which do not run at
 *            it, 0 when they all do
 */
struct cpr3_cpu_fmax_map {
	u8 bins;
	u8 min_rev;
	u8 fmax[CPR3_CPU_NUM_FUSE_CORNERS];
	u32 turbo_hz;
};

/**
 * struct cpr3_cpu_vadj - speed bin specific adjustment of a corner
 * @bins:  speed bins using the adjustment
 * @level: level of the corner
 * @oloop: open-loop voltage adjustment
 * @cloop: closed-loop voltage adjustment
 */
struct cpr3_cpu_vadj {
	u8 bins;
	u8 level;
	int oloop;
	int cloop;
};

/**
 * struct cpr3_cpu_domain_desc - parameters of one power domain
 * @thread:            CPR thread measuring the domain
 * @pd_bypass_mask:    CPR power domains whose collapse bypasses its sensors
 * @max_corners:       per speed bin number of corners
 * @fmax_maps:         fuse corner layouts, the last one matching wins
 * @num_fmax_maps:     number of entries in @fmax_maps
 * @vadj:              per corner open- and closed-loop voltage adjustment,
 *                     0 past the end
 * @num_vadj:          number of entries in @vadj
 * @bin_vadj:          speed bin specific exceptions to @vadj
 * @num_bin_vadj:      number of entries in @bin_vadj
 * @oloop_fuse_adjust: per fusing revision, per fuse corner open-loop
 *                     adjustment of the fused voltage
 * @cloop_fuse_adjust: per fusing revision, per fuse corner closed-loop
 *                     adjustment of the target quotient
 * @oloop_min_diff:    per corner smallest allowed open-loop voltage
 *                     difference to the corner below, NULL for 0
 * @num_oloop_min_diff: number of entries in @oloop_min_diff
 * @dynamic_floor_level: level whose settled voltage stays the floor while
 *                     the domain is collapsed, 0 for none
 * @ldo_supply:        supply name of the LDO which can run the cluster, NULL
 *                     for none
 * @ldo_min_headroom_uV: smallest rail to LDO output difference
 * @cluster:           index of the cluster in the APCC
 * @mem_acc_mask:      accelerator selector bits of the cluster memories
 * @mem_acc_low:       their value below the threshold
 * @voltage_offset:    the fused voltage offsets apply to the domain
 */
struct cpr3_cpu_domain_desc {
	unsigned int thread;
	u8 pd_bypass_mask;
	unsigned int max_corners[CPR3_CPU_NUM_SPEED_BINS];
	const struct cpr3_cpu_fmax_map *fmax_maps;
	unsigned int num_fmax_maps;
	const int *vadj;
	unsigned int num_vadj;
	const struct cpr3_cpu_vadj *bin_vadj;
	unsigned int num_bin_vadj;
	const int (*oloop_fuse_adjust)[CPR3_CPU_NUM_FUSE_CORNERS];
	const int (*cloop_fuse_adjust)[CPR3_CPU_NUM_FUSE_CORNERS];
	const int *oloop_min_diff;
	unsigned int num_oloop_min_diff;
	unsigned int dynamic_floor_level;
	const char *ldo_supply;
	int ldo_min_headroom_uV;
	unsigned int cluster;
	u32 mem_acc_mask;
	u32 mem_acc_low;
	bool voltage_offset;
};

/**
 * struct cpr3_cpu_ldo_desc - CPU cluster LDO parameters
 * @max_headroom_uV: largest rail ceiling to LDO output difference
 * @min_uV:          lowest LDO output
 * @max_uV:          highest LDO output
 */
struct cpr3_cpu_ldo_desc {
	int max_headroom_uV;
	int min_uV;
	int max_uV;
};

/**
 * struct cpr3_cpu_aging_desc - silicon aging compensation parameters
 * @sensor:      aging sensor parameters
 * @min_rev:     lowest fusing revision compensating aging
 * @ref_uV:      rail voltage of the aging measurement
 * @max_uV:      largest aging margin, 0 for no aging compensation
 * @ro_scale:    aging sensor RO scaling factor in quotient per V
 * @diff_step:   quotient per step of the fused initial aging difference
 * @diff_width:  bit-width of the fused initial aging difference
 * @oloop:       the aging margin also raises the open-loop voltages
 */
struct cpr3_cpu_aging_desc {
	struct cpr3_aging_desc sensor;
	u32 min_rev;
	int ref_uV;
	int max_uV;
	int ro_scale;
	int diff_step;
	int diff_width;
	bool oloop;
};

/**
 * struct cpr3_cpu_desc - CPR controller description
 * @min_soc_version:    lowest SoC version the parameters apply to, 0 for any
 * @num_domains:        number of power domains
 * @domains:            per power domain parameters
 * @num_speed_bins:     number of supported speed bins
 * @loop:               closed-loop parameters
 * @clock_throttle:     CPU clock throttling while below the ceiling
 * @init_voltage_step:  voltage in uV per step of the fused initial voltages
 * @init_voltage_width: bit-width of the fused initial voltages
 * @quot_offset_scale:  quotient per step of the fused quotient offsets
 * @ref_uV:             per fuse corner reference of the fused voltages
 * @alt_turbo_ref_uV:   TURBO reference voltage for parts of
 *                      @alt_turbo_speed_bin from @alt_turbo_min_rev on
 * @alt_turbo_speed_bin: speed bin using @alt_turbo_ref_uV
 * @alt_turbo_min_rev:  lowest fusing revision using @alt_turbo_ref_uV
 * @ceiling_uV:         per fuse corner highest voltage
 * @floor_uV:           per fusing revision lowest voltage
 * @range_uV:           per fuse corner largest floor to ceiling distance
 * @ro_scale:           per fuse corner RO scaling factors in quotient per V
 * @vreg_step:          rail voltage step in uV
 * @apm_threshold_uV:   voltage from which the arrays run from the CPU rail
 * @mem_acc_threshold_uV: voltage below which the memories need the
 *                      low-voltage accelerator setting
 * @mem_acc_mask:       accelerator selector bits
 * @mem_acc_low:        accelerator selector value below the threshold
 * @tz_clk_ctrl:        the CPU clocks must be parked by the TZ across APM
 *                      switches and recalibrated after voltage changes
 * @hw_recal:           the hardware recalibrates the CPU clocks after voltage
 *                      changes once given the settling delays
 * @voltage_offset_bits: per fuse corner bit-widths of the segments of the
 *                      fused voltage offset, least significant first, NULL
 *                      for none
 * @voltage_offset_min_rev: lowest fusing revision with voltage offsets
 * @voltage_offset_step: voltage in uV per step of the fused voltage offsets
 * @voltage_offset_width: bit-width of the fused voltage offsets
 * @aging:              silicon aging compensation parameters
 * @ldo:                CPU cluster LDO parameters
 */
struct cpr3_cpu_desc {
	u32 min_soc_version;
	unsigned int num_domains;
	const struct cpr3_cpu_domain_desc *domains;
	unsigned int num_speed_bins;

	struct cpr3_loop_desc loop;
	u32 clock_throttle;

	int init_voltage_step;
	int init_voltage_width;
	int quot_offset_scale;
	int ref_uV[CPR3_CPU_NUM_FUSE_CORNERS];
	int alt_turbo_ref_uV;
	u32 alt_turbo_speed_bin;
	u32 alt_turbo_min_rev;
	int ceiling_uV[CPR3_CPU_NUM_FUSE_CORNERS];
	int floor_uV[CPR3_CPU_NUM_FUSE_REVS];
	int range_uV[CPR3_CPU_NUM_FUSE_CORNERS];
	const int (*ro_scale)[CPR3_RO_COUNT];

	int vreg_step;
	int apm_threshold_uV;
	int mem_acc_threshold_uV;
	u32 mem_acc_mask;
	u32 mem_acc_low;
	bool tz_clk_ctrl;
	bool hw_recal;
	const u8 (*voltage_offset_bits)[CPR3_CPU_MAX_OFFSET_SEGMENTS];
	u32 voltage_offset_min_rev;
	int voltage_offset_step;
	int voltage_offset_width;
	struct cpr3_cpu_aging_desc aging;
	struct cpr3_cpu_ldo_desc ldo;
};

struct cpr3_cpu_fuses {
	u32 ro_sel[CPR3_CPU_NUM_FUSE_CORNERS];
	u32 init_voltage[CPR3_CPU_NUM_FUSE_CORNERS];
	u32 quot[CPR3_CPU_NUM_FUSE_CORNERS];
	u32 quot_offset[CPR3_CPU_NUM_FUSE_CORNERS];
};

struct cpr3_cpu_corner {
	u64 freq;
	int floor_uV;
	int ceiling_uV;
	int open_uV;
	int last_uV;
	u32 quot;
	u8 ro;
	u8 fuse_corner;
};

struct cpr3_cpu_drv;

struct cpr3_cpu_domain {
	struct generic_pm_domain pd;
	struct cpr3_cpu_drv *drv;
	const struct cpr3_cpu_domain_desc *desc;
	unsigned int index;
	struct device *consumer;
	struct cpr3_cpu_corner *corners;
	unsigned int num_corners;
	int *oloop_vadj;
	int *cloop_vadj;
	struct cpr3_cpu_corner *corner;
	int fmax[CPR3_CPU_NUM_FUSE_CORNERS];
	bool voted;

	struct cpumask cpus;
	struct regulator *ldo;
	int ldo_uV;
	bool ldo_on;
	bool ldo_acc_low;
	bool ldo_failed;
};

struct cpr3_cpu_thread {
	struct cpr3_cpu_fuses fuses;
};

struct cpr3_cpu_drv {
	struct device *dev;
	struct mutex lock; /* protects the voltage and corner state */
	struct cpr3_loop loop;
	struct regmap *apcc;
	struct regulator *vdd;
	struct clk *clk;
	int irq;

	const struct cpr3_cpu_desc *desc;
	u32 speed_bin;
	u32 fusing_rev;
	u32 limitation;
	u32 partial_binning;
	int voltage_offset_uV[CPR3_CPU_NUM_FUSE_CORNERS];
	bool aging_pending;
	int aging_uV;
	int aging_init_diff;

	struct cpr3_cpu_thread *threads;
	struct cpr3_cpu_domain *domains;
	struct genpd_onecell_data cell_data;

	bool cloop;
	bool resume_loop;
	bool ldo_blocked;
	struct cpumask online;
	struct hlist_node cpuhp_node;
	int cpuhp_state;
	bool apm_apcc;
	bool mem_acc_low;
	int boot_uV;
	int last_uV;
	int floor_uV;
	int ceiling_uV;
	struct dentry *debugfs;
};

static void cpr_write(struct cpr3_cpu_drv *drv, u32 offset, u32 value)
{
	writel(value, drv->loop.base + offset);
}

static u32 cpr_read(struct cpr3_cpu_drv *drv, u32 offset)
{
	return readl(drv->loop.base + offset);
}

static void cpr3_cpu_tz_clk(struct cpr3_cpu_drv *drv, unsigned long op)
{
	struct arm_smccc_res res;

	if (!drv->desc->tz_clk_ctrl)
		return;

	arm_smccc_smc(QCOM_APCC_CLK_SMC, GENMASK(1, 0), op, 0, 0, 0, 0, 0,
		      &res);
	if (res.a0)
		dev_err_ratelimited(drv->dev, "TZ clock request %lu failed: %ld\n",
				    op, (long)res.a0);
}

static int cpr3_cpu_set_vdd(struct cpr3_cpu_drv *drv, int uV)
{
	int now_uV;
	int ret;

	/*
	 * Not (uV, uV): the core steps the rail down by max_uV_step and
	 * rejects a step above the requested maximum.
	 */
	ret = regulator_set_voltage(drv->vdd, uV, INT_MAX);
	now_uV = regulator_get_voltage(drv->vdd);
	if (!ret && now_uV != uV)
		ret = -EIO;
	if (ret) {
		dev_err_ratelimited(drv->dev, "failed to set %d uV, at %d uV: %d\n",
				    uV, now_uV, ret);
		if (now_uV > 0 && now_uV != drv->last_uV) {
			cpr3_cpu_tz_clk(drv, QCOM_APCC_CLK_TOGGLE);
			drv->last_uV = now_uV;
		}
		return ret;
	}

	cpr3_cpu_tz_clk(drv, QCOM_APCC_CLK_TOGGLE);
	drv->last_uV = uV;

	return 0;
}

static int cpr3_cpu_switch_apm(struct cpr3_cpu_drv *drv, bool apcc)
{
	u32 sts;
	int ret;

	cpr3_cpu_tz_clk(drv, QCOM_APCC_CLK_ASSERT);

	regmap_write(drv->apcc, APCC_APM_MODE,
		     apcc ? APCC_APM_MODE_APCC : APCC_APM_MODE_MX);
	ret = regmap_read_poll_timeout_atomic(drv->apcc, APCC_APM_CTL_STS, sts,
					      FIELD_GET(APCC_APM_CTL_STS_MASK, sts) ==
					      (apcc ? APCC_APM_CTL_STS_APCC :
						      APCC_APM_CTL_STS_MX),
					      1, APCC_APM_SWITCH_TIMEOUT_US);

	cpr3_cpu_tz_clk(drv, QCOM_APCC_CLK_DEASSERT);

	if (ret) {
		dev_err(drv->dev, "APM switch to %s timed out: %#x\n",
			apcc ? "APCC" : "MX", sts);
		drv->apm_apcc = FIELD_GET(APCC_APM_CTL_STS_MASK, sts) ==
				APCC_APM_CTL_STS_APCC;
		return ret;
	}

	drv->apm_apcc = apcc;

	return 0;
}

/* The memories of a cluster running from its LDO follow the LDO output */
static void cpr3_cpu_set_mem_acc(struct cpr3_cpu_drv *drv, bool low)
{
	const struct cpr3_cpu_desc *desc = drv->desc;
	u32 mask = desc->mem_acc_mask;
	unsigned int i;

	for (i = 0; i < desc->num_domains; i++)
		if (drv->domains[i].ldo_on)
			mask &= ~drv->domains[i].desc->mem_acc_mask;

	regmap_update_bits(drv->apcc, APCC_MEM_ACC, mask,
			   low ? desc->mem_acc_low : 0);
	drv->mem_acc_low = low;
}

static void cpr3_cpu_ldo_write(struct cpr3_cpu_drv *drv,
			       struct cpr3_cpu_domain *dom, int uV)
{
	int ret;

	if (uV == dom->ldo_uV)
		return;

	ret = regulator_set_voltage(dom->ldo, uV, INT_MAX);
	if (ret) {
		dev_err_ratelimited(drv->dev, "%s: failed to set the LDO to %d uV: %d\n",
				    dom->pd.name, uV, ret);
		return;
	}

	dom->ldo_uV = uV;
}

static void cpr3_cpu_ldo_move(struct cpr3_cpu_drv *drv,
			      struct cpr3_cpu_domain *dom, int uV)
{
	const struct cpr3_cpu_domain_desc *ddesc = dom->desc;
	int acc = drv->desc->mem_acc_threshold_uV;

	if (acc && dom->ldo_acc_low != (uV < acc)) {
		cpr3_cpu_ldo_write(drv, dom, acc);
		regmap_update_bits(drv->apcc, APCC_MEM_ACC, ddesc->mem_acc_mask,
				   uV < acc ? ddesc->mem_acc_low : 0);
		dom->ldo_acc_low = uV < acc;
	}

	cpr3_cpu_ldo_write(drv, dom, uV);
}

static int cpr3_cpu_ldo_set_mode(struct cpr3_cpu_drv *drv,
				 struct cpr3_cpu_domain *dom, bool ldo)
{
	int ret;

	ret = regulator_allow_bypass(dom->ldo, !ldo);
	if (ret) {
		dev_err(drv->dev, "%s: failed to switch to %s: %d\n",
			dom->pd.name, ldo ? "LDO" : "BHS", ret);
		return ret;
	}

	dom->ldo_on = ldo;

	return 0;
}

/*
 * The LDO output starts from the rail minus the headroom, which is above the
 * memory accelerator threshold, and the cluster memories keep the settings
 * of the rail until the output moves.
 */
static int cpr3_cpu_ldo_enter(struct cpr3_cpu_drv *drv,
			      struct cpr3_cpu_domain *dom, int rail_uV)
{
	const struct cpr3_cpu_ldo_desc *ldo = &drv->desc->ldo;

	dom->ldo_acc_low = drv->mem_acc_low;
	cpr3_cpu_ldo_write(drv, dom, min(rail_uV - dom->desc->ldo_min_headroom_uV,
					 ldo->max_uV));

	return cpr3_cpu_ldo_set_mode(drv, dom, true);
}

static int cpr3_cpu_ldo_exit(struct cpr3_cpu_drv *drv,
			     struct cpr3_cpu_domain *dom, int rail_uV)
{
	const struct cpr3_cpu_ldo_desc *ldo = &drv->desc->ldo;

	cpr3_cpu_ldo_move(drv, dom, min(rail_uV - dom->desc->ldo_min_headroom_uV,
					ldo->max_uV));

	return cpr3_cpu_ldo_set_mode(drv, dom, false);
}

/*
 * A cluster runs from its LDO at the open-loop voltage of its corner when
 * the rail is high enough above it. The rail must also be at the array power
 * mux threshold or above: the LDO can then always be parked at the memory
 * accelerator threshold to switch the cluster memories, and its headroom
 * only depends on the CPU rail. The transitions happen at @now_uV, the rail
 * voltage before a decrease and after an increase to @new_uV.
 */
static int cpr3_cpu_ldo_update(struct cpr3_cpu_drv *drv, int new_uV,
			       int now_uV)
{
	const struct cpr3_cpu_desc *desc = drv->desc;
	const struct cpr3_cpu_ldo_desc *ldo = &desc->ldo;
	unsigned int i;
	int ret;

	for (i = 0; i < desc->num_domains; i++) {
		struct cpr3_cpu_domain *dom = &drv->domains[i];
		struct cpr3_cpu_corner *c = dom->corner;
		bool allowed;

		if (!dom->ldo)
			continue;

		allowed = c && !drv->ldo_blocked && !dom->ldo_failed &&
			  cpumask_intersects(&dom->cpus, &drv->online) &&
			  new_uV >= desc->apm_threshold_uV &&
			  new_uV >= c->open_uV + dom->desc->ldo_min_headroom_uV &&
			  c->open_uV >= ldo->min_uV && c->open_uV <= ldo->max_uV;

		if (!allowed) {
			if (dom->ldo_on) {
				ret = cpr3_cpu_ldo_exit(drv, dom, now_uV);
				if (ret)
					return ret;
			}
			continue;
		}

		if (!dom->ldo_on) {
			ret = cpr3_cpu_ldo_enter(drv, dom, now_uV);
			if (ret) {
				dom->ldo_failed = true;
				return cpr3_cpu_ldo_exit(drv, dom, now_uV);
			}
		}

		cpr3_cpu_ldo_move(drv, dom,
				  min(max(c->open_uV,
					  max(drv->ceiling_uV, now_uV) -
					  ldo->max_headroom_uV),
				      ldo->max_uV));
	}

	return 0;
}

/*
 * The memory accelerator and the array power mux are switched with the rail
 * at their threshold, so that they match the voltage on both sides of the
 * switch, unless their state is stale and the threshold is out of the way.
 */
static int cpr3_cpu_scale_vdd(struct cpr3_cpu_drv *drv, int new_uV)
{
	const struct cpr3_cpu_desc *desc = drv->desc;
	int acc = roundup(desc->mem_acc_threshold_uV, desc->vreg_step);
	int apm = roundup(desc->apm_threshold_uV, desc->vreg_step);
	int lo = min(new_uV, drv->last_uV), hi = max(new_uV, drv->last_uV);
	bool up = new_uV > drv->last_uV;
	unsigned int i;
	int ret;

	if (new_uV < drv->last_uV) {
		ret = cpr3_cpu_ldo_update(drv, new_uV, drv->last_uV);
		if (ret)
			return ret;
	}

	if (new_uV == drv->last_uV)
		return cpr3_cpu_ldo_update(drv, new_uV, new_uV);

	for (i = 0; i < 2; i++) {
		bool acc_first = up == (acc <= apm);

		if (acc_first == !i) {
			if (!acc || drv->mem_acc_low == (new_uV < acc))
				continue;

			ret = cpr3_cpu_set_vdd(drv, clamp(acc, lo, hi));
			if (ret)
				return ret;
			cpr3_cpu_set_mem_acc(drv, new_uV < acc);
		} else {
			if (!apm || drv->apm_apcc == (new_uV >= apm))
				continue;

			ret = cpr3_cpu_set_vdd(drv, clamp(apm, lo, hi));
			if (ret)
				return ret;
			ret = cpr3_cpu_switch_apm(drv, new_uV >= apm);
			if (ret)
				return ret;
		}
	}

	ret = cpr3_cpu_set_vdd(drv, new_uV);
	if (ret)
		return ret;

	return cpr3_cpu_ldo_update(drv, new_uV, new_uV);
}

static bool cpr3_cpu_all_voted(struct cpr3_cpu_drv *drv)
{
	unsigned int i;

	for (i = 0; i < drv->desc->num_domains; i++)
		if (!drv->domains[i].voted)
			return false;

	return true;
}

static void cpr3_cpu_program_quots(struct cpr3_cpu_drv *drv)
{
	const struct cpr3_cpu_desc *desc = drv->desc;
	unsigned int t, i;

	for (t = 0; t < desc->loop.num_threads; t++) {
		u32 quot[CPR3_RO_COUNT] = { };
		u32 mask = CPR3_RO_MASK;

		for (i = 0; i < desc->num_domains; i++) {
			struct cpr3_cpu_corner *corner = drv->domains[i].corner;

			if (!corner || drv->domains[i].desc->thread != t)
				continue;

			mask &= ~BIT(corner->ro);
			quot[corner->ro] = max(quot[corner->ro], corner->quot);
		}

		cpr3_loop_set_targets(&drv->loop, t, mask, quot);
	}
}

static int cpr3_cpu_corner_init(struct cpr3_cpu_domain *dom);
static int cpr3_cpu_corner_compute(struct cpr3_cpu_domain *dom);

/*
 * The aging sensor is measured once, at the aging reference voltage, when no
 * domain needs more: every domain has voted for a corner up to its NOM fmax
 * one and no ceiling is above the reference.
 */
static bool cpr3_cpu_aging_ready(struct cpr3_cpu_drv *drv)
{
	unsigned int i;

	if (!drv->aging_pending || !cpr3_cpu_all_voted(drv))
		return false;

	for (i = 0; i < drv->desc->num_domains; i++) {
		struct cpr3_cpu_domain *dom = &drv->domains[i];

		if (!dom->corner ||
		    dom->corner - dom->corners > dom->fmax[CPR3_CPU_FC_NOM] ||
		    dom->corner->ceiling_uV > drv->desc->aging.ref_uV)
			return false;
	}

	return true;
}

static void cpr3_cpu_aging(struct cpr3_cpu_drv *drv)
{
	const struct cpr3_cpu_aging_desc *aging = &drv->desc->aging;
	unsigned int sensor = aging->sensor.sensor, i, tries, mode;
	int diff, ret;

	if (cpr_read(drv, CPR3_REG_SENSOR_MASK_READ(sensor / 32)) &
	    BIT(sensor % 32))
		return;

	ret = regulator_get_mode(drv->vdd);
	mode = ret;
	if (ret > 0)
		ret = regulator_set_mode(drv->vdd, REGULATOR_MODE_NORMAL);
	if (ret) {
		dev_warn(drv->dev, "cannot force PWM, keeping the full aging margin: %d\n",
			 ret);
		drv->aging_pending = false;
		return;
	}

	ret = cpr3_cpu_scale_vdd(drv, aging->ref_uV);
	if (ret) {
		regulator_set_mode(drv->vdd, mode);
		return;
	}

	for (tries = 0; tries < CPR3_CPU_AGING_TRIES; tries++) {
		ret = cpr3_loop_measure_aging(&drv->loop, &aging->sensor, &diff);
		if (!ret || ret == -EAGAIN)
			break;
	}

	regulator_set_mode(drv->vdd, mode);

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
		 diff, drv->aging_init_diff,
		 min(drv->aging_uV, aging->max_uV));

	for (i = 0; i < drv->desc->num_domains; i++)
		if (drv->domains[i].num_corners)
			cpr3_cpu_corner_compute(&drv->domains[i]);
}

/*
 * Aggregate the corners of all the voting domains on the shared rail: the
 * highest floor, ceiling and settled voltage win. Until each domain has
 * voted once, the rail does not go below the voltage the bootloader left,
 * which the domains that have not voted yet may still rely on.
 */
static int cpr3_cpu_update(struct cpr3_cpu_drv *drv)
{
	const struct cpr3_cpu_desc *desc = drv->desc;
	int floor = 0, ceiling = 0, last = 0, ret;
	bool valid = false;
	unsigned int i;

	if (drv->cloop)
		cpr3_loop_enable(&drv->loop, false);

	if (drv->cloop && cpr3_cpu_aging_ready(drv))
		cpr3_cpu_aging(drv);

	for (i = 0; i < desc->num_domains; i++) {
		struct cpr3_cpu_corner *corner = drv->domains[i].corner;

		if (!corner)
			continue;

		floor = max(floor, corner->floor_uV);
		ceiling = max(ceiling, corner->ceiling_uV);
		last = max(last, corner->last_uV);
		valid = true;
	}

	if (!valid)
		return 0;

	if (!cpr3_cpu_all_voted(drv))
		floor = max(floor, drv->boot_uV);
	ceiling = max(ceiling, floor);
	last = clamp(last, floor, ceiling);

	drv->floor_uV = floor;
	drv->ceiling_uV = ceiling;

	ret = cpr3_cpu_scale_vdd(drv, last);
	if (ret)
		return ret;

	if (!drv->cloop)
		return 0;

	cpr3_cpu_program_quots(drv);
	cpr3_loop_arm(&drv->loop, last < ceiling, last > floor);

	if (desc->clock_throttle)
		cpr_write(drv, CPR3_REG_PD_THROTTLE,
			  ceiling > floor && last < ceiling ?
			  desc->clock_throttle : 0);

	if (ceiling > floor)
		cpr3_loop_enable(&drv->loop, true);

	return 0;
}

static int cpr3_cpu_set_performance_state(struct generic_pm_domain *pd,
					  unsigned int state)
{
	struct cpr3_cpu_domain *dom = container_of(pd, struct cpr3_cpu_domain, pd);
	struct cpr3_cpu_drv *drv = dom->drv;
	struct cpr3_cpu_corner *old;
	bool voted;
	int ret;

	guard(mutex)(&drv->lock);

	old = dom->corner;
	voted = dom->voted;

	if (state && !dom->num_corners) {
		if (!dom->consumer)
			return -ENODEV;

		ret = cpr3_cpu_corner_init(dom);
		if (ret)
			return ret;
	}

	if (state > dom->num_corners)
		return -EINVAL;

	dom->corner = state ? &dom->corners[state - 1] : NULL;
	if (state)
		dom->voted = true;

	ret = cpr3_cpu_update(drv);
	if (ret) {
		dom->corner = old;
		dom->voted = voted;
		if (cpr3_cpu_update(drv))
			dev_err(drv->dev, "%s: cannot restore the previous corner\n",
				pd->name);
	}

	return ret;
}

static int cpr3_cpu_ref_uV(struct cpr3_cpu_drv *drv, unsigned int fc)
{
	const struct cpr3_cpu_desc *desc = drv->desc;

	if (fc == CPR3_CPU_FC_TURBO && desc->alt_turbo_ref_uV &&
	    drv->speed_bin == desc->alt_turbo_speed_bin &&
	    drv->fusing_rev >= desc->alt_turbo_min_rev)
		return desc->alt_turbo_ref_uV;

	return desc->ref_uV[fc];
}

/*
 * There is no LowSVS voltage fuse: LowSVS takes the SVS voltage, and the
 * corners below SVS interpolate between MinSVS and SVS.
 */
static void cpr3_cpu_corner_voltages(struct cpr3_cpu_domain *dom,
				     const int *fmax, const int *oloop_vadj)
{
	struct cpr3_cpu_drv *drv = dom->drv;
	const struct cpr3_cpu_desc *desc = drv->desc;
	const struct cpr3_cpu_domain_desc *ddesc = dom->desc;
	const struct cpr3_cpu_fuses *fuses = &drv->threads[ddesc->thread].fuses;
	struct cpr3_cpu_corner *c = dom->corners;
	static const unsigned int pts[] = {
		CPR3_CPU_FC_MINSVS, CPR3_CPU_FC_SVS, CPR3_CPU_FC_NOM,
		CPR3_CPU_FC_TURBO,
	};
	int fuse_uV[CPR3_CPU_NUM_FUSE_CORNERS];
	unsigned int i, j, n = dom->num_corners;
	int step = desc->vreg_step;

	for (i = 0; i < CPR3_CPU_NUM_FUSE_CORNERS; i++)
		fuse_uV[i] = cpr_fused_uV(fuses->init_voltage[i],
					  desc->init_voltage_width,
					  desc->init_voltage_step,
					  cpr3_cpu_ref_uV(drv, i)) +
			     ddesc->oloop_fuse_adjust[drv->fusing_rev][i];

	if (ddesc->voltage_offset)
		for (i = 0; i < CPR3_CPU_NUM_FUSE_CORNERS; i++)
			fuse_uV[i] += drv->voltage_offset_uV[i];

	fuse_uV[CPR3_CPU_FC_LOWSVS] = fuse_uV[CPR3_CPU_FC_SVS];
	for (i = 1; i < CPR3_CPU_NUM_FUSE_CORNERS; i++)
		fuse_uV[i] = max(fuse_uV[i], fuse_uV[i - 1]);

	for (i = 0; i < n; i++)
		c[i].open_uV = fuse_uV[c[i].fuse_corner];

	if (drv->limitation != CPR3_CPU_LIMITATION_NO_CPR) {
		for (j = 1; j < ARRAY_SIZE(pts); j++) {
			int lo = fmax[pts[j - 1]], hi = fmax[pts[j]];

			if (lo < 0 || hi < 0)
				continue;

			for (i = lo + 1; i <= hi; i++)
				c[i].open_uV = cpr_interpolate_linear(c[lo].freq,
								      fuse_uV[pts[j - 1]],
								      c[hi].freq, fuse_uV[pts[j]],
								      c[i].freq);
		}
	}

	for (i = 0; i < n; i++)
		c[i].open_uV += oloop_vadj[i];

	for (i = 1; i < n; i++) {
		int diff = i < ddesc->num_oloop_min_diff ?
			   ddesc->oloop_min_diff[i] : 0;

		c[i].open_uV = max(c[i].open_uV, c[i - 1].open_uV + diff);
	}

	for (i = 0; i < n; i++) {
		unsigned int fc = c[i].fuse_corner;

		c[i].floor_uV = desc->floor_uV[drv->fusing_rev];
		c[i].ceiling_uV = desc->ceiling_uV[fc];
		c[i].open_uV = clamp(roundup(c[i].open_uV, step),
				     c[i].floor_uV, c[i].ceiling_uV);

		/* The open-loop voltage is the ceiling */
		c[i].ceiling_uV = c[i].open_uV;
		c[i].floor_uV = max(c[i].floor_uV,
				    roundup(c[i].ceiling_uV - desc->range_uV[fc],
					    step));
		c[i].open_uV = max(c[i].open_uV, c[i].floor_uV);
	}

	for (i = 1; i < n; i++) {
		c[i].floor_uV = max(c[i].floor_uV, c[i - 1].floor_uV);
		c[i].open_uV = max(c[i].open_uV, c[i].floor_uV);
		c[i].ceiling_uV = max(c[i].ceiling_uV, c[i].floor_uV);
	}
}

/*
 * The LowSVS quotient is the SVS one minus the SVS offset; MinSVS, LowSVS
 * and SVS normally share an RO, so the quotients interpolate through LowSVS.
 */
static void cpr3_cpu_corner_quots(struct cpr3_cpu_domain *dom, const int *fmax,
				  const int *cloop_vadj)
{
	struct cpr3_cpu_drv *drv = dom->drv;
	const struct cpr3_cpu_desc *desc = drv->desc;
	const struct cpr3_cpu_domain_desc *ddesc = dom->desc;
	const struct cpr3_cpu_fuses *f = &drv->threads[ddesc->thread].fuses;
	int adj[CPR3_CPU_NUM_FUSE_CORNERS];
	int quot_low[CPR3_CPU_NUM_FUSE_CORNERS], quot_high[CPR3_CPU_NUM_FUSE_CORNERS];
	int scale[CPR3_CPU_NUM_FUSE_CORNERS];
	struct cpr3_cpu_corner *c = dom->corners;
	unsigned int i, j, n = dom->num_corners;
	int quot;

	for (i = 0; i < CPR3_CPU_NUM_FUSE_CORNERS; i++) {
		scale[i] = desc->ro_scale[i][f->ro_sel[i]];
		adj[i] = ddesc->cloop_fuse_adjust[drv->fusing_rev][i];
		if (ddesc->voltage_offset)
			adj[i] += drv->voltage_offset_uV[i];
	}

	quot_high[CPR3_CPU_FC_MINSVS] = f->quot[CPR3_CPU_FC_MINSVS] +
		cpr_quot_adjustment(scale[CPR3_CPU_FC_MINSVS],
				    adj[CPR3_CPU_FC_MINSVS]);
	quot_low[CPR3_CPU_FC_MINSVS] = quot_high[CPR3_CPU_FC_MINSVS];

	quot_high[CPR3_CPU_FC_LOWSVS] = f->quot[CPR3_CPU_FC_SVS] -
		f->quot_offset[CPR3_CPU_FC_SVS];
	quot_low[CPR3_CPU_FC_LOWSVS] = f->quot[CPR3_CPU_FC_MINSVS];
	quot_high[CPR3_CPU_FC_LOWSVS] = max(quot_high[CPR3_CPU_FC_LOWSVS],
					    quot_low[CPR3_CPU_FC_LOWSVS]);
	if (f->ro_sel[CPR3_CPU_FC_MINSVS] != f->ro_sel[CPR3_CPU_FC_SVS])
		quot_low[CPR3_CPU_FC_LOWSVS] = quot_high[CPR3_CPU_FC_LOWSVS];

	for (i = CPR3_CPU_FC_SVS; i < CPR3_CPU_NUM_FUSE_CORNERS; i++) {
		quot_high[i] = f->quot[i];
		if (f->ro_sel[i] == f->ro_sel[i - 1])
			quot_low[i] = quot_high[i - 1];
		else
			quot_low[i] = quot_high[i] - f->quot_offset[i];
		quot_high[i] = max(quot_high[i], quot_low[i]);
	}

	for (i = 1; i < CPR3_CPU_NUM_FUSE_CORNERS; i++) {
		quot_high[i] += cpr_quot_adjustment(scale[i], adj[i]);
		if (f->ro_sel[i] == f->ro_sel[i - 1])
			quot_low[i] = quot_high[i - 1];
		else
			quot_low[i] += cpr_quot_adjustment(scale[i], adj[i - 1]);
		quot_high[i] = max(quot_high[i], quot_low[i]);
	}

	for (i = 0; i < n; i++) {
		unsigned int fc = c[i].fuse_corner;

		c[i].ro = f->ro_sel[fc];
		c[i].quot = quot_high[fc];
	}

	for (j = 1; j < CPR3_CPU_NUM_FUSE_CORNERS; j++) {
		int lo = fmax[j - 1], hi = fmax[j];

		if (lo < 0 || hi < 0)
			continue;

		for (i = lo + 1; i <= hi; i++)
			c[i].quot = cpr_interpolate_linear(c[lo].freq,
							   quot_low[j],
							   c[hi].freq,
							   quot_high[j],
							   c[i].freq);
	}

	for (i = 0; i < n; i++) {
		quot = c[i].quot + cpr_quot_adjustment(scale[c[i].fuse_corner],
						       cloop_vadj[i]);
		if (i && c[i - 1].ro == c[i].ro)
			quot = max(quot, (int)c[i - 1].quot);
		c[i].quot = max(quot, 0);
	}
}

/*
 * Parts which cannot run at the lowest voltages are flagged by the partial
 * binning fuse: every corner below the top one of the given fuse corner
 * runs with its voltages and quotients.
 */
static void cpr3_cpu_partial_binning(struct cpr3_cpu_domain *dom,
				     const int *fmax)
{
	struct cpr3_cpu_drv *drv = dom->drv;
	struct cpr3_cpu_corner *top;
	unsigned int i;
	int fc;

	switch (drv->partial_binning) {
	case 11:
		fc = CPR3_CPU_FC_SVS;
		break;
	case 12:
		fc = CPR3_CPU_FC_NOM;
		break;
	default:
		return;
	}

	if (fmax[fc] < 0)
		return;

	top = &dom->corners[fmax[fc]];
	for (i = 0; i < fmax[fc]; i++) {
		u64 freq = dom->corners[i].freq;

		dom->corners[i] = *top;
		dom->corners[i].freq = freq;
	}
}

static const struct cpr3_cpu_fmax_map *
cpr3_cpu_fmax_map(struct cpr3_cpu_domain *dom, unsigned int bin)
{
	const struct cpr3_cpu_domain_desc *ddesc = dom->desc;
	const struct cpr3_cpu_fmax_map *map = NULL;
	unsigned int i;

	for (i = 0; i < ddesc->num_fmax_maps; i++)
		if ((ddesc->fmax_maps[i].bins & BIT(bin)) &&
		    dom->drv->fusing_rev >= ddesc->fmax_maps[i].min_rev)
			map = &ddesc->fmax_maps[i];

	return map;
}

/*
 * The corner frequencies come from the consumer OPP table, which only holds
 * the operating points of the speed bin of the part once the consumer has
 * populated it: build the corners on the first vote. A corner the part does
 * not run at is never voted for, but the fmax corners bound the
 * interpolation of the others and need a frequency.
 */
static int cpr3_cpu_corner_init(struct cpr3_cpu_domain *dom)
{
	struct cpr3_cpu_drv *drv = dom->drv;
	const struct cpr3_cpu_domain_desc *ddesc = dom->desc;
	const struct cpr3_cpu_fmax_map *map;
	unsigned int bin = drv->speed_bin;
	int fmax[CPR3_CPU_NUM_FUSE_CORNERS];
	unsigned int i, fc, n;
	struct dev_pm_opp *opp;
	int ret;

	map = cpr3_cpu_fmax_map(dom, bin);
	if (!map) {
		dev_err(drv->dev, "%s: no fuse corner layout\n", dom->pd.name);
		return -EINVAL;
	}

	ret = dev_pm_opp_get_opp_count(&dom->pd.dev);
	if (ret < 0)
		return ret;

	n = min_t(unsigned int, ret, ddesc->max_corners[bin]);
	if (n < map->fmax[CPR3_CPU_FC_TURBO]) {
		dev_err(drv->dev, "%s: only %u levels\n", dom->pd.name, n);
		return -EINVAL;
	}

	for (fc = 0; fc < CPR3_CPU_NUM_FUSE_CORNERS; fc++) {
		dom->fmax[fc] = map->fmax[fc] - 1;
		fmax[fc] = dom->fmax[fc];
	}

	for (i = 0, fc = 0; i < n; i++) {
		u64 freq;

		opp = dev_pm_opp_find_level_exact(&dom->pd.dev, i + 1);
		if (IS_ERR(opp))
			return PTR_ERR(opp);

		freq = cpr_get_opp_hz_for_req(opp, dom->consumer);
		dev_pm_opp_put(opp);

		while (fc < CPR3_CPU_FC_TURBO && i > fmax[fc])
			fc++;

		if (!freq && i == fmax[CPR3_CPU_FC_TURBO])
			freq = map->turbo_hz;

		if (!freq) {
			if (!i || i == fmax[fc]) {
				dev_err(drv->dev, "%s: no frequency for level %u\n",
					dom->pd.name, i + 1);
				return -EINVAL;
			}
			freq = dom->corners[i - 1].freq;
		} else if (i && freq < dom->corners[i - 1].freq) {
			dev_err(drv->dev, "%s: levels not in ascending order\n",
				dom->pd.name);
			return -EINVAL;
		}

		dom->corners[i].freq = freq;
		dom->corners[i].fuse_corner = fc;
	}

	dom->num_corners = n;

	return cpr3_cpu_corner_compute(dom);
}

static void cpr3_cpu_corner_aging(struct cpr3_cpu_domain *dom)
{
	struct cpr3_cpu_drv *drv = dom->drv;
	const struct cpr3_cpu_desc *desc = drv->desc;
	const struct cpr3_cpu_aging_desc *aging = &desc->aging;
	int margin = min(drv->aging_uV, aging->max_uV), oloop = 0;
	unsigned int i;

	if (margin <= 0)
		return;

	if (aging->oloop)
		oloop = roundup(margin, desc->vreg_step);

	for (i = 0; i < dom->num_corners; i++) {
		struct cpr3_cpu_corner *c = &dom->corners[i];
		unsigned int fc = c->fuse_corner;

		c->quot += cpr_quot_adjustment(desc->ro_scale[fc][c->ro], margin);
		if (!oloop)
			continue;

		c->ceiling_uV = min(c->ceiling_uV + oloop, desc->ceiling_uV[fc]);
		c->floor_uV = min(c->floor_uV + oloop, c->ceiling_uV);
		c->open_uV = min(c->open_uV + oloop, c->ceiling_uV);
	}
}

static int cpr3_cpu_corner_compute(struct cpr3_cpu_domain *dom)
{
	struct cpr3_cpu_drv *drv = dom->drv;
	const struct cpr3_cpu_domain_desc *ddesc = dom->desc;
	unsigned int i, n = dom->num_corners, bin = drv->speed_bin;
	int *oloop_vadj = dom->oloop_vadj, *cloop_vadj = dom->cloop_vadj;

	memset(oloop_vadj, 0, n * sizeof(*oloop_vadj));
	memset(cloop_vadj, 0, n * sizeof(*cloop_vadj));

	for (i = 0; i < n && i < ddesc->num_vadj; i++) {
		oloop_vadj[i] = ddesc->vadj[i];
		cloop_vadj[i] = ddesc->vadj[i];
	}

	for (i = 0; i < ddesc->num_bin_vadj; i++) {
		const struct cpr3_cpu_vadj *v = &ddesc->bin_vadj[i];

		if ((v->bins & BIT(bin)) && v->level && v->level <= n) {
			oloop_vadj[v->level - 1] = v->oloop;
			cloop_vadj[v->level - 1] = v->cloop;
		}
	}

	cpr3_cpu_corner_voltages(dom, dom->fmax, oloop_vadj);
	cpr3_cpu_corner_quots(dom, dom->fmax, cloop_vadj);
	cpr3_cpu_partial_binning(dom, dom->fmax);
	cpr3_cpu_corner_aging(dom);

	for (i = 0; i < dom->num_corners; i++) {
		struct cpr3_cpu_corner *c = &dom->corners[i];

		c->last_uV = c->open_uV;
		dev_dbg(drv->dev, "%s corner %u: %llu Hz [%d %d %d] RO%u quot %u\n",
			dom->pd.name, i, c->freq, c->floor_uV, c->open_uV,
			c->ceiling_uV, c->ro, c->quot);
	}

	return 0;
}

/*
 * The CPUs attach through virtual devices, which do not hold the OPP table
 * of the CPU: look the CPU device up instead.
 */
static int cpr3_cpu_attach_dev(struct generic_pm_domain *pd,
			       struct device *dev,
			       const struct of_phandle_args *genpdspec)
{
	struct cpr3_cpu_domain *dom = container_of(pd, struct cpr3_cpu_domain, pd);
	struct cpr3_cpu_drv *drv = dom->drv;
	int cpu;

	guard(mutex)(&drv->lock);

	cpu = of_cpu_node_to_id(dev->of_node);
	if (cpu >= 0)
		cpumask_set_cpu(cpu, &dom->cpus);

	if (dom->consumer)
		return 0;

	dom->consumer = cpu >= 0 ? get_cpu_device(cpu) : dev;
	if (!dom->consumer)
		return -ENODEV;

	return 0;
}

/*
 * The settled voltage of a corner is only updated when its own thread
 * agreed with the step: with several threads, the rail moves as soon as any
 * of them asks for more, or when all of them allow less.
 */
static void cpr3_cpu_track_voltage(struct cpr3_cpu_drv *drv, u32 meas)
{
	unsigned int i;
	int uV = drv->last_uV;

	if (!(meas & CPR3_LAST_MEAS_VALID))
		return;

	for (i = 0; i < drv->desc->num_domains; i++) {
		struct cpr3_cpu_domain *dom = &drv->domains[i];
		struct cpr3_cpu_corner *c = dom->corner;
		unsigned int t = dom->desc->thread;
		u32 bypass = FIELD_GET(CPR3_LAST_MEAS_PD_BYPASS, meas);
		bool dn = meas & CPR3_LAST_MEAS_THREAD_DN(t);
		bool up = meas & CPR3_LAST_MEAS_THREAD_UP(t);

		if (!c || (dn && up))
			continue;

		if ((bypass & dom->desc->pd_bypass_mask) ==
		    dom->desc->pd_bypass_mask)
			continue;

		if (((meas & CPR3_LAST_MEAS_AGGR_DN) && dn && uV < c->last_uV) ||
		    ((meas & CPR3_LAST_MEAS_AGGR_UP) && up && uV > c->last_uV) ||
		    (meas & CPR3_LAST_MEAS_AGGR_MID) ||
		    ((meas & CPR3_LAST_MEAS_SAW_ERROR) &&
		     (uV == c->ceiling_uV || uV == c->floor_uV)))
			c->last_uV = clamp(uV, c->floor_uV, c->ceiling_uV);
	}
}

/*
 * While a domain is collapsed, its sensors are bypassed and the rail must
 * not drop below the settled voltage of its dynamic floor level, which it
 * needs to come back up.
 */
static int cpr3_cpu_dynamic_floor(struct cpr3_cpu_drv *drv, u32 meas)
{
	u32 bypass = FIELD_GET(CPR3_LAST_MEAS_PD_BYPASS, meas);
	bool valid = meas & CPR3_LAST_MEAS_VALID;
	int floor = 0;
	unsigned int i;

	for (i = 0; i < drv->desc->num_domains; i++) {
		struct cpr3_cpu_domain *dom = &drv->domains[i];
		unsigned int level = dom->desc->dynamic_floor_level;

		if (!level || level > dom->num_corners)
			continue;

		if (!valid || (bypass & dom->desc->pd_bypass_mask) ==
			      dom->desc->pd_bypass_mask)
			floor = max(floor, dom->corners[level - 1].last_uV);
	}

	return floor;
}

static irqreturn_t cpr3_cpu_irq_handler(int irq, void *data)
{
	struct cpr3_cpu_drv *drv = data;
	const struct cpr3_cpu_desc *desc = drv->desc;
	enum cpr3_loop_request req;
	bool up, stepped = false;
	int new_uV, last_uV;
	bool can_up, can_down;
	u32 meas;

	guard(mutex)(&drv->lock);

	req = cpr3_loop_request(&drv->loop);
	if (req == CPR3_LOOP_NONE)
		return IRQ_HANDLED;
	up = req == CPR3_LOOP_UP;

	meas = cpr_read(drv, CPR3_REG_LAST_MEASUREMENT);
	last_uV = drv->last_uV;

	new_uV = last_uV + (up ? desc->vreg_step : -desc->vreg_step);
	new_uV = clamp(new_uV, drv->floor_uV, drv->ceiling_uV);
	can_down = true;
	if (!up && new_uV < cpr3_cpu_dynamic_floor(drv, meas)) {
		new_uV = last_uV;
		can_down = false;
	}

	if (new_uV != last_uV && !cpr3_cpu_scale_vdd(drv, new_uV)) {
		cpr3_cpu_track_voltage(drv, meas);
		stepped = true;
	}

	can_up = drv->last_uV < drv->ceiling_uV;
	can_down = can_down && drv->last_uV > drv->floor_uV;

	if (desc->clock_throttle)
		cpr_write(drv, CPR3_REG_PD_THROTTLE,
			  drv->last_uV < drv->ceiling_uV ?
			  desc->clock_throttle : 0);

	cpr3_loop_ack(&drv->loop, up, stepped, can_up, can_down);

	return IRQ_HANDLED;
}

static void cpr3_cpu_ldo_block(struct cpr3_cpu_drv *drv, bool block)
{
	guard(mutex)(&drv->lock);

	drv->ldo_blocked = block;
	cpr3_cpu_ldo_update(drv, drv->last_uV, drv->last_uV);
}

/*
 * The firmware may collapse a cluster once its last CPU is off, which the
 * LDO must not be used across.
 */
static int cpr3_cpu_cpu_online(unsigned int cpu, struct hlist_node *node)
{
	struct cpr3_cpu_drv *drv = hlist_entry(node, struct cpr3_cpu_drv,
					       cpuhp_node);

	guard(mutex)(&drv->lock);

	cpumask_set_cpu(cpu, &drv->online);
	cpr3_cpu_ldo_update(drv, drv->last_uV, drv->last_uV);

	return 0;
}

static int cpr3_cpu_cpu_offline(unsigned int cpu, struct hlist_node *node)
{
	struct cpr3_cpu_drv *drv = hlist_entry(node, struct cpr3_cpu_drv,
					       cpuhp_node);

	guard(mutex)(&drv->lock);

	cpumask_clear_cpu(cpu, &drv->online);

	return cpr3_cpu_ldo_update(drv, drv->last_uV, drv->last_uV);
}

/*
 * The clusters start from the rail, with LDO retention disallowed like the
 * vendor driver does.
 */
static int cpr3_cpu_ldo_init(struct cpr3_cpu_drv *drv)
{
	const struct cpr3_cpu_desc *desc = drv->desc;
	bool found = false;
	unsigned int i;
	int ret;

	for (i = 0; i < desc->num_domains; i++) {
		struct cpr3_cpu_domain *dom = &drv->domains[i];
		const struct cpr3_cpu_domain_desc *ddesc = dom->desc;
		struct regulator *ldo;

		if (!ddesc->ldo_supply)
			continue;

		ldo = devm_regulator_get_optional(drv->dev, ddesc->ldo_supply);
		if (IS_ERR(ldo)) {
			if (PTR_ERR(ldo) == -ENODEV)
				continue;
			return dev_err_probe(drv->dev, PTR_ERR(ldo),
					     "failed to get the %s supply\n",
					     ddesc->ldo_supply);
		}

		ret = regulator_allow_bypass(ldo, true);
		if (ret)
			return dev_err_probe(drv->dev, ret,
					     "failed to bypass the %s supply\n",
					     ddesc->ldo_supply);

		ret = regulator_get_voltage(ldo);
		if (ret < 0)
			return ret;

		dom->ldo = ldo;
		dom->ldo_uV = ret;
		regmap_update_bits(drv->apcc, APCC_PWR_CTL_OVERRIDE,
				   APCC_PWR_CTL_OVERRIDE_PGS(ddesc->cluster),
				   APCC_PWR_CTL_OVERRIDE_PGS(ddesc->cluster));
		found = true;
	}

	if (!found)
		return 0;

	ret = cpuhp_setup_state_multi(CPUHP_AP_ONLINE_DYN,
				      "pmdomain/qcom/cpr3-cpu:online",
				      cpr3_cpu_cpu_online, cpr3_cpu_cpu_offline);
	if (ret < 0)
		return ret;
	drv->cpuhp_state = ret;

	ret = cpuhp_state_add_instance(drv->cpuhp_state, &drv->cpuhp_node);
	if (ret) {
		cpuhp_remove_multi_state(drv->cpuhp_state);
		drv->cpuhp_state = 0;
	}

	return ret;
}

static void cpr3_cpu_ldo_remove(struct cpr3_cpu_drv *drv)
{
	if (!drv->cpuhp_state)
		return;

	cpuhp_state_remove_instance_nocalls(drv->cpuhp_state, &drv->cpuhp_node);
	cpuhp_remove_multi_state(drv->cpuhp_state);
	cpr3_cpu_ldo_block(drv, true);
}

static int cpr3_cpu_cl_init(struct platform_device *pdev,
			    struct cpr3_cpu_drv *drv, void __iomem *base)
{
	const struct cpr3_cpu_desc *desc = drv->desc;
	struct device *dev = &pdev->dev;
	unsigned int t, i;
	u32 ro_used = 0;
	int ret;

	drv->irq = platform_get_irq(pdev, 0);
	if (drv->irq < 0)
		return drv->irq;

	for (t = 0; t < desc->loop.num_threads; t++)
		for (i = 0; i < CPR3_CPU_NUM_FUSE_CORNERS; i++)
			ro_used |= BIT(drv->threads[t].fuses.ro_sel[i]);

	cpr3_loop_init(&drv->loop, base, &desc->loop, ro_used);

	ret = devm_request_threaded_irq(dev, drv->irq, NULL,
					cpr3_cpu_irq_handler, IRQF_ONESHOT,
					dev_name(dev), drv);
	if (ret)
		return ret;

	drv->cloop = true;

	return 0;
}

static int cpr3_cpu_read_cell(struct cpr3_cpu_drv *drv, const char *fmt,
			      unsigned int tid, unsigned int fc, bool redundant,
			      u32 *val)
{
	char *name __free(kfree) = kasprintf(GFP_KERNEL, fmt, tid, fc + 1,
					     redundant ? "_redun" : "");

	if (!name)
		return -ENOMEM;

	return nvmem_cell_read_variable_le_u32(drv->dev, name, val);
}

/*
 * Each thread fuses the RO, initial voltage and target quotient of the five
 * fuse corners and the quotient offsets of the top three. Parts fused at
 * the redundant location say so in a separate fuse.
 */
static int cpr3_cpu_read_fuses(struct cpr3_cpu_drv *drv, unsigned int tid,
			       bool redundant)
{
	struct cpr3_cpu_fuses *f = &drv->threads[tid].fuses;
	unsigned int i;
	int ret;

	for (i = 0; i < CPR3_CPU_NUM_FUSE_CORNERS; i++) {
		ret = cpr3_cpu_read_cell(drv, "cpr%u_ring_osc%u%s", tid, i,
					 redundant, &f->ro_sel[i]);
		if (ret)
			return ret;

		ret = cpr3_cpu_read_cell(drv, "cpr%u_init_voltage%u%s", tid, i,
					 redundant, &f->init_voltage[i]);
		if (ret)
			return ret;

		ret = cpr3_cpu_read_cell(drv, "cpr%u_quotient%u%s", tid, i,
					 redundant, &f->quot[i]);
		if (ret)
			return ret;

		if (i < CPR3_CPU_FC_SVS)
			continue;

		ret = cpr3_cpu_read_cell(drv, "cpr%u_quotient_offset%u%s", tid,
					 i, redundant, &f->quot_offset[i]);
		if (ret)
			return ret;

		f->quot_offset[i] *= drv->desc->quot_offset_scale;
	}

	for (i = 0; i < CPR3_CPU_NUM_FUSE_CORNERS; i++)
		dev_dbg(drv->dev, "thread %u fuse corner %u: RO%u init %#x quot %u offset %u\n",
			tid, i, f->ro_sel[i], f->init_voltage[i], f->quot[i],
			f->quot_offset[i]);

	return 0;
}

/*
 * The voltage offsets are sign-magnitude numbers whose bits are scattered
 * over several fuse rows.
 */
static int cpr3_cpu_read_voltage_offsets(struct cpr3_cpu_drv *drv)
{
	const struct cpr3_cpu_desc *desc = drv->desc;
	unsigned int fc, i;
	int ret;

	if (!desc->voltage_offset_bits ||
	    drv->fusing_rev < desc->voltage_offset_min_rev)
		return 0;

	for (fc = 0; fc < CPR3_CPU_NUM_FUSE_CORNERS; fc++) {
		unsigned int shift = 0;
		u32 val = 0;

		for (i = 0; i < CPR3_CPU_MAX_OFFSET_SEGMENTS; i++) {
			unsigned int bits = desc->voltage_offset_bits[fc][i];
			char name[32];
			u32 seg;

			if (!bits)
				break;

			snprintf(name, sizeof(name), "cpr_voltage_offset%u_%u",
				 fc + 1, i);
			ret = nvmem_cell_read_variable_le_u32(drv->dev, name, &seg);
			if (ret)
				return ret;

			val |= (seg & GENMASK(bits - 1, 0)) << shift;
			shift += bits;
		}

		drv->voltage_offset_uV[fc] = cpr_fused_uV(val,
							  desc->voltage_offset_width,
							  desc->voltage_offset_step, 0);
		dev_dbg(drv->dev, "fuse corner %u voltage offset %d uV\n", fc,
			drv->voltage_offset_uV[fc]);
	}

	return 0;
}

/*
 * Until the aging sensor is measured, the corners carry the largest aging
 * margin.
 */
static int cpr3_cpu_aging_init(struct cpr3_cpu_drv *drv)
{
	const struct cpr3_cpu_aging_desc *aging = &drv->desc->aging;
	u32 val;
	int ret;

	if (!aging->max_uV || drv->fusing_rev < aging->min_rev ||
	    drv->limitation == CPR3_CPU_LIMITATION_NO_CPR)
		return 0;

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

static int cpr3_cpu_read_hw_state(struct cpr3_cpu_drv *drv)
{
	const struct cpr3_cpu_desc *desc = drv->desc;
	u32 val;
	int ret;

	ret = regulator_get_voltage(drv->vdd);
	if (ret < 0)
		return ret;
	drv->boot_uV = ret;
	drv->last_uV = ret;

	ret = regmap_read(drv->apcc, APCC_APM_CTL_STS, &val);
	if (ret)
		return ret;
	drv->apm_apcc = FIELD_GET(APCC_APM_CTL_STS_MASK, val) ==
			APCC_APM_CTL_STS_APCC;

	ret = regmap_read(drv->apcc, APCC_MEM_ACC, &val);
	if (ret)
		return ret;
	drv->mem_acc_low = (val & desc->mem_acc_mask) == desc->mem_acc_low;

	dev_dbg(drv->dev, "boot: %d uV, APM %s, mem-acc %s\n", drv->boot_uV,
		drv->apm_apcc ? "APCC" : "MX",
		drv->mem_acc_low ? "low" : "high");

	return 0;
}

static int cpr3_cpu_debug_domain_show(struct seq_file *s, void *unused)
{
	struct cpr3_cpu_domain *dom = s->private;
	struct cpr3_cpu_drv *drv = dom->drv;
	unsigned int i;

	guard(mutex)(&drv->lock);

	seq_printf(s, "corner %d\n", dom->corner ? (int)(dom->corner - dom->corners) : -1);
	if (dom->ldo)
		seq_printf(s, "%s, LDO %d uV, mem-acc %s%s\n",
			   dom->ldo_on ? "LDO" : "BHS", dom->ldo_uV,
			   (dom->ldo_on ? dom->ldo_acc_low : drv->mem_acc_low) ?
			   "low" : "high", dom->ldo_failed ? ", failed" : "");
	for (i = 0; i < dom->num_corners; i++) {
		struct cpr3_cpu_corner *c = &dom->corners[i];

		seq_printf(s, "%2u: %10llu Hz fc %u [%d %d %d] last %d RO%u quot %u\n",
			   i, c->freq, c->fuse_corner, c->floor_uV, c->open_uV,
			   c->ceiling_uV, c->last_uV, c->ro, c->quot);
	}

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(cpr3_cpu_debug_domain);

static int cpr3_cpu_debug_state_show(struct seq_file *s, void *unused)
{
	struct cpr3_cpu_drv *drv = s->private;
	unsigned int t, i;

	guard(mutex)(&drv->lock);

	seq_printf(s, "vdd %d uV [%d %d], boot %d uV%s\n", drv->last_uV,
		   drv->floor_uV, drv->ceiling_uV, drv->boot_uV,
		   cpr3_cpu_all_voted(drv) ? "" : " (floor)");
	seq_printf(s, "APM %s, mem-acc %s, loop %s, irq_en %#x\n",
		   drv->apm_apcc ? "APCC" : "MX",
		   drv->mem_acc_low ? "low" : "high",
		   drv->loop.on ? "on" : "off", drv->loop.irq_en);
	seq_printf(s, "speed bin %u, fusing rev %u, limitation %u, partial binning %u\n",
		   drv->speed_bin, drv->fusing_rev, drv->limitation,
		   drv->partial_binning);
	if (drv->desc->aging.max_uV)
		seq_printf(s, "aging margin %d uV%s, fused difference %d\n",
			   min(drv->aging_uV, drv->desc->aging.max_uV),
			   drv->aging_pending ? " (not measured)" : "",
			   drv->aging_init_diff);
	if (drv->desc->voltage_offset_bits)
		seq_printf(s, "voltage offsets %d %d %d %d %d uV\n",
			   drv->voltage_offset_uV[0], drv->voltage_offset_uV[1],
			   drv->voltage_offset_uV[2], drv->voltage_offset_uV[3],
			   drv->voltage_offset_uV[4]);

	for (t = 0; t < drv->desc->loop.num_threads; t++) {
		const struct cpr3_cpu_fuses *f = &drv->threads[t].fuses;

		for (i = 0; i < CPR3_CPU_NUM_FUSE_CORNERS; i++)
			seq_printf(s, "thread %u fuse corner %u: RO%u init %#x quot %u offset %u\n",
				   t, i, f->ro_sel[i], f->init_voltage[i],
				   f->quot[i], f->quot_offset[i]);
	}

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(cpr3_cpu_debug_state);

static void cpr3_cpu_debugfs_init(struct cpr3_cpu_drv *drv)
{
	unsigned int i;

	drv->debugfs = debugfs_create_dir(dev_name(drv->dev), NULL);
	debugfs_create_file("state", 0444, drv->debugfs, drv,
			    &cpr3_cpu_debug_state_fops);

	for (i = 0; i < drv->desc->num_domains; i++) {
		char name[20];

		snprintf(name, sizeof(name), "domain%u", i);
		debugfs_create_file(name, 0444, drv->debugfs, &drv->domains[i],
				    &cpr3_cpu_debug_domain_fops);
	}
}

static int cpr3_cpu_domains_init(struct cpr3_cpu_drv *drv)
{
	const struct cpr3_cpu_desc *desc = drv->desc;
	unsigned int i;
	int ret;

	for (i = 0; i < desc->num_domains; i++) {
		struct cpr3_cpu_domain *dom = &drv->domains[i];
		unsigned int n = desc->domains[i].max_corners[drv->speed_bin];

		dom->drv = drv;
		dom->desc = &desc->domains[i];
		dom->index = i;
		dom->corners = devm_kcalloc(drv->dev, n, sizeof(*dom->corners),
					    GFP_KERNEL);
		dom->oloop_vadj = devm_kcalloc(drv->dev, n,
					       sizeof(*dom->oloop_vadj),
					       GFP_KERNEL);
		dom->cloop_vadj = devm_kcalloc(drv->dev, n,
					       sizeof(*dom->cloop_vadj),
					       GFP_KERNEL);
		if (!dom->corners || !dom->oloop_vadj || !dom->cloop_vadj)
			return -ENOMEM;

		dom->pd.name = devm_kasprintf(drv->dev, GFP_KERNEL, "%s_%u",
					      dev_name(drv->dev), i);
		if (!dom->pd.name)
			return -ENOMEM;

		dom->pd.attach_dev = cpr3_cpu_attach_dev;
		dom->pd.set_performance_state = cpr3_cpu_set_performance_state;
		dom->pd.flags = GENPD_FLAG_ALWAYS_ON;

		ret = pm_genpd_init(&dom->pd, NULL, false);
		if (ret)
			return ret;

		drv->cell_data.domains[i] = &dom->pd;
	}

	return 0;
}

static void cpr3_cpu_domains_remove(struct cpr3_cpu_drv *drv)
{
	unsigned int i;

	for (i = 0; i < drv->desc->num_domains; i++)
		if (drv->cell_data.domains[i])
			pm_genpd_remove(&drv->domains[i].pd);
}

static int cpr3_cpu_check_soc_version(struct device *dev, u32 min_version)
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

static int cpr3_cpu_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	const struct cpr3_cpu_desc *desc;
	struct cpr3_cpu_drv *drv;
	void __iomem *base;
	u32 redundant = 0;
	unsigned int t;
	int ret;

	desc = of_device_get_match_data(dev);
	if (!desc)
		return -EINVAL;

	ret = cpr3_cpu_check_soc_version(dev, desc->min_soc_version);
	if (ret)
		return ret;

	drv = devm_kzalloc(dev, sizeof(*drv), GFP_KERNEL);
	if (!drv)
		return -ENOMEM;

	drv->dev = dev;
	drv->desc = desc;
	mutex_init(&drv->lock);

	drv->threads = devm_kcalloc(dev, desc->loop.num_threads,
				    sizeof(*drv->threads), GFP_KERNEL);
	drv->domains = devm_kcalloc(dev, desc->num_domains,
				    sizeof(*drv->domains), GFP_KERNEL);
	drv->cell_data.domains = devm_kcalloc(dev, desc->num_domains,
					      sizeof(*drv->cell_data.domains),
					      GFP_KERNEL);
	if (!drv->threads || !drv->domains || !drv->cell_data.domains)
		return -ENOMEM;
	drv->cell_data.num_domains = desc->num_domains;

	base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(base))
		return PTR_ERR(base);
	drv->loop.base = base;

	drv->apcc = syscon_regmap_lookup_by_phandle(dev->of_node, "acc-syscon");
	if (IS_ERR(drv->apcc))
		return dev_err_probe(dev, PTR_ERR(drv->apcc),
				     "failed to get the APCC regmap\n");

	/* Running the corners against a dummy supply would undervolt the CPUs */
	drv->vdd = devm_regulator_get_optional(dev, "vdd");
	if (IS_ERR(drv->vdd))
		return dev_err_probe(dev, PTR_ERR(drv->vdd),
				     "failed to get the CPU supply\n");

	drv->clk = devm_clk_get_enabled(dev, "core");
	if (IS_ERR(drv->clk))
		return PTR_ERR(drv->clk);

	ret = clk_set_rate(drv->clk, desc->loop.clock_rate);
	if (ret)
		return ret;

	ret = nvmem_cell_read_variable_le_u32(dev, "cpr_speed_bin",
					      &drv->speed_bin);
	if (ret)
		return ret;
	if (drv->speed_bin >= desc->num_speed_bins)
		return dev_err_probe(dev, -EINVAL, "unsupported speed bin %u\n",
				     drv->speed_bin);

	ret = nvmem_cell_read_variable_le_u32(dev, "cpr_fuse_revision",
					      &drv->fusing_rev);
	if (ret)
		return ret;
	drv->fusing_rev = min(drv->fusing_rev, CPR3_CPU_NUM_FUSE_REVS - 1);

	ret = nvmem_cell_read_variable_le_u32(dev, "cpr_limitation",
					      &drv->limitation);
	if (ret)
		return ret;
	if (drv->limitation == CPR3_CPU_LIMITATION_UNSUPPORTED)
		return dev_err_probe(dev, -EPERM, "unsupported part\n");

	ret = nvmem_cell_read_variable_le_u32(dev, "cpr_partial_binning",
					      &drv->partial_binning);
	if (ret)
		return ret;

	ret = nvmem_cell_read_variable_le_u32(dev, "cpr_redundant", &redundant);
	if (ret)
		return ret;

	dev_dbg(dev, "speed bin %u, fusing revision %u, limitation %u, partial binning %u%s\n",
		drv->speed_bin, drv->fusing_rev, drv->limitation,
		drv->partial_binning, redundant == 1 ? ", redundant" : "");

	for (t = 0; t < desc->loop.num_threads; t++) {
		ret = cpr3_cpu_read_fuses(drv, t, redundant == 1);
		if (ret)
			return ret;
	}

	ret = cpr3_cpu_read_voltage_offsets(drv);
	if (ret)
		return ret;

	ret = cpr3_cpu_aging_init(drv);
	if (ret)
		return ret;

	ret = cpr3_cpu_read_hw_state(drv);
	if (ret)
		return ret;

	if (desc->hw_recal) {
		regmap_write(drv->apcc, APCC_RECAL_CPR_DLY,
			     APCC_RECAL_CPR_DLY_SETTING);
		regmap_write(drv->apcc, APCC_RECAL_VCTL_DLY,
			     APCC_RECAL_VCTL_DLY_SETTING);
	}

	if (drv->limitation != CPR3_CPU_LIMITATION_NO_CPR) {
		ret = cpr3_cpu_cl_init(pdev, drv, base);
		if (ret)
			return ret;
	}

	ret = cpr3_cpu_domains_init(drv);
	if (ret)
		goto err_remove;

	ret = cpr3_cpu_ldo_init(drv);
	if (ret)
		goto err_remove;

	ret = of_genpd_add_provider_onecell(dev->of_node, &drv->cell_data);
	if (ret)
		goto err_ldo;

	platform_set_drvdata(pdev, drv);
	cpr3_cpu_debugfs_init(drv);

	return 0;

err_ldo:
	cpr3_cpu_ldo_remove(drv);
err_remove:
	cpr3_cpu_domains_remove(drv);
	return ret;
}

static void cpr3_cpu_shutdown(struct platform_device *pdev)
{
	cpr3_cpu_ldo_block(platform_get_drvdata(pdev), true);
}

static int cpr3_cpu_suspend(struct device *dev)
{
	struct cpr3_cpu_drv *drv = dev_get_drvdata(dev);

	cpr3_cpu_ldo_block(drv, true);

	guard(mutex)(&drv->lock);

	drv->resume_loop = drv->loop.on;
	if (drv->loop.on)
		cpr3_loop_enable(&drv->loop, false);

	return 0;
}

static int cpr3_cpu_resume(struct device *dev)
{
	struct cpr3_cpu_drv *drv = dev_get_drvdata(dev);

	scoped_guard(mutex, &drv->lock)
		if (drv->resume_loop)
			cpr3_loop_enable(&drv->loop, true);

	cpr3_cpu_ldo_block(drv, false);

	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(cpr3_cpu_pm_ops, cpr3_cpu_suspend,
				cpr3_cpu_resume);

static const struct cpr3_loop_thread_desc msm8996_cpu_threads[] = {
	{
		.sensor_first = 0,
		.sensor_last = 14,
		.consecutive_up = 0,
		.consecutive_down = 3,
		.up_threshold = 2,
		.down_threshold = 2,
	},
	{
		.sensor_first = 15,
		.sensor_last = 24,
		.consecutive_up = 0,
		.consecutive_down = 3,
		.up_threshold = 2,
		.down_threshold = 2,
	},
};

static const int msm8996_pwrcl_oloop_fuse_adjust[][CPR3_CPU_NUM_FUSE_CORNERS] = {
	{ 20000, 0, 25000, -5000, -10000 },
	{ 20000, 0, 25000, -5000, -10000 },
	{ 20000, 0, 25000, -5000, -10000 },
	{ 35000, 0, 40000, 10000,   5000 },
	{ 35000, 0, 40000, 10000,   5000 },
	{ 35000, 0, 40000, 10000,   5000 },
	{ 35000, 0, 40000, 10000,   5000 },
	{ 35000, 0, 40000, 10000,   5000 },
};

static const int msm8996_pwrcl_cloop_fuse_adjust[][CPR3_CPU_NUM_FUSE_CORNERS] = {
	{ 35000, 35000, 40000, 40000, 40000 },
	{ 20000, 10000,  5000, -5000, -5000 },
	{ 20000, 10000,  5000, -5000, -5000 },
	{ 20000, 10000,  5000, -5000, -5000 },
	{ 20000, 10000,  5000, -5000, -5000 },
	{ 20000, 10000,  5000, -5000, -5000 },
	{ 20000, 10000,  5000, -5000, -5000 },
	{ 20000, 10000,  5000, -5000, -5000 },
};

static const int msm8996_perfcl_oloop_fuse_adjust[][CPR3_CPU_NUM_FUSE_CORNERS] = {
	{ 20000, 0, 15000, -55000,     0 },
	{ 20000, 0, 15000, -55000,     0 },
	{ 20000, 0, 15000,      0,     0 },
	{ 35000, 0, 30000,  15000, 15000 },
	{ 35000, 0, 30000,  15000, 15000 },
	{ 35000, 0, 30000,  15000, 15000 },
	{ 35000, 0, 30000,  15000, 15000 },
	{ 35000, 0, 30000,  15000, 15000 },
};

static const int msm8996_perfcl_cloop_fuse_adjust[][CPR3_CPU_NUM_FUSE_CORNERS] = {
	{ 35000, 35000, 40000, -30000, 40000 },
	{     0,     0,     0, -70000,     0 },
	{ },
	{ },
	{ },
	{ },
	{ },
	{ },
};

static const int msm8996_cbf_oloop_fuse_adjust[][CPR3_CPU_NUM_FUSE_CORNERS] = {
	{ 30000, 0, -10000, -10000, -40000 },
	{ 30000, 0, -10000, -10000, -40000 },
	{ 30000, 0, -10000, -10000, -40000 },
	{ 45000, 0,   5000,   5000, -25000 },
	{ 45000, 0,   5000,   5000, -25000 },
	{ 45000, 0,   5000,   5000, -25000 },
	{ 45000, 0,   5000,   5000, -25000 },
	{ 45000, 0,   5000,   5000, -25000 },
};

static const int msm8996_cbf_cloop_fuse_adjust[][CPR3_CPU_NUM_FUSE_CORNERS] = {
	{ 10000, 5000,      0, 0,      0 },
	{ 10000, 5000, -20000, 0, -35000 },
	{ 10000, 5000, -20000, 0, -35000 },
	{ 10000, 5000, -20000, 0, -35000 },
	{ 10000, 5000, -20000, 0, -35000 },
	{ 10000, 5000, -20000, 0, -35000 },
	{ 10000, 5000, -20000, 0, -35000 },
	{ 10000, 5000, -20000, 0, -35000 },
};

static const struct cpr3_cpu_fmax_map msm8996_pwrcl_fmax_maps[] = {
	{
		.bins = BIT(0) | BIT(2) | BIT(3),
		.fmax = { 1, 2, 7, 12, 16 },
		.turbo_hz = 1593600000,
	},
	{ .bins = BIT(1), .fmax = { 1, 2, 7, 12, 13 } },
};

static const struct cpr3_cpu_fmax_map msm8996_perfcl_fmax_maps[] = {
	{
		.bins = BIT(0) | BIT(2) | BIT(3),
		.fmax = { 1, 4, 9, 13, 25 },
		.turbo_hz = 2150400000,
	},
	{ .bins = BIT(1), .fmax = { 1, 4, 9, 13, 21 } },
};

static const struct cpr3_cpu_fmax_map msm8996_cbf_fmax_maps[] = {
	{
		.bins = BIT(0) | BIT(2) | BIT(3),
		.fmax = { 1, 2, 5, 13, 19 },
		.turbo_hz = 1593600000,
	},
	{ .bins = BIT(1), .fmax = { 1, 2, 5, 13, 15 } },
};

static const int msm8996_pwrcl_vadj[] = {
	-15000, -15000, -15000, -15000, -13000, -14000, -15000, -18000,
	-20000, -22000, -24000, -25000, -26000, -27000, -28000, -30000,
};

static const int msm8996_perfcl_vadj[] = {
	-15000, -15000, -15000, -15000, -11000, -12000, -13000, -14000,
	-15000, -18000, -21000, -23000, -25000, -25000, -26000, -26000,
	-27000, -27000, -28000, -28000, -28000, -29000, -29000, -30000,
	-30000,
};

/* The fifth corner may sit up to 50 mV below the fourth one */
static const int msm8996_cpu_oloop_min_diff[] = {
	0, 0, 0, 0, -50000,
};

static const struct cpr3_cpu_domain_desc msm8996_cpu_domains[] = {
	/* Power cluster */
	{
		.thread = 0,
		.pd_bypass_mask = 0x07,
		.max_corners = { 16, 13, 16, 16 },
		.fmax_maps = msm8996_pwrcl_fmax_maps,
		.num_fmax_maps = ARRAY_SIZE(msm8996_pwrcl_fmax_maps),
		.vadj = msm8996_pwrcl_vadj,
		.num_vadj = ARRAY_SIZE(msm8996_pwrcl_vadj),
		.oloop_fuse_adjust = msm8996_pwrcl_oloop_fuse_adjust,
		.cloop_fuse_adjust = msm8996_pwrcl_cloop_fuse_adjust,
		.oloop_min_diff = msm8996_cpu_oloop_min_diff,
		.num_oloop_min_diff = ARRAY_SIZE(msm8996_cpu_oloop_min_diff),
		.ldo_supply = "pwrcl-ldo",
		.ldo_min_headroom_uV = 150000,
		.cluster = 0,
		.mem_acc_mask = GENMASK(1, 0),
		.mem_acc_low = 2,
	},
	/* Performance cluster */
	{
		.thread = 1,
		.pd_bypass_mask = 0xe0,
		.max_corners = { 25, 21, 25, 25 },
		.fmax_maps = msm8996_perfcl_fmax_maps,
		.num_fmax_maps = ARRAY_SIZE(msm8996_perfcl_fmax_maps),
		.vadj = msm8996_perfcl_vadj,
		.num_vadj = ARRAY_SIZE(msm8996_perfcl_vadj),
		.oloop_fuse_adjust = msm8996_perfcl_oloop_fuse_adjust,
		.cloop_fuse_adjust = msm8996_perfcl_cloop_fuse_adjust,
		.oloop_min_diff = msm8996_cpu_oloop_min_diff,
		.num_oloop_min_diff = ARRAY_SIZE(msm8996_cpu_oloop_min_diff),
		.dynamic_floor_level = 1,
		.ldo_supply = "perfcl-ldo",
		.ldo_min_headroom_uV = 150000,
		.cluster = 1,
		.mem_acc_mask = GENMASK(3, 2),
		.mem_acc_low = 2 << 2,
	},
	/* CPU bus fabric */
	{
		.thread = 0,
		.pd_bypass_mask = 0x18,
		.max_corners = { 19, 15, 19, 19 },
		.fmax_maps = msm8996_cbf_fmax_maps,
		.num_fmax_maps = ARRAY_SIZE(msm8996_cbf_fmax_maps),
		.oloop_fuse_adjust = msm8996_cbf_oloop_fuse_adjust,
		.cloop_fuse_adjust = msm8996_cbf_cloop_fuse_adjust,
	},
};

static const int msm8996_cpu_ro_scale[][CPR3_RO_COUNT] = {
	{ 0, 0, 3112, 2666, 2947, 2543, 2271, 1979, 2623, 2317, 2772, 2450 },
	{ 0, 0, 3112, 2666, 2947, 2543, 2271, 1979, 2623, 2317, 2772, 2450 },
	{ 0, 0, 3112, 2666, 2947, 2543, 2271, 1979, 2623, 2317, 2772, 2450 },
	{ 0, 0, 3112, 2666, 2947, 2543, 2271, 1979, 2623, 2317, 2772, 2450 },
	{ 0, 0, 2889, 2528, 2740, 2426, 2310, 2040, 2519, 2257, 2668, 2372 },
};

static const struct cpr3_cpu_desc msm8996_cpu_desc = {
	.min_soc_version = SOCINFO_VERSION(3, 0),
	.num_domains = ARRAY_SIZE(msm8996_cpu_domains),
	.domains = msm8996_cpu_domains,
	.num_speed_bins = 4,

	.loop = {
		.clock_rate = 19200000,
		.sensor_time = 1000,
		.loop_time = 5000000,
		.up_down_delay = 3000,
		.idle_clocks = 15,
		.step_quot_min = 11,
		.step_quot_max = 13,
		.count_mode = CPR3_CPR_CTL_COUNT_MODE_ALL_AT_ONCE_MIN,
		.count_repeat = 25,
		.num_threads = ARRAY_SIZE(msm8996_cpu_threads),
		.threads = msm8996_cpu_threads,
	},
	.clock_throttle = 0x20,

	.init_voltage_step = 10000,
	.init_voltage_width = 6,
	.quot_offset_scale = 5,
	.ref_uV = { 605000, 745000, 745000, 905000, 1140000 },
	.alt_turbo_ref_uV = 1040000,
	.alt_turbo_speed_bin = 1,
	.alt_turbo_min_rev = 5,
	.ceiling_uV = { 670000, 670000, 745000, 905000, 1140000 },
	.floor_uV = {
		625000, 625000, 625000, 625000,
		625000, 625000, 470000, 470000,
	},
	.range_uV = { 50000, 50000, 80000, 80000, 80000 },
	.ro_scale = msm8996_cpu_ro_scale,

	.vreg_step = 5000,
	.apm_threshold_uV = 850000,
	.mem_acc_threshold_uV = 700000,
	.mem_acc_mask = GENMASK(4, 0),
	.mem_acc_low = BIT(4) | (2 << 2) | 2,
	.tz_clk_ctrl = true,
	.aging = {
		.sensor = {
			.sensor = 11,
			.bypass_mask = { GENMASK(7, 0) & ~BIT(3) },
			.gcnt_scale = 1500,
		},
		.min_rev = 3,
		.ref_uV = 905000,
		.max_uV = 15000,
		.ro_scale = 3200,
		.diff_step = 2,
		.diff_width = 6,
	},
	.ldo = {
		.max_headroom_uV = 470000,
		.min_uV = 545000,
		.max_uV = 890000,
	},
};

static const int msm8996pro_pwrcl_oloop_fuse_adjust[][CPR3_CPU_NUM_FUSE_CORNERS] = {
	{ -45000, 0, 0, -25000, 0 },
	{ }, { }, { }, { }, { }, { }, { },
};

static const int msm8996pro_pwrcl_cloop_fuse_adjust[][CPR3_CPU_NUM_FUSE_CORNERS] = {
	{ -55000, -25000,  -5000, -20000, -15000 },
	{      0, -15000, -15000, -15000, -15000 },
	{      0, -15000, -15000, -15000, -15000 },
	{      0, -15000, -15000, -15000, -15000 },
	{      0, -15000, -15000, -15000, -15000 },
	{      0, -15000, -15000, -15000, -15000 },
	{      0, -15000, -15000, -15000, -15000 },
	{      0, -15000, -15000, -15000, -15000 },
};

static const int msm8996pro_perfcl_oloop_fuse_adjust[][CPR3_CPU_NUM_FUSE_CORNERS] = {
	{ -45000, 0, 15000, -20000, 0 },
	{ }, { }, { }, { }, { }, { }, { },
};

static const int msm8996pro_perfcl_cloop_fuse_adjust[][CPR3_CPU_NUM_FUSE_CORNERS] = {
	{ -55000, -20000,  15000, -15000, -10000 },
	{      0, -10000, -15000,      0, -10000 },
	{      0, -10000, -15000,      0, -10000 },
	{      0, -10000, -15000,      0, -10000 },
	{      0, -10000, -15000,      0, -10000 },
	{      0, -10000, -15000,      0, -10000 },
	{      0, -10000, -15000,      0, -10000 },
	{      0, -10000, -15000,      0, -10000 },
};

static const int msm8996pro_cbf_oloop_fuse_adjust[][CPR3_CPU_NUM_FUSE_CORNERS] = {
	{ -40000, 0, 0, -10000, -50000 },
	{      0, 0, 0,  15000,      0 },
	{      0, 0, 0,  15000,      0 },
	{      0, 0, 0,  15000,      0 },
	{      0, 0, 0,  15000,      0 },
	{      0, 0, 0,  15000,      0 },
	{      0, 0, 0,  15000,      0 },
	{      0, 0, 0,  15000,      0 },
};

static const int msm8996pro_cbf_cloop_fuse_adjust[][CPR3_CPU_NUM_FUSE_CORNERS] = {
	{ -45000, -25000, 10000, -10000, -40000 },
	{ -15000, -10000,  5000,  20000,      0 },
	{ -15000, -10000,  5000,  20000,      0 },
	{ -15000, -10000,  5000,  20000,      0 },
	{ -15000, -10000,  5000,  20000,      0 },
	{ -15000, -10000,  5000,  20000,      0 },
	{ -15000, -10000,  5000,  20000,      0 },
	{ -15000, -10000,  5000,  20000,      0 },
};

/* The MinSVS fuse corner spans several corners from fusing revision 2 on */
static const struct cpr3_cpu_fmax_map msm8996pro_pwrcl_fmax_maps[] = {
	{
		.bins = BIT(0) | BIT(1) | BIT(2),
		.fmax = { 1, 6, 9, 14, 19 },
		.turbo_hz = 1785600000,
	}, {
		.bins = BIT(0) | BIT(1) | BIT(2),
		.min_rev = 2,
		.fmax = { 3, 6, 9, 14, 19 },
		.turbo_hz = 1785600000,
	},
};

static const struct cpr3_cpu_fmax_map msm8996pro_perfcl_fmax_maps[] = {
	{ .bins = BIT(0), .fmax = { 1, 7, 10, 15, 27 } },
	{ .bins = BIT(0), .min_rev = 2, .fmax = { 4, 7, 10, 15, 27 } },
	{
		.bins = BIT(1) | BIT(2),
		.fmax = { 1, 7, 10, 15, 25 },
		.turbo_hz = 2150400000,
	}, {
		.bins = BIT(1) | BIT(2),
		.min_rev = 2,
		.fmax = { 4, 7, 10, 15, 25 },
		.turbo_hz = 2150400000,
	},
};

static const struct cpr3_cpu_fmax_map msm8996pro_cbf_fmax_maps[] = {
	{ .bins = BIT(0) | BIT(1) | BIT(2), .fmax = { 1, 4, 7, 14, 19 } },
};

static const int msm8996pro_pwrcl_vadj[] = {
	-15000, -15000, -15000, -15000, -15000, -15000, -15000, -15000,
	-15000, -17000, -19000, -21000, -23000, -25000, -26000, -27000,
	-27000, -28000, -30000,
};

/* The top corner is above the TURBO fmax, at a speed bin specific rate */
static const struct cpr3_cpu_vadj msm8996pro_pwrcl_bin_vadj[] = {
	{ .bins = BIT(0), .level = 20, .oloop = 120000, .cloop = 110000 },
	{ .bins = BIT(1), .level = 20, .oloop = 70000, .cloop = 60000 },
};

static const int msm8996pro_perfcl_vadj[] = {
	-15000, -15000, -15000, -15000, -15000, -15000, -15000, -15000,
	-15000, -15000, -17000, -19000, -21000, -23000, -25000, -25000,
	-26000, -26000, -27000, -27000, -28000, -28000, -29000, -29000,
	-30000, -30000, -30000,
};

static const struct cpr3_cpu_domain_desc msm8996pro_cpu_domains[] = {
	/* Power cluster */
	{
		.thread = 0,
		.pd_bypass_mask = 0x07,
		.max_corners = { 20, 20, 19 },
		.fmax_maps = msm8996pro_pwrcl_fmax_maps,
		.num_fmax_maps = ARRAY_SIZE(msm8996pro_pwrcl_fmax_maps),
		.vadj = msm8996pro_pwrcl_vadj,
		.num_vadj = ARRAY_SIZE(msm8996pro_pwrcl_vadj),
		.bin_vadj = msm8996pro_pwrcl_bin_vadj,
		.num_bin_vadj = ARRAY_SIZE(msm8996pro_pwrcl_bin_vadj),
		.oloop_fuse_adjust = msm8996pro_pwrcl_oloop_fuse_adjust,
		.cloop_fuse_adjust = msm8996pro_pwrcl_cloop_fuse_adjust,
		.oloop_min_diff = msm8996_cpu_oloop_min_diff,
		.num_oloop_min_diff = ARRAY_SIZE(msm8996_cpu_oloop_min_diff),
		.ldo_supply = "pwrcl-ldo",
		.ldo_min_headroom_uV = 80000,
		.cluster = 0,
		.mem_acc_mask = GENMASK(1, 0),
		.mem_acc_low = 2,
	},
	/* Performance cluster */
	{
		.thread = 1,
		.pd_bypass_mask = 0xe0,
		.max_corners = { 27, 25, 25 },
		.fmax_maps = msm8996pro_perfcl_fmax_maps,
		.num_fmax_maps = ARRAY_SIZE(msm8996pro_perfcl_fmax_maps),
		.vadj = msm8996pro_perfcl_vadj,
		.num_vadj = ARRAY_SIZE(msm8996pro_perfcl_vadj),
		.oloop_fuse_adjust = msm8996pro_perfcl_oloop_fuse_adjust,
		.cloop_fuse_adjust = msm8996pro_perfcl_cloop_fuse_adjust,
		.oloop_min_diff = msm8996_cpu_oloop_min_diff,
		.num_oloop_min_diff = ARRAY_SIZE(msm8996_cpu_oloop_min_diff),
		.dynamic_floor_level = 1,
		.ldo_supply = "perfcl-ldo",
		.ldo_min_headroom_uV = 130000,
		.cluster = 1,
		.mem_acc_mask = GENMASK(3, 2),
		.mem_acc_low = 2 << 2,
	},
	/* CPU bus fabric */
	{
		.thread = 0,
		.pd_bypass_mask = 0x18,
		.max_corners = { 19, 19, 19 },
		.fmax_maps = msm8996pro_cbf_fmax_maps,
		.num_fmax_maps = ARRAY_SIZE(msm8996pro_cbf_fmax_maps),
		.oloop_fuse_adjust = msm8996pro_cbf_oloop_fuse_adjust,
		.cloop_fuse_adjust = msm8996pro_cbf_cloop_fuse_adjust,
		.voltage_offset = true,
	},
};

static const u8 msm8996pro_voltage_offset_bits[][CPR3_CPU_MAX_OFFSET_SEGMENTS] = {
	{ 3, 1 },
	{ 2, 1, 1 },
	{ 2, 2 },
	{ 1, 3 },
	{ 4 },
};

static const struct cpr3_cpu_desc msm8996pro_cpu_desc = {
	.num_domains = ARRAY_SIZE(msm8996pro_cpu_domains),
	.domains = msm8996pro_cpu_domains,
	.num_speed_bins = 3,

	.loop = {
		.clock_rate = 19200000,
		.sensor_time = 1000,
		.loop_time = 5000000,
		.up_down_delay = 3000,
		.idle_clocks = 15,
		.step_quot_min = 11,
		.step_quot_max = 13,
		.count_mode = CPR3_CPR_CTL_COUNT_MODE_ALL_AT_ONCE_MIN,
		.count_repeat = 25,
		.num_threads = ARRAY_SIZE(msm8996_cpu_threads),
		.threads = msm8996_cpu_threads,
	},
	.clock_throttle = 0x20,

	.init_voltage_step = 10000,
	.init_voltage_width = 6,
	.quot_offset_scale = 5,
	.ref_uV = { 605000, 745000, 745000, 905000, 1140000 },
	.ceiling_uV = { 670000, 670000, 745000, 905000, 1140000 },
	.floor_uV = {
		470000, 470000, 470000, 470000,
		470000, 470000, 470000, 470000,
	},
	.range_uV = { 80000, 80000, 80000, 80000, 80000 },
	.ro_scale = msm8996_cpu_ro_scale,

	.vreg_step = 5000,
	.apm_threshold_uV = 850000,
	.mem_acc_threshold_uV = 700000,
	.mem_acc_mask = GENMASK(4, 0),
	.mem_acc_low = BIT(4) | (2 << 2) | 2,
	.hw_recal = true,
	.voltage_offset_bits = msm8996pro_voltage_offset_bits,
	.voltage_offset_min_rev = 1,
	.voltage_offset_step = 10000,
	.voltage_offset_width = 4,
	.aging = {
		.sensor = {
			.sensor = 11,
			.bypass_mask = { GENMASK(7, 0) & ~BIT(3) },
			.gcnt_scale = 1500,
		},
		.ref_uV = 905000,
		.max_uV = 15000,
		.ro_scale = 3200,
		.diff_step = 2,
		.diff_width = 6,
		.oloop = true,
	},
	.ldo = {
		.max_headroom_uV = 470000,
		.min_uV = 545000,
		.max_uV = 890000,
	},
};

static const struct of_device_id cpr3_cpu_match_table[] = {
	{ .compatible = "qcom,msm8996-cpr3-cpu", .data = &msm8996_cpu_desc },
	{ .compatible = "qcom,msm8996pro-cpr3-cpu", .data = &msm8996pro_cpu_desc },
	{ }
};
MODULE_DEVICE_TABLE(of, cpr3_cpu_match_table);

static struct platform_driver cpr3_cpu_driver = {
	.probe = cpr3_cpu_probe,
	.shutdown = cpr3_cpu_shutdown,
	.driver = {
		.name = "qcom-cpr3-cpu",
		.of_match_table = cpr3_cpu_match_table,
		.pm = pm_sleep_ptr(&cpr3_cpu_pm_ops),
		.suppress_bind_attrs = true,
	},
};

static int __init cpr3_cpu_init(void)
{
	return platform_driver_register(&cpr3_cpu_driver);
}
module_init(cpr3_cpu_init);

MODULE_DESCRIPTION("MSM8996 CPU Core Power Reduction (CPR3) driver");
MODULE_LICENSE("GPL");
