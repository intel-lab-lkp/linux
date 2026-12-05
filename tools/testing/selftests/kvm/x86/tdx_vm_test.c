// SPDX-License-Identifier: GPL-2.0-only

#include "processor.h"
#include "kvm_util.h"
#include "tdx/tdx_util.h"
#include "ucall_common.h"
#include "kselftest_harness.h"

#define TDX_TEST(test, guest_code)						\
static void __tdx_test_##test(struct kvm_vm *vm, struct kvm_vcpu *vcpu);	\
										\
TEST(test)									\
{										\
	struct kvm_vcpu *vcpu;							\
	struct kvm_vm *vm;							\
										\
	vm = vm_create_shape_with_one_vcpu(VM_SHAPE_TDX, &vcpu, guest_code);	\
	__tdx_test_##test(vm, vcpu);						\
	kvm_vm_free(vm);							\
}										\
static void __tdx_test_##test(struct kvm_vm *vm, struct kvm_vcpu *vcpu)

static void guest_code_lifecycle(void)
{
	GUEST_DONE();
}

TDX_TEST(verify_td_lifecycle, guest_code_lifecycle)
{
	struct ucall uc;

	vcpu_run(vcpu);
	TEST_ASSERT_EQ(get_ucall(vcpu, &uc), UCALL_DONE);
}

int main(int argc, char **argv)
{
	TEST_REQUIRE(is_tdx_supported());
	return test_harness_run(argc, argv);
}
