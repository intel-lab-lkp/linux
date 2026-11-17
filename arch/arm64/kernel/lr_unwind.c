// SPDX-License-Identifier: GPL-2.0-only
/*
 * Kernel .lr_unwind lookup and validation
 */

#define pr_fmt(fmt)	"lr_unwind: " fmt

#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/kprobes.h>
#include <linux/limits.h>
#include <linux/printk.h>

#include <asm/lr_unwind.h>
#include <asm/sections.h>

static bool lr_unwind_init __ro_after_init;
static struct lr_unwind_section kernel_lr_sec __ro_after_init;

static const char *objname(const struct lr_unwind_section *sec)
{
	return "vmlinux";
}

#define dbg_sec(sec, fmt, ...) \
	pr_debug("(%s): " fmt, objname(sec), ##__VA_ARGS__)

static __always_inline unsigned long lr_fde_start_addr(const struct lr_fde *fde)
{
	return (unsigned long)&fde->start_offset + fde->start_offset;
}

static __always_inline bool is_kernel_ip_valid(unsigned long ip)
{
	if (ip >= (unsigned long)_stext && ip < (unsigned long)_etext)
		return true;

	if (system_state < SYSTEM_FREEING_INITMEM &&
	    ip >= (unsigned long)_sinittext && ip < (unsigned long)_einittext)
		return true;

	/* .exit.text is retained in vmlinux on arm64. */
	if (ip >= (unsigned long)__exittext_begin &&
	    ip < (unsigned long)__exittext_end)
		return true;

	/*
	 * .rodata.text is never executed from the kernel mapping, but it still
	 * has unwind data.
	 */
	if (ip >= (unsigned long)_srodatatext &&
	    ip < (unsigned long)_erodatatext)
		return true;

	return false;
}

static __always_inline bool is_sec_ip_valid(const struct lr_unwind_section *sec,
					    unsigned long ip)
{
	return is_kernel_ip_valid(ip);
}

static __always_inline int __find_fde(const struct lr_unwind_section *sec,
				      unsigned long ip,
				      const struct lr_fde **fde_out)
{
	unsigned long func_addr_low = 0, func_addr_high = ULONG_MAX;
	unsigned int low = 0, high = sec->num_fdes;
	const struct lr_fde *found = NULL;

	while (low < high) {
		unsigned int mid = low + ((high - low) / 2);
		const struct lr_fde *fde = &sec->fdes[mid];
		unsigned long func_addr = lr_fde_start_addr(fde);

		if (ip >= func_addr) {
			if (func_addr < func_addr_low)
				return -EFAULT;

			func_addr_low = func_addr;
			found = fde;
			low = mid + 1;
		} else {
			if (func_addr > func_addr_high)
				return -EFAULT;

			func_addr_high = func_addr;
			high = mid;
		}
	}

	if (!found || !is_sec_ip_valid(sec, lr_fde_start_addr(found)))
		return -EINVAL;

	*fde_out = found;
	return 0;
}

static __always_inline int __lr_unwind_find(const struct lr_unwind_section *sec,
					    unsigned long ip,
					    enum lr_unwind_mode *mode,
					    unsigned int *sp_off)
{
	lr_range_t inline_ranges[4];
	const lr_range_t *ranges;
	const struct lr_fde *fde;
	unsigned long insn_off;
	u32 desc, cnt;
	int ret;

	if (ip & 0x3)
		return -EINVAL;

	ret = __find_fde(sec, ip, &fde);
	if (ret)
		return ret;

	insn_off = (ip - lr_fde_start_addr(fde)) >> 2;
	desc = fde->range_desc;

	if (likely(desc & LR_FDE_INLINE)) {
		lr_fde_unpack_inline(desc, inline_ranges);
		ranges = inline_ranges;
		cnt = 4;
	} else {
		u32 idx = LR_OOL_IDX(desc);

		cnt = LR_OOL_COUNT(desc);
		if (!cnt || idx + cnt > sec->num_ranges)
			return -EFAULT;
		ranges = &sec->ranges[idx];
	}

	for (u32 i = 0; i < cnt; i++) {
		u32 len = LR_RANGE_LEN(ranges[i]);

		if (insn_off < len) {
			enum lr_unwind_mode m = LR_RANGE_MODE(ranges[i]);

			if (unlikely(m > LR_UNWIND_SP))
				return -EFAULT;
			*mode = m;
			*sp_off = LR_FDE_SP_OFF_BYTES(desc);
			return 0;
		}
		insn_off -= len;
	}

	/* Make sure IP is not in an unannotated gap past this FDE */
	return -EINVAL;
}

noinstr int lr_unwind_find(unsigned long ip, enum lr_unwind_mode *mode,
			   unsigned int *sp_off)
{
	if (!mode || !sp_off)
		return -EINVAL;

	if (is_kernel_ip_valid(ip)) {
		if (!lr_unwind_init)
			return -EINVAL;

		return __lr_unwind_find(&kernel_lr_sec, ip, mode, sp_off);
	}

	return -EINVAL;
}
NOKPROBE_SYMBOL(lr_unwind_find);

#ifdef CONFIG_ARM64_LR_UNWIND_VALIDATION

static int lr_unwind_validate_section(const struct lr_unwind_section *sec)
{
	unsigned long prev_end = 0;

	for (unsigned int i = 0; i < sec->num_fdes; i++) {
		const struct lr_fde *fde = &sec->fdes[i];
		unsigned long ip = lr_fde_start_addr(fde);
		u32 desc = fde->range_desc;
		u32 total_insns = 0;

		if ((ip & 0x3) || !is_sec_ip_valid(sec, ip)) {
			dbg_sec(sec, "FDE %u invalid start IP 0x%lx\n", i, ip);
			return -EINVAL;
		}

		if (ip < prev_end) {
			dbg_sec(sec, "FDE %u unsorted or overlapping\n", i);
			return -EFAULT;
		}

		if (desc & LR_FDE_INLINE) {
			total_insns = LR_INLINE_R0(desc) +
				      LR_INLINE_R1(desc) +
				      LR_INLINE_R2(desc) +
				      LR_INLINE_R3(desc);
		} else {
			u32 idx = LR_OOL_IDX(desc);
			u32 cnt = LR_OOL_COUNT(desc);

			if (!cnt || idx + cnt > sec->num_ranges) {
				dbg_sec(sec, "FDE %u OOL range out of bounds\n", i);
				return -EFAULT;
			}
			for (u32 j = 0; j < cnt; j++) {
				lr_range_t r = sec->ranges[idx + j];
				u32 len = LR_RANGE_LEN(r);

				if (!len || LR_RANGE_MODE(r) > LR_UNWIND_SP) {
					dbg_sec(sec, "FDE %u invalid OOL entry\n", i);
					return -EINVAL;
				}
				total_insns += len;
			}
		}

		if (!total_insns) {
			dbg_sec(sec, "FDE %u has empty range\n", i);
			return -EINVAL;
		}

		prev_end = ip + ((unsigned long)total_insns << 2);
		if (!is_sec_ip_valid(sec, prev_end - 4)) {
			dbg_sec(sec, "FDE %u end IP out of bounds\n", i);
			return -EINVAL;
		}
	}

	return 0;
}

#else /* !CONFIG_ARM64_LR_UNWIND_VALIDATION */

static int lr_unwind_validate_section(const struct lr_unwind_section *sec)
{
	return 0;
}

#endif /* CONFIG_ARM64_LR_UNWIND_VALIDATION */

static void dbg_print_section(const struct lr_unwind_section *sec)
{
	dbg_sec(sec, "fdes:0x%lx (%u) ranges:0x%lx (%u)\n",
		(unsigned long)sec->fdes, sec->num_fdes,
		(unsigned long)sec->ranges, sec->num_ranges);
}

void __init init_lr_unwind_table(void)
{
	size_t fde_bytes = (unsigned long)__stop_lr_unwind_fde -
			   (unsigned long)__start_lr_unwind_fde;
	size_t range_bytes = (unsigned long)__stop_lr_unwind_ranges -
			     (unsigned long)__start_lr_unwind_ranges;

	if (!fde_bytes || (fde_bytes % sizeof(struct lr_fde)) ||
	    (range_bytes % sizeof(lr_range_t))) {
		pr_warn("invalid vmlinux .lr_unwind section sizes\n");
		return;
	}

	kernel_lr_sec.fdes = (const struct lr_fde *)__start_lr_unwind_fde;
	kernel_lr_sec.num_fdes = fde_bytes / sizeof(struct lr_fde);
	kernel_lr_sec.ranges = (const lr_range_t *)__start_lr_unwind_ranges;
	kernel_lr_sec.num_ranges = range_bytes / sizeof(lr_range_t);

	if (lr_unwind_validate_section(&kernel_lr_sec)) {
		pr_warn("invalid vmlinux .lr_unwind section\n");
		return;
	}

	lr_unwind_init = true;
	dbg_print_section(&kernel_lr_sec);
}
