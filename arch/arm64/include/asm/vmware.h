/* SPDX-License-Identifier: GPL-2.0 OR MIT */
/*
 * Copyright (C) 2021, VMware, Inc.
 */
#ifndef _ASM_ARM64_VMWARE_H
#define _ASM_ARM64_VMWARE_H

#include <linux/acpi.h>
#include <linux/bits.h>
#include <linux/string.h>
#include <linux/types.h>

/*
 * VMware virtualizes x86 I/O port instructions on arm64 using HVC #0x86.
 * Registers x0 through x6 correspond to x86 AX, BX, CX, DX, SI, DI and BP.
 * Register w7 describes the I/O instruction to emulate.
 */
#define X86_IO_MAGIC		0x86

/* Transfer size in w7[1:0]: 0 = byte, 1 = word, 2 = doubleword. */
#define X86_IO_W7_SIZE_SHIFT	0

/* Read from the port (IN), rather than write to it (OUT). */
#define X86_IO_W7_DIR		BIT(2)

/* Use the port number in DX (w3), rather than an immediate port number. */
#define X86_IO_W7_WITH		BIT(3)

/* x86 general purpose registers passed to and returned by the hypervisor. */
struct vmware_x86_regs {
	u64 ax, bx, cx, dx, si, di, bp;
};

/*
 * Ask the hypervisor to emulate "inl (%dx), %eax". The port number is in
 * regs->dx. All registers are passed in and updated with the values
 * returned by the hypervisor.
 */
static inline void vmware_x86_inl(struct vmware_x86_regs *regs)
{
	register u64 x0 asm("x0") = regs->ax;
	register u64 x1 asm("x1") = regs->bx;
	register u64 x2 asm("x2") = regs->cx;
	register u64 x3 asm("x3") = regs->dx;
	register u64 x4 asm("x4") = regs->si;
	register u64 x5 asm("x5") = regs->di;
	register u64 x6 asm("x6") = regs->bp;
	register u32 w7 asm("w7") = X86_IO_W7_WITH | X86_IO_W7_DIR |
				  (2 << X86_IO_W7_SIZE_SHIFT);

	asm volatile ("hvc %[magic]"
		: "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3),
		  "+r" (x4), "+r" (x5), "+r" (x6)
		: "r" (w7), [magic] "i" (X86_IO_MAGIC)
		: "cc", "memory");

	regs->ax = x0;
	regs->bx = x1;
	regs->cx = x2;
	regs->dx = x3;
	regs->si = x4;
	regs->di = x5;
	regs->bp = x6;
}

/*
 * VMware's arm64 firmware identifies the hypervisor in the ACPI FADT
 * Hypervisor Vendor Identity field (ACPI 6.0+) as "VMware".
 */
static inline bool vmware_hypervisor_detected(void)
{
#ifdef CONFIG_ACPI
	if (acpi_disabled || acpi_gbl_FADT.header.revision < 6)
		return false;

	return !strncmp((char *)&acpi_gbl_FADT.hypervisor_id, "VMware", 8);
#else
	return false;
#endif
}

#endif /* _ASM_ARM64_VMWARE_H */
