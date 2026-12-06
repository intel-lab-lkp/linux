/* SPDX-License-Identifier: GPL-2.0-only */
#include "aspeed_ast2600_ssp_layout.h"

ENTRY(reset_handler)

PHDRS
{
	image PT_LOAD FLAGS(5);
}

SECTIONS
{
	.vectors AST2600_SSP_VECTOR_BASE : { KEEP(*(.vectors)) } :image
	.text : { *(.text) } :image

	ASSERT(SIZEOF(.vectors) == 64, "invalid Cortex-M3 vector table")
	ASSERT(. <= AST2600_SSP_STACK_BASE, "image overlaps the SSP stack")
}
