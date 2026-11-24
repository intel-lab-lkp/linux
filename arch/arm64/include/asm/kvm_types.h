/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_ARM64_KVM_TYPES_H
#define _ASM_ARM64_KVM_TYPES_H

/* Must cover kvm_mmu_cache_min_pages(), at most 2 with 64 KiB pages. */
#ifdef CONFIG_ARM64_64K_PAGES
#define KVM_ARCH_NR_OBJS_PER_MEMORY_CACHE 8
#else
#define KVM_ARCH_NR_OBJS_PER_MEMORY_CACHE 40
#endif

#endif /* _ASM_ARM64_KVM_TYPES_H */

