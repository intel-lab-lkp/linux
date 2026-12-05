// SPDX-License-Identifier: GPL-2.0-only

#include "processor.h"
#include "kvm_util.h"
#include "tdx/tdx_util.h"
#include "tdx/tdx.h"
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

#define TEST_IO_PORT		0x50
#define TEST_IO_DATA_VALUE	0xABCDBABA

static void guest_io_write(void)
{
	u64 ret;

	ret = tdx_io_write(TEST_IO_PORT, sizeof(TEST_IO_DATA_VALUE),
			   TEST_IO_DATA_VALUE);
	GUEST_ASSERT(!ret);
	ret = tdx_io_write(TEST_IO_PORT, 8, TEST_IO_DATA_VALUE);
	GUEST_ASSERT_EQ(ret, TDVMCALL_STATUS_INVALID_OPERAND);
	GUEST_DONE();
}

TDX_TEST(verify_td_io_write, guest_io_write)
{
	struct ucall uc;
	u32 port_data;

	vcpu_run(vcpu);
	TEST_ASSERT_EQ(vcpu->run->exit_reason, KVM_EXIT_IO);
	TEST_ASSERT_EQ(vcpu->run->io.port, TEST_IO_PORT);
	TEST_ASSERT_EQ(vcpu->run->io.size, sizeof(TEST_IO_DATA_VALUE));
	TEST_ASSERT_EQ(vcpu->run->io.direction, TDVMCALL_IO_WRITE);
	port_data = *(u32 *)((void *)vcpu->run + vcpu->run->io.data_offset);
	TEST_ASSERT_EQ(port_data, TEST_IO_DATA_VALUE);

	vcpu_run(vcpu);
	TEST_ASSERT_EQ(get_ucall(vcpu, &uc), UCALL_DONE);
}

static void guest_io_read(void)
{
	u64 data = 0, ret;

	ret = tdx_io_read(TEST_IO_PORT, sizeof(TEST_IO_DATA_VALUE), &data);
	GUEST_ASSERT(!ret);
	GUEST_ASSERT_EQ(data, TEST_IO_DATA_VALUE);
	ret = tdx_io_read(TEST_IO_PORT, 8, &data);
	GUEST_ASSERT_EQ(ret, TDVMCALL_STATUS_INVALID_OPERAND);
	GUEST_DONE();
}

TDX_TEST(verify_td_io_read, guest_io_read)
{
	struct ucall uc;

	vcpu_run(vcpu);
	TEST_ASSERT_EQ(vcpu->run->exit_reason, KVM_EXIT_IO);
	TEST_ASSERT_EQ(vcpu->run->io.port, TEST_IO_PORT);
	TEST_ASSERT_EQ(vcpu->run->io.size, sizeof(TEST_IO_DATA_VALUE));
	TEST_ASSERT_EQ(vcpu->run->io.direction, TDVMCALL_IO_READ);
	*(u32 *)((void *)vcpu->run + vcpu->run->io.data_offset) = TEST_IO_DATA_VALUE;

	vcpu_run(vcpu);
	TEST_ASSERT_EQ(get_ucall(vcpu, &uc), UCALL_DONE);
}

static u64 tdx_msr_test_allow_bits = ~0ULL;
static struct kvm_msr_filter tdx_msr_test_filter = {
	.flags = KVM_MSR_FILTER_DEFAULT_DENY,
	.ranges = {
		{
			.flags = KVM_MSR_FILTER_READ,
			.nmsrs = 1,
			.base = MSR_IA32_MISC_ENABLE,
			.bitmap = (u8 *)&tdx_msr_test_allow_bits,
		}, {
			.flags = KVM_MSR_FILTER_WRITE,
			.nmsrs = 1,
			.base = MSR_IA32_POWER_CTL,
			.bitmap = (u8 *)&tdx_msr_test_allow_bits,
		},
	},
};

static void apply_tdx_msr_test_filter(struct kvm_vm *vm)
{
	int ret;

	ret = kvm_check_cap(KVM_CAP_X86_MSR_FILTER);
	TEST_ASSERT(ret, "KVM_CAP_X86_MSR_FILTER is unavailable");
	ret = ioctl(vm->fd, KVM_X86_SET_MSR_FILTER, &tdx_msr_test_filter);
	TEST_ASSERT(ret == 0, "KVM_X86_SET_MSR_FILTER failed");
}

#define TEST_MSR_DATA_VALUE	0x1234567800007892ULL

static void guest_msr_write(void)
{
	u64 ret;

	ret = tdx_msr_write(MSR_IA32_MISC_ENABLE, TEST_MSR_DATA_VALUE);
	GUEST_ASSERT_EQ(ret, TDVMCALL_STATUS_INVALID_OPERAND);

	ret = tdx_msr_write(MSR_IA32_POWER_CTL, TEST_MSR_DATA_VALUE);
	GUEST_ASSERT(!ret);

	GUEST_DONE();
}

TDX_TEST(verify_td_msr_write, guest_msr_write)
{
	u64 ia32_misc_enable_val;
	struct ucall uc;

	apply_tdx_msr_test_filter(vm);

	ia32_misc_enable_val = vcpu_get_msr(vcpu, MSR_IA32_MISC_ENABLE);

	vcpu_run(vcpu);
	TEST_ASSERT_EQ(get_ucall(vcpu, &uc), UCALL_DONE);

	TEST_ASSERT_EQ(vcpu_get_msr(vcpu, MSR_IA32_MISC_ENABLE), ia32_misc_enable_val);
	TEST_ASSERT_EQ(vcpu_get_msr(vcpu, MSR_IA32_POWER_CTL), TEST_MSR_DATA_VALUE);
}

static void guest_msr_read(void)
{
	u64 data = 0, ret;

	ret = tdx_msr_read(MSR_IA32_MISC_ENABLE, &data);
	GUEST_ASSERT(!ret);
	GUEST_ASSERT_EQ(data, TEST_MSR_DATA_VALUE);

	ret = tdx_msr_read(MSR_IA32_POWER_CTL, &data);
	GUEST_ASSERT_EQ(ret, TDVMCALL_STATUS_INVALID_OPERAND);

	GUEST_DONE();
}

TDX_TEST(verify_td_msr_read, guest_msr_read)
{
	struct ucall uc;

	apply_tdx_msr_test_filter(vm);

	vcpu_set_msr(vcpu, MSR_IA32_MISC_ENABLE, TEST_MSR_DATA_VALUE);

	vcpu_run(vcpu);
	TEST_ASSERT_EQ(get_ucall(vcpu, &uc), UCALL_DONE);
}

int main(int argc, char **argv)
{
	TEST_REQUIRE(is_tdx_supported());
	return test_harness_run(argc, argv);
}
