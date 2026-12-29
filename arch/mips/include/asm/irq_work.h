/* SPDX-License-Identifier: GPL-2.0 */

#ifndef _ASM_MIPS_IRQ_WORK_H
#define _ASM_MIPS_IRQ_WORK_H
static inline bool arch_irq_work_has_interrupt(void)
{
	return IS_ENABLED(CONFIG_SMP) &&
	       (IS_ENABLED(CONFIG_MACH_LOONGSON64) ||
		IS_ENABLED(CONFIG_CAVIUM_OCTEON_SOC));
}
#endif /* _ASM_MIPS_IRQ_WORK_H */
