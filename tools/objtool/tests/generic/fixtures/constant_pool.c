// SPDX-License-Identifier: GPL-2.0
/*
 * A changed function that loads a constant from a .rodata.cst* pool.
 *
 * The compiler reaches a pool entry through a local label with no size: .LC0
 * for gcc, .LCPI0_0 for clang.  The assembler keeps that label in the symbol
 * table, rather than relocating against the section, because the section is
 * SHF_MERGE and the linker may move its entries.
 *
 * A floating-point constant is used because it is the one way freestanding C
 * gets a constant pool from both compilers on both architectures: neither x86
 * nor arm64 can encode an arbitrary double as an immediate.  1234.5678 is
 * chosen so that no other bytes in the object look like it.
 */

static const char __modinfo[]
	__attribute__((section(".modinfo"), used, aligned(1))) = "\0name=vmlinux";

int untouched(int x)
{
	return x * 3;
}

double changed(double x)
{
#ifdef PATCHED
	return x * 1234.5678;
#else
	return x * 2.5;
#endif
}
