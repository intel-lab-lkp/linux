/* SPDX-License-Identifier: GPL-2.0-only */

/*
 * Copyright (C) 2025 Feng Jiang <jiangfeng@kylinos.cn>
 */

#include <linux/linkage.h>
#include <asm/alternative-macros.h>
#include <asm/asm.h>
#include <asm/hwcap.h>

/* char *strrchr(const char *s, int c) */
SYM_FUNC_START(strrchr)
	/*
	 * Parameters
	 *	a0 - The string to be searched
	 *	a1 - The character to search for
	 *
	 * Returns
	 *	a0 - Address of last occurrence of 'c' or 0
	 */
	andi	a1, a1, 0xff
#if defined(CONFIG_RISCV_ISA_ZBB) && defined(CONFIG_TOOLCHAIN_HAS_ZBB)
	ALTERNATIVE("nop", "j .Lstrrchr_zbb", 0, RISCV_ISA_EXT_ZBB,
		    CONFIG_RISCV_ISA_ZBB)
#endif
	mv	t1, a0
	li	a0, 0
1:
	lbu	t0, 0(t1)
	bne	t0, a1, 2f
	mv	a0, t1
2:
	addi	t1, t1, 1
	bnez	t0, 1b
	ret

#if defined(CONFIG_RISCV_ISA_ZBB) && defined(CONFIG_TOOLCHAIN_HAS_ZBB)
	.option push
	.option arch,+zbb
.Lstrrchr_zbb:
	li	a2, 0
	addi	t1, a0, SZREG-1
	andi	t1, t1, -SZREG
	beq	a0, t1, .Lstrrchr_setup
.Lstrrchr_prefix:
	lbu	t0, 0(a0)
	bne	t0, a1, 3f
	mv	a2, a0
3:
	beqz	t0, .Lstrrchr_return
	addi	a0, a0, 1
	bne	a0, t1, .Lstrrchr_prefix
.Lstrrchr_setup:
#ifdef CONFIG_64BIT
	li	t2, 0x0101010101010101
#else
	li	t2, 0x01010101
#endif
	mul	t2, a1, t2
	li	t6, SZREG-1

	.p2align 3
.Lstrrchr_words:
	REG_L	t0, 0(a0)
	xor	t1, t0, t2
	orc.b	t1, t1
	orc.b	t3, t0
	not	t1, t1
	not	t3, t3
	bnez	t3, .Lstrrchr_end
	beqz	t1, .Lstrrchr_next
.Lstrrchr_record:
#ifdef CONFIG_CPU_BIG_ENDIAN
	ctz	t1, t1
#else
	clz	t1, t1
#endif
	srli	t1, t1, 3
	sub	t1, t6, t1
	add	a2, a0, t1
	bnez	t3, .Lstrrchr_return
.Lstrrchr_next:
	addi	a0, a0, SZREG
	j	.Lstrrchr_words

.Lstrrchr_end:
	/* Ignore matches after the first NUL in the final word. */
	li	t4, -1
#ifdef CONFIG_CPU_BIG_ENDIAN
	clz	t0, t3
	srl	t4, t4, t0
#else
	ctz	t0, t3
	sll	t4, t4, t0
#endif
	beqz	a1, .Lstrrchr_nul
	andn	t1, t1, t4
	bnez	t1, .Lstrrchr_record
.Lstrrchr_return:
	mv	a0, a2
	ret
.Lstrrchr_nul:
	srli	t0, t0, 3
	add	a0, a0, t0
	ret
	.option pop
#endif
SYM_FUNC_END(strrchr)

SYM_FUNC_ALIAS_WEAK(__pi_strrchr, strrchr)
EXPORT_SYMBOL(strrchr)
