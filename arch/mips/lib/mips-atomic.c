/*
 * This file is subject to the terms and conditions of the GNU General Public
 * License.  See the file "COPYING" in the main directory of this archive
 * for more details.
 *
 * Copyright (C) 1994-2000, 2003, 2006, 2007 Ralf Baechle (ralf@linux-mips.org)
 * Copyright (C) 1996 by Paul M. Antoine
 * Copyright (C) 1999, 2000 Silicon Graphics, Inc.
 * Copyright (C) 2000 MIPS Technologies, Inc.
 */
#include <asm/irqflags.h>
#include <asm/hazards.h>
#include <linux/bitops.h>
#include <linux/compiler.h>
#include <linux/irqflags.h>
#include <linux/preempt.h>
#include <linux/export.h>
#include <linux/stringify.h>

#if !defined(CONFIG_CPU_HAS_DIEI)

/*
 * For cli() we have to insert nops to make sure that the new value
 * has actually arrived in the status register before the end of this
 * macro.
 * R4000/R4400 need three nops, the R4600 two nops and the R10000 needs
 * no nops at all.
 */
/*
 * For TX49, operating only IE bit is not enough.
 *
 * If mfc0 $12 follows store and the mfc0 is last instruction of a
 * page and fetching the next instruction causes TLB miss, the result
 * of the mfc0 might wrongly contain EXL bit.
 *
 * ERT-TX49H2-027, ERT-TX49H3-012, ERT-TX49HL3-006, ERT-TX49H4-008
 *
 * Workaround: mask EXL bit of the result or place a nop before mfc0.
 */
notrace void arch_local_irq_disable(void)
{
	preempt_disable_notrace();

	__asm__ __volatile__(
	"	.set	push						\n"
	"	.set	noat						\n"
	"	mfc0	$1,$12						\n"
	"	ori	$1,0x1f						\n"
	"	xori	$1,0x1f						\n"
	"	.set	noreorder					\n"
	"	mtc0	$1,$12						\n"
	"	" __stringify(__irq_disable_hazard) "			\n"
	"	.set	pop						\n"
	: /* no outputs */
	: /* no inputs */
	: "memory");

	preempt_enable_notrace();
}
EXPORT_SYMBOL(arch_local_irq_disable);

notrace unsigned long arch_local_irq_save(void)
{
	unsigned long flags;

	preempt_disable_notrace();

	__asm__ __volatile__(
	"	.set	push						\n"
	"	.set	reorder						\n"
	"	.set	noat						\n"
	"	mfc0	%[flags], $12					\n"
	"	ori	$1, %[flags], 0x1f				\n"
	"	xori	$1, 0x1f					\n"
	"	.set	noreorder					\n"
	"	mtc0	$1, $12						\n"
	"	" __stringify(__irq_disable_hazard) "			\n"
	"	.set	pop						\n"
	: [flags] "=r" (flags)
	: /* no inputs */
	: "memory");

	preempt_enable_notrace();

	return flags;
}
EXPORT_SYMBOL(arch_local_irq_save);

notrace void arch_local_irq_restore(unsigned long flags)
{
	unsigned long __tmp1;

	preempt_disable_notrace();

	__asm__ __volatile__(
	"	.set	push						\n"
	"	.set	noreorder					\n"
	"	.set	noat						\n"
	"	mfc0	$1, $12						\n"
	"	andi	%[flags], 1					\n"
	"	ori	$1, 0x1f					\n"
	"	xori	$1, 0x1f					\n"
	"	or	%[flags], $1					\n"
	"	mtc0	%[flags], $12					\n"
	"	" __stringify(__irq_disable_hazard) "			\n"
	"	.set	pop						\n"
	: [flags] "=r" (__tmp1)
	: "0" (flags)
	: "memory");

	preempt_enable_notrace();
}
EXPORT_SYMBOL(arch_local_irq_restore);

#endif /* !CONFIG_CPU_HAS_DIEI */

/*
 * Keep the non-LL/SC bit operations here so the compiler can inline the
 * IRQ helpers above. Split the bit number before masking interrupts to
 * keep the word address calculation out of the critical section.
 */

/**
 * __mips_set_bit - Atomically set a bit in memory.  This is called by
 * set_bit() if it cannot find a faster solution.
 * @nr: the bit to set
 * @addr: the address to start counting from
 */
void __mips_set_bit(unsigned long nr, volatile unsigned long *addr)
{
	unsigned long flags;

	addr += BIT_WORD(nr);
	nr %= BITS_PER_LONG;
	raw_local_irq_save(flags);
	__set_bit(nr, addr);
	raw_local_irq_restore(flags);
}
EXPORT_SYMBOL(__mips_set_bit);

/**
 * __mips_clear_bit - Clears a bit in memory.  This is called by clear_bit() if
 * it cannot find a faster solution.
 * @nr: Bit to clear
 * @addr: Address to start counting from
 */
void __mips_clear_bit(unsigned long nr, volatile unsigned long *addr)
{
	unsigned long flags;

	addr += BIT_WORD(nr);
	nr %= BITS_PER_LONG;
	raw_local_irq_save(flags);
	__clear_bit(nr, addr);
	raw_local_irq_restore(flags);
}
EXPORT_SYMBOL(__mips_clear_bit);

/**
 * __mips_change_bit - Toggle a bit in memory. This is called by change_bit()
 * if it cannot find a faster solution.
 * @nr: Bit to change
 * @addr: Address to start counting from
 */
void __mips_change_bit(unsigned long nr, volatile unsigned long *addr)
{
	unsigned long flags;

	addr += BIT_WORD(nr);
	nr %= BITS_PER_LONG;
	raw_local_irq_save(flags);
	__change_bit(nr, addr);
	raw_local_irq_restore(flags);
}
EXPORT_SYMBOL(__mips_change_bit);

/**
 * __mips_test_and_set_bit_lock - Set a bit and return its old value.  This is
 * called by test_and_set_bit_lock() if it cannot find a faster solution.
 * @nr: Bit to set
 * @addr: Address to count from
 */
int __mips_test_and_set_bit_lock(unsigned long nr,
				 volatile unsigned long *addr)
{
	unsigned long flags;
	int res;

	addr += BIT_WORD(nr);
	nr %= BITS_PER_LONG;
	raw_local_irq_save(flags);
	res = __test_and_set_bit(nr, addr);
	raw_local_irq_restore(flags);

	return res;
}
EXPORT_SYMBOL(__mips_test_and_set_bit_lock);

/**
 * __mips_test_and_clear_bit - Clear a bit and return its old value.  This is
 * called by test_and_clear_bit() if it cannot find a faster solution.
 * @nr: Bit to clear
 * @addr: Address to count from
 */
int __mips_test_and_clear_bit(unsigned long nr, volatile unsigned long *addr)
{
	unsigned long flags;
	int res;

	addr += BIT_WORD(nr);
	nr %= BITS_PER_LONG;
	raw_local_irq_save(flags);
	res = __test_and_clear_bit(nr, addr);
	raw_local_irq_restore(flags);

	return res;
}
EXPORT_SYMBOL(__mips_test_and_clear_bit);

/**
 * __mips_test_and_change_bit - Change a bit and return its old value. This is
 * called by test_and_change_bit() if it cannot find a faster solution.
 * @nr: Bit to change
 * @addr: Address to count from
 */
int __mips_test_and_change_bit(unsigned long nr, volatile unsigned long *addr)
{
	unsigned long flags;
	int res;

	addr += BIT_WORD(nr);
	nr %= BITS_PER_LONG;
	raw_local_irq_save(flags);
	res = __test_and_change_bit(nr, addr);
	raw_local_irq_restore(flags);

	return res;
}
EXPORT_SYMBOL(__mips_test_and_change_bit);

bool __mips_xor_is_negative_byte(unsigned long mask,
				 volatile unsigned long *addr)
{
	unsigned long flags;
	unsigned long data;

	raw_local_irq_save(flags);
	data = *addr;
	*addr = data ^ mask;
	raw_local_irq_restore(flags);

	return (data & BIT(7)) != 0;
}
