/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2025 Google LLC
 * Author: Will Deacon <will@kernel.org>
 */

#ifndef SELFTEST_KVM_ARM64_PKVM_H
#define SELFTEST_KVM_ARM64_PKVM_H

#ifndef __ASSEMBLER__
#include <sched.h>

#include "arch_timer.h"
#include "kvm_util.h"
#include "ucall_common.h"

/*
 * Register state the boot trampoline (pvm-entry.S) restores. Only PC and X0
 * survive to a protected guest's first run, so X0 points at this block.
 */
struct pvm_boot_args {
	u64	jump_tgt;

	u64	regs[8];
	u64	cpacr_el1;
	u64	sctlr_el1;
	u64	tcr_el1;
	u64	mair_el1;
	u64	ttbr0_el1;
	u64	vbar_el1;

	u64	tpidr_el1;
	u64	sp_el1;
};

/* Memslot of the trampoline's page. Test memslots start above it. */
#define PKVM_IDMAP_MEMSLOT	1

bool pkvm_supported(void);
struct kvm_vm *pkvm_vm_create(unsigned int nr_vcpus, u32 features, struct kvm_vcpu *vcpus[]);
struct kvm_vm *pkvm_vm_create_with_one_vcpu(struct kvm_vcpu **vcpu, void *guest_code);

/* Call after all register setup, since later register writes don't reach the guest. */
void pkvm_vcpu_setup_boot(struct kvm_vcpu *vcpu, void *guest_code);

/* Call before the primary's first run. */
gpa_t pkvm_vcpu_setup_boot_secondary(struct kvm_vcpu *vcpu, void *guest_code);
gpa_t pkvm_idmap_gpa(struct kvm_vm *vm);

void pkvm_run_loop(struct kvm_vcpu *vcpu, void (*on_sync)(struct kvm_vcpu *vcpu, struct ucall *uc));
size_t pkvm_host_locked_vm(void);
void pkvm_migrate_thread(const cpu_set_t *cpus);

/* Called from the guest. */
unsigned long pkvm_hvc(u32 func, u64 arg0, u64 arg1, u64 arg2);

void pkvm_guest_init(void);

#define PKVM_GUEST_WAIT_MS	30000

/* Fails the test if @cond stays false for PKVM_GUEST_WAIT_MS. */
#define pkvm_guest_wait_until(cond)							\
do {											\
	u64 __end = timer_get_cntct(VIRTUAL) + msec_to_cycles(PKVM_GUEST_WAIT_MS);	\
											\
	while (!(cond))									\
		__GUEST_ASSERT(timer_get_cntct(VIRTUAL) < __end || (cond),		\
			       "timed out waiting for %s", #cond);			\
} while (0)
#endif

#define PVM_BOOT_ARGS_OFF_JUMP_TGT	0
#define PVM_BOOT_ARGS_OFF_X0		(PVM_BOOT_ARGS_OFF_JUMP_TGT + 8)
#define PVM_BOOT_ARGS_OFF_X1		(PVM_BOOT_ARGS_OFF_X0 + 8)
#define PVM_BOOT_ARGS_OFF_X2		(PVM_BOOT_ARGS_OFF_X1 + 8)
#define PVM_BOOT_ARGS_OFF_X3		(PVM_BOOT_ARGS_OFF_X2 + 8)
#define PVM_BOOT_ARGS_OFF_X4		(PVM_BOOT_ARGS_OFF_X3 + 8)
#define PVM_BOOT_ARGS_OFF_X5		(PVM_BOOT_ARGS_OFF_X4 + 8)
#define PVM_BOOT_ARGS_OFF_X6		(PVM_BOOT_ARGS_OFF_X5 + 8)
#define PVM_BOOT_ARGS_OFF_X7		(PVM_BOOT_ARGS_OFF_X6 + 8)
#define PVM_BOOT_ARGS_OFF_CPACR_EL1	(PVM_BOOT_ARGS_OFF_X7 + 8)
#define PVM_BOOT_ARGS_OFF_SCTLR_EL1	(PVM_BOOT_ARGS_OFF_CPACR_EL1 + 8)
#define PVM_BOOT_ARGS_OFF_TCR_EL1	(PVM_BOOT_ARGS_OFF_SCTLR_EL1 + 8)
#define PVM_BOOT_ARGS_OFF_MAIR_EL1	(PVM_BOOT_ARGS_OFF_TCR_EL1 + 8)
#define PVM_BOOT_ARGS_OFF_TTBR0_EL1	(PVM_BOOT_ARGS_OFF_MAIR_EL1 + 8)
#define PVM_BOOT_ARGS_OFF_VBAR_EL1	(PVM_BOOT_ARGS_OFF_TTBR0_EL1 + 8)
#define PVM_BOOT_ARGS_OFF_TPIDR_EL1	(PVM_BOOT_ARGS_OFF_VBAR_EL1 + 8)
#define PVM_BOOT_ARGS_OFF_SP_EL1	(PVM_BOOT_ARGS_OFF_TPIDR_EL1 + 8)

#endif /* SELFTEST_KVM_ARM64_PKVM_H */
