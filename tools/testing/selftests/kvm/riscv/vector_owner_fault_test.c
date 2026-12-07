// SPDX-License-Identifier: GPL-2.0
/* Check that failed Vector SET_ONE_REG copies cannot leave a stale owner. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <asm/ptrace.h>

#include "kvm_syscalls.h"
#include "kvm_util.h"
#include "processor.h"
#include "ucall_common.h"
#include "vector_owner_test.h"

#define OLD_PATTERN 0x31
#define NEW_PATTERN 0xa7

static unsigned char source[RISCV_MAX_VLENB] __aligned(64);
static unsigned char observed[RISCV_MAX_VLENB] __aligned(64);

static void guest_code(void)
{
	unsigned long i, vlenb;

	csr_set(CSR_SSTATUS, SR_VS_INITIAL);
	vlenb = csr_read(CSR_VLENB);
	GUEST_ASSERT(vlenb && vlenb <= RISCV_MAX_VLENB);
	for (i = 0; i < vlenb; i++)
		source[i] = OLD_PATTERN;

	vector_load_bare_ucall_store(source, observed, vlenb);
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

int main(void)
{
	unsigned char expected[RISCV_MAX_VLENB] __aligned(64) = {};
	struct kvm_vm *vm;
	struct kvm_vcpu *vcpu;
	struct kvm_one_reg reg;
	unsigned char *mapping;
	unsigned long i, vlenb;
	u64 vlenb_id, v0_id, size;
	long page_size;
	bool changed = false;
	int ret, saved_errno;

	pin_self_to_any_cpu();
	vm = vm_create_with_one_vcpu(&vcpu, guest_code);
	TEST_REQUIRE(__vcpu_has_isa_ext(vcpu, KVM_RISCV_ISA_EXT_V));
	vm_init_vector_tables(vm);
	vcpu_init_vector_tables(vcpu);
	vlenb_id = KVM_REG_RISCV | KVM_REG_RISCV_VECTOR |
		KVM_REG_SIZE_ULONG | KVM_REG_RISCV_VECTOR_CSR_REG(vlenb);
	vlenb = vcpu_get_reg(vcpu, vlenb_id);
	TEST_ASSERT(vlenb && vlenb <= RISCV_MAX_VLENB &&
		    !(vlenb & (vlenb - 1)), "bad vlenb: %lu", vlenb);
	size = (u64)__builtin_ctzl(vlenb) << KVM_REG_SIZE_SHIFT;
	v0_id = KVM_REG_RISCV | KVM_REG_RISCV_VECTOR | size |
		KVM_REG_RISCV_VECTOR_REG(0);

	page_size = sysconf(_SC_PAGESIZE);
	TEST_ASSERT(page_size > 0 && vlenb <= 2 * page_size, "bad page size");
	mapping = kvm_mmap(2 * page_size, PROT_READ | PROT_WRITE,
			   MAP_PRIVATE | MAP_ANONYMOUS, -1);
	memset(mapping, NEW_PATTERN, page_size);
	ret = mprotect(mapping + page_size, page_size, PROT_NONE);
	TEST_ASSERT(!ret, "mprotect failed: %d", errno);
	reg.id = v0_id;
	reg.addr = (u64)(mapping + page_size - vlenb / 2);

	run_to(vcpu, UCALL_NONE);
	ret = __vcpu_ioctl(vcpu, KVM_SET_ONE_REG, &reg);
	saved_errno = errno;
	TEST_ASSERT(ret == -1 && saved_errno == EFAULT,
		    "SET should fault: ret=%d errno=%d", ret, saved_errno);
	ret = __vcpu_get_reg(vcpu, v0_id, expected);
	TEST_ASSERT(!ret, "GET v0 after failed SET: %d", ret);

	/* Compare with memory, without assuming an exact partial-copy length. */
	run_to(vcpu, UCALL_DONE);
	sync_global_from_guest(vm, observed);
	for (i = 0; i < vlenb; i++)
		changed |= expected[i] != OLD_PATTERN;
	TEST_ASSERT(changed, "failed copy did not exercise a memory update");
	for (i = 0; i < vlenb; i++)
		TEST_ASSERT(observed[i] == expected[i],
			    "partial fault byte %lu: guest=%#x memory=%#x",
			    i, observed[i], expected[i]);

	pr_info("Vector SET_ONE_REG partial fault test passed (vlenb=%lu)\n",
		vlenb);
	kvm_vm_free(vm);
	kvm_munmap(mapping, 2 * page_size);
	return 0;
}
