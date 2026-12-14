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
#include <linux/unaligned.h>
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

#if defined(CONFIG_UNWIND_USER) && defined(CONFIG_HAVE_UNWIND_USER_CFI)
static bool x86_plt_is_jmp_got(const u8 *p, bool is_64)
{
	return p[0] == 0xff && (p[1] == 0x25 || (!is_64 && p[1] == 0xa3));
}

static bool x86_plt_is_endbr(const u8 *p, bool is_64)
{
	return p[0] == 0xf3 && p[1] == 0x0f && p[2] == 0x1e &&
	       p[3] == (is_64 ? 0xfa : 0xfb);
}

static bool x86_plt_is_pad(u8 b)
{
	return b == 0x66 || b == 0x90 || b == 0x0f || b == 0xcc;
}

/**
 * unwind_user_cfi_plt_frame() - Match x86/x86-64 PLT stubs lacking CFI FDEs
 * @state: Current user unwind state (topmost or signal-interrupted).
 * @vma_start: Start address of the executable ELF VMA containing @state->ip.
 * @vma_end: End address (exclusive) of the executable ELF VMA.
 * @out_frame: Output frame recovery rule for unwind_user_next_common().
 *
 * Recognizes canonical 64-bit and 32-bit .plt0, lazy .plt, CET/IBT .plt and
 * .plt.sec, and .plt.got stubs emitted by linkers such as ld.lld without
 * synthesized .eh_frame FDEs.
 *
 * Return: 0 on match, or -ENOENT if @state->ip is not a recognized PLT stub.
 */
int unwind_user_cfi_plt_frame(struct unwind_user_state *state,
			      unsigned long vma_start, unsigned long vma_end,
			      struct unwind_user_frame *out_frame)
{
	unsigned long base;
	unsigned int ws = state->ws;
	unsigned int off;
	bool is_64;
	s32 cfa_off = 0;
	u8 code[16];

	if (!state->sp_valid || (ws != 8 && ws != 4) ||
	    state->ip < vma_start || state->ip >= vma_end)
		return -ENOENT;

	base = ALIGN_DOWN(state->ip, 16);
	if (base < vma_start || vma_end - base < sizeof(code))
		return -ENOENT;

	if (copy_from_user(code, (const void __user *)base, sizeof(code)))
		return -ENOENT;

	off = state->ip - base;
	is_64 = (ws == 8);

	/*
	 * .plt0: pushq GOT+8(%rip); jmpq *GOT+16(%rip) (64-bit / non-PIC 32-bit)
	 * or pushl 4(%ebx); jmpl *8(%ebx) (PIC 32-bit).
	 */
	if ((code[0] == 0xff && code[1] == 0x35 &&
	     code[6] == 0xff && code[7] == 0x25 &&
	     get_unaligned_le32(&code[8]) ==
	     get_unaligned_le32(&code[2]) + (is_64 ? 2U : 4U)) ||
	    (!is_64 && code[0] == 0xff && code[1] == 0xb3 &&
	     get_unaligned_le32(&code[2]) == 4U &&
	     code[6] == 0xff && code[7] == 0xa3 &&
	     get_unaligned_le32(&code[8]) == 8U)) {
		if (off == 0)
			cfa_off = 2 * ws;
		else if (off == 6)
			cfa_off = 3 * ws;
		else
			return -ENOENT;
	} else if (x86_plt_is_jmp_got(&code[0], is_64) &&
		   code[6] == 0x68 && code[11] == 0xe9 &&
		   (s32)get_unaligned_le32(&code[12]) < 0) {
		/* Standard lazy .plt: jmp *got; push $idx; jmp .plt0 */
		if (off == 0 || off == 6)
			cfa_off = ws;
		else if (off == 11)
			cfa_off = 2 * ws;
		else
			return -ENOENT;
	} else if (x86_plt_is_endbr(&code[0], is_64) &&
		   code[4] == 0x68 && code[9] == 0xe9 &&
		   (s32)get_unaligned_le32(&code[10]) < 0) {
		/* CET/IBT lazy .plt: endbr; push $idx; jmp .plt0 */
		if (off == 0 || off == 4)
			cfa_off = ws;
		else if (off == 9)
			cfa_off = 2 * ws;
		else
			return -ENOENT;
	} else if (x86_plt_is_endbr(&code[0], is_64) &&
		   x86_plt_is_jmp_got(&code[4], is_64)) {
		/* CET/IBT .plt.sec or .plt.got: endbr; jmp *got */
		if (off == 0 || off == 4)
			cfa_off = ws;
		else
			return -ENOENT;
	} else {
		/* Non-CET 8-byte aligned .plt.got: jmp *got + NOP/INT3 pad */
		unsigned int half = off & 8;
		const u8 *p = code + half;

		if (off != half || !x86_plt_is_jmp_got(p, is_64) ||
		    !x86_plt_is_pad(p[6]))
			return -ENOENT;
		cfa_off = ws;
	}

	*out_frame = (struct unwind_user_frame){
		.cfa_rule	= UNWIND_USER_CFA_SP,
		.cfa_off	= cfa_off,
		.sp_rule	= UNWIND_USER_REG_SAME,
		.ra_rule	= UNWIND_USER_REG_OFFSET,
		.ra_off		= -(s32)ws,
		.fp_rule	= UNWIND_USER_REG_SAME,
	};
	return 0;
}
#endif /* CONFIG_UNWIND_USER && CONFIG_HAVE_UNWIND_USER_CFI */

