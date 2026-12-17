/*
 * Stack trace management functions
 *
 *  Copyright (C) 2006-2009 Red Hat, Inc., Ingo Molnar <mingo@redhat.com>
 */
#include <linux/sched.h>
#include <linux/sched/debug.h>
#include <linux/sched/task_stack.h>
#include <linux/stacktrace.h>
#include <linux/export.h>
#include <linux/uaccess.h>
#include <linux/unwind_user.h>
#include <asm/stacktrace.h>
#include <asm/unwind.h>

void arch_stack_walk(stack_trace_consume_fn consume_entry, void *cookie,
		     struct task_struct *task, struct pt_regs *regs)
{
	struct unwind_state state;
	unsigned long addr;

	if (regs && !consume_entry(cookie, regs->ip))
		return;

	for (unwind_start(&state, task, regs, NULL); !unwind_done(&state);
	     unwind_next_frame(&state)) {
		addr = unwind_get_return_address(&state);
		if (!addr || !consume_entry(cookie, addr))
			break;
	}
}

int arch_stack_walk_reliable(stack_trace_consume_fn consume_entry,
			     void *cookie, struct task_struct *task)
{
	struct unwind_state state;
	struct pt_regs *regs;
	unsigned long addr;

	for (unwind_start(&state, task, NULL, NULL);
	     !unwind_done(&state) && !unwind_error(&state);
	     unwind_next_frame(&state)) {

		regs = unwind_get_entry_regs(&state, NULL);
		if (regs) {
			/* Success path for user tasks */
			if (user_mode(regs))
				return 0;

			/*
			 * Kernel mode registers on the stack indicate an
			 * in-kernel interrupt or exception (e.g., preemption
			 * or a page fault), which can make frame pointers
			 * unreliable.
			 */
			if (IS_ENABLED(CONFIG_FRAME_POINTER))
				return -EINVAL;
		}

		addr = unwind_get_return_address(&state);

		/*
		 * A NULL or invalid return address probably means there's some
		 * generated code which __kernel_text_address() doesn't know
		 * about.
		 */
		if (!addr)
			return -EINVAL;

		if (!consume_entry(cookie, addr))
			return -EINVAL;
	}

	/* Check for stack corruption */
	if (unwind_error(&state))
		return -EINVAL;

	return 0;
}

/* Userspace stacktrace - based on kernel/trace/trace_sysprof.c */

struct stack_frame_user {
	const void __user	*next_fp;
	unsigned long		ret_addr;
};

static int
copy_stack_frame(const struct stack_frame_user __user *fp,
		 struct stack_frame_user *frame)
{
	int ret = 0;

	pagefault_disable();
	scoped_user_read_access(fp, out) {
		unsafe_get_user(frame->next_fp, &fp->next_fp, out);
		unsafe_get_user(frame->ret_addr, &fp->ret_addr, out);
	}
	ret = 1;
out:
	pagefault_enable();

	return ret;
}

void arch_stack_walk_user(stack_trace_consume_fn consume_entry, void *cookie,
			  const struct pt_regs *regs)
{
	const void __user *fp = (const void __user *)regs->bp;

	if (!consume_entry(cookie, regs->ip))
		return;

	while (1) {
		struct stack_frame_user frame;

		frame.next_fp = NULL;
		frame.ret_addr = 0;
		if (!copy_stack_frame(fp, &frame))
			break;
		if ((unsigned long)fp < regs->sp)
			break;
		if (!frame.ret_addr)
			break;
		if (!consume_entry(cookie, frame.ret_addr))
			break;
		fp = frame.next_fp;
	}
}

#ifdef CONFIG_UNWIND_USER
/**
 * unwind_user_get_reg() - Fetch an x86/x86-64 user GPR by DWARF register number
 * @state: Current user unwind state (must have @state->regs_valid set).
 * @val: Output register value (masked to 32 bits for 32-bit IA-32 user tasks).
 * @regnum: DWARF register number (0..15 for x86-64, 0..7 for IA-32).
 *
 * Resolves DWARF scratch-register CFA definitions (e.g. OpenSSL/BoringSSL
 * perlasm prologues/epilogues or DRAP setup) and DW_CFA_register rules on
 * the topmost frame from the interrupted task's &struct pt_regs. Note that
 * DWARF register numbers 1 and 2 are swapped between x86-64 (1=%rdx, 2=%rcx)
 * and IA-32 (1=%ecx, 2=%edx).
 *
 * Return: 0 on success, or -EINVAL if @state has no valid pt_regs or @regnum
 * is unsupported for @state->ws.
 */
int unwind_user_get_reg(struct unwind_user_state *state,
			unsigned long *val, unsigned int regnum)
{
	const struct pt_regs *regs = state->pt_regs;

	if (!state->regs_valid || !regs)
		return -EINVAL;

#ifdef CONFIG_X86_64
	if (state->ws == 8) {
		switch (regnum) {
		case 0:
			*val = regs->ax;
			return 0;
		case 1:
			*val = regs->dx;
			return 0;
		case 2:
			*val = regs->cx;
			return 0;
		case 3:
			*val = regs->bx;
			return 0;
		case 4:
			*val = regs->si;
			return 0;
		case 5:
			*val = regs->di;
			return 0;
		case 6:
			*val = regs->bp;
			return 0;
		case 7:
			*val = regs->sp;
			return 0;
		case 8:
			*val = regs->r8;
			return 0;
		case 9:
			*val = regs->r9;
			return 0;
		case 10:
			*val = regs->r10;
			return 0;
		case 11:
			*val = regs->r11;
			return 0;
		case 12:
			*val = regs->r12;
			return 0;
		case 13:
			*val = regs->r13;
			return 0;
		case 14:
			*val = regs->r14;
			return 0;
		case 15:
			*val = regs->r15;
			return 0;
		default:
			return -EINVAL;
		}
	}
#endif
	if (state->ws == 4) {
		switch (regnum) {
		case 0:
			*val = (u32)regs->ax;
			return 0;
		case 1:
			*val = (u32)regs->cx;
			return 0;
		case 2:
			*val = (u32)regs->dx;
			return 0;
		case 3:
			*val = (u32)regs->bx;
			return 0;
		case 4:
			*val = (u32)regs->sp;
			return 0;
		case 5:
			*val = (u32)regs->bp;
			return 0;
		case 6:
			*val = (u32)regs->si;
			return 0;
		case 7:
			*val = (u32)regs->di;
			return 0;
		default:
			return -EINVAL;
		}
	}
	return -EINVAL;
}
#endif /* CONFIG_UNWIND_USER */
