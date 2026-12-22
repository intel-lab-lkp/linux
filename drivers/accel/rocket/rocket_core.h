/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright 2024-2025 Tomeu Vizoso <tomeu@tomeuvizoso.net> */

#ifndef __ROCKET_CORE_H__
#define __ROCKET_CORE_H__

#include <drm/gpu_scheduler.h>
#include <linux/clk.h>
#include <linux/io.h>
#include <linux/mutex_types.h>
#include <linux/reset.h>

#include "rocket_registers.h"

struct rocket_vm;

/**
 * struct rocket_soc_data - per-SoC configuration data
 * @num_cores: Number of NPU cores in this SoC.
 * @dma_bits: Physical address width reachable by the NPU's AXI master.
 * @pc_data_amount_scale: Number of 64-bit register commands per PC_DATA_AMOUNT
 *                       unit: 2 on RK3588/RK3576, 1 on RK3568.
 * @npu_clk_hz: Compute clock rate to program when the core is powered on,
 *              or 0 to leave the clock to the device tree (assigned-clocks).
 *              Needed on RK3568, where the PVTPLL is SCMI/TF-A managed and
 *              must only be touched while PD_NPU is powered on.
 */
struct rocket_soc_data {
	unsigned int num_cores;
	unsigned int dma_bits;
	unsigned int pc_data_amount_scale;
	unsigned int npu_clk_hz;
};

#define rocket_pc_readl(core, reg) \
	readl((core)->pc_iomem + (REG_PC_##reg))
#define rocket_pc_writel(core, reg, value) \
	writel(value, (core)->pc_iomem + (REG_PC_##reg))

#define rocket_cna_readl(core, reg) \
	readl((core)->cna_iomem + (REG_CNA_##reg) - REG_CNA_S_STATUS)
#define rocket_cna_writel(core, reg, value) \
	writel(value, (core)->cna_iomem + (REG_CNA_##reg) - REG_CNA_S_STATUS)

#define rocket_core_readl(core, reg) \
	readl((core)->core_iomem + (REG_CORE_##reg) - REG_CORE_S_STATUS)
#define rocket_core_writel(core, reg, value) \
	writel(value, (core)->core_iomem + (REG_CORE_##reg) - REG_CORE_S_STATUS)

enum rocket_clk {
	ROCKET_CLK_ACLK,
	ROCKET_CLK_HCLK,
	ROCKET_CLK_NPU,
	ROCKET_CLK_PCLK,
	ROCKET_CLK_MAX,
};

struct rocket_core {
	struct device *dev;
	struct rocket_device *rdev;
	/*
	 * Hardware number of the core: its position among the core nodes in
	 * the devicetree.
	 */
	unsigned int index;
	const struct rocket_soc_data *soc_data;

	int irq;
	void __iomem *pc_iomem;
	void __iomem *cna_iomem;
	void __iomem *core_iomem;
	struct clk_bulk_data clks[ROCKET_CLK_MAX];
	struct reset_control_bulk_data resets[2];

	struct iommu_group *iommu_group;
	/*
	 * VM whose IOMMU domain is currently attached to this core.  A
	 * reference on the VM is held for as long as its domain is attached,
	 * so the domain cannot be freed under us when a client closes its fd.
	 */
	struct rocket_vm *attached_vm;

	struct mutex job_lock;
	struct rocket_job *in_flight_job;

	/* Serializes accesses to @attached_vm. */
	struct mutex vm_lock;

	spinlock_t fence_lock;

	struct {
		struct workqueue_struct *wq;
		struct work_struct work;
		atomic_t pending;
	} reset;

	struct drm_gpu_scheduler sched;
	u64 fence_context;
	u64 emit_seqno;
};

int rocket_core_init(struct rocket_core *core);
void rocket_core_fini(struct rocket_core *core);
void rocket_core_reset(struct rocket_core *core);
void rocket_core_detach_vm(struct rocket_core *core);

#endif
