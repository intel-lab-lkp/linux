/* SPDX-License-Identifier: GPL-2.0-only */

/*
 * Copyright (C) 2025 Feng Jiang <jiangfeng@kylinos.cn>
 */

#include <linux/linkage.h>
#include <asm/alternative-macros.h>
#include <asm/asm.h>
#include <asm/hwcap.h>

/* char *strchr(const char *s, int c) */
SYM_FUNC_START(strchr)
	/*
	 * Parameters
	 *   a0 - The string to be searched
	 *   a1 - The character to search for
	 *
	 * Returns
	 *   a0 - Address of first occurrence of 'c' or 0
	 */
	andi	a1, a1, 0xff
#if defined(CONFIG_RISCV_ISA_ZBB) && defined(CONFIG_TOOLCHAIN_HAS_ZBB)
	/* A match in the first byte needs no word setup. */
	lbu	t0, 0(a0)
	beq	t0, a1, 2f
	beqz	t0, .Lstrchr_miss
	andi	t1, a0, SZREG-1
	bnez	t1, .Lstrchr_byte_next
	ALTERNATIVE("nop", "j .Lstrchr_zbb", 0, RISCV_ISA_EXT_ZBB,
		    CONFIG_RISCV_ISA_ZBB)
.Lstrchr_byte_next:
	addi	a0, a0, 1
#endif
1:
	lbu	t0, 0(a0)
	beq	t0, a1, 2f
	addi	a0, a0, 1
	bnez	t0, 1b
	li	a0, 0
2:
	ret

#if defined(CONFIG_RISCV_ISA_ZBB) && defined(CONFIG_TOOLCHAIN_HAS_ZBB)
	.option push
	.option arch,+zbb
.Lstrchr_zbb:
#ifdef CONFIG_64BIT
	li	t2, 0x0101010101010101
#else
	li	t2, 0x01010101
#endif
	mul	t2, a1, t2
	li	t3, -1

	/* Stop at the first matching byte or NUL. */
	.p2align 3
.Lstrchr_words:
	REG_L	t0, 0(a0)
	xor	t1, t0, t2
	orc.b	t1, t1
	orc.b	t0, t0
	and	t1, t1, t0
	bne	t1, t3, .Lstrchr_match
	addi	a0, a0, SZREG
	j	.Lstrchr_words
.Lstrchr_match:
	not	t1, t1
#ifdef CONFIG_CPU_BIG_ENDIAN
	clz	t1, t1
#else
	ctz	t1, t1
#endif
	srli	t1, t1, 3
	add	a0, a0, t1
	lbu	t0, 0(a0)
	beq	t0, a1, 2b
.Lstrchr_miss:
	li	a0, 0
	ret
	.option pop
#endif
SYM_FUNC_END(strchr)

SYM_FUNC_ALIAS_WEAK(__pi_strchr, strchr)
EXPORT_SYMBOL(strchr)
