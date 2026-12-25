/* SPDX-License-Identifier: GPL-2.0-only */

#include <linux/linkage.h>
#include <asm/alternative-macros.h>
#include <asm/asm.h>
#include <asm/hwcap.h>

#if __riscv_xlen == 64
#define REPEAT_BYTE_01	0x0101010101010101
#else
#define REPEAT_BYTE_01	0x01010101
#endif

/* void *memchr(const void *s, int c, size_t n) */
SYM_FUNC_START(memchr)
	andi	a1, a1, 0xff
	li	t0, 64
	bltu	a2, t0, .Lbytes
	ALTERNATIVE("nop", "j .Lzbb", 0, RISCV_ISA_EXT_ZBB,
		    CONFIG_RISCV_ISA_ZBB)

.Lbytes:
	beqz	a2, .Lnot_found
.Lbyte_loop:
	lbu	t0, 0(a0)
	beq	t0, a1, .Lreturn
	addi	a0, a0, 1
	addi	a2, a2, -1
	bnez	a2, .Lbyte_loop
.Lnot_found:
	li	a0, 0
.Lreturn:
	ret

	.option push
	.option arch,+zbb
.Lzbb:
	/* Align the pointer using bytes from the start of the buffer. */
	neg	t0, a0
	andi	t0, t0, SZREG-1
	beqz	t0, .Lword_setup
	sub	a2, a2, t0
.Lprefix:
	lbu	t1, 0(a0)
	beq	t1, a1, .Lreturn
	addi	a0, a0, 1
	addi	t0, t0, -1
	bnez	t0, .Lprefix

.Lword_setup:
	li	t1, REPEAT_BYTE_01
	mul	t1, a1, t1
	srli	t2, a2, LGREG
	andi	a2, a2, SZREG-1
	li	t3, -1
.Lword_loop:
	REG_L	t0, 0(a0)
	xor	t0, t0, t1
	orc.b	t0, t0
	bne	t0, t3, .Lmatch
	addi	a0, a0, SZREG
	addi	t2, t2, -1
	bnez	t2, .Lword_loop
	j	.Lbytes

.Lmatch:
	/* A matching byte is zero in the ORC.B result. */
	not	t0, t0
#ifdef CONFIG_CPU_BIG_ENDIAN
	clz	t0, t0
#else
	ctz	t0, t0
#endif
	srli	t0, t0, 3
	add	a0, a0, t0
	ret
	.option pop
SYM_FUNC_END(memchr)
EXPORT_SYMBOL(memchr)
