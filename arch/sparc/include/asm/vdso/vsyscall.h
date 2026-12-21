/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_SPARC_VDSO_VSYSCALL_H
#define _ASM_SPARC_VDSO_VSYSCALL_H

#include <vdso/datapage.h>
#include <asm/cacheflush.h>

/* The user mapping may alias the kernel one in the VIPT D-cache. */
static __always_inline
void __arch_sync_vdso_time_data(struct vdso_time_data *vdata)
{
	flush_dcache_page(virt_to_page(vdata));
}
#define __arch_sync_vdso_time_data __arch_sync_vdso_time_data

#endif /* _ASM_SPARC_VDSO_VSYSCALL_H */
