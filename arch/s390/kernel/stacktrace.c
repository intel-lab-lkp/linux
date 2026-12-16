// SPDX-License-Identifier: GPL-2.0
/*
 * Stack trace management functions
 *
 *  Copyright IBM Corp. 2006
 */

#include <linux/perf_event.h>
#include <linux/stacktrace.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/unwind_user.h>
#include <asm/asm-offsets.h>
#include <asm/stacktrace.h>
#include <asm/unwind.h>
#include <asm/kprobes.h>
#include <asm/ptrace.h>

void arch_stack_walk(stack_trace_consume_fn consume_entry, void *cookie,
		     struct task_struct *task, struct pt_regs *regs)
{
	struct unwind_state state;
	unsigned long addr;

	unwind_for_each_frame(&state, task, regs, 0) {
		addr = unwind_get_return_address(&state);
		if (!addr || !consume_entry(cookie, addr))
			break;
	}
}

int arch_stack_walk_reliable(stack_trace_consume_fn consume_entry,
			     void *cookie, struct task_struct *task)
{
	struct unwind_state state;
	unsigned long addr;

	unwind_for_each_frame(&state, task, NULL, 0) {
		if (state.stack_info.type != STACK_TYPE_TASK)
			return -EINVAL;

		if (state.regs)
			return -EINVAL;

		addr = unwind_get_return_address(&state);
		if (!addr)
			return -EINVAL;

#ifdef CONFIG_RETHOOK
		/*
		 * Mark stacktraces with krethook functions on them
		 * as unreliable.
		 */
		if (state.ip == (unsigned long)arch_rethook_trampoline)
			return -EINVAL;
#endif

		if (!consume_entry(cookie, addr))
			return -EINVAL;
	}

	/* Check for stack corruption */
	if (unwind_error(&state))
		return -EINVAL;
	return 0;
}

static inline bool store_ip(stack_trace_consume_fn consume_entry, void *cookie,
			    struct perf_callchain_entry_ctx *entry, bool perf,
			    unsigned long ip)
{
#ifdef CONFIG_PERF_EVENTS
	if (perf) {
		if (perf_callchain_store(entry, ip))
			return false;
		return true;
	}
#endif
	return consume_entry(cookie, ip);
}

static inline bool ip_invalid(unsigned long ip)
{
	/*
	 * Perform some basic checks if an instruction address taken
	 * from unreliable source is invalid.
	 */
	if (ip & 1)
		return true;
	if (ip < mmap_min_addr)
		return true;
	if (ip >= current->mm->context.asce_limit)
		return true;
	return false;
}

static inline bool ip_within_vdso(unsigned long ip)
{
	return in_range(ip, current->mm->context.vdso_base, vdso_text_size());
}

void arch_stack_walk_user_common(stack_trace_consume_fn consume_entry, void *cookie,
				 struct perf_callchain_entry_ctx *entry,
				 const struct pt_regs *regs, bool perf)
{
	struct stack_frame_vdso_wrapper __user *sf_vdso;
	struct stack_frame_user __user *sf;
	unsigned long ip, sp;

	if (!current->mm)
		return;
	ip = instruction_pointer(regs);
	if (!store_ip(consume_entry, cookie, entry, perf, ip))
		return;
	sf = (void __user *)user_stack_pointer(regs);
	pagefault_disable();
	while (1) {
		if (get_user(sp, &sf->back_chain))
			break;
		/*
		 * VDSO entry code has a non-standard stack frame layout.
		 * See VDSO user wrapper code for details.
		 */
		if (!sp && ip_within_vdso(ip)) {
			sf_vdso = (void __user *)sf;
			if (get_user(ip, &sf_vdso->return_address))
				break;
			sp = (unsigned long)sf + STACK_FRAME_VDSO_OVERHEAD;
			sf = (void __user *)sp;
			if (get_user(sp, &sf->back_chain))
				break;
		} else {
			sf = (void __user *)sp;
			if (get_user(ip, &sf->gprs[8]))
				break;
		}
		/* Validate SP and RA (ABI requires SP to be 8 byte aligned). */
		if (sp & 0x7 || ip_invalid(ip))
			break;
		if (!store_ip(consume_entry, cookie, entry, perf, ip))
			break;
	}
	pagefault_enable();
}

void arch_stack_walk_user(stack_trace_consume_fn consume_entry, void *cookie,
			  const struct pt_regs *regs)
{
	arch_stack_walk_user_common(consume_entry, cookie, NULL, regs, false);
}

#if defined(CONFIG_UNWIND_USER) && defined(CONFIG_HAVE_UNWIND_USER_CFI)
/**
 * unwind_user_cfi_plt_frame() - Match s390x PLT stubs lacking CFI FDEs
 * @state: Current user unwind state (topmost or signal-interrupted).
 * @vma_start: Start address of the executable ELF VMA containing @state->ip.
 * @vma_end: End address (exclusive) of the executable ELF VMA.
 * @out_frame: Output frame recovery rule for unwind_user_next_common().
 *
 * Recognizes canonical 64-bit s390x .plt and .plt0 stubs emitted without
 * .eh_frame FDEs by linkers such as ld.lld. Neither modifies r15 (SP),
 * r11 (FP), or r14 (RA).
 *
 * Return: 0 on match, or -ENOENT if @state->ip is not a recognized PLT stub.
 */
int unwind_user_cfi_plt_frame(struct unwind_user_state *state,
			      unsigned long vma_start, unsigned long vma_end,
			      struct unwind_user_frame *out_frame)
{
	static const u8 s390_plt_body[18] = {
		0xe3, 0x10, 0x10, 0x00, 0x00, 0x04,	/* lg   %r1, 0(%r1) */
		0x07, 0xf1,				/* br   %r1 */
		0x0d, 0x10,				/* basr %r1, 0 */
		0xe3, 0x10, 0x10, 0x0c, 0x00, 0x14,	/* lgf  %r1, 12(%r1) */
		0xc0, 0xf4,				/* jg   .plt0 */
	};
	static const u8 s390_plt0_head[8] = {
		0xe3, 0x10, 0xf0, 0x38, 0x00, 0x24,	/* stg  %r1, 56(%r15) */
		0xc0, 0x10,				/* larl %r1, GOT */
	};
	static const u8 s390_plt0_tail[14] = {
		0xd2, 0x07, 0xf0, 0x30, 0x10, 0x08,	/* mvc  48(8,%r15), 8(%r1) */
		0xe3, 0x10, 0x10, 0x10, 0x00, 0x04,	/* lg   %r1, 16(%r1) */
		0x07, 0xf1,				/* br   %r1 */
	};
	unsigned long before, after;
	unsigned int n, ip_off, k;
	u8 buf[52];

	if (!state->sp_valid || state->ws != 8 ||
	    state->ip < vma_start || state->ip >= vma_end || (state->ip & 1))
		return -ENOENT;

	before = min_t(unsigned long, state->ip - vma_start, 24);
	after = min_t(unsigned long, vma_end - state->ip, 28);
	n = before + after;
	ip_off = before;
	if (after < 2 || n < 26)
		return -ENOENT;

	if (copy_from_user(buf, (const void __user *)(state->ip - before), n))
		return -ENOENT;

	/* .plt entry: larl %r1; lg %r1,0(%r1); br %r1; basr %r1,0; lgf %r1,12(%r1); jg */
	for (k = 0; k + 28 <= n; k += 2) {
		unsigned int off;

		if (ip_off < k || ip_off > k + 22)
			continue;
		off = ip_off - k;
		if (off != 0 && off != 6 && off != 12 &&
		    off != 14 && off != 16 && off != 22)
			continue;
		if (buf[k] == 0xc0 && buf[k + 1] == 0x10 &&
		    !memcmp(&buf[k + 6], s390_plt_body, sizeof(s390_plt_body)))
			goto matched;
	}

	/* .plt0 resolver stub */
	for (k = 0; k + 26 <= n; k += 2) {
		unsigned int off;

		if (ip_off < k || ip_off > k + 24)
			continue;
		off = ip_off - k;
		if (off != 0 && off != 6 && off != 12 &&
		    off != 18 && off != 24)
			continue;
		if (!memcmp(&buf[k], s390_plt0_head, sizeof(s390_plt0_head)) &&
		    !memcmp(&buf[k + 12], s390_plt0_tail, sizeof(s390_plt0_tail)))
			goto matched;
	}

	return -ENOENT;

matched:
	*out_frame = (struct unwind_user_frame){
		.cfa_rule	= UNWIND_USER_CFA_SP,
		.cfa_off	= 0,
		.sp_rule	= UNWIND_USER_REG_SAME,
		.ra_rule	= UNWIND_USER_REG_SAME,
		.fp_rule	= UNWIND_USER_REG_SAME,
	};
	return 0;
}
#endif /* CONFIG_UNWIND_USER && CONFIG_HAVE_UNWIND_USER_CFI */
