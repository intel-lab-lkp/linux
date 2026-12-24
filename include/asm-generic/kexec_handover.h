/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __ASM_GENERIC_KEXEC_HANDOVER_H
#define __ASM_GENERIC_KEXEC_HANDOVER_H

#include <linux/sizes.h>
#include <linux/types.h>

#include <asm/page.h>

struct kho_bootmem {
	phys_addr_t addr;
	phys_addr_t size;
};

/* The bootmem array must fit in one early_memremap() slot. */
#define KHO_BOOTMEM_MAX_BYTES SZ_256K

static inline bool kho_bootmem_valid(u64 addr, u64 len)
{
	return addr && len && addr + len - 1 >= addr &&
	       !(addr % __alignof__(struct kho_bootmem)) &&
	       !(len % sizeof(struct kho_bootmem)) &&
	       len <= KHO_BOOTMEM_MAX_BYTES - (addr & (PAGE_SIZE - 1));
}

#endif /* __ASM_GENERIC_KEXEC_HANDOVER_H */
