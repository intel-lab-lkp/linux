/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2026 MediaTek Inc.
 *
 * MediaTek MMDVFS Microprocessor Abstraction Layer - Private Header
 */

#ifndef __MMDVFS_UP_PRIV_H__
#define __MMDVFS_UP_PRIV_H__

#include <linux/types.h>

/* Forward declarations */
struct mmdvfs_device;

/* UP (microprocessor) types */
enum mmdvfs_up_type {
	MMDVFS_UP_VCP = 0,	/* Video Co-Processor (VCP RV55 with MMUP RV33 support) */
	MMDVFS_UP_MAX,
};

/**
 * struct mmdvfs_up_ops - Micrsoprocessor abstraction operations
 * @init: Initialize microprocessor communication
 * @deinit: Deinitialize microprocessor communication
 * @send_ipi: Send IPI message to microprocessor
 * @enable: Enable/disable microprocessor power
 * @get_base: Get microprocessor base address by mem_id (MMDVFS_VCP_MEM_ID or MMDVFS_MMUP_MEM_ID)
 * @get_sram: Get SRAM virtual address
 * @get_cb_ready: Get callback ready status (VCP/MMUP ready)
 *
 * This structure defines the operations that each UP implementation must provide.
 * Different microprocessor types (VCP, ADSP, SCP) implement these operations differently.
 */
struct mmdvfs_up_ops {
	int (*init)(struct mmdvfs_device *mmdvfs);
	void (*deinit)(struct mmdvfs_device *mmdvfs);
	int (*send_ipi)(struct mmdvfs_device *mmdvfs, void *data, u32 len, const bool vcp);

	/* Hardware-specific microprocessor operations */
	int (*enable)(struct mmdvfs_device *mmdvfs, bool enable, u8 idx);
	void *(*get_base)(struct mmdvfs_device *mmdvfs, u32 mem_id, phys_addr_t *pa);
	void __iomem *(*get_sram)(struct mmdvfs_device *mmdvfs);
	bool (*get_cb_ready)(struct mmdvfs_device *mmdvfs);
};

/* UP instance structure for multiple UP support */
struct mmdvfs_up_instance {
	enum mmdvfs_up_type type;
	const struct mmdvfs_up_ops *ops;
	void *priv_data;
};

/* UP implementation declarations */
extern const struct mmdvfs_up_ops mmdvfs_vcp_ops;   /* VCP (Video Co-Processor) with MMUP support */

#endif /* __MMDVFS_UP_PRIV_H__ */
