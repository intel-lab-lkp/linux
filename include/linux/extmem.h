/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_EXTMEM_H
#define _LINUX_EXTMEM_H

#ifdef CONFIG_EXTMEM
void extmem_init(void);
void extmem_unmap_regions(void);
#else
static inline void extmem_init(void) { }
static inline void extmem_unmap_regions(void) { }
#endif

#endif /* _LINUX_EXTMEM_H */
