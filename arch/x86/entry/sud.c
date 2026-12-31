// SPDX-License-Identifier: GPL-2.0
/*
 * x86-64 Syscall User Dispatch (SUD) zero-SIGSYS SYSRETQ trampoline support.
 */
#include <linux/compat.h>
#include <linux/errno.h>
#include <linux/prctl.h>
#include <linux/ptrace.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/syscall_user_dispatch.h>
#include <linux/uaccess.h>

#include <asm/page_types.h>
#include <asm/prctl.h>
#include <asm/processor-flags.h>
#include <asm/ptrace.h>
#include <asm/segment.h>
#include <asm/shstk.h>
#include <asm/syscall.h>
#include <asm/thread_info.h>

int arch_validate_sud_trampoline(struct task_struct *task,
				 unsigned long rip,
				 unsigned long untagged_tls,
				 unsigned long untagged_sel)
{
	const unsigned long tls_len =
		sizeof(struct syscall_user_dispatch_trampoline);

	/*
	 * CET User Shadow Stack requires kernel-maintained shadow stack
	 * frames across asynchronous control-flow redirection; reject
	 * trampoline registration when SHSTK is active so userspace stays
	 * on standard SIGSYS delivery.
	 */
#ifdef CONFIG_X86_USER_SHADOW_STACK
	if (task->thread.features & ARCH_SHSTK_SHSTK)
		return -EOPNOTSUPP;
#endif

	/*
	 * Enforce runtime canonical user bounds (4-level or LA57) and
	 * exclude the NULL page and top guard page so hardware SYSRETQ
	 * can never #GP in Ring 0.
	 */
	if (rip < PAGE_SIZE || rip >= TASK_SIZE_MAX || rip > __VIRTUAL_MASK)
		return -EFAULT;
	if (!access_ok((void __user *)rip, 1))
		return -EFAULT;

	/*
	 * x86-64 __access_ok() optimizes size <= PAGE_SIZE to
	 * (ptr <= USER_PTR_MAX) without checking (ptr + size).  Enforce
	 * strict non-wrapping bounds below TASK_SIZE_MAX for both the
	 * control block and selector byte so neither can land on or
	 * straddle the top guard page (or non-canonical space under LAM).
	 */
	if (!untagged_tls || !untagged_sel ||
	    untagged_tls + tls_len < untagged_tls ||
	    untagged_tls + tls_len > TASK_SIZE_MAX ||
	    untagged_sel >= TASK_SIZE_MAX)
		return -EFAULT;

	return 0;
}

bool arch_syscall_user_dispatch_trampoline(struct syscall_user_dispatch *sd,
					   struct pt_regs *regs)
{
	struct syscall_user_dispatch_trampoline __user *tls =
		untagged_addr(sd->trampoline_tls);
	unsigned long saved_rip = instruction_pointer(regs);
	unsigned long saved_rflags = regs->flags;

	/*
	 * Fall back to standard SIGSYS delivery for 32-bit/compat CS/SS,
	 * CET User Shadow Stack enabled after registration, debugger
	 * single/block-stepping, or when TF/RF flags require a real trap
	 * and cannot exit via hardware SYSRETQ.
	 */
	if (unlikely(regs->cs != __USER_CS ||
		     regs->ss != __USER_DS ||
		     in_ia32_syscall() ||
		     shstk_is_enabled() ||
		     test_thread_flag(TIF_SINGLESTEP) ||
		     test_thread_flag(TIF_BLOCKSTEP) ||
		     (saved_rflags & (X86_EFLAGS_TF | X86_EFLAGS_RF))))
		return false;

	if (unlikely(put_user(saved_rip, &tls->saved_rip) ||
		     put_user(saved_rflags, &tls->saved_rflags) ||
		     put_user((char)SYSCALL_DISPATCH_FILTER_ALLOW,
			      untagged_addr(sd->selector)))) {
		force_exit_sig(SIGSEGV);
		return true;
	}

	/*
	 * Clear orig_ax after syscall_rollback() so a pending asynchronous
	 * signal delivered during syscall_exit_to_user_mode() cannot treat
	 * the rolled-back foreign syscall number in regs->ax as a
	 * restartable Linux errno (-ERESTARTSYS) and rewind trampoline_rip
	 * by 2 bytes.
	 */
	syscall_set_nr(current, regs, -1);

	/*
	 * Match regs->cx == regs->ip and regs->r11 == regs->flags so
	 * do_syscall_64() exits directly to sd->trampoline_rip via hardware
	 * SYSRETQ without signal frame construction or FPU/AVX clearing.
	 *
	 * Leave sd->on_dispatch set so syscall_exit_work() consumes and
	 * clears it via syscall_user_dispatch_clear_on_dispatch(),
	 * preventing unpaired PTRACE_SYSCALL, audit, or tracepoint exit
	 * events for a syscall that skipped syscall_trace_enter().
	 */
	instruction_pointer_set(regs, sd->trampoline_rip);
	regs->cx = sd->trampoline_rip;
	regs->r11 = saved_rflags;
	return true;
}
