// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/bits.h>
#include <linux/iopoll.h>
#include <linux/pm_domain.h>
#include <linux/reset.h>

#include "iris_core.h"
#include "iris_instance.h"
#include "iris_utils.h"
#include "iris_vpu_common.h"

#define CPU_CS_BASE_AR50			0xd2000
#define CPU_CS_A2HSOFTINTCLR_AR50		(CPU_CS_BASE_AR50 + 0x1c)
#define CTRL_INIT_AR50				(CPU_CS_BASE_AR50 + 0x48)
#define CTRL_STATUS_AR50			(CPU_CS_BASE_AR50 + 0x4c)
#define QTBL_INFO_AR50				(CPU_CS_BASE_AR50 + 0x50)
#define QTBL_ADDR_AR50				(CPU_CS_BASE_AR50 + 0x54)
#define SFR_ADDR_AR50				(CPU_CS_BASE_AR50 + 0x5c)
#define UC_REGION_ADDR_AR50			(CPU_CS_BASE_AR50 + 0x64)
#define UC_REGION_SIZE_AR50			(CPU_CS_BASE_AR50 + 0x68)

#define CTRL_INIT_IDLE_MSG_BMSK			BIT(30)
#define CTRL_ERROR_STATUS__M			0xfe
#define CTRL_STATUS_PC_READY			BIT(8)
#define QTBL_ENABLE				BIT(0)

#define CPU_IC_SOFTINT_AR50			0xdf018
#define CPU_IC_SOFTINT_H2A_AR50			BIT(15)

#define WRAPPER_INTR_STATUS_AR50		0xe000c
#define WRAPPER_INTR_STATUS_A2H_BMSK		BIT(2)
#define WRAPPER_INTR_MASK_AR50			0xe0010
#define WRAPPER_INTR_MASK_A2HCPU_BMSK		BIT(2)
#define WRAPPER_INTR_MASK_A2HWD_BMSK		BIT(4)
#define WRAPPER_INTR_CLEAR_AR50			0xe0014

#define WRAPPER_CPA_START_ADDR_AR50		0xe1020
#define WRAPPER_CPA_END_ADDR_AR50		0xe1024
#define WRAPPER_FW_START_ADDR_AR50		0xe1028
#define WRAPPER_FW_END_ADDR_AR50		0xe102c
#define WRAPPER_NONPIX_START_ADDR_AR50		0xe1030
#define WRAPPER_NONPIX_END_ADDR_AR50		0xe1034
#define WRAPPER_CPU_CLOCK_CONFIG_AR50		0xe2000
#define WRAPPER_CPU_CGC_DIS_AR50		0xe2010
#define WRAPPER_A9SS_SW_RESET_AR50		0xe3000
#define WRAPPER_A9SS_SW_RESET_BIT		BIT(4)

#define WRAPPER_CPU_AXI_HALT_AR50		0xe2008
#define WRAPPER_CPU_AXI_HALT			BIT(16)
#define WRAPPER_CPU_AXI_HALT_STATUS_AR50	0xe200c
#define WRAPPER_CPU_AXI_HALT_STATUS_IDLE	BIT(24)
#define WRAPPER_CPU_STATUS_AR50			0xe2014
#define WRAPPER_CPU_STATUS_WFI			BIT(0)

static void iris_vpu_ar50_setup_ucregion(struct iris_core *core)
{
	u32 queue_size, uc_size;

	queue_size = ALIGN(sizeof(struct iris_hfi_queue_table_header) +
			   (IFACEQ_QUEUE_SIZE * IFACEQ_NUMQ), SZ_4K);
	uc_size = ALIGN(SFR_SIZE + queue_size, SZ_1M);

	writel((u32)core->iface_q_table_daddr, core->reg_base + UC_REGION_ADDR_AR50);
	writel(uc_size, core->reg_base + UC_REGION_SIZE_AR50);
	writel((u32)core->iface_q_table_daddr, core->reg_base + QTBL_ADDR_AR50);
	writel(QTBL_ENABLE, core->reg_base + QTBL_INFO_AR50);

	if (core->sfr_daddr)
		writel((u32)core->sfr_daddr, core->reg_base + SFR_ADDR_AR50);
}

static int iris_vpu_ar50_start_cpu(struct iris_core *core)
{
	u32 ctrl_status = 0, count = 0, max_tries = 1000;

	writel(BIT(0), core->reg_base + CTRL_INIT_AR50);

	while (!ctrl_status && count < max_tries) {
		ctrl_status = readl(core->reg_base + CTRL_STATUS_AR50);
		if ((ctrl_status & CTRL_ERROR_STATUS__M) == 0x4) {
			dev_err(core->dev, "invalid setting for uc_region\n");
			return -EINVAL;
		}

		usleep_range(50, 100);
		count++;
	}

	if (count >= max_tries) {
		dev_err(core->dev, "error booting up iris firmware\n");
		return -ETIME;
	}

	return 0;
}

static int iris_vpu_ar50_boot_firmware(struct iris_core *core)
{
	iris_vpu_ar50_setup_ucregion(core);

	return iris_vpu_ar50_start_cpu(core);
}

static void iris_vpu_ar50_raise_interrupt(struct iris_core *core)
{
	writel(CPU_IC_SOFTINT_H2A_AR50, core->reg_base + CPU_IC_SOFTINT_AR50);
}

static void iris_vpu_ar50_clear_interrupt(struct iris_core *core)
{
	u32 wd_intr_mask = core->iris_platform_data->wd_intr_mask;
	u32 intr_status, mask;

	intr_status = readl(core->reg_base + WRAPPER_INTR_STATUS_AR50);
	mask = WRAPPER_INTR_STATUS_A2H_BMSK | wd_intr_mask | CTRL_INIT_IDLE_MSG_BMSK;

	if (intr_status & mask)
		core->intr_status |= intr_status;

	writel(BIT(0), core->reg_base + CPU_CS_A2HSOFTINTCLR_AR50);
	writel(intr_status, core->reg_base + WRAPPER_INTR_CLEAR_AR50);
}

static int iris_vpu_ar50_prepare_pc(struct iris_core *core)
{
	u32 ctrl_status, wfi_status, val;
	int ret;

	ctrl_status = readl(core->reg_base + CTRL_STATUS_AR50);
	if (ctrl_status & CTRL_STATUS_PC_READY)
		return 0;

	wfi_status = readl(core->reg_base + WRAPPER_CPU_STATUS_AR50) & WRAPPER_CPU_STATUS_WFI;
	if (!wfi_status || !(ctrl_status & CTRL_INIT_IDLE_MSG_BMSK))
		goto skip_power_off;

	ret = core->hfi_sys_ops->sys_pc_prep(core);
	if (ret)
		goto skip_power_off;

	ret = readl_poll_timeout(core->reg_base + CTRL_STATUS_AR50, val,
				 val & CTRL_STATUS_PC_READY, 250, 2500);
	if (ret)
		goto skip_power_off;

	ret = readl_poll_timeout(core->reg_base + WRAPPER_CPU_STATUS_AR50, val,
				 val & WRAPPER_CPU_STATUS_WFI, 250, 2500);
	if (ret)
		goto skip_power_off;

	return 0;

skip_power_off:
	dev_err(core->dev, "skip power collapse, wfi=%#x, ctrl=%#x\n",
		readl(core->reg_base + WRAPPER_CPU_STATUS_AR50),
		readl(core->reg_base + CTRL_STATUS_AR50));

	return -EAGAIN;
}

static void iris_vpu_ar50_interrupt_init(struct iris_core *core)
{
	u32 mask_val;

	mask_val = readl(core->reg_base + WRAPPER_INTR_MASK_AR50);
	mask_val &= ~(WRAPPER_INTR_MASK_A2HWD_BMSK | WRAPPER_INTR_MASK_A2HCPU_BMSK);
	writel(mask_val, core->reg_base + WRAPPER_INTR_MASK_AR50);
}

static void iris_vpu_ar50_set_preset_registers(struct iris_core *core)
{
}

static int iris_vpu_ar50_power_on_controller(struct iris_core *core)
{
	u32 rst_tbl_size = core->iris_platform_data->clk_rst_tbl_size;
	int ret;

	ret = iris_enable_power_domain_and_clocks(core, core->ctrl);
	if (ret)
		return ret;

	ret = reset_control_bulk_reset(rst_tbl_size, core->resets);
	if (ret)
		iris_disable_power_domain_and_clocks(core, core->ctrl);

	return ret;
}

static int iris_vpu_ar50_power_off_controller(struct iris_core *core)
{
	u32 val;
	int ret;

	writel(readl(core->reg_base + WRAPPER_CPU_AXI_HALT_AR50) | WRAPPER_CPU_AXI_HALT,
	       core->reg_base + WRAPPER_CPU_AXI_HALT_AR50);

	ret = readl_poll_timeout(core->reg_base + WRAPPER_CPU_AXI_HALT_STATUS_AR50, val,
				 val & WRAPPER_CPU_AXI_HALT_STATUS_IDLE, 200, 2000);
	if (ret)
		dev_err(core->dev, "AXI bus port halt timeout\n");

	iris_disable_power_domain_and_clocks(core, core->ctrl);

	return 0;
}

static void iris_vpu_ar50_power_off_vcodec(struct iris_core *core, int core_id)
{
	iris_genpd_set_hwmode(&core->vcodec[core_id], false);
	iris_disable_power_domain_and_clocks(core, &core->vcodec[core_id]);
}

static int iris_vpu_ar50_power_on_hw(struct iris_core *core)
{
	u32 num_cores = max(core->iris_platform_data->num_cores, 1);
	int i, ret;

	for (i = 0; i < num_cores; i++) {
		ret = iris_enable_power_domain_and_clocks(core, &core->vcodec[i]);
		if (ret)
			goto error;
	}

	return 0;

error:
	while (--i >= 0)
		iris_vpu_ar50_power_off_vcodec(core, i);

	return ret;
}

static void iris_vpu_ar50_power_off_hw(struct iris_core *core)
{
	u32 num_cores = max(core->iris_platform_data->num_cores, 1);
	int i;

	for (i = 0; i < num_cores; i++)
		iris_vpu_ar50_power_off_vcodec(core, i);
}

static int iris_vpu_ar50_set_hwmode(struct iris_core *core)
{
	u32 num_cores = max(core->iris_platform_data->num_cores, 1);
	int i, ret;

	for (i = 0; i < num_cores; i++) {
		ret = iris_genpd_set_hwmode(&core->vcodec[i], true);
		if (ret)
			goto error;
	}

	return 0;

error:
	while (--i >= 0)
		iris_genpd_set_hwmode(&core->vcodec[i], false);

	return ret;
}

static void iris_vpu_ar50_start_cpu_no_tz(struct iris_core *core, size_t fw_size)
{
	writel(0, core->reg_base + WRAPPER_FW_START_ADDR_AR50);
	writel(fw_size, core->reg_base + WRAPPER_FW_END_ADDR_AR50);
	writel(0, core->reg_base + WRAPPER_CPA_START_ADDR_AR50);
	writel(fw_size, core->reg_base + WRAPPER_CPA_END_ADDR_AR50);
	writel(fw_size, core->reg_base + WRAPPER_NONPIX_START_ADDR_AR50);
	writel(fw_size, core->reg_base + WRAPPER_NONPIX_END_ADDR_AR50);

	writel(0, core->reg_base + WRAPPER_CPU_CGC_DIS_AR50);
	writel(0, core->reg_base + WRAPPER_CPU_CLOCK_CONFIG_AR50);

	writel(0, core->reg_base + WRAPPER_A9SS_SW_RESET_AR50);
}

static void iris_vpu_ar50_stop_cpu_no_tz(struct iris_core *core)
{
	writel(readl(core->reg_base + WRAPPER_A9SS_SW_RESET_AR50) | WRAPPER_A9SS_SW_RESET_BIT,
	       core->reg_base + WRAPPER_A9SS_SW_RESET_AR50);
}

static int iris_vpu_ar50_check_core_load(struct iris_inst *inst, bool mbpf)
{
	const struct iris_platform_data *platform_data = inst->core->iris_platform_data;
	u32 max_load = mbpf ? platform_data->max_core_mbpf : platform_data->max_core_mbps;
	u32 num_cores = clamp(platform_data->num_cores, 1, IRIS_VCODEC1);
	u32 load[IRIS_VCODEC1] = { }, sessions[IRIS_VCODEC1] = { };
	u32 new_load, id, best = 0;
	struct iris_inst *instance;

	list_for_each_entry(instance, &inst->core->instances, list) {
		if (!instance->core_id || instance->core_id > num_cores)
			continue;

		load[instance->core_id - 1] += mbpf ? iris_get_mbpf(instance) :
						      iris_get_mbps(instance);
		sessions[instance->core_id - 1]++;
	}

	if (inst->core_id)
		return load[inst->core_id - 1] <= max_load ? 0 : -ENOMEM;

	new_load = mbpf ? iris_get_mbpf(inst) : iris_get_mbps(inst);

	for (id = 1; id <= num_cores; id++) {
		if (load[id - 1] + new_load > max_load ||
		    sessions[id - 1] >= platform_data->max_session_count)
			continue;

		if (!best || load[id - 1] < load[best - 1])
			best = id;
	}

	if (!best)
		return -ENOMEM;

	inst->core_id = best;

	return 0;
}

static u64 iris_vpu_ar50_get_required_freq(struct iris_inst *inst)
{
	u64 freq[IRIS_VCODEC1] = { };
	struct iris_inst *instance;

	list_for_each_entry(instance, &inst->core->instances, list) {
		if (!instance->max_input_data_size || !instance->core_id)
			continue;

		freq[instance->core_id - 1] += instance->power.min_freq;
	}

	return max(freq[0], freq[1]);
}

const struct vpu_ops iris_vpu_ar50_ops = {
	.power_off_hw = iris_vpu_ar50_power_off_hw,
	.power_on_hw = iris_vpu_ar50_power_on_hw,
	.power_off_controller = iris_vpu_ar50_power_off_controller,
	.power_on_controller = iris_vpu_ar50_power_on_controller,
	.calc_freq = iris_vpu2_calculate_frequency,
	.set_hwmode = iris_vpu_ar50_set_hwmode,
	.set_preset_registers = iris_vpu_ar50_set_preset_registers,
	.interrupt_init = iris_vpu_ar50_interrupt_init,
	.boot_firmware = iris_vpu_ar50_boot_firmware,
	.raise_interrupt = iris_vpu_ar50_raise_interrupt,
	.clear_interrupt = iris_vpu_ar50_clear_interrupt,
	.prepare_pc = iris_vpu_ar50_prepare_pc,
	.start_cpu_no_tz = iris_vpu_ar50_start_cpu_no_tz,
	.stop_cpu_no_tz = iris_vpu_ar50_stop_cpu_no_tz,
	.check_core_load = iris_vpu_ar50_check_core_load,
	.get_required_freq = iris_vpu_ar50_get_required_freq,
};
