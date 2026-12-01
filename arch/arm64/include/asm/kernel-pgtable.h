/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Kernel page table mapping
 *
 * Copyright (C) 2015 ARM Ltd.
 */

#ifndef __ASM_KERNEL_PGTABLE_H
#define __ASM_KERNEL_PGTABLE_H

#include <asm/boot.h>
#include <asm/pgtable-hwdef.h>
#include <asm/sparsemem.h>

#define PGTABLE_LEVELS(page_shift, va_bits)				\
	__ARM64_HW_PGTABLE_LEVELS(page_shift, va_bits)
#define PGTABLE_LEVEL_SHIFT(page_shift, n)				\
	__ARM64_HW_PGTABLE_LEVEL_SHIFT(page_shift, n)
#define PGTABLE_LEVEL_SIZE(page_shift, n)				\
	(UL(1) << PGTABLE_LEVEL_SHIFT(page_shift, n))

/*
 * The physical and virtual addresses of the start of the kernel image are
 * equal modulo 2 MiB (per the arm64 booting.txt requirements). Hence we can
 * use section mapping with 4K (section size = 2M) but not with 16K (section
 * size = 32M) or 64K (section size = 512M).
 */
#define SWAPPER_BLOCK_SHIFT(page_shift)					\
	((PGTABLE_LEVEL_SIZE(page_shift, 2) <= MIN_KIMG_ALIGN) ?	\
		PGTABLE_LEVEL_SHIFT(page_shift, 2) : (page_shift))

#define SWAPPER_SKIP_LEVEL(page_shift)					\
	((PGTABLE_LEVEL_SIZE(page_shift, 2) <= MIN_KIMG_ALIGN) ? 1 : 0)

#define SWAPPER_BLOCK_SIZE(page_shift)					\
	(UL(1) << SWAPPER_BLOCK_SHIFT(page_shift))

#define SWAPPER_PGTABLE_LEVELS(page_shift)				\
	(PGTABLE_LEVELS(page_shift, VA_BITS) - SWAPPER_SKIP_LEVEL(page_shift))

#define INIT_IDMAP_PGTABLE_LEVELS(page_shift)				\
	(IDMAP_LEVELS(page_shift) - SWAPPER_SKIP_LEVEL(page_shift))

#define IDMAP_VA_BITS			48
#define IDMAP_LEVELS(page_shift)	PGTABLE_LEVELS(page_shift, IDMAP_VA_BITS)
#define IDMAP_ROOT_LEVEL(page_shift)	(4 - IDMAP_LEVELS(page_shift))

#define KIMAGE_VADDR_END	(_AT(u64, _end) - _AT(u64, _text) + KIMAGE_VADDR)
#define KIMAGE_VADDR_LIMIT	(_AT(u64, kimage_limit) - _AT(u64, _text) + KIMAGE_VADDR)

/*
 * A relocatable kernel may execute from an address that differs from the one at
 * which it was linked. In the worst case, its runtime placement may intersect
 * with two adjacent PGDIR entries, which means that an additional page table
 * may be needed at each subordinate level.
 */
#define EXTRA_PAGE			__is_defined(CONFIG_RELOCATABLE)

#define SPAN_NR_ENTRIES(vstart, vend, shift)				\
	((((vend) - 1) >> (shift)) - ((vstart) >> (shift)) + 1)

#define EARLY_ENTRIES(page_shift, lvl, vstart, vend)			\
	SPAN_NR_ENTRIES(vstart, vend,					\
		SWAPPER_BLOCK_SHIFT(page_shift) +			\
		(lvl) * ((page_shift) - PTDESC_ORDER))

#define EARLY_LEVEL(page_shift, lvl, lvls, vstart, vend, add)		\
	((lvls) > (lvl) ?						\
		EARLY_ENTRIES(page_shift, lvl, vstart, vend) + (add) : 0)

#define EARLY_PAGES(page_shift, lvls, vstart, vend, add) (1 /* PGDIR */	\
	+ EARLY_LEVEL((page_shift), 3, (lvls), (vstart), (vend), add)	\
	+ EARLY_LEVEL((page_shift), 2, (lvls), (vstart), (vend), add)	\
	+ EARLY_LEVEL((page_shift), 1, (lvls), (vstart), (vend), add))

/* The number of segments in the kernel image (text, rodata, inittext, initdata, data+bss) */
#define KERNEL_SEGMENT_COUNT		5

/*
 * KERNEL_SEGMENT_COUNT counts the permanent kernel VMAs. The early mapping
 * has one additional split, [_text, _stext). Reserve one more page for the
 * SWAPPER_BLOCK_SIZE-unaligned boundaries.
 */
#define EARLY_SEGMENT_EXTRA_PAGES(page_shift)				\
	((SWAPPER_BLOCK_SIZE(page_shift) > SEGMENT_ALIGN) ?		\
		(KERNEL_SEGMENT_COUNT + 2) : 0)

/*
 * The initial ID map consists of the kernel image, mapped as two separate
 * segments, and may appear misaligned wrt the swapper block size. This means
 * we need 3 additional pages. The DT could straddle a swapper block boundary,
 * so it may need 2.
 */
#define EARLY_IDMAP_EXTRA_PAGES(page_shift)				\
	((SWAPPER_BLOCK_SIZE(page_shift) > SEGMENT_ALIGN) ? 3 : 0)

#define EARLY_IDMAP_EXTRA_FDT_PAGES(page_shift)				\
	((SWAPPER_BLOCK_SIZE(page_shift) > SEGMENT_ALIGN) ? 2 : 0)

#define INIT_DIR_PAGES(page_shift)					\
	(EARLY_PAGES((page_shift), SWAPPER_PGTABLE_LEVELS(page_shift),	\
		KIMAGE_VADDR, KIMAGE_VADDR_END, EXTRA_PAGE))

#define INIT_DIR_SIZE(page_shift)					\
	((INIT_DIR_PAGES(page_shift) +					\
	EARLY_SEGMENT_EXTRA_PAGES(page_shift)) * (UL(1) << (page_shift)))

#define INIT_IDMAP_DIR_PAGES(page_shift)				\
	(EARLY_PAGES((page_shift),					\
		INIT_IDMAP_PGTABLE_LEVELS(page_shift),			\
		KIMAGE_VADDR, KIMAGE_VADDR_LIMIT, 1))

#define INIT_IDMAP_DIR_SIZE(page_shift)					\
	((INIT_IDMAP_DIR_PAGES(page_shift) +				\
	EARLY_IDMAP_EXTRA_PAGES(page_shift)) * (UL(1) << (page_shift)))

#define INIT_IDMAP_FDT_PAGES(page_shift)				\
	(EARLY_PAGES((page_shift),					\
		INIT_IDMAP_PGTABLE_LEVELS(page_shift),			\
		UL(0), UL(MAX_FDT_SIZE), 1) - 1)

#define INIT_IDMAP_FDT_SIZE(page_shift)					\
	((INIT_IDMAP_FDT_PAGES(page_shift) +				\
	EARLY_IDMAP_EXTRA_FDT_PAGES(page_shift)) * (UL(1) << (page_shift)))

#define VAL_IF_HAVE_PGSZ(val, page_shift)				\
	((page_shift) >= PAGE_SHIFT_MIN &&				\
	 (page_shift) <= PAGE_SHIFT_MAX ? (val) : 0)

#define MAX_IF_HAVE_PGSZ(val4k, val16k, val64k)				\
	MAX(VAL_IF_HAVE_PGSZ((val4k), ARM64_PAGE_SHIFT_4K), MAX(	\
	    VAL_IF_HAVE_PGSZ((val16k), ARM64_PAGE_SHIFT_16K),		\
	    VAL_IF_HAVE_PGSZ((val64k), ARM64_PAGE_SHIFT_64K)))

#define IDMAP_LEVELS_MAX						\
	MAX_IF_HAVE_PGSZ(IDMAP_LEVELS(ARM64_PAGE_SHIFT_4K),		\
			 IDMAP_LEVELS(ARM64_PAGE_SHIFT_16K),		\
			 IDMAP_LEVELS(ARM64_PAGE_SHIFT_64K))

#define __INIT_DIR_SIZE_MAX						\
	MAX_IF_HAVE_PGSZ(INIT_DIR_SIZE(ARM64_PAGE_SHIFT_4K),		\
			 INIT_DIR_SIZE(ARM64_PAGE_SHIFT_16K),		\
			 INIT_DIR_SIZE(ARM64_PAGE_SHIFT_64K))

#define INIT_DIR_SIZE_MAX						\
	MAX(__INIT_DIR_SIZE_MAX, INIT_IDMAP_DIR_SIZE_MAX)

#define INIT_IDMAP_DIR_SIZE_MAX						\
	MAX_IF_HAVE_PGSZ(INIT_IDMAP_DIR_SIZE(ARM64_PAGE_SHIFT_4K),	\
			 INIT_IDMAP_DIR_SIZE(ARM64_PAGE_SHIFT_16K),	\
			 INIT_IDMAP_DIR_SIZE(ARM64_PAGE_SHIFT_64K))

#define INIT_IDMAP_FDT_SIZE_MAX						\
	MAX_IF_HAVE_PGSZ(INIT_IDMAP_FDT_SIZE(ARM64_PAGE_SHIFT_4K),	\
			 INIT_IDMAP_FDT_SIZE(ARM64_PAGE_SHIFT_16K),	\
			 INIT_IDMAP_FDT_SIZE(ARM64_PAGE_SHIFT_64K))

#endif	/* __ASM_KERNEL_PGTABLE_H */
