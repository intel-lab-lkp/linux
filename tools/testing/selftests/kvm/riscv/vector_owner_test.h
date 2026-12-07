/* SPDX-License-Identifier: GPL-2.0 */
#ifndef SELFTEST_KVM_RISCV_VECTOR_OWNER_TEST_H
#define SELFTEST_KVM_RISCV_VECTOR_OWNER_TEST_H

#include "sbi.h"

/*
 * Keep the Vector access and the SBI exit in one asm block. Vector registers
 * are caller-saved, so a C call between the access and exit could legally
 * clobber v0 when the selftest is compiled for an RVV-capable target.
 */
static inline void vector_load_bare_ucall_store(const void *source,
						void *destination,
						unsigned long vlenb)
{
	asm volatile(".option push\n"
		".option arch, +v\n"
		"vsetvli zero, %[vlenb], e8, m1, ta, ma\n"
		"vle8.v v0, (%[source])\n"
		"li a0, 0\n"
		"li a6, %[fid]\n"
		"li a7, %[ext]\n"
		"ecall\n"
		"vsetvli zero, %[vlenb], e8, m1, ta, ma\n"
		"vse8.v v0, (%[destination])\n"
		".option pop\n"
		:
		: [source] "r" (source), [destination] "r" (destination),
		  [vlenb] "r" (vlenb),
		  [fid] "i" (KVM_RISCV_SELFTESTS_SBI_UCALL),
		  [ext] "i" (KVM_RISCV_SELFTESTS_SBI_EXT)
		: "a0", "a1", "a6", "a7", "memory");
}

static inline void vector_load_bare_ucall(const void *source,
					  unsigned long vlenb)
{
	asm volatile(".option push\n"
		".option arch, +v\n"
		"vsetvli zero, %[vlenb], e8, m1, ta, ma\n"
		"vle8.v v0, (%[source])\n"
		"li a0, 0\n"
		"li a6, %[fid]\n"
		"li a7, %[ext]\n"
		"ecall\n"
		".option pop\n"
		:
		: [source] "r" (source), [vlenb] "r" (vlenb),
		  [fid] "i" (KVM_RISCV_SELFTESTS_SBI_UCALL),
		  [ext] "i" (KVM_RISCV_SELFTESTS_SBI_EXT)
		: "a0", "a1", "a6", "a7", "memory");
}

static inline void vector_bare_ucall_store(void *destination,
					   unsigned long vlenb)
{
	asm volatile(".option push\n"
		".option arch, +v\n"
		"li a0, 0\n"
		"li a6, %[fid]\n"
		"li a7, %[ext]\n"
		"ecall\n"
		"vsetvli zero, %[vlenb], e8, m1, ta, ma\n"
		"vse8.v v0, (%[destination])\n"
		".option pop\n"
		:
		: [destination] "r" (destination), [vlenb] "r" (vlenb),
		  [fid] "i" (KVM_RISCV_SELFTESTS_SBI_UCALL),
		  [ext] "i" (KVM_RISCV_SELFTESTS_SBI_EXT)
		: "a0", "a1", "a6", "a7", "memory");
}

static inline void vector_store(void *destination, unsigned long vlenb)
{
	asm volatile(".option push\n"
		".option arch, +v\n"
		"vsetvli zero, %[vlenb], e8, m1, ta, ma\n"
		"vse8.v v0, (%[destination])\n"
		".option pop\n"
		:
		: [destination] "r" (destination), [vlenb] "r" (vlenb)
		: "memory");
}

#endif /* SELFTEST_KVM_RISCV_VECTOR_OWNER_TEST_H */
