/* SPDX-License-Identifier: GPL-2.0-only */
#include "aspeed_ast2600_ssp_layout.h"

#ifndef SSP_RUN_ID
#define SSP_RUN_ID 1
#endif

.syntax unified
.cpu cortex-m3
.thumb

.section .vectors, "a", %progbits
.word AST2600_SSP_STACK_TOP
.word reset_handler
.rept 14
.word default_handler
.endr

.section .text, "ax", %progbits
.global reset_handler
.thumb_func
reset_handler:
	ldr	r0, =AST2600_SSP_COUNTER
	movs	r1, #0
	str	r1, [r0]
	dmb	sy
	ldr	r2, =AST2600_SSP_RUN_ID
	ldr	r3, =SSP_RUN_ID
	str	r3, [r2]
	dmb	sy
1:
	adds	r1, #1
	str	r1, [r0]
	b	1b

.thumb_func
default_handler:
	b	default_handler

.ltorg
