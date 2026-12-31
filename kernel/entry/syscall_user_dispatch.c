// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2020 Collabora Ltd.
 */
#include <linux/elf.h>
#include <linux/entry-common.h>
#include <linux/mm.h>
#include <linux/prctl.h>
#include <linux/ptrace.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/sched/signal.h>
#include <linux/sched/task_stack.h>
#include <linux/signal.h>
#include <linux/syscall_user_dispatch.h>
#include <linux/sysctl.h>
#include <linux/uaccess.h>

#include <asm/syscall.h>

static bool syscall_user_dispatch_allowed __read_mostly = true;

int __weak arch_validate_sud_trampoline(struct task_struct *task,
					unsigned long rip,
					unsigned long untagged_tls,
					unsigned long untagged_sel)
{
	return -EOPNOTSUPP;
}

bool __weak arch_syscall_user_dispatch_trampoline(struct syscall_user_dispatch *sd,
						  struct pt_regs *regs)
{
	return false;
}

static void trigger_sigsys(struct pt_regs *regs)
{
	struct kernel_siginfo info;

	clear_siginfo(&info);
	info.si_signo = SIGSYS;
	info.si_code = SYS_USER_DISPATCH;
	info.si_call_addr = (void __user *)KSTK_EIP(current);
	info.si_errno = 0;
	info.si_arch = syscall_get_arch(current);
	info.si_syscall = syscall_get_nr(current, regs);

	force_sig_info(&info);
}

bool syscall_user_dispatch(struct pt_regs *regs)
{
	struct syscall_user_dispatch *sd = &current->syscall_dispatch;
	char state;

	if (likely(instruction_pointer(regs) - sd->offset < sd->len))
		return false;

	if (unlikely(arch_syscall_is_vdso_sigreturn(regs)))
		return false;

	if (likely(sd->selector)) {
		if (unlikely(get_user(state, untagged_addr(sd->selector)))) {
			sd->on_dispatch = true;
			force_exit_sig(SIGSEGV);
			return true;
		}

		if (likely(state == SYSCALL_DISPATCH_FILTER_ALLOW))
			return false;

		if (state != SYSCALL_DISPATCH_FILTER_BLOCK) {
			sd->on_dispatch = true;
			force_exit_sig(SIGSYS);
			return true;
		}
	}

	sd->on_dispatch = true;
	syscall_rollback(current, regs);
	if (sd->trampoline_tls &&
	    arch_syscall_user_dispatch_trampoline(sd, regs))
		return true;

	trigger_sigsys(regs);

	return true;
}

static int task_set_syscall_user_dispatch(struct task_struct *task, unsigned long mode,
					  unsigned long offset, unsigned long len,
					  char __user *selector)
{
	struct syscall_user_dispatch_trampoline __user *tramp_tls = NULL;
	unsigned long tramp_rip = 0;
	int ret;

	switch (mode) {
	case PR_SYS_DISPATCH_OFF:
		if (offset || len || selector)
			return -EINVAL;
		break;
	case PR_SYS_DISPATCH_EXCLUSIVE_ON:
		/*
		 * Validate the direct dispatcher region just for basic
		 * sanity against overflow and a 0-sized dispatcher
		 * region.  If the user is able to submit a syscall from
		 * an address, that address is obviously valid.
		 */
		if (offset && offset + len <= offset)
			return -EINVAL;
		break;
	case PR_SYS_DISPATCH_INCLUSIVE_ON:
		if (len == 0 || offset + len <= offset)
			return -EINVAL;
		/*
		 * Invert the range, the check in syscall_user_dispatch()
		 * supports wrap-around.
		 */
		offset = offset + len;
		len = -len;
		break;
	case PR_SYS_DISPATCH_TRAMPOLINE_ON: {
		struct syscall_user_dispatch_trampoline cfg;
		void __user *untagged_tls;
		void __user *untagged_sel;

		/*
		 * Cross-task ptrace configuration cannot use copy_from_user()
		 * or untagged_addr() against current->mm.
		 */
		if (task != current)
			return -EINVAL;
		if (!syscall_user_dispatch_allowed)
			return -EPERM;
		if (!selector)
			return -EFAULT;

		tramp_tls = (struct syscall_user_dispatch_trampoline __user *)selector;
		untagged_tls = untagged_addr(tramp_tls);
		if (!untagged_tls ||
		    (unsigned long)untagged_tls + sizeof(*tramp_tls) <
		    (unsigned long)untagged_tls ||
		    !access_ok(untagged_tls, sizeof(*tramp_tls)))
			return -EFAULT;
		if (copy_from_user(&cfg, untagged_tls, sizeof(cfg)))
			return -EFAULT;

		if (cfg.reserved)
			return -EINVAL;

		switch (cfg.flags) {
		case PR_SYS_DISPATCH_EXCLUSIVE_ON:
			if (offset && offset + len <= offset)
				return -EINVAL;
			break;
		case PR_SYS_DISPATCH_INCLUSIVE_ON:
			if (len == 0 || offset + len <= offset)
				return -EINVAL;
			offset = offset + len;
			len = -len;
			break;
		default:
			return -EINVAL;
		}

		if (!cfg.selector_ptr || !cfg.trampoline_rip)
			return -EINVAL;

		if (cfg.selector_ptr != (uintptr_t)cfg.selector_ptr ||
		    cfg.trampoline_rip != (unsigned long)cfg.trampoline_rip)
			return -EFAULT;

		selector = (char __user *)(uintptr_t)cfg.selector_ptr;
		untagged_sel = untagged_addr(selector);
		if (!untagged_sel || !access_ok(untagged_sel, sizeof(*selector)))
			return -EFAULT;

		ret = arch_validate_sud_trampoline(task,
						   (unsigned long)cfg.trampoline_rip,
						   (unsigned long)untagged_tls,
						   (unsigned long)untagged_sel);
		if (ret)
			return ret;

		tramp_rip = (unsigned long)cfg.trampoline_rip;
		break;
	}
	default:
		return -EINVAL;
	}

	/* Arming can be denied at runtime via sysctl, disarming is allowed */
	if (mode != PR_SYS_DISPATCH_OFF && !syscall_user_dispatch_allowed)
		return -EPERM;

	/*
	 * access_ok() will clear memory tags for tagged addresses
	 * if current has memory tagging enabled.
	 *
	 * To enable a tracer to set a tracees selector the
	 * selector address must be untagged for access_ok(),
	 * otherwise an untagged tracer will always fail to set a
	 * tagged tracees selector.
	 */
	if (mode != PR_SYS_DISPATCH_OFF && selector &&
		!access_ok(untagged_addr(selector), sizeof(*selector)))
		return -EFAULT;

	task->syscall_dispatch.selector = selector;
	task->syscall_dispatch.offset = offset;
	task->syscall_dispatch.len = len;
	task->syscall_dispatch.trampoline_tls = tramp_tls;
	task->syscall_dispatch.trampoline_rip = tramp_rip;
	task->syscall_dispatch.on_dispatch = false;

	if (mode != PR_SYS_DISPATCH_OFF)
		set_task_syscall_work(task, SYSCALL_USER_DISPATCH);
	else
		clear_task_syscall_work(task, SYSCALL_USER_DISPATCH);

	return 0;
}

int set_syscall_user_dispatch(unsigned long mode, unsigned long offset,
			      unsigned long len, char __user *selector)
{
	return task_set_syscall_user_dispatch(current, mode, offset, len, selector);
}

int syscall_user_dispatch_get_config(struct task_struct *task, unsigned long size,
				     void __user *data)
{
	struct syscall_user_dispatch *sd = &task->syscall_dispatch;

	if (size == sizeof(struct ptrace_sud_config)) {
		struct ptrace_sud_config cfg;

		if (sd->trampoline_tls)
			return -EOPNOTSUPP;

		if (test_task_syscall_work(task, SYSCALL_USER_DISPATCH))
			cfg.mode = PR_SYS_DISPATCH_ON;
		else
			cfg.mode = PR_SYS_DISPATCH_OFF;

		cfg.offset = sd->offset;
		cfg.len = sd->len;
		cfg.selector = (__u64)(uintptr_t)sd->selector;

		if (copy_to_user(data, &cfg, sizeof(cfg)))
			return -EFAULT;

		return 0;
	}

	if (size == sizeof(struct ptrace_sud_config_v2)) {
		struct ptrace_sud_config_v2 cfg2;

		if (!test_task_syscall_work(task, SYSCALL_USER_DISPATCH))
			cfg2.mode = PR_SYS_DISPATCH_OFF;
		else if (sd->trampoline_tls)
			cfg2.mode = PR_SYS_DISPATCH_TRAMPOLINE_ON;
		else
			cfg2.mode = PR_SYS_DISPATCH_ON;

		cfg2.offset = sd->offset;
		cfg2.len = sd->len;
		cfg2.selector = (__u64)(uintptr_t)sd->selector;
		cfg2.trampoline_tls = (__u64)(uintptr_t)sd->trampoline_tls;
		cfg2.trampoline_rip = sd->trampoline_rip;

		if (copy_to_user(data, &cfg2, sizeof(cfg2)))
			return -EFAULT;

		return 0;
	}

	return -EINVAL;
}

static int task_set_sud_trampoline_ptrace(struct task_struct *task,
					  const struct ptrace_sud_config_v2 *cfg2)
{
	struct syscall_user_dispatch_trampoline __user *tramp_tls;
	struct mm_struct *mm;
	void __user *untagged_tls;
	void __user *untagged_sel;
	char __user *selector;
	unsigned long tramp_rip;
	int ret;

	if (!syscall_user_dispatch_allowed)
		return -EPERM;

	if (!cfg2->selector || !cfg2->trampoline_tls || !cfg2->trampoline_rip)
		return -EINVAL;

	if (cfg2->offset && cfg2->len == 0)
		return -EINVAL;

	if (cfg2->selector != (uintptr_t)cfg2->selector ||
	    cfg2->offset != (unsigned long)cfg2->offset ||
	    cfg2->len != (unsigned long)cfg2->len ||
	    cfg2->trampoline_tls != (uintptr_t)cfg2->trampoline_tls ||
	    cfg2->trampoline_rip != (unsigned long)cfg2->trampoline_rip)
		return -EFAULT;

	selector = (char __user *)(uintptr_t)cfg2->selector;
	tramp_tls = (struct syscall_user_dispatch_trampoline __user *)
		(uintptr_t)cfg2->trampoline_tls;
	tramp_rip = (unsigned long)cfg2->trampoline_rip;

	mm = get_task_mm(task);
	if (!mm)
		return -ESRCH;
	mmap_read_lock(mm);
	untagged_tls = untagged_addr_remote(mm, tramp_tls);
	untagged_sel = untagged_addr_remote(mm, selector);
	mmap_read_unlock(mm);
	mmput(mm);

	if (!untagged_tls || !untagged_sel ||
	    (unsigned long)untagged_tls + sizeof(*tramp_tls) <
	    (unsigned long)untagged_tls ||
	    !access_ok(untagged_tls, sizeof(*tramp_tls)) ||
	    !access_ok(untagged_sel, sizeof(*selector)))
		return -EFAULT;

	ret = arch_validate_sud_trampoline(task, tramp_rip,
					   (unsigned long)untagged_tls,
					   (unsigned long)untagged_sel);
	if (ret)
		return ret;

	task->syscall_dispatch.selector = selector;
	task->syscall_dispatch.offset = (unsigned long)cfg2->offset;
	task->syscall_dispatch.len = (unsigned long)cfg2->len;
	task->syscall_dispatch.trampoline_tls = tramp_tls;
	task->syscall_dispatch.trampoline_rip = tramp_rip;
	task->syscall_dispatch.on_dispatch = false;
	set_task_syscall_work(task, SYSCALL_USER_DISPATCH);
	return 0;
}

int syscall_user_dispatch_set_config(struct task_struct *task, unsigned long size,
				     void __user *data)
{
	if (size == sizeof(struct ptrace_sud_config)) {
		struct ptrace_sud_config cfg;

		if (copy_from_user(&cfg, data, sizeof(cfg)))
			return -EFAULT;

		return task_set_syscall_user_dispatch(task, cfg.mode, cfg.offset,
						      cfg.len,
						      (char __user *)(uintptr_t)cfg.selector);
	}

	if (size == sizeof(struct ptrace_sud_config_v2)) {
		struct ptrace_sud_config_v2 cfg2;

		if (copy_from_user(&cfg2, data, sizeof(cfg2)))
			return -EFAULT;

		if (cfg2.mode == PR_SYS_DISPATCH_TRAMPOLINE_ON)
			return task_set_sud_trampoline_ptrace(task, &cfg2);

		if (cfg2.trampoline_tls || cfg2.trampoline_rip)
			return -EINVAL;

		if (cfg2.mode != (unsigned long)cfg2.mode)
			return -EINVAL;

		if (cfg2.offset != (unsigned long)cfg2.offset ||
		    cfg2.len != (unsigned long)cfg2.len ||
		    cfg2.selector != (uintptr_t)cfg2.selector)
			return -EFAULT;

		return task_set_syscall_user_dispatch(task,
						      (unsigned long)cfg2.mode,
						      (unsigned long)cfg2.offset,
						      (unsigned long)cfg2.len,
						      (char __user *)(uintptr_t)cfg2.selector);
	}

	return -EINVAL;
}

#ifdef CONFIG_SYSCTL
static const struct ctl_table syscall_user_dispatch_sysctls[] = {
	{
		.procname	= "syscall_user_dispatch",
		.data		= &syscall_user_dispatch_allowed,
		.maxlen		= sizeof(syscall_user_dispatch_allowed),
		.mode		= 0644,
		.proc_handler	= proc_dobool,
	},
};

static int __init syscall_user_dispatch_sysctl_init(void)
{
	register_sysctl_init("kernel", syscall_user_dispatch_sysctls);
	return 0;
}
late_initcall(syscall_user_dispatch_sysctl_init);
#endif /* CONFIG_SYSCTL */
