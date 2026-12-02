/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_EXTMEM_H
#define _LINUX_EXTMEM_H

#include <linux/types.h>

#ifdef CONFIG_EXTMEM
void extmem_init(void);
void extmem_unmap_regions(void);
#else
static inline void extmem_init(void) { }
static inline void extmem_unmap_regions(void) { }
#endif

#if defined(CONFIG_EXTMEM) && defined(CONFIG_KEXEC_HANDOVER)
bool extmem_kho_early_active(void);
#else
static inline bool extmem_kho_early_active(void) { return false; }
#endif

#endif /* _LINUX_EXTMEM_H */
