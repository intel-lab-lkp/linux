/* SPDX-License-Identifier: GPL-2.0-only */

#include <linux/linkage.h>
#include <asm/alternative-macros.h>
#include <asm/hwcap.h>

/* int memcmp(const void *s1, const void *s2, size_t n) */
SYM_FUNC_START(memcmp)
	li	t0, 8
	bltu	a2, t0, .Lbytes

#ifndef CONFIG_HAVE_EFFICIENT_UNALIGNED_ACCESS
	/* Align both pointers when their offsets within a word match. */
	andi	t0, a0, 7
	andi	t1, a1, 7
	bne	t0, t1, .Lbytes
	beqz	t0, .Lwords
	li	t1, 8
	sub	t0, t1, t0
	sub	a2, a2, t0
.Lprefix:
	lbu	t1, 0(a0)
	lbu	t2, 0(a1)
	bne	t1, t2, .Lbyte_diff
	addi	a0, a0, 1
	addi	a1, a1, 1
	addi	t0, t0, -1
	bnez	t0, .Lprefix
#endif

.Lwords:
	srli	a3, a2, 4
	andi	a2, a2, 15
	beqz	a3, .Ltail
.Lword_loop:
	ld	a4, 0(a0)
	ld	a5, 0(a1)
	bne	a4, a5, .Lword_diff
	ld	a4, 8(a0)
	ld	a5, 8(a1)
	bne	a4, a5, .Lsecond_word_diff
	addi	a0, a0, 16
	addi	a1, a1, 16
	addi	a3, a3, -1
	bnez	a3, .Lword_loop

.Ltail:
	li	t4, 8
	bltu	a2, t4, .Lbytes
	ld	a4, 0(a0)
	ld	a5, 0(a1)
	bne	a4, a5, .Lword_diff
	addi	a0, a0, 8
	addi	a1, a1, 8
	addi	a2, a2, -8

.Lbytes:
	beqz	a2, .Lequal
.Lbyte_loop:
	lbu	t1, 0(a0)
	lbu	t2, 0(a1)
	bne	t1, t2, .Lbyte_diff
	addi	a0, a0, 1
	addi	a1, a1, 1
	addi	a2, a2, -1
	bnez	a2, .Lbyte_loop
.Lequal:
	li	a0, 0
	ret
.Lbyte_diff:
	sub	a0, t1, t2
	ret

.Lsecond_word_diff:
	addi	a0, a0, 8
	addi	a1, a1, 8
.Lword_diff:
#if defined(CONFIG_RISCV_ISA_ZBB) && defined(CONFIG_TOOLCHAIN_HAS_ZBB)
	ALTERNATIVE("nop", "j .Lword_diff_zbb", 0, RISCV_ISA_EXT_ZBB,
		    CONFIG_RISCV_ISA_ZBB)
#endif
	li	a2, 8
	j	.Lbyte_loop

#if defined(CONFIG_RISCV_ISA_ZBB) && defined(CONFIG_TOOLCHAIN_HAS_ZBB)
	.option push
	.option arch,+zbb
.Lword_diff_zbb:
	/* Put the earliest byte at the most significant end for SLTU. */
#ifndef CONFIG_CPU_BIG_ENDIAN
	rev8	a4, a4
	rev8	a5, a5
#endif
	sltu	a0, a4, a5
	neg	a0, a0
	ori	a0, a0, 1
	ret
	.option pop
#endif
SYM_FUNC_END(memcmp)
EXPORT_SYMBOL(memcmp)
