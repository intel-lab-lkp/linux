// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2018 Nuvoton Technology corporation.
// Copyright 2018 Google, Inc.

#include <linux/linkage.h>
#include <linux/init.h>
#include <asm/assembler.h>
#include <asm/cp15.h>

.arch armv7-a

/*
 * The boot ROM does not start secondary CPUs in SVC mode, so we need to do that
 * here.
 */
ENTRY(npcm7xx_secondary_startup)
	safe_svcmode_maskall r0

	b	secondary_startup
ENDPROC(npcm7xx_secondary_startup)

#ifdef CONFIG_HOTPLUG_CPU
/*
 * void npcm7xx_cpu_park(unsigned long phys_reset, unsigned long rom_addr)
 *
 * Exit cache coherency and jump back to the boot ROM reset vector via
 * cpu_reset() in the identity mapping.  Must be called after
 * setup_mm_for_reboot() with IRQs and FIQs disabled, and must not access
 * memory or the stack once SCTLR.C is cleared.
 */
ENTRY(npcm7xx_cpu_park)
	mov	r7, r0
	mov	r8, r1

	mrc	p15, 0, r0, c1, c0, 0
	bic	r0, r0, #(CR_I | CR_Z)
	bic	r0, r0, #(CR_C | CR_A)
	mcr	p15, 0, r0, c1, c0, 0
	isb

	bl	v7_flush_dcache_louis

	mrc	p15, 0, r0, c1, c0, 1
	bic	r0, r0, #(1 << 6)		@ clear ACTLR.SMP
	mcr	p15, 0, r0, c1, c0, 1

	mov	r0, #0
	mcr	p15, 0, r0, c7, c5, 0		@ ICIALLU
	mcr	p15, 0, r0, c7, c5, 6		@ BPIALL
	dsb
	isb

	mov	r0, r8
	mov	r1, #0
	bx	r7
ENDPROC(npcm7xx_cpu_park)
#endif
