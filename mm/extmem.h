/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MM_EXTMEM_INTERNAL_H
#define __MM_EXTMEM_INTERNAL_H

#include <linux/errno.h>
#include <linux/init.h>
#include <linux/types.h>

#define EXTMEM_MAX_REGIONS	64

struct extmem_region {
	phys_addr_t base;
	phys_addr_t size;
	phys_addr_t align;
	int nid;
};

extern struct extmem_region extmem_regions[EXTMEM_MAX_REGIONS] __initdata;
extern unsigned int extmem_nr_regions __initdata;

int extmem_commit_regions(unsigned int nr, const char *verb);

#ifdef CONFIG_KEXEC_HANDOVER
int extmem_kho_revive(void);
#else
static inline int extmem_kho_revive(void) { return -EOPNOTSUPP; }
#endif

#endif /* __MM_EXTMEM_INTERNAL_H */
