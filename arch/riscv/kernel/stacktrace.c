// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2008 ARM Limited
 * Copyright (C) 2014 Regents of the University of California
 */

#include <linux/export.h>
#include <linux/kallsyms.h>
#include <linux/sched.h>
#include <linux/sched/debug.h>
#include <linux/sched/task_stack.h>
#include <linux/stacktrace.h>
#include <linux/ftrace.h>
#include <linux/uaccess.h>
#include <linux/unwind_user.h>

#include <asm/stacktrace.h>

#ifdef CONFIG_FRAME_POINTER

/*
 * This disables KASAN checking when reading a value from another task's stack,
 * since the other task could be running on another CPU and could have poisoned
 * the stack in the meantime.
 */
#define READ_ONCE_TASK_STACK(task, x)			\
({							\
	unsigned long val;				\
	unsigned long addr = x;				\
	if ((task) == current)				\
		val = READ_ONCE(addr);			\
	else						\
		val = READ_ONCE_NOCHECK(addr);		\
	val;						\
})

extern asmlinkage void handle_exception(void);
extern unsigned long ret_from_exception_end;

static inline int fp_is_valid(unsigned long fp, unsigned long sp)
{
	unsigned long low, high;

	low = sp + sizeof(struct stackframe);
	high = ALIGN(sp, THREAD_SIZE);

	return !(fp < low || fp > high || fp & 0x07);
}

void notrace walk_stackframe(struct task_struct *task, struct pt_regs *regs,
			     bool (*fn)(void *, unsigned long), void *arg)
{
	unsigned long fp, sp, pc;
	int graph_idx = 0;
	int level = 0;

	if (regs) {
		fp = frame_pointer(regs);
		sp = user_stack_pointer(regs);
		pc = instruction_pointer(regs);
	} else if (task == NULL || task == current) {
		fp = (unsigned long)__builtin_frame_address(0);
		sp = current_stack_pointer;
		pc = (unsigned long)walk_stackframe;
		level = -1;
	} else {
		/* task blocked in __switch_to */
		fp = task->thread.s[0];
		sp = task->thread.sp;
		pc = task->thread.ra;
	}

	for (;;) {
		struct stackframe *frame;

		if (unlikely(!__kernel_text_address(pc) || (level++ >= 0 && !fn(arg, pc))))
			break;

		if (unlikely(!fp_is_valid(fp, sp)))
			break;

		/* Unwind stack frame */
		frame = (struct stackframe *)fp - 1;
		sp = fp;
		if (regs && (regs->epc == pc) && fp_is_valid(frame->ra, sp)) {
			/* We hit function where ra is not saved on the stack */
			fp = frame->ra;
			pc = regs->ra;
		} else {
			fp = READ_ONCE_TASK_STACK(task, frame->fp);
			pc = READ_ONCE_TASK_STACK(task, frame->ra);
			pc = ftrace_graph_ret_addr(task, &graph_idx, pc,
						   &frame->ra);
			if (pc >= (unsigned long)handle_exception &&
			    pc < (unsigned long)&ret_from_exception_end) {
				if (unlikely(!fn(arg, pc)))
					break;

				pc = ((struct pt_regs *)sp)->epc;
				fp = ((struct pt_regs *)sp)->s0;
			}
		}

	}
}

#else /* !CONFIG_FRAME_POINTER */

void notrace walk_stackframe(struct task_struct *task,
	struct pt_regs *regs, bool (*fn)(void *, unsigned long), void *arg)
{
	unsigned long sp, pc;
	unsigned long *ksp;

	if (regs) {
		sp = user_stack_pointer(regs);
		pc = instruction_pointer(regs);
	} else if (task == NULL || task == current) {
		sp = current_stack_pointer;
		pc = (unsigned long)walk_stackframe;
	} else {
		/* task blocked in __switch_to */
		sp = task->thread.sp;
		pc = task->thread.ra;
	}

	if (unlikely(sp & 0x7))
		return;

	ksp = (unsigned long *)sp;
	while (!kstack_end(ksp)) {
		if (__kernel_text_address(pc) && unlikely(!fn(arg, pc)))
			break;
		pc = READ_ONCE_NOCHECK(*ksp++);
	}
}

#endif /* CONFIG_FRAME_POINTER */

static bool print_trace_address(void *arg, unsigned long pc)
{
	const char *loglvl = arg;

	print_ip_sym(loglvl, pc);
	return true;
}

noinline void dump_backtrace(struct pt_regs *regs, struct task_struct *task,
		    const char *loglvl)
{
	walk_stackframe(task, regs, print_trace_address, (void *)loglvl);
}

void show_stack(struct task_struct *task, unsigned long *sp, const char *loglvl)
{
	pr_cont("%sCall Trace:\n", loglvl);
	dump_backtrace(NULL, task, loglvl);
}

static bool save_wchan(void *arg, unsigned long pc)
{
	if (!in_sched_functions(pc)) {
		unsigned long *p = arg;
		*p = pc;
		return false;
	}
	return true;
}

unsigned long __get_wchan(struct task_struct *task)
{
	unsigned long pc = 0;

	if (!try_get_task_stack(task))
		return 0;
	walk_stackframe(task, NULL, save_wchan, &pc);
	put_task_stack(task);
	return pc;
}

noinline noinstr void arch_stack_walk(stack_trace_consume_fn consume_entry, void *cookie,
		     struct task_struct *task, struct pt_regs *regs)
{
	walk_stackframe(task, regs, consume_entry, cookie);
}

/*
 * Get the return address for a single stackframe and return a pointer to the
 * next frame tail.
 */
static unsigned long unwind_user_frame(stack_trace_consume_fn consume_entry,
				       void *cookie, unsigned long fp,
				       unsigned long reg_ra)
{
	struct stackframe buftail;
	unsigned long ra = 0;
	unsigned long __user *user_frame_tail =
		(unsigned long __user *)(fp - sizeof(struct stackframe));

	/* Check accessibility of one struct frame_tail beyond */
	if (!access_ok(user_frame_tail, sizeof(buftail)))
		return 0;
	if (__copy_from_user_inatomic(&buftail, user_frame_tail,
				      sizeof(buftail)))
		return 0;

	ra = reg_ra ? : buftail.ra;

	fp = buftail.fp;
	if (!ra || !consume_entry(cookie, ra))
		return 0;

	return fp;
}

void arch_stack_walk_user(stack_trace_consume_fn consume_entry, void *cookie,
			  const struct pt_regs *regs)
{
	unsigned long fp = 0;

	fp = regs->s0;
	if (!consume_entry(cookie, regs->epc))
		return;

	fp = unwind_user_frame(consume_entry, cookie, fp, regs->ra);
	while (fp && !(fp & 0x7))
		fp = unwind_user_frame(consume_entry, cookie, fp, 0);
}

#if defined(CONFIG_UNWIND_USER) && defined(CONFIG_HAVE_UNWIND_USER_CFI)
/**
 * unwind_user_cfi_plt_frame() - Match RISC-V PLT stubs lacking CFI FDEs
 * @state: Current user unwind state (topmost or signal-interrupted).
 * @vma_start: Start address of the executable ELF VMA containing @state->ip.
 * @vma_end: End address (exclusive) of the executable ELF VMA.
 * @out_frame: Output frame recovery rule for unwind_user_next_common().
 *
 * Recognizes canonical RV64 and RV32 .plt and .plt0 stubs emitted without
 * .eh_frame FDEs by linkers such as ld.lld. Neither modifies sp, s0, or ra.
 *
 * Return: 0 on match, or -ENOENT if @state->ip is not a recognized PLT stub.
 */
int unwind_user_cfi_plt_frame(struct unwind_user_state *state,
			      unsigned long vma_start, unsigned long vma_end,
			      struct unwind_user_frame *out_frame)
{
	unsigned long before, after;
	unsigned int n, ip_idx, i, k;
	u32 ld_t3_t3, ld_t3_t2, srli_t1, ld_t0_t0;
	__le32 raw[15];
	u32 insns[15];

	if (!state->sp_valid || (state->ws != 8 && state->ws != 4) ||
	    state->ip < vma_start || state->ip >= vma_end || (state->ip & 3))
		return -ENOENT;

	before = min_t(unsigned long, (state->ip - vma_start) / 4, 7);
	after = min_t(unsigned long, (vma_end - state->ip) / 4, 8);
	n = before + after;
	ip_idx = before;
	if (!after || n < 3)
		return -ENOENT;

	if (copy_from_user(raw, (const void __user *)(state->ip - before * 4),
			   n * sizeof(raw[0])))
		return -ENOENT;

	for (i = 0; i < n; i++)
		insns[i] = le32_to_cpu(raw[i]);

	ld_t3_t3 = state->ws == 8 ? 0x000e3e03U : 0x000e2e03U;
	ld_t3_t2 = state->ws == 8 ? 0x0003be03U : 0x0003ae03U;
	srli_t1 = state->ws == 8 ? 0x00135313U : 0x00235313U;
	ld_t0_t0 = state->ws == 8 ? 0x0082b283U : 0x0042a283U;

	/* .plt entry: auipc t3, hi; ld/lw t3, lo(t3); jalr t1, t3 */
	for (k = 0; k + 2 < n; k++) {
		if (ip_idx < k || ip_idx > k + 2)
			continue;
		if ((insns[k] & 0x00000fffU) == 0x00000e17U &&
		    (insns[k + 1] & 0x000fffffU) == ld_t3_t3 &&
		    insns[k + 2] == 0x000e0367U)
			goto matched;
	}

	/* .plt0 resolver trampoline */
	for (k = 0; k + 7 < n; k++) {
		if (ip_idx < k || ip_idx > k + 7)
			continue;
		if ((insns[k] & 0x00000fffU) == 0x00000397U &&
		    insns[k + 1] == 0x41c30333U &&
		    (insns[k + 2] & 0x000fffffU) == ld_t3_t2 &&
		    insns[k + 3] == 0xfd430313U &&
		    (insns[k + 4] & 0x000fffffU) == 0x00038293U &&
		    (insns[k + 2] >> 20) == (insns[k + 4] >> 20) &&
		    insns[k + 5] == srli_t1 &&
		    insns[k + 6] == ld_t0_t0 &&
		    insns[k + 7] == 0x000e0067U)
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
