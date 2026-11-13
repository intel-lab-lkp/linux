// SPDX-License-Identifier: GPL-2.0-only
/*
 * Linux performance counter support for MIPS.
 *
 * Copyright (C) 2010 MIPS Technologies, Inc.
 * Author: Deng-Cheng Zhu
 *
 * This code is based on the implementation for ARM, which is in turn
 * based on the sparc64 perf event code and the x86 code. Performance
 * counter access is based on the MIPS Oprofile code. And the callchain
 * support references the code of MIPS stacktrace.c.
 */

#include <linux/perf_event.h>
#include <linux/sched/task_stack.h>
#include <linux/uaccess.h>

#include <asm/cpu-type.h>
#include <asm/inst.h>
#include <asm/stacktrace.h>

/* Callchain handling code. */

struct sb1_user_frame {
	unsigned long pc;
	unsigned long sp;
	unsigned long ra;
};

static unsigned long sb1_user_address(unsigned long addr)
{
	if (IS_ENABLED(CONFIG_64BIT) && test_thread_flag(TIF_32BIT_ADDR))
		return (u32)addr;
	return addr;
}

/* Best-effort prologue unwinding, as provided by the former MIPS OProfile. */
static bool sb1_unwind_user(struct sb1_user_frame *frame)
{
	unsigned long pc = frame->pc, caller = frame->ra;
	unsigned int frame_size = 0, ra_size = 0, ra_offset = 0, n;
	union mips_instruction insn;

	/* SB1 has neither MIPS16 nor microMIPS instructions. */
	if ((pc & 3) || (frame->sp & 3))
		return false;

	for (n = 0; n < 128 && pc >= sizeof(insn); n++) {
		pc -= sizeof(insn);
		if (copy_from_user_nofault(&insn, (void __user *)pc, sizeof(insn)))
			break;
		if (insn.i_format.rs == 29 && insn.i_format.rt == 29 &&
		    (insn.i_format.opcode == addiu_op ||
		     insn.i_format.opcode == daddiu_op)) {
			/* A positive adjustment belongs to an epilogue. */
			if (insn.i_format.simmediate >= 0)
				break;
			frame_size = -insn.i_format.simmediate;
			break;
		}
		if (insn.i_format.rs == 29 && insn.i_format.rt == 31 &&
		    insn.i_format.simmediate >= 0) {
			if (insn.i_format.opcode == sw_op)
				ra_size = sizeof(u32);
			else if (insn.i_format.opcode == sd_op)
				ra_size = sizeof(u64);
			else
				continue;
			ra_offset = insn.i_format.simmediate;
		}
		/* Do not scan into the preceding function through a return. */
		if (insn.r_format.opcode == spec_op &&
		    insn.r_format.func == jr_op)
			break;
	}

	if (ra_size) {
		u64 ra64;
		u32 ra32;
		void __user *slot = (void __user *)(frame->sp + ra_offset);

		if (!frame_size || ra_offset + ra_size > frame_size)
			return false;
		if (ra_size == sizeof(ra32)) {
			if (copy_from_user_nofault(&ra32, slot, sizeof(ra32)))
				return false;
			caller = ra32;
		} else {
			if (copy_from_user_nofault(&ra64, slot, sizeof(ra64)))
				return false;
			caller = ra64;
		}
	}

	caller = sb1_user_address(caller);
	if (!caller || (caller == frame->pc && !frame_size) || (caller & 3) ||
	    !access_ok((void __user *)caller, sizeof(insn)) ||
	    frame->sp + frame_size < frame->sp)
		return false;
	frame->sp += frame_size;
	frame->pc = caller;
	/* Only the sampled leaf may use the live return-address register. */
	frame->ra = 0;
	return true;
}

void perf_callchain_user(struct perf_callchain_entry_ctx *entry,
			 struct pt_regs *regs)
{
	struct sb1_user_frame frame = {
		.pc = sb1_user_address(regs->cp0_epc),
		.sp = sb1_user_address(regs->regs[29]),
		.ra = sb1_user_address(regs->regs[31]),
	};
	unsigned long saved_baduaddr;

	if (current_cpu_type() != CPU_SB1 && current_cpu_type() != CPU_SB1A)
		return;
	/* Nofault reads must not clobber an interrupted usercopy's fault address. */
	saved_baduaddr = current->thread.cp0_baduaddr;
	do {
		if (perf_callchain_store(entry, frame.pc))
			break;
	} while (sb1_unwind_user(&frame));
	current->thread.cp0_baduaddr = saved_baduaddr;
}

static void save_raw_perf_callchain(struct perf_callchain_entry_ctx *entry,
				    unsigned long reg29)
{
	unsigned long *sp = (unsigned long *)reg29;
	unsigned long addr;

	while (!kstack_end(sp)) {
		addr = *sp++;
		if (__kernel_text_address(addr)) {
			perf_callchain_store(entry, addr);
			if (entry->nr >= entry->max_stack)
				break;
		}
	}
}

void perf_callchain_kernel(struct perf_callchain_entry_ctx *entry,
			   struct pt_regs *regs)
{
	unsigned long sp = regs->regs[29];
#ifdef CONFIG_KALLSYMS
	unsigned long ra = regs->regs[31];
	unsigned long pc = regs->cp0_epc;

	if (raw_show_trace || !__kernel_text_address(pc)) {
		unsigned long stack_page =
			(unsigned long)task_stack_page(current);
		if (stack_page && sp >= stack_page &&
		    sp <= stack_page + THREAD_SIZE - 32)
			save_raw_perf_callchain(entry, sp);
		return;
	}
	do {
		perf_callchain_store(entry, pc);
		if (entry->nr >= entry->max_stack)
			break;
		pc = unwind_stack(current, &sp, pc, &ra);
	} while (pc);
#else
	save_raw_perf_callchain(entry, sp);
#endif
}
