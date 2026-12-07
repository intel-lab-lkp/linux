// SPDX-License-Identifier: GPL-2.0
/*
 * Validate that a stale per-hart Vector owner from a destroyed vCPU cannot
 * be treated as the owner of a different vCPU.
 */
#include <stdio.h>

#include <asm/ptrace.h>

#include "kvm_syscalls.h"
#include "kvm_util.h"
#include "processor.h"
#include "ucall_common.h"
#include "vector_owner_test.h"

#define OLD_PATTERN 0x5d

static unsigned char old_source[RISCV_MAX_VLENB] __aligned(64);
static unsigned char new_observed[RISCV_MAX_VLENB] __aligned(64);

static void old_guest(void)
{
	unsigned long i, vlenb;

	csr_set(CSR_SSTATUS, SR_VS_INITIAL);
	vlenb = csr_read(CSR_VLENB);
	GUEST_ASSERT(vlenb && vlenb <= RISCV_MAX_VLENB);
	for (i = 0; i < vlenb; i++)
		old_source[i] = OLD_PATTERN;
	vector_load_bare_ucall(old_source, vlenb);
	GUEST_FAIL("old vCPU unexpectedly resumed");
}

static void new_guest(void)
{
	unsigned long i, vlenb;

	csr_set(CSR_SSTATUS, SR_VS_INITIAL);
	vlenb = csr_read(CSR_VLENB);
	GUEST_ASSERT(vlenb && vlenb <= RISCV_MAX_VLENB);
	vector_store(new_observed, vlenb);
	for (i = 0; i < vlenb; i++)
		GUEST_ASSERT_EQ(new_observed[i], 0);
	GUEST_DONE();
}

static void run_to(struct kvm_vcpu *vcpu, u64 expected)
{
	struct ucall uc;
	u64 cmd;

	vcpu_run(vcpu);
	cmd = get_ucall(vcpu, &uc);
	if (cmd == UCALL_ABORT)
		REPORT_GUEST_ASSERT(uc);
	TEST_ASSERT_EQ(cmd, expected);
}

static struct kvm_vm *create_vector_vm(struct kvm_vcpu **vcpu,
				       void (*guest_code)(void))
{
	struct kvm_vm *vm;

	vm = vm_create_with_one_vcpu(vcpu, guest_code);
	TEST_REQUIRE(__vcpu_has_isa_ext(*vcpu, KVM_RISCV_ISA_EXT_V));
	vm_init_vector_tables(vm);
	vcpu_init_vector_tables(*vcpu);
	return vm;
}

int main(void)
{
	struct kvm_vm *keeper_vm, *old_vm, *new_vm;
	struct kvm_vcpu *old_vcpu, *new_vcpu;

	pin_self_to_any_cpu();
	/*
	 * Keep one VM alive while old_vm is destroyed. This prevents a 1=>0
	 * transition from disabling KVM and clearing per-CPU owner state before
	 * new_vm can test the vCPU lifetime boundary.
	 */
	keeper_vm = vm_create_barebones();
	old_vm = create_vector_vm(&old_vcpu, old_guest);
	run_to(old_vcpu, UCALL_NONE);
	kvm_vm_free(old_vm);

	new_vm = create_vector_vm(&new_vcpu, new_guest);
	run_to(new_vcpu, UCALL_DONE);
	kvm_vm_free(new_vm);
	kvm_vm_free(keeper_vm);

	pr_info("Vector owner lifetime test passed\n");
	return 0;
}
