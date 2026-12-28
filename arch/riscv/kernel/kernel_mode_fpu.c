// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2023 SiFive
 */

#include <linux/export.h>
#include <linux/kvm_types.h>
#include <linux/percpu.h>
#include <linux/preempt.h>
#include <linux/sched/task.h>

#include <asm/csr.h>
#include <asm/fpu.h>
#include <asm/processor.h>
#include <asm/switch_to.h>

static DEFINE_PER_CPU(struct task_struct *, riscv_fstate_owner);

static unsigned int fstate_task_cpu(struct task_struct *task)
{
#ifdef CONFIG_SMP
	return READ_ONCE(task->thread.prev_cpu);
#else
	return 0;
#endif
}

static void fstate_set_owner(struct task_struct *task)
{
	struct task_struct **owner = this_cpu_ptr(&riscv_fstate_owner);
	struct task_struct *old;

	if (READ_ONCE(*owner) == task)
		return;

	if (task)
		get_task_struct(task);
	old = xchg(owner, task);
	if (old)
		put_task_struct(old);
}

void riscv_fpu_invalidate_cpu(void)
{
	fstate_set_owner(NULL);
}

void riscv_fpu_invalidate_task(struct task_struct *task)
{
	unsigned int cpu = fstate_task_cpu(task);

	if (cpu < nr_cpu_ids &&
	    cmpxchg(&per_cpu(riscv_fstate_owner, cpu), task, NULL) == task)
		put_task_struct(task);
}

void riscv_fpu_prepare_guest(void)
{
	riscv_fpu_invalidate_cpu();
}
EXPORT_SYMBOL_FOR_KVM(riscv_fpu_prepare_guest);

noinline void riscv_fpu_save_and_record(struct task_struct *task,
				       struct pt_regs *regs)
{
	fstate_save_preempt_off(task, regs);
	fstate_set_owner(task->flags & PF_EXITING ? NULL : task);
}

noinline void riscv_fpu_restore_or_reuse(struct task_struct *task,
					struct pt_regs *regs)
{
	if (READ_ONCE(*this_cpu_ptr(&riscv_fstate_owner)) == task &&
	    fstate_task_cpu(task) == smp_processor_id())
		return;

	fstate_set_owner(NULL);
	__fstate_restore(task);
	__fstate_clean(regs);
}

void kernel_fpu_begin(void)
{
	struct pt_regs *regs = task_pt_regs(current);

	preempt_disable();
	riscv_fpu_invalidate_cpu();
	csr_set(CSR_STATUS, SR_FS);
	if ((regs->status & SR_FS) == SR_FS_DIRTY) {
		__fstate_save_fs_on(current);
		__fstate_clean(regs);
	}
}
EXPORT_SYMBOL_GPL(kernel_fpu_begin);

void kernel_fpu_end(void)
{
	struct pt_regs *regs = task_pt_regs(current);

	if ((regs->status & SR_FS) != SR_FS_OFF) {
		__fstate_restore_fs_on(current);
		__fstate_clean(regs);
	}
	csr_clear(CSR_STATUS, SR_FS);
	preempt_enable();
}
EXPORT_SYMBOL_GPL(kernel_fpu_end);
