/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2012 Regents of the University of California
 */

#ifndef _ASM_RISCV_IRQFLAGS_H
#define _ASM_RISCV_IRQFLAGS_H

#include <asm/csr.h>
#include <asm/pvm_pvcs.h>

/* read interrupt enabled status */
static inline unsigned long arch_local_save_flags(void)
{
#ifdef CONFIG_PVM_GUEST
	if (READ_ONCE(pvm_pvcs_available)) {
		unsigned long fl;

		if (pvm_pvcs_save_flags(&fl))
			return fl;
	}
#endif
	return csr_read(CSR_STATUS);
}

/* unconditionally enable interrupts */
static inline void arch_local_irq_enable(void)
{
#ifdef CONFIG_PVM_GUEST
	if (READ_ONCE(pvm_pvcs_available) && pvm_pvcs_irq_enable())
		return;
#endif
	csr_set(CSR_STATUS, SR_IE);
}

/* unconditionally disable interrupts */
static inline void arch_local_irq_disable(void)
{
#ifdef CONFIG_PVM_GUEST
	if (READ_ONCE(pvm_pvcs_available) && pvm_pvcs_irq_disable())
		return;
#endif
	csr_clear(CSR_STATUS, SR_IE);
}

/* get status and disable interrupts */
static inline unsigned long arch_local_irq_save(void)
{
#ifdef CONFIG_PVM_GUEST
	if (READ_ONCE(pvm_pvcs_available)) {
		unsigned long flags;

		if (pvm_pvcs_irq_save(&flags))
			return flags;
	}
#endif
	return csr_read_clear(CSR_STATUS, SR_IE);
}

/* test flags */
static inline int arch_irqs_disabled_flags(unsigned long flags)
{
	return !(flags & SR_IE);
}

/* test hardware interrupt enable bit */
static inline int arch_irqs_disabled(void)
{
#ifdef CONFIG_PVM_GUEST
	if (READ_ONCE(pvm_pvcs_available)) {
		int ret = pvm_pvcs_irqs_disabled();

		if (ret >= 0)
			return ret;
	}
#endif
	return arch_irqs_disabled_flags(arch_local_save_flags());
}

/* set interrupt enabled status */
static inline void arch_local_irq_restore(unsigned long flags)
{
#ifdef CONFIG_PVM_GUEST
	if (READ_ONCE(pvm_pvcs_available)) {
		if (flags & SR_IE)
			arch_local_irq_enable();
		else
			arch_local_irq_disable();
		return;
	}
#endif
	csr_set(CSR_STATUS, flags & SR_IE);
}

#endif /* _ASM_RISCV_IRQFLAGS_H */
