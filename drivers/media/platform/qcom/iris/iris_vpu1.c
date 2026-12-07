// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2026 Robert Ijtsma <robertijtsma@gmail.com>
 */

#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/iopoll.h>
#include <linux/reset.h>
#include <linux/sizes.h>

#include "iris_core.h"
#include "iris_instance.h"
#include "iris_vpu_common.h"
#include "iris_vpu_register_defines.h"

#define CPU_BASE_OFFS_VPU1				0x000c0000
#define CPU_CS_BASE_OFFS_VPU1				(CPU_BASE_OFFS_VPU1 + 0x12000)
#define CPU_IC_BASE_OFFS_VPU1				(CPU_BASE_OFFS_VPU1 + 0x1f000)
#define WRAPPER_BASE_OFFS_VPU1				0x000e0000

#define CPU_CS_A2HSOFTINTCLR_VPU1			(CPU_CS_BASE_OFFS_VPU1 + 0x1c)
#define CPU_CS_VCICMD_VPU1				(CPU_CS_BASE_OFFS_VPU1 + 0x20)
#define CPU_CS_VCICMD_ARP_OFF				BIT(0)

#define CTRL_INIT_VPU1					(CPU_CS_BASE_OFFS_VPU1 + 0x48)
#define CTRL_STATUS_VPU1				(CPU_CS_BASE_OFFS_VPU1 + 0x4c)
#define CTRL_INIT_IDLE_MSG_BMSK				BIT(30)
#define CTRL_ERROR_STATUS__M				0xfe
#define CTRL_STATUS_PC_READY				BIT(8)

#define QTBL_INFO_VPU1					(CPU_CS_BASE_OFFS_VPU1 + 0x50)
#define QTBL_ENABLE					BIT(0)
#define QTBL_ADDR_VPU1					(CPU_CS_BASE_OFFS_VPU1 + 0x54)
#define SFR_ADDR_VPU1					(CPU_CS_BASE_OFFS_VPU1 + 0x5c)
#define MMAP_ADDR_VPU1					(CPU_CS_BASE_OFFS_VPU1 + 0x60)
#define UC_REGION_ADDR_VPU1				(CPU_CS_BASE_OFFS_VPU1 + 0x64)
#define UC_REGION_SIZE_VPU1				(CPU_CS_BASE_OFFS_VPU1 + 0x68)

#define CPU_IC_SOFTINT_VPU1				(CPU_IC_BASE_OFFS_VPU1 + 0x18)
#define CPU_IC_SOFTINT_H2A_BMSK_VPU1			BIT(15)

#define WRAPPER_INTR_STATUS_VPU1			(WRAPPER_BASE_OFFS_VPU1 + 0x0c)
#define WRAPPER_INTR_MASK_VPU1				(WRAPPER_BASE_OFFS_VPU1 + 0x10)
#define WRAPPER_INTR_MASK_A2HWD_BMSK_VPU1		BIT(4)

#define WRAPPER_VDEC_VENC_AHB_BRIDGE_SYNC_RESET_VPU1	(WRAPPER_BASE_OFFS_VPU1 + 0x64)

#define WRAPPER_CPU_CLOCK_CONFIG_VPU1			(WRAPPER_BASE_OFFS_VPU1 + 0x2000)
#define WRAPPER_CPU_AXI_HALT_VPU1			(WRAPPER_BASE_OFFS_VPU1 + 0x2008)
#define WRAPPER_CPU_AXI_HALT_HALT			BIT(16)
#define WRAPPER_CPU_AXI_HALT_STATUS_VPU1		(WRAPPER_BASE_OFFS_VPU1 + 0x200c)
#define WRAPPER_CPU_AXI_HALT_STATUS_IDLE		BIT(24)
#define WRAPPER_CPU_CGC_DIS_VPU1			(WRAPPER_BASE_OFFS_VPU1 + 0x2010)
#define WRAPPER_CPU_STATUS_VPU1				(WRAPPER_BASE_OFFS_VPU1 + 0x2014)
#define WRAPPER_CPU_STATUS_WFI				BIT(0)

static void iris_vpu1_set_preset_registers(struct iris_core *core)
{
	u32 val;

	val = readl(core->reg_base + WRAPPER_CPU_AXI_HALT_VPU1);
	val &= ~WRAPPER_CPU_AXI_HALT_HALT;
	writel(val, core->reg_base + WRAPPER_CPU_AXI_HALT_VPU1);

	writel(0x0, core->reg_base + WRAPPER_CPU_CGC_DIS_VPU1);
	writel(0x0, core->reg_base + WRAPPER_CPU_CLOCK_CONFIG_VPU1);
}

static void iris_vpu1_interrupt_init(struct iris_core *core)
{
	u32 mask_val;

	mask_val = readl(core->reg_base + WRAPPER_INTR_MASK_VPU1);
	mask_val &= ~(WRAPPER_INTR_MASK_A2HWD_BMSK_VPU1 |
		      WRAPPER_INTR_MASK_A2HCPU_BMSK);
	writel(mask_val, core->reg_base + WRAPPER_INTR_MASK_VPU1);
}

static void iris_vpu1_setup_ucregion_memory_map(struct iris_core *core)
{
	u32 queue_size, value;

	/* Iris hardware requires 4K queue alignment */
	queue_size = ALIGN(sizeof(struct iris_hfi_queue_table_header) +
			   (IFACEQ_QUEUE_SIZE * IFACEQ_NUMQ), SZ_4K);

	value = (u32)core->iface_q_table_daddr;
	writel(value, core->reg_base + UC_REGION_ADDR_VPU1);

	/* Iris hardware requires 1M UC region alignment */
	value = ALIGN(SFR_SIZE + queue_size, SZ_1M);
	writel(value, core->reg_base + UC_REGION_SIZE_VPU1);

	value = (u32)core->iface_q_table_daddr;
	writel(value, core->reg_base + QTBL_ADDR_VPU1);

	writel(QTBL_ENABLE, core->reg_base + QTBL_INFO_VPU1);
	writel(0x0, core->reg_base + MMAP_ADDR_VPU1);

	if (core->sfr_daddr) {
		value = (u32)core->sfr_daddr + core->iris_firmware_data->core_arch;
		writel(value, core->reg_base + SFR_ADDR_VPU1);
	}
}

static int iris_vpu1_boot_firmware(struct iris_core *core)
{
	u32 ctrl_status = 0, count = 0, max_tries = 1000;

	iris_vpu1_setup_ucregion_memory_map(core);

	writel(BIT(0), core->reg_base + CTRL_INIT_VPU1);

	while (!ctrl_status && count < max_tries) {
		ctrl_status = readl(core->reg_base + CTRL_STATUS_VPU1);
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

static void iris_vpu1_raise_interrupt(struct iris_core *core)
{
	writel(CPU_IC_SOFTINT_H2A_BMSK_VPU1, core->reg_base + CPU_IC_SOFTINT_VPU1);
}

static void iris_vpu1_clear_interrupt(struct iris_core *core)
{
	u32 wd_intr_mask = core->iris_platform_data->wd_intr_mask;
	u32 intr_status, mask;

	intr_status = readl(core->reg_base + WRAPPER_INTR_STATUS_VPU1);
	mask = WRAPPER_INTR_STATUS_A2H_BMSK | wd_intr_mask |
	       CTRL_INIT_IDLE_MSG_BMSK;

	if (intr_status & mask)
		core->intr_status |= intr_status;

	writel(CLEAR_XTENSA2HOST_INTR, core->reg_base + CPU_CS_A2HSOFTINTCLR_VPU1);
}

static int iris_vpu1_prepare_pc(struct iris_core *core)
{
	u32 wfi_status, idle_status, pc_ready;
	u32 ctrl_status, val = 0;
	int ret;

	ctrl_status = readl(core->reg_base + CTRL_STATUS_VPU1);
	pc_ready = ctrl_status & CTRL_STATUS_PC_READY;
	idle_status = ctrl_status & CTRL_INIT_IDLE_MSG_BMSK;
	if (pc_ready)
		return 0;

	wfi_status = readl(core->reg_base + WRAPPER_CPU_STATUS_VPU1);
	wfi_status &= WRAPPER_CPU_STATUS_WFI;
	if (!wfi_status || !idle_status)
		goto skip_power_off;

	ret = core->hfi_sys_ops->sys_pc_prep(core);
	if (ret)
		goto skip_power_off;

	ret = readl_poll_timeout(core->reg_base + CTRL_STATUS_VPU1, val,
				 val & CTRL_STATUS_PC_READY, 250, 2500);
	if (ret)
		goto skip_power_off;

	ret = readl_poll_timeout(core->reg_base + WRAPPER_CPU_STATUS_VPU1,
				 val, val & WRAPPER_CPU_STATUS_WFI, 250, 2500);
	if (ret)
		goto skip_power_off;

	return 0;

skip_power_off:
	ctrl_status = readl(core->reg_base + CTRL_STATUS_VPU1);
	wfi_status = readl(core->reg_base + WRAPPER_CPU_STATUS_VPU1);
	wfi_status &= WRAPPER_CPU_STATUS_WFI;
	dev_err(core->dev, "skip power collapse, wfi=%#x, idle=%#x, pcr=%#x, ctrl=%#x\n",
		wfi_status, idle_status, pc_ready, ctrl_status);

	return -EAGAIN;
}

static int iris_vpu1_set_hwmode(struct iris_core *core)
{
	writel(CORE_BRIDGE_SW_RESET | CORE_BRIDGE_HW_RESET_DISABLE,
	       core->reg_base + WRAPPER_VDEC_VENC_AHB_BRIDGE_SYNC_RESET_VPU1);
	writel(CORE_BRIDGE_HW_RESET_DISABLE,
	       core->reg_base + WRAPPER_VDEC_VENC_AHB_BRIDGE_SYNC_RESET_VPU1);
	writel(0x0,
	       core->reg_base + WRAPPER_VDEC_VENC_AHB_BRIDGE_SYNC_RESET_VPU1);

	return dev_pm_genpd_set_hwmode(core->pmdomain_tbl->pd_devs[IRIS_HW_POWER_DOMAIN], true);
}

static void iris_vpu1_disable_arp(struct iris_core *core)
{
	writel(CPU_CS_VCICMD_ARP_OFF, core->reg_base + CPU_CS_VCICMD_VPU1);
}

static int iris_vpu1_power_on_controller(struct iris_core *core)
{
	u32 rst_tbl_size = core->iris_platform_data->clk_rst_tbl_size;
	int ret;

	ret = iris_enable_power_domains(core, core->pmdomain_tbl->pd_devs[IRIS_CTRL_POWER_DOMAIN]);
	if (ret)
		return ret;

	ret = reset_control_bulk_assert(rst_tbl_size, core->resets);
	if (ret)
		goto err_disable_power;

	usleep_range(150, 200);

	ret = reset_control_bulk_deassert(rst_tbl_size, core->resets);
	if (ret)
		goto err_disable_power;

	ret = iris_prepare_enable_clock(core, IRIS_AXI1_CLK);
	if (ret)
		goto err_disable_power;

	ret = iris_prepare_enable_clock(core, IRIS_CTRL_CLK);
	if (ret)
		goto err_disable_axi1_clock;

	ret = iris_prepare_enable_clock(core, IRIS_AHB_CLK);
	if (ret)
		goto err_disable_ctrl_clock;

	return 0;

err_disable_ctrl_clock:
	iris_disable_unprepare_clock(core, IRIS_CTRL_CLK);
err_disable_axi1_clock:
	iris_disable_unprepare_clock(core, IRIS_AXI1_CLK);
err_disable_power:
	iris_disable_power_domains(core, core->pmdomain_tbl->pd_devs[IRIS_CTRL_POWER_DOMAIN]);

	return ret;
}

static int iris_vpu1_power_off_controller(struct iris_core *core)
{
	u32 val = 0;
	int ret;

	val = readl(core->reg_base + WRAPPER_CPU_AXI_HALT_VPU1);
	val |= WRAPPER_CPU_AXI_HALT_HALT;
	writel(val, core->reg_base + WRAPPER_CPU_AXI_HALT_VPU1);

	ret = readl_poll_timeout(core->reg_base + WRAPPER_CPU_AXI_HALT_STATUS_VPU1,
				 val, val & WRAPPER_CPU_AXI_HALT_STATUS_IDLE,
				 200, 2000);
	if (ret)
		dev_err(core->dev, "AXI bus port halt timeout\n");

	iris_disable_unprepare_clock(core, IRIS_AHB_CLK);
	iris_disable_unprepare_clock(core, IRIS_CTRL_CLK);
	iris_disable_unprepare_clock(core, IRIS_AXI1_CLK);
	iris_disable_power_domains(core, core->pmdomain_tbl->pd_devs[IRIS_CTRL_POWER_DOMAIN]);

	return 0;
}

static int iris_vpu1_power_on_hw(struct iris_core *core)
{
	int ret;

	ret = iris_enable_power_domains(core, core->pmdomain_tbl->pd_devs[IRIS_HW_POWER_DOMAIN]);
	if (ret)
		return ret;

	ret = iris_prepare_enable_clock(core, IRIS_AXI_CLK);
	if (ret)
		goto err_disable_power;

	ret = iris_prepare_enable_clock(core, IRIS_HW_CLK);
	if (ret)
		goto err_disable_axi_clock;

	return 0;

err_disable_axi_clock:
	iris_disable_unprepare_clock(core, IRIS_AXI_CLK);
err_disable_power:
	iris_disable_power_domains(core, core->pmdomain_tbl->pd_devs[IRIS_HW_POWER_DOMAIN]);

	return ret;
}

static void iris_vpu1_power_off_hw(struct iris_core *core)
{
	dev_pm_genpd_set_hwmode(core->pmdomain_tbl->pd_devs[IRIS_HW_POWER_DOMAIN], false);
	iris_disable_unprepare_clock(core, IRIS_HW_CLK);
	iris_disable_unprepare_clock(core, IRIS_AXI_CLK);
	iris_disable_power_domains(core, core->pmdomain_tbl->pd_devs[IRIS_HW_POWER_DOMAIN]);
}

const struct vpu_ops iris_vpu1_ops = {
	.power_off_hw = iris_vpu1_power_off_hw,
	.power_on_hw = iris_vpu1_power_on_hw,
	.power_off_controller = iris_vpu1_power_off_controller,
	.power_on_controller = iris_vpu1_power_on_controller,
	.calc_freq = iris_vpu2_calculate_frequency,
	.set_hwmode = iris_vpu1_set_hwmode,
	.set_preset_registers = iris_vpu1_set_preset_registers,
	.interrupt_init = iris_vpu1_interrupt_init,
	.disable_arp = iris_vpu1_disable_arp,
	.boot_firmware = iris_vpu1_boot_firmware,
	.raise_interrupt = iris_vpu1_raise_interrupt,
	.clear_interrupt = iris_vpu1_clear_interrupt,
	.prepare_pc = iris_vpu1_prepare_pc,
};
