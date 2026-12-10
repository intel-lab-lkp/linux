/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2026 Andes Technology Corporation.
 */
#ifndef __LINUX_SOC_ANDES_CACHE_H
#define __LINUX_SOC_ANDES_CACHE_H

#include <linux/cacheflush.h>
#include <linux/types.h>

/*
 * riscv_cbom_block_size value that marks a core that needs the CCTL cache
 * ops of the Andes LLC driver. It is not a real block size.
 */
#define ANDES_CBOM_CCTL_MARKER	1

static inline void andes_set_cctl_cmo_needed(void)
{
	riscv_cbom_block_size = ANDES_CBOM_CCTL_MARKER;
}

static inline bool andes_cctl_cmo_needed(void)
{
	return riscv_cbom_block_size == ANDES_CBOM_CCTL_MARKER;
}

#endif /* !__LINUX_SOC_ANDES_CACHE_H */
