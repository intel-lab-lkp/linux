/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * All CPUs will wake up on an SGI. Wait in the holding pen until
 * bcmbca_cpu_release matches the MPIDR.
 *
 * Based on arch/arm/mach-versatile/headsmp.S
 */
#include <linux/linkage.h>
#include <asm/assembler.h>

	.arm
ENTRY(bcmbca_secondary_startup)
 ARM_BE8(setend	be)
 THUMB(	badr	r9, 1f		)
 THUMB(	bx	r9		)
 THUMB(	.thumb			)
 THUMB(1:			)
	mrc	p15, 0, r0, c0, c0, 5
	bic	r0, #0xff000000
	adr_l	r6, bcmbca_cpu_release
pen:	ldr	r7, [r6]
	cmp	r7, r0
	bne	pen

	b	secondary_startup
ENDPROC(bcmbca_secondary_startup)
