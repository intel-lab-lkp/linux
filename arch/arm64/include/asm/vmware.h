/* SPDX-License-Identifier: GPL-2.0 OR MIT */
/*
 * Copyright (C) 2021, VMware, Inc.
 */
#ifndef _ASM_ARM64_VMWARE_H
#define _ASM_ARM64_VMWARE_H

#include <linux/bits.h>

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

#endif /* _ASM_ARM64_VMWARE_H */
