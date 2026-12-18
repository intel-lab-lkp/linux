// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2013-2015, The Linux Foundation. All rights reserved.
 * Copyright (c) 2019, Linaro Limited
 */

#include <linux/bitfield.h>
#include <linux/bitops.h>
#include <linux/clk.h>
#include <linux/debugfs.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/nvmem-consumer.h>
#include <linux/of_device.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_opp.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/string.h>

#include "cpr-common.h"

int cpr_populate_ring_osc_idx(struct device *dev,
			      struct fuse_corner *fuse_corner,
			      const struct cpr_fuse *cpr_fuse,
			      int num_fuse_corners)
{
	struct fuse_corner *end = fuse_corner + num_fuse_corners;
	u32 data;
	int ret;

	for (; fuse_corner < end; fuse_corner++, cpr_fuse++) {
		ret = nvmem_cell_read_variable_le_u32(dev, cpr_fuse->ring_osc, &data);
		if (ret)
			return ret;
		fuse_corner->ring_osc_idx = data;
	}

	return 0;
}
EXPORT_SYMBOL_GPL(cpr_populate_ring_osc_idx);

static int cpr_read_fuse_uV(int init_v_width, int step_size_uV, int ref_uV,
			    int adj, const char *init_v_efuse,
			    struct device *dev)
{
	u32 bits = 0;
	int ret;

	ret = nvmem_cell_read_variable_le_u32(dev, init_v_efuse, &bits);
	if (ret)
		return ret;

	/* Apply open-loop fixed adjustments to fused values */
	return cpr_fused_uV(bits, init_v_width, step_size_uV, ref_uV) + adj;
}

const struct cpr_fuse *cpr_get_fuses(struct device *dev, int tid,
				     unsigned int num_fuse_corners)
{
	struct cpr_fuse *fuses;
	char cpr_name[11]; /* length of "cpr" + length of UINT_MAX (7) + \0 */
	unsigned int i;

	fuses = devm_kzalloc_objs(dev, *fuses, num_fuse_corners);
	if (!fuses)
		return ERR_PTR(-ENOMEM);

	/* Support legacy bindings */
	if (tid == UINT_MAX)
		snprintf(cpr_name, sizeof(cpr_name), "cpr");
	else
		snprintf(cpr_name, sizeof(cpr_name), "cpr%d", tid);

	for (i = 0; i < num_fuse_corners; i++) {
		char tbuf[50];

		snprintf(tbuf, sizeof(tbuf), "%s_ring_osc%d", cpr_name, i + 1);
		fuses[i].ring_osc = devm_kstrdup(dev, tbuf, GFP_KERNEL);
		if (!fuses[i].ring_osc)
			return ERR_PTR(-ENOMEM);

		snprintf(tbuf, sizeof(tbuf), "%s_init_voltage%d", cpr_name, i + 1);
		fuses[i].init_voltage = devm_kstrdup(dev, tbuf, GFP_KERNEL);
		if (!fuses[i].init_voltage)
			return ERR_PTR(-ENOMEM);

		snprintf(tbuf, sizeof(tbuf), "%s_quotient%d", cpr_name, i + 1);
		fuses[i].quotient = devm_kstrdup(dev, tbuf, GFP_KERNEL);
		if (!fuses[i].quotient)
			return ERR_PTR(-ENOMEM);

		snprintf(tbuf, sizeof(tbuf), "%s_quotient_offset%d", cpr_name, i + 1);
		fuses[i].quotient_offset = devm_kstrdup(dev, tbuf, GFP_KERNEL);
		if (!fuses[i].quotient_offset)
			return ERR_PTR(-ENOMEM);
	}

	return fuses;
}
EXPORT_SYMBOL_GPL(cpr_get_fuses);

int cpr_populate_fuse_common(struct device *dev,
			     struct fuse_corner_data *fdata,
			     const struct cpr_fuse *cpr_fuse,
			     struct fuse_corner *fuse_corner,
			     int step_volt, int init_v_width,
			     int init_v_step)
{
	int uV, ret;

	/* Populate uV */
	uV = cpr_read_fuse_uV(init_v_width, init_v_step,
			      fdata->ref_uV, fdata->volt_oloop_adjust,
			      cpr_fuse->init_voltage, dev);
	if (uV < 0)
		return uV;

	/*
	 * Update SoC voltages: platforms might choose a different
	 * regulators than the one used to characterize the algorithms
	 * (ie, init_voltage_step).
	 */
	fdata->min_uV = roundup(fdata->min_uV, step_volt);
	fdata->max_uV = roundup(fdata->max_uV, step_volt);

	fuse_corner->min_uV = fdata->min_uV;
	fuse_corner->max_uV = fdata->max_uV;
	fuse_corner->fused_uV = uV;
	uV = roundup(uV, step_volt);
	fuse_corner->uV = clamp(uV, fuse_corner->min_uV, fuse_corner->max_uV);

	/* Populate target quotient by scaling */
	if (cpr_fuse->quotient) {
		ret = nvmem_cell_read_variable_le_u32(dev, cpr_fuse->quotient,
						      &fuse_corner->quot);
		if (ret)
			return ret;

		fuse_corner->quot *= fdata->quot_scale;
		fuse_corner->quot += fdata->quot_offset;
		fuse_corner->quot += fdata->quot_adjust;
	}

	return 0;
}
EXPORT_SYMBOL_GPL(cpr_populate_fuse_common);

struct corner *cpr_find_initial_corner(struct device *dev, struct clk *cpu_clk,
				       struct corner *corners, int num_corners)
{
	unsigned long rate;
	struct corner *iter, *corner = NULL;
	const struct corner *end;
	unsigned int i = 0;

	if (!cpu_clk) {
		dev_err(dev, "cannot get rate from NULL clk\n");
		return ERR_PTR(-EINVAL);
	}

	end = &corners[num_corners - 1];
	rate = clk_get_rate(cpu_clk);

	/*
	 * Some bootloaders set a CPU clock frequency that is not defined
	 * in the OPP table. When running at an unlisted frequency,
	 * cpufreq_online() will change to the OPP which has the lowest
	 * frequency, at or above the unlisted frequency.
	 * Since cpufreq_online() always "rounds up" in the case of an
	 * unlisted frequency, this function always "rounds down" in case
	 * of an unlisted frequency. That way, when cpufreq_online()
	 * triggers the first ever call to cpr_set_performance_state(),
	 * it will correctly determine the direction as UP.
	 */
	for (iter = corners; iter <= end; iter++) {
		if (iter->freq > rate)
			break;
		i++;
		if (iter->freq == rate) {
			corner = iter;
			break;
		}
		if (iter->freq < rate)
			corner = iter;
	}

	if (!corner) {
		dev_err(dev, "boot up corner not found\n");
		return ERR_PTR(-EINVAL);
	}

	dev_dbg(dev, "boot up perf state: %u\n", i);

	return corner;
}
EXPORT_SYMBOL_GPL(cpr_find_initial_corner);

unsigned int cpr_get_fuse_corner(struct dev_pm_opp *opp, u32 tid)
{
	struct device_node *np;
	unsigned int fuse_corner = 0;

	np = dev_pm_opp_get_of_node(opp);
	if (of_property_read_u32_index(np, "qcom,opp-fuse-level", tid, &fuse_corner))
		pr_err("%s: missing 'qcom,opp-fuse-level[%u]' property\n",
		       __func__, tid);

	of_node_put(np);

	return fuse_corner;
}
EXPORT_SYMBOL_GPL(cpr_get_fuse_corner);

u64 cpr_get_opp_hz_for_req(struct dev_pm_opp *ref,
			   struct device *cpu_dev)
{
	struct device_node *ref_np __free(device_node) = NULL;
	struct device_node *desc_np __free(device_node) =
		dev_pm_opp_of_get_opp_desc_node(cpu_dev);
	bool filter;

	if (!desc_np)
		return 0;

	ref_np = dev_pm_opp_get_of_node(ref);
	if (!ref_np)
		return 0;

	filter = dev_pm_opp_get_opp_count(cpu_dev) > 0;

	for_each_available_child_of_node_scoped(desc_np, child_np) {
		struct device_node *child_req_np __free(device_node) =
			of_parse_phandle(child_np, "required-opps", 0);
		struct device_node *opp_np;
		struct dev_pm_opp *opp;
		u64 rate = 0;

		if (child_req_np != ref_np)
			continue;

		of_property_read_u64(child_np, "opp-hz", &rate);
		if (!filter)
			return rate;

		/*
		 * Speed bins may map different frequencies to the same level,
		 * or the same frequency to different levels: only the OPP the
		 * consumer kept for this part counts.
		 */
		opp = dev_pm_opp_find_freq_exact(cpu_dev, rate, true);
		if (IS_ERR(opp))
			continue;

		opp_np = dev_pm_opp_get_of_node(opp);
		dev_pm_opp_put(opp);
		of_node_put(opp_np);
		if (opp_np == child_np)
			return rate;
	}

	return 0;
}
EXPORT_SYMBOL_GPL(cpr_get_opp_hz_for_req);

int cpr_read_quot_offset(struct device *dev, const char *quot_offset,
			 const struct fuse_corner_data *fdata, u32 *offset)
{
	u32 val;
	int ret;

	ret = nvmem_cell_read_variable_le_u32(dev, quot_offset, &val);
	if (ret)
		return ret;

	if (fdata->quot_offset_lsb_bits) {
		char *msb_name;
		u32 msb;

		msb_name = kasprintf(GFP_KERNEL, "%s_msb", quot_offset);
		if (!msb_name)
			return -ENOMEM;

		ret = nvmem_cell_read_variable_le_u32(dev, msb_name, &msb);
		kfree(msb_name);
		if (ret)
			return ret;

		val |= msb << fdata->quot_offset_lsb_bits;
	}

	*offset = val * fdata->quot_offset_scale + fdata->quot_offset_adjust;

	return 0;
}
EXPORT_SYMBOL_GPL(cpr_read_quot_offset);

int cpr_calculate_scaling(struct device *dev,
			  const char *quot_offset,
			  const struct fuse_corner_data *fdata,
			  const struct corner *corner)
{
	u32 quot_diff = 0;
	u64 freq_diff;
	int scaling;
	const struct fuse_corner *fuse, *prev_fuse;
	int ret;

	fuse = corner->fuse_corner;
	prev_fuse = fuse - 1;

	if (quot_offset) {
		ret = cpr_read_quot_offset(dev, quot_offset, fdata, &quot_diff);
		if (ret)
			return ret;
	} else {
		quot_diff = fuse->quot - prev_fuse->quot;
	}

	freq_diff = fuse->max_freq - prev_fuse->max_freq;
	freq_diff = div_u64(freq_diff, 1000000); /* Convert to MHz */
	scaling = div64_u64(1000ULL * quot_diff, freq_diff);
	return min(scaling, fdata->max_quot_scale);
}
EXPORT_SYMBOL_GPL(cpr_calculate_scaling);

int cpr_interpolate(const struct corner *corner, int step_volt,
		    const struct fuse_corner_data *fdata)
{
	u64 f_high, f_low, f_diff;
	int uV_high, uV_low, uV;
	u64 temp, temp_limit;
	const struct fuse_corner *fuse, *prev_fuse;

	fuse = corner->fuse_corner;
	prev_fuse = fuse - 1;

	f_high = fuse->max_freq;
	f_low = prev_fuse->max_freq;
	uV_high = fuse->uV;
	uV_low = prev_fuse->uV;
	f_diff = fuse->max_freq - corner->freq;

	/*
	 * Don't interpolate in the wrong direction. This could happen
	 * if the adjusted fuse voltage overlaps with the previous fuse's
	 * adjusted voltage.
	 */
	if (f_high <= f_low || uV_high <= uV_low || f_high <= corner->freq)
		return corner->uV;

	temp = f_diff * (uV_high - uV_low);
	temp = div64_ul(temp, f_high - f_low);

	/*
	 * max_volt_scale has units of uV/MHz while freq values
	 * have units of Hz.  Divide by 1000000 to convert to.
	 */
	temp_limit = f_diff * fdata->max_volt_scale;
	do_div(temp_limit, 1000000);

	uV = uV_high - min(temp, temp_limit);
	return roundup(uV, step_volt);
}
EXPORT_SYMBOL_GPL(cpr_interpolate);

int cpr_check_vreg_constraints(struct device *dev, struct regulator *vreg,
			       struct fuse_corner *f)
{
	int ret;

	ret = regulator_is_supported_voltage(vreg, f->min_uV, f->min_uV);
	if (!ret) {
		dev_err(dev, "min uV: %d not supported by regulator\n",
			f->min_uV);
		return -EINVAL;
	}

	ret = regulator_is_supported_voltage(vreg, f->max_uV, f->max_uV);
	if (!ret) {
		dev_err(dev, "max uV: %d not supported by regulator\n",
			f->max_uV);
		return -EINVAL;
	}

	return 0;
}
EXPORT_SYMBOL_GPL(cpr_check_vreg_constraints);

void cpr_restrict_corner(struct corner *corner, int threshold, int hysteresis,
			 int step)
{
	if (threshold > corner->min_uV && threshold <= corner->max_uV) {
		if (corner->uV >= threshold) {
			corner->min_uV = max(corner->min_uV,
					     threshold - hysteresis);
			if (corner->min_uV > corner->uV)
				corner->uV = corner->min_uV;
		} else {
			corner->max_uV = threshold;
			corner->max_uV -= step;
		}
	}
}
EXPORT_SYMBOL_GPL(cpr_restrict_corner);

static void cpr3_write(struct cpr3_loop *loop, u32 offset, u32 value)
{
	writel(value, loop->base + offset);
}

static u32 cpr3_read(struct cpr3_loop *loop, u32 offset)
{
	return readl(loop->base + offset);
}

/**
 * cpr3_loop_init() - set a CPR3 controller up for a software closed loop
 * @loop:    loop state
 * @base:    controller registers
 * @desc:    loop parameters
 * @ro_used: mask of the ROs any corner may use
 *
 * Controllers capable of HW closed loop time the loop with their mid and
 * up/down timers and get their HW closed loop disabled.
 */
void cpr3_loop_init(struct cpr3_loop *loop, void __iomem *base,
		    const struct cpr3_loop_desc *desc, u32 ro_used)
{
	unsigned int t, i;
	u64 temp;
	u32 gcnt;

	loop->base = base;
	loop->desc = desc;

	/* GCNT == 0 means one reference clock cycle */
	temp = (u64)desc->clock_rate * desc->sensor_time;
	gcnt = DIV_ROUND_UP_ULL(temp, NSEC_PER_SEC) - 1;
	loop->gcnt = gcnt;
	for (i = 0; i < CPR3_RO_COUNT; i++)
		if (ro_used & BIT(i))
			cpr3_write(loop, CPR3_REG_GCNT(i), gcnt);

	temp = div_u64((u64)desc->clock_rate * desc->loop_time, NSEC_PER_SEC);
	if (desc->up_down_delay) {
		cpr3_write(loop, CPR3_REG_CPR_TIMER_MID_CONT, temp);
		temp = div_u64((u64)desc->clock_rate * desc->up_down_delay,
			       NSEC_PER_SEC);
		cpr3_write(loop, CPR3_REG_CPR_TIMER_UP_DN_CONT, temp);
	} else {
		cpr3_write(loop, CPR3_REG_CPR_TIMER_AUTO_CONT, temp);
	}

	cpr3_write(loop, CPR3_REG_CPR_CTL,
		   FIELD_PREP(CPR3_CPR_CTL_IDLE_CLOCKS, desc->idle_clocks) |
		   FIELD_PREP(CPR3_CPR_CTL_COUNT_MODE, desc->count_mode) |
		   FIELD_PREP(CPR3_CPR_CTL_COUNT_REPEAT, desc->count_repeat));

	cpr3_write(loop, CPR3_REG_CPR_STEP_QUOT,
		   FIELD_PREP(CPR3_CPR_STEP_QUOT_MIN, desc->step_quot_min) |
		   FIELD_PREP(CPR3_CPR_STEP_QUOT_MAX, desc->step_quot_max));

	for (t = 0; t < desc->num_threads; t++) {
		const struct cpr3_loop_thread_desc *tdesc = &desc->threads[t];

		for (i = tdesc->sensor_first; i <= tdesc->sensor_last; i++)
			cpr3_write(loop, CPR3_REG_SENSOR_OWNER(i), t);

		cpr3_write(loop, CPR3_REG_THRESH(t),
			   FIELD_PREP(CPR3_THRESH_CONS_DOWN, tdesc->consecutive_down) |
			   FIELD_PREP(CPR3_THRESH_CONS_UP, tdesc->consecutive_up) |
			   FIELD_PREP(CPR3_THRESH_DOWN_THRESH, tdesc->down_threshold) |
			   FIELD_PREP(CPR3_THRESH_UP_THRESH, tdesc->up_threshold));

		cpr3_write(loop, CPR3_REG_RO_MASK(t), CPR3_RO_MASK);
		loop->ro_mask[t] = CPR3_RO_MASK;
	}

	if (desc->up_down_delay)
		cpr3_write(loop, CPR3_REG_HW_CLOSED_LOOP,
			   CPR3_HW_CLOSED_LOOP_DISABLE);

	cpr3_write(loop, CPR3_REG_IRQ_EN, 0);
	cpr3_write(loop, CPR3_REG_IRQ_CLEAR, CPR3_IRQ_UP | CPR3_IRQ_DOWN);
}
EXPORT_SYMBOL_GPL(cpr3_loop_init);

void cpr3_loop_enable(struct cpr3_loop *loop, bool enable)
{
	u32 val = cpr3_read(loop, CPR3_REG_CPR_CTL);

	val &= ~CPR3_CPR_CTL_LOOP_EN;
	if (enable)
		val |= CPR3_CPR_CTL_LOOP_EN;
	cpr3_write(loop, CPR3_REG_CPR_CTL, val);
	loop->on = enable;
}
EXPORT_SYMBOL_GPL(cpr3_loop_enable);

/**
 * cpr3_loop_set_targets() - program the measurement targets of a thread
 * @loop:    loop state
 * @thread:  CPR thread
 * @ro_mask: ROs the thread does not measure
 * @quot:    target quotient of each RO
 */
void cpr3_loop_set_targets(struct cpr3_loop *loop, unsigned int thread,
			   u32 ro_mask, const u32 *quot)
{
	unsigned int i;

	for (i = 0; i < CPR3_RO_COUNT; i++) {
		if (!(ro_mask & BIT(i)) && quot[i] != loop->quot[thread][i])
			cpr3_write(loop, CPR3_REG_TARGET_QUOT(thread, i),
				   quot[i]);
		loop->quot[thread][i] = quot[i];
	}

	if (ro_mask != loop->ro_mask[thread])
		cpr3_write(loop, CPR3_REG_RO_MASK(thread), ro_mask);
	loop->ro_mask[thread] = ro_mask;
}
EXPORT_SYMBOL_GPL(cpr3_loop_set_targets);

/* Arm the step requests the rail can still follow */
void cpr3_loop_arm(struct cpr3_loop *loop, bool can_up, bool can_down)
{
	loop->irq_en = (can_up ? CPR3_IRQ_UP : 0) |
		       (can_down ? CPR3_IRQ_DOWN : 0);

	cpr3_write(loop, CPR3_REG_IRQ_CLEAR, CPR3_IRQ_UP | CPR3_IRQ_DOWN);
	cpr3_write(loop, CPR3_REG_IRQ_EN, loop->irq_en);
}
EXPORT_SYMBOL_GPL(cpr3_loop_arm);

#define CPR3_LOOP_TOGGLE_TIMEOUT_US	200

static void cpr3_loop_cont(struct cpr3_loop *loop, bool ack)
{
	cpr3_write(loop, CPR3_REG_IRQ_CLEAR, CPR3_IRQ_UP | CPR3_IRQ_DOWN);
	cpr3_write(loop, CPR3_REG_CONT_CMD,
		   ack ? CPR3_CONT_CMD_ACK : CPR3_CONT_CMD_NACK);
}

/**
 * cpr3_loop_request() - get the step requested by the controller
 * @loop: loop state
 *
 * Interrupts which cannot be acted upon are handled here: they arrive with
 * the loop stopped, while a thread is still measuring, or with no request
 * at all when HW and SW got out of sync.
 *
 * Return: the requested step, CPR3_LOOP_NONE when there is nothing to do;
 * the up request wins when both are set. A step has to be completed with
 * cpr3_loop_ack().
 */
enum cpr3_loop_request cpr3_loop_request(struct cpr3_loop *loop)
{
	unsigned int t;
	u32 status;

	if (!loop->on) {
		cpr3_loop_cont(loop, false);
		return CPR3_LOOP_NONE;
	}

	status = cpr3_read(loop, CPR3_REG_IRQ_STATUS);
	if (!(status & (CPR3_IRQ_UP | CPR3_IRQ_DOWN))) {
		cpr3_loop_enable(loop, false);
		readl_poll_timeout(loop->base + CPR3_REG_CPR_STATUS, status,
				   status & CPR3_CPR_STATUS_BUSY, 10,
				   CPR3_LOOP_TOGGLE_TIMEOUT_US);
		cpr3_write(loop, CPR3_REG_IRQ_CLEAR,
			   CPR3_IRQ_UP | CPR3_IRQ_DOWN);
		readl_poll_timeout(loop->base + CPR3_REG_IRQ_STATUS, status,
				   !(status & (CPR3_IRQ_UP | CPR3_IRQ_DOWN)),
				   10, CPR3_LOOP_TOGGLE_TIMEOUT_US);
		cpr3_loop_enable(loop, true);
		return CPR3_LOOP_NONE;
	}

	for (t = 0; t < loop->desc->num_threads; t++) {
		if (cpr3_read(loop, CPR3_REG_RESULT0(t)) & CPR3_RESULT0_BUSY) {
			cpr3_loop_cont(loop, false);
			return CPR3_LOOP_NONE;
		}
	}

	return status & CPR3_IRQ_UP ? CPR3_LOOP_UP : CPR3_LOOP_DOWN;
}
EXPORT_SYMBOL_GPL(cpr3_loop_request);

/**
 * cpr3_loop_ack() - complete a step request
 * @loop:     loop state
 * @up:       the request was an up one
 * @stepped:  the rail moved
 * @can_up:   the rail can still go up
 * @can_down: the rail can still go down
 *
 * A request in one direction makes the opposite one possible again.
 */
void cpr3_loop_ack(struct cpr3_loop *loop, bool up, bool stepped,
		   bool can_up, bool can_down)
{
	u32 irq_en = loop->irq_en | (up ? CPR3_IRQ_DOWN : CPR3_IRQ_UP);

	if (!can_up)
		irq_en &= ~CPR3_IRQ_UP;
	if (!can_down)
		irq_en &= ~CPR3_IRQ_DOWN;

	if (irq_en != loop->irq_en) {
		loop->irq_en = irq_en;
		cpr3_write(loop, CPR3_REG_IRQ_EN, irq_en);
	}

	cpr3_loop_cont(loop, stepped);
}
EXPORT_SYMBOL_GPL(cpr3_loop_ack);

#define CPR3_AGING_ITERATIONS		16
#define CPR3_AGING_FILTER		3
#define CPR3_AGING_TIMEOUT_US		5000

static int cpr3_loop_wait_idle(struct cpr3_loop *loop)
{
	u32 sts;

	return read_poll_timeout(readl, sts, !(sts & CPR3_CPR_STATUS_BUSY),
				 100, CPR3_AGING_TIMEOUT_US, true,
				 loop->base + CPR3_REG_CPR_STATUS);
}

static int cpr3_cmp_int(const void *a, const void *b)
{
	return *(const int *)a - *(const int *)b;
}

static unsigned int cpr3_loop_num_sensors(const struct cpr3_loop_desc *desc)
{
	unsigned int t, n = 0;

	for (t = 0; t < desc->num_threads; t++)
		n = max_t(unsigned int, n, desc->threads[t].sensor_last + 1);

	return n;
}

static unsigned int cpr3_loop_sensor_owner(const struct cpr3_loop_desc *desc,
					   unsigned int sensor)
{
	unsigned int t;

	for (t = 0; t < desc->num_threads; t++)
		if (sensor >= desc->threads[t].sensor_first &&
		    sensor <= desc->threads[t].sensor_last)
			return t;

	return 0;
}

/**
 * cpr3_loop_measure_aging() - measure the aging of the silicon
 * @loop:      loop state, with the loop stopped
 * @aging:     aging sensor parameters
 * @quot_diff: measured quotient difference of the aging sensor ROs
 *
 * The aging sensor compares a stressed RO with a reference one. Each
 * CONT_CMD NACK runs one measurement on thread 0 with only the aging sensor
 * left, and the extremes of the results are dropped before averaging them,
 * like the vendor driver does. The rail must be at the aging reference
 * voltage. The loop is left stopped, with its configuration restored.
 *
 * Return: 0 on success, -EAGAIN if the sensor is masked, -EBUSY if too few
 * measurements completed, or another negative error code
 */
int cpr3_loop_measure_aging(struct cpr3_loop *loop,
			    const struct cpr3_aging_desc *aging, int *quot_diff)
{
	const struct cpr3_loop_desc *desc = loop->desc;
	unsigned int bank = aging->sensor / 32, nbanks, i, count = 0;
	unsigned int sensors = cpr3_loop_num_sensors(desc);
	int results[CPR3_AGING_ITERATIONS];
	u32 gcnt, gcnt_restore[2], val;
	int sum = 0, ret;

	if (cpr3_read(loop, CPR3_REG_SENSOR_MASK_READ(bank)) &
	    BIT(aging->sensor % 32))
		return -EAGAIN;

	nbanks = DIV_ROUND_UP(sensors, 32);
	gcnt = loop->gcnt * aging->gcnt_scale / 1000;
	gcnt_restore[0] = cpr3_read(loop, CPR3_REG_GCNT(0));
	gcnt_restore[1] = cpr3_read(loop, CPR3_REG_GCNT(1));

	cpr3_write(loop, CPR3_REG_IRQ_EN,
		   CPR3_IRQ_UP | CPR3_IRQ_DOWN | CPR3_IRQ_MID);
	cpr3_write(loop, CPR3_REG_SENSOR_OWNER(aging->sensor), 0);
	cpr3_write(loop, CPR3_REG_GCNT(0), gcnt);
	cpr3_write(loop, CPR3_REG_GCNT(1), gcnt);
	cpr3_write(loop, CPR3_REG_RO_MASK(0), 0);

	for (i = 0; i < nbanks; i++) {
		u32 mask = GENMASK(min(31U, sensors - 1 - i * 32), 0);

		if (i == bank)
			mask &= ~BIT(aging->sensor % 32);
		cpr3_write(loop, CPR3_REG_SENSOR_MASK_WRITE(i), mask);
		cpr3_write(loop, CPR3_REG_SENSOR_BYPASS_WRITE(i),
			   i < CPR3_AGING_BANKS ? aging->bypass_mask[i] : 0);
	}

	if (desc->up_down_delay) {
		cpr3_write(loop, CPR3_REG_CPR_TIMER_MID_CONT, 0);
		cpr3_write(loop, CPR3_REG_CPR_TIMER_UP_DN_CONT, 0);
	} else {
		cpr3_write(loop, CPR3_REG_CPR_TIMER_AUTO_CONT, 0);
	}

	val = cpr3_read(loop, CPR3_REG_CPR_CTL);
	val &= ~(CPR3_CPR_CTL_COUNT_MODE | CPR3_CPR_CTL_COUNT_REPEAT);
	val |= FIELD_PREP(CPR3_CPR_CTL_COUNT_MODE,
			  CPR3_CPR_CTL_COUNT_MODE_ALL_AT_ONCE_MIN);
	cpr3_write(loop, CPR3_REG_CPR_CTL, val);
	cpr3_loop_enable(loop, true);

	ret = cpr3_loop_wait_idle(loop);
	if (ret)
		goto restore;

	val = cpr3_read(loop, CPR3_REG_CPR_CTL);
	val &= ~CPR3_CPR_CTL_COUNT_MODE;
	val |= FIELD_PREP(CPR3_CPR_CTL_COUNT_MODE,
			  CPR3_CPR_CTL_COUNT_MODE_ALL_AT_ONCE_AGE);
	cpr3_write(loop, CPR3_REG_CPR_CTL, val);

	for (i = 0; i < CPR3_AGING_ITERATIONS; i++) {
		u32 res, qmin, qmax;

		cpr3_write(loop, CPR3_REG_CONT_CMD, CPR3_CONT_CMD_NACK);
		ret = cpr3_loop_wait_idle(loop);
		if (ret)
			goto restore;

		if (!(cpr3_read(loop, CPR3_REG_CPR_STATUS) &
		      CPR3_CPR_STATUS_PAGE_IS_AGE))
			continue;

		/* Scale the quotients to the gate count of the fused value */
		res = cpr3_read(loop, CPR3_REG_RESULT1(0));
		qmin = FIELD_GET(CPR3_RESULT1_QUOT_MIN, res) *
		       (loop->gcnt + 1) / (gcnt + 1);
		qmax = FIELD_GET(CPR3_RESULT1_QUOT_MAX, res) *
		       (loop->gcnt + 1) / (gcnt + 1);

		if (FIELD_GET(CPR3_RESULT1_RO_MAX, res) == 1)
			results[count++] = qmax - qmin;
		else
			results[count++] = qmin - qmax;
	}

	if (count <= 2 * CPR3_AGING_FILTER) {
		ret = -EBUSY;
		goto restore;
	}

	sort(results, count, sizeof(*results), cpr3_cmp_int, NULL);
	for (i = CPR3_AGING_FILTER; i < count - CPR3_AGING_FILTER; i++)
		sum += results[i];
	*quot_diff = sum / (int)(count - 2 * CPR3_AGING_FILTER);

restore:
	cpr3_loop_enable(loop, false);
	cpr3_write(loop, CPR3_REG_IRQ_EN, loop->irq_en);
	cpr3_write(loop, CPR3_REG_RO_MASK(0), loop->ro_mask[0]);
	cpr3_write(loop, CPR3_REG_GCNT(0), gcnt_restore[0]);
	cpr3_write(loop, CPR3_REG_GCNT(1), gcnt_restore[1]);

	val = div_u64((u64)desc->clock_rate * desc->loop_time, NSEC_PER_SEC);
	if (desc->up_down_delay) {
		cpr3_write(loop, CPR3_REG_CPR_TIMER_MID_CONT, val);
		cpr3_write(loop, CPR3_REG_CPR_TIMER_UP_DN_CONT,
			   div_u64((u64)desc->clock_rate * desc->up_down_delay,
				   NSEC_PER_SEC));
	} else {
		cpr3_write(loop, CPR3_REG_CPR_TIMER_AUTO_CONT, val);
	}

	for (i = 0; i < nbanks; i++) {
		cpr3_write(loop, CPR3_REG_SENSOR_MASK_WRITE(i), 0);
		cpr3_write(loop, CPR3_REG_SENSOR_BYPASS_WRITE(i), 0);
	}

	val = cpr3_read(loop, CPR3_REG_CPR_CTL);
	val &= ~(CPR3_CPR_CTL_COUNT_MODE | CPR3_CPR_CTL_COUNT_REPEAT);
	val |= FIELD_PREP(CPR3_CPR_CTL_COUNT_MODE, desc->count_mode) |
	       FIELD_PREP(CPR3_CPR_CTL_COUNT_REPEAT, desc->count_repeat);
	cpr3_write(loop, CPR3_REG_CPR_CTL, val);

	cpr3_write(loop, CPR3_REG_SENSOR_OWNER(aging->sensor),
		   cpr3_loop_sensor_owner(desc, aging->sensor));
	cpr3_write(loop, CPR3_REG_IRQ_CLEAR,
		   CPR3_IRQ_UP | CPR3_IRQ_DOWN | CPR3_IRQ_MID);

	return ret;
}
EXPORT_SYMBOL_GPL(cpr3_loop_measure_aging);

MODULE_DESCRIPTION("Core Power Reduction (CPR) common");
MODULE_LICENSE("GPL");
