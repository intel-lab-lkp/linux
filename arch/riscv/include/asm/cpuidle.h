/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2021 Allwinner Ltd
 * Copyright (C) 2021 Western Digital Corporation or its affiliates.
 */

#ifndef _ASM_RISCV_CPUIDLE_H
#define _ASM_RISCV_CPUIDLE_H

#include <asm/barrier.h>
#include <asm/processor.h>

static inline void riscv_zawrs_idle(void)
{
	if (!current_set_polling_and_test()) {
		unsigned long *flags = &current_thread_info()->flags;
		unsigned long tmp;
		/*
		 * Add mb() here to ensure that all
		 * IO/MEM accesses are completed prior
		 * to entering idle state.
		 */
		mb();

#ifdef CONFIG_32BIT
		asm volatile(
		"	lr.w	%0, %1\n"
		"	and	%0, %0, %2\n"
		"	bnez	%0, 1f\n"
			ZAWRS_WRS_NTO "\n"
		"1:"
		: "=&r" (tmp), "+A" (*(u32 *)flags)
		: "r" (_TIF_NEED_RESCHED)
		: "memory");
#else
		asm volatile(
		"	lr.d	%0, %1\n"
		"	and	%0, %0, %2\n"
		"	bnez	%0, 1f\n"
			ZAWRS_WRS_NTO "\n"
		"1:"
		: "=&r" (tmp), "+A" (*(u64 *)flags)
		: "r" (_TIF_NEED_RESCHED)
		: "memory");
#endif
	}
}

static inline void riscv_wfi_idle(void)
{
	/*
	 * Add mb() here to ensure that all
	 * IO/MEM accesses are completed prior
	 * to entering WFI.
	 */
	mb();
	wait_for_interrupt();
}

static inline void cpu_do_idle(void)
{
	if (IS_ENABLED(CONFIG_RISCV_ISA_ZAWRS) &&
	    riscv_has_extension_likely(RISCV_ISA_EXT_ZAWRS)) {
		riscv_zawrs_idle();
		return;
	}

	riscv_wfi_idle();
}

#endif
