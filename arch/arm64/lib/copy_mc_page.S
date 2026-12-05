/* SPDX-License-Identifier: GPL-2.0-only */

#include <linux/linkage.h>
#include <linux/const.h>
#include <asm/assembler.h>
#include <asm/page.h>
#include <asm/cpufeature.h>
#include <asm/alternative.h>
#include <asm/asm-extable.h>
#include <asm/asm-uaccess.h>

/*
 * Copy a page from src to dest (both are page aligned) with memory error safe
 *
 * Parameters:
 *	x0 - dest
 *	x1 - src
 * Returns:
 *	x0 - Return 0 on success, or -EFAULT for a supported source SEA.
 */
	.macro ldp1 reg1, reg2, ptr, val
	KERNEL_SEA(9998f, ldp \reg1, \reg2, [\ptr, \val])
	.endm

	.macro cpy1 dst, src, count
	.arch_extension mops
	KERNEL_SEA(9998f, cpypwn [\dst]!, [\src]!, \count!)
	KERNEL_SEA(9998f, cpymwn [\dst]!, [\src]!, \count!)
	KERNEL_SEA(9998f, cpyewn [\dst]!, [\src]!, \count!)
	.endm

SYM_FUNC_START(__pi_copy_mc_page)
#include "copy_page_template.S"

	mov x0, #0
	ret

9998:	mov x0, #-EFAULT
	ret

SYM_FUNC_END(__pi_copy_mc_page)
SYM_FUNC_ALIAS(copy_mc_page, __pi_copy_mc_page)
EXPORT_SYMBOL(copy_mc_page)
