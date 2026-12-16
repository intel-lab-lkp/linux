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

#if defined(CONFIG_UNWIND_USER) && defined(CONFIG_HAVE_UNWIND_USER_CFI)
/*
 * Return true if @p starts "jmp *mem": ff 25 (RIP-relative on x86-64,
 * absolute on i386) or, on i386, ff a3 (PIC, relative to %ebx).
 */
static bool x86_plt_is_jmp_got(const u8 *p, bool is_64)
{
	return p[0] == 0xff && (p[1] == 0x25 || (!is_64 && p[1] == 0xa3));
}

/*
 * Return the length of the 0xf2 (BND) prefix (0 or 1) of a "jmp *mem" at @p,
 * or UINT_MAX if @p does not start one. GNU ld emits the prefix in x86-64 IBT
 * and -z bndplt PLT stubs.
 */
static unsigned int x86_plt_jmp_got_prefix(const u8 *p, bool is_64)
{
	if (x86_plt_is_jmp_got(p, is_64))
		return 0;
	if (is_64 && p[0] == 0xf2 && x86_plt_is_jmp_got(p + 1, is_64))
		return 1;
	return UINT_MAX;
}

static bool x86_plt_is_endbr(const u8 *p, bool is_64)
{
	return p[0] == 0xf3 && p[1] == 0x0f && p[2] == 0x1e &&
	       p[3] == (is_64 ? 0xfa : 0xfb);
}

/*
 * Return true if @p starts a "jmp rel32" back to .plt0 (negative
 * displacement), with the 0xf2 (BND) prefix only if @bnd_ok. Callers pass
 * @bnd_ok only where the prefixed 6-byte form fits in their 16-byte buffer.
 * On a match *@len is set to the instruction length (5 or 6).
 */
static bool x86_plt_is_jmp_plt0(const u8 *p, bool bnd_ok, unsigned int *len)
{
	unsigned int pfx = (bnd_ok && p[0] == 0xf2) ? 1 : 0;

	if (p[pfx] != 0xe9 || (s32)get_unaligned_le32(&p[pfx + 1]) >= 0)
		return false;
	*len = pfx + 5;
	return true;
}

/*
 * Return true if the @len (1 or 2) bytes at @p are padding that linkers place
 * after an 8-byte .plt.got "jmp *mem": a NOP (90), the 2-byte NOP "xchg
 * %ax,%ax" (66 90), or INT3 (cc). Both bytes are checked so the first byte of
 * an arbitrary instruction (e.g. a 0x66 operand-size prefix) cannot match.
 */
static bool x86_plt_is_pad(const u8 *p, unsigned int len)
{
	if (len == 2 && p[0] == 0x66 && p[1] == 0x90)
		return true;
	for (unsigned int i = 0; i < len; i++) {
		if (p[i] != 0x90 && p[i] != 0xcc)
			return false;
	}
	return true;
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
 * synthesized .eh_frame FDEs, including the 0xf2 (BND) prefixed jumps that
 * GNU ld emits in x86-64 IBT and -z bndplt PLTs. Only instruction boundaries
 * are accepted: before the first instruction CFA = SP + ws (return address
 * on top of stack), and each push of .plt0 or the lazy-binding index adds
 * one word.
 *
 * Return: 0 on match, or -ENOENT if @state->ip is not a recognized PLT stub.
 */
int unwind_user_cfi_plt_frame(struct unwind_user_state *state,
			      unsigned long vma_start, unsigned long vma_end,
			      struct unwind_user_frame *out_frame)
{
	unsigned long base;
	unsigned int ws = state->ws;
	unsigned int off, pfx, jlen;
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
	 * .plt0: pushq GOT+8(%rip); [bnd] jmpq *GOT+16(%rip) (64-bit /
	 * non-PIC 32-bit) or pushl 4(%ebx); jmpl *8(%ebx) (PIC 32-bit). Both
	 * RIP-relative displacements address the GOT, so the jmp's equals the
	 * push's plus 8 (GOT+16 vs GOT+8) minus the extra distance from the end
	 * of the push (6) to the end of the jmp: 6 bytes, or 7 with BND.
	 * Non-PIC 32-bit uses absolute addresses differing by 4.
	 */
	pfx = x86_plt_jmp_got_prefix(&code[6], is_64);
	if ((code[0] == 0xff && code[1] == 0x35 && pfx <= 1 &&
	     code[7 + pfx] == 0x25 &&
	     get_unaligned_le32(&code[8 + pfx]) ==
	     get_unaligned_le32(&code[2]) + (is_64 ? 2U - pfx : 4U)) ||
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
		   code[6] == 0x68 && x86_plt_is_jmp_plt0(&code[11], false, &jlen)) {
		/* Standard lazy .plt: jmp *got; push $idx; jmp .plt0 */
		if (off == 0 || off == 6)
			cfa_off = ws;
		else if (off == 11)
			cfa_off = 2 * ws;
		else
			return -ENOENT;
	} else if (x86_plt_is_endbr(&code[0], is_64) &&
		   code[4] == 0x68 && x86_plt_is_jmp_plt0(&code[9], is_64, &jlen)) {
		/* CET/IBT lazy .plt: endbr; push $idx; [bnd] jmp .plt0 */
		if (off == 0 || off == 4)
			cfa_off = ws;
		else if (off == 9)
			cfa_off = 2 * ws;
		else
			return -ENOENT;
	} else if (x86_plt_is_endbr(&code[0], is_64) &&
		   x86_plt_jmp_got_prefix(&code[4], is_64) <= 1) {
		/* CET/IBT .plt.sec or .plt.got: endbr; [bnd] jmp *got */
		if (off == 0 || off == 4)
			cfa_off = ws;
		else
			return -ENOENT;
	} else if (is_64 && code[0] == 0x68 &&
		   x86_plt_is_jmp_plt0(&code[5], is_64, &jlen) && jlen == 6) {
		/* -z bndplt lazy .plt: push $idx; bnd jmp .plt0 */
		if (off == 0)
			cfa_off = ws;
		else if (off == 5)
			cfa_off = 2 * ws;
		else
			return -ENOENT;
	} else {
		/*
		 * 8-byte aligned .plt.got or -z bndplt .plt.sec entry:
		 * [bnd] jmp *got followed by 1-2 bytes of NOP/INT3 padding.
		 */
		unsigned int half = off & 8;
		const u8 *p = code + half;

		pfx = x86_plt_jmp_got_prefix(p, is_64);
		if (off != half || pfx > 1 ||
		    !x86_plt_is_pad(p + 6 + pfx, 2 - pfx))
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
