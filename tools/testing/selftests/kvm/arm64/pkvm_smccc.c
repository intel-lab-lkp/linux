// SPDX-License-Identifier: GPL-2.0
/*
 * pkvm_smccc - the SMCCC calls EL2 handles for a protected VM, and its SMC.
 *
 * Copyright (C) 2025 Google LLC
 * Author: Fuad Tabba <fuad.tabba@linux.dev>
 */

#include <linux/arm-smccc.h>
#include <linux/bits.h>

#include "kvm_util.h"
#include "pkvm.h"
#include "processor.h"
#include "test_util.h"

/* KVM UID 28b46fb6-2ec5-11e9-a9ca-4b564d003a74, as four SMCCC result regs. */
#define ARM_SMCCC_VENDOR_HYP_UID_KVM_REG_0	0xb66fb428U
#define ARM_SMCCC_VENDOR_HYP_UID_KVM_REG_1	0xe911c52eU
#define ARM_SMCCC_VENDOR_HYP_UID_KVM_REG_2	0x564bcaa9U
#define ARM_SMCCC_VENDOR_HYP_UID_KVM_REG_3	0x743a004dU

/* The vendor-hyp feature bitmap EL2 advertises to protected guests. */
#define KVM_FEATURES (					\
	BIT(ARM_SMCCC_KVM_FUNC_FEATURES) |		\
	BIT(ARM_SMCCC_KVM_FUNC_HYP_MEMINFO) |		\
	BIT(ARM_SMCCC_KVM_FUNC_MEM_SHARE) |		\
	BIT(ARM_SMCCC_KVM_FUNC_MEM_UNSHARE))

#define FFA_VERSION_FUNC_ID						\
	ARM_SMCCC_CALL_VAL(ARM_SMCCC_FAST_CALL, ARM_SMCCC_SMC_32,	\
			   ARM_SMCCC_OWNER_STANDARD, 0x63)

/* An unallocated vendor-hyp function id. */
#define UNKNOWN_FUNC_ID							\
	ARM_SMCCC_CALL_VAL(ARM_SMCCC_FAST_CALL, ARM_SMCCC_SMC_64,	\
			   ARM_SMCCC_OWNER_VENDOR_HYP, 30)

extern unsigned char smc_insn;

static volatile u64 undef_pc;

static void guest_code(void)
{
	struct arm_smccc_res res;
	unsigned long ret;

	pkvm_guest_init();

	/* The vendor-hyp calls require SMCCC 1.1. */
	ret = pkvm_hvc(ARM_SMCCC_VERSION_FUNC_ID, 0, 0, 0);
	__GUEST_ASSERT((s32)ret >= ARM_SMCCC_VERSION_1_1, "SMCCC_VERSION 0x%lx", ret);

	smccc_hvc(ARM_SMCCC_VENDOR_HYP_CALL_UID_FUNC_ID, 0, 0, 0, 0, 0, 0, 0, &res);
	GUEST_ASSERT_EQ(res.a0, ARM_SMCCC_VENDOR_HYP_UID_KVM_REG_0);
	GUEST_ASSERT_EQ(res.a1, ARM_SMCCC_VENDOR_HYP_UID_KVM_REG_1);
	GUEST_ASSERT_EQ(res.a2, ARM_SMCCC_VENDOR_HYP_UID_KVM_REG_2);
	GUEST_ASSERT_EQ(res.a3, ARM_SMCCC_VENDOR_HYP_UID_KVM_REG_3);

	ret = pkvm_hvc(ARM_SMCCC_VENDOR_HYP_KVM_FEATURES_FUNC_ID, 0, 0, 0);
	GUEST_ASSERT_EQ(ret, KVM_FEATURES);

	/* EL2 returns NOT_SUPPORTED for a call it doesn't implement, rather than forward it. */
	GUEST_ASSERT_EQ(pkvm_hvc(FFA_VERSION_FUNC_ID, 0, 0, 0), SMCCC_RET_NOT_SUPPORTED);
	GUEST_ASSERT_EQ(pkvm_hvc(ARM_SMCCC_TRNG_VERSION, 0, 0, 0), SMCCC_RET_NOT_SUPPORTED);
	GUEST_ASSERT_EQ(pkvm_hvc(UNKNOWN_FUNC_ID, 0, 0, 0), SMCCC_RET_NOT_SUPPORTED);

	GUEST_DONE();
}

static void undef_handler(struct ex_regs *regs)
{
	undef_pc = regs->pc;
	regs->pc += 4;
}

/* EL2 injects an UNDEF for a protected guest's SMC. */
static void guest_smc(void)
{
	pkvm_guest_init();

	{
		register u64 x0 asm("x0") = ARM_SMCCC_VENDOR_HYP_KVM_FEATURES_FUNC_ID;

		asm volatile("smc_insn: smc #0" : "+r"(x0) : : "memory");
	}
	GUEST_ASSERT_EQ(undef_pc, (u64)&smc_insn);
	GUEST_DONE();
}

static void run_guest(void *guest_code, bool smc)
{
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;

	vm = pkvm_vm_create_with_one_vcpu(&vcpu, guest_code);
	if (smc)
		vm_install_sync_handler(vm, VECTOR_SYNC_CURRENT, ESR_ELx_EC_UNKNOWN, undef_handler);
	pkvm_run_loop(vcpu, NULL);
	kvm_vm_free(vm);
}

int main(void)
{
	TEST_REQUIRE(pkvm_supported());

	ksft_print_header();
	ksft_set_plan(2);

	run_guest(guest_code, false);
	ksft_test_result_pass("SMCCC surface\n");

	run_guest(guest_smc, true);
	ksft_test_result_pass("SMC takes an UNDEF\n");

	ksft_finished();
}
