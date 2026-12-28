// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2023 SiFive
 */

#include <linux/export.h>
#include <linux/preempt.h>

#include <asm/csr.h>
#include <asm/fpu.h>
#include <asm/processor.h>
#include <asm/switch_to.h>

void kernel_fpu_begin(void)
{
	struct pt_regs *regs = task_pt_regs(current);

	preempt_disable();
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
