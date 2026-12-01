// SPDX-License-Identifier: GPL-2.0-only
#include <errno.h>
#include <stdlib.h>

#include "kvm_util.h"
#include "processor.h"
#include "sev.h"
#include "svm_util.h"

#define DIRECT_MARKER	0x444952454354564dULL
#define LEGACY_MARKER	0x4c4547414359564dULL
#define GHCB_MSR_INFO_MASK	GENMASK_ULL(11, 0)
#define GHCB_MSR_SEV_INFO_RESP	0x001

struct direct_results {
	u64 marker;
	u64 initial_ghcb_msr;
};

static void guest_direct_entry(struct direct_results *results)
{
	results->initial_ghcb_msr = rdmsr(MSR_AMD64_SEV_ES_GHCB);
	results->marker = DIRECT_MARKER;
	wrmsr(MSR_AMD64_SEV_ES_GHCB, GHCB_MSR_TERM_REQ);
	vmgexit();
}

static void guest_legacy_entry(u64 *marker)
{
	*marker = LEGACY_MARKER;
	wrmsr(MSR_AMD64_SEV_ES_GHCB, GHCB_MSR_TERM_REQ);
	vmgexit();
}

static void expect_launch_update_vmsa_error(struct kvm_vm *vm, gpa_t gpa,
					    void *vmsa, u64 size)
{
	struct kvm_sev_snp_launch_update update = {
		.gfn_start = gpa >> PAGE_SHIFT,
		.uaddr = (u64)vmsa,
		.len = size,
		.type = KVM_SEV_SNP_PAGE_TYPE_VMSA,
	};

	errno = 0;
	TEST_ASSERT_EQ(__vm_sev_ioctl(vm, KVM_SEV_SNP_LAUNCH_UPDATE, &update), -1);
	TEST_ASSERT_EQ(errno, EINVAL);
}

static void exclude_from_normal_launch(struct kvm_vm *vm, gpa_t gpa,
				       unsigned int npages)
{
	struct userspace_mem_region *region;

	region = memslot2region(vm, vm->memslots[MEM_REGION_TEST_DATA]);
	sparsebit_clear_num(region->protected_phy_pages, gpa >> PAGE_SHIFT, npages);
}

static void assert_vcpu_terminated(struct kvm_vcpu *vcpu)
{
	vcpu_run(vcpu);
	TEST_ASSERT_EQ(vcpu->run->exit_reason, KVM_EXIT_SYSTEM_EVENT);
	TEST_ASSERT_EQ(vcpu->run->system_event.type, KVM_SYSTEM_EVENT_SEV_TERM);
}

static void assert_vcpu_entry_failed(struct kvm_vcpu *vcpu)
{
	vcpu_run(vcpu);
	TEST_ASSERT_KVM_EXIT_REASON(vcpu, KVM_EXIT_FAIL_ENTRY);
	TEST_ASSERT_EQ(vcpu->run->fail_entry.hardware_entry_failure_reason,
		       SVM_EXIT_ERR);
}

static struct kvm_vm *create_direct_vmsa_vm(unsigned int nr_vcpus,
					    void *guest_code,
					    struct kvm_vcpu **vcpus)
{
	struct vm_shape shape = {
		.mode = VM_MODE_DEFAULT,
		.type = KVM_X86_SNP_VM,
	};
	struct kvm_vm *vm;
	unsigned int i;

	vm = __vm_create(shape, nr_vcpus, 0);
	vm_enable_cap(vm, KVM_CAP_SNP_DIRECT_VMSA, 0);
	for (i = 0; i < nr_vcpus; i++)
		vcpus[i] = vm_vcpu_add(vm, i, guest_code);
	kvm_arch_vm_finalize_vcpus(vm);

	return vm;
}

static void expect_set_vcpu_state_error(struct kvm_vcpu *vcpu,
					struct kvm_sev_snp_vcpu_state *state,
					int expected_errno)
{
	errno = 0;
	TEST_ASSERT_EQ(__vcpu_sev_ioctl(vcpu, KVM_SEV_SNP_SET_VCPU_STATE, state), -1);
	TEST_ASSERT_EQ(errno, expected_errno);
}

static void expect_vcpu_state_unavailable(struct kvm_vcpu *vcpu,
					  struct kvm_sev_snp_vcpu_state *state,
					  int expected_errno)
{
	errno = 0;
	TEST_ASSERT_EQ(__vcpu_sev_ioctl(vcpu, KVM_SEV_SNP_GET_VCPU_STATE, state), -1);
	TEST_ASSERT_EQ(errno, expected_errno);
	expect_set_vcpu_state_error(vcpu, state, expected_errno);
}

static void test_direct_vmsa(void)
{
	struct snp_test_vmsa *vmsas, *selected_vmsa;
	struct kvm_sev_snp_vcpu_state state = {};
	struct kvm_mp_state mp_state = {
		.mp_state = KVM_MP_STATE_UNINITIALIZED,
	};
	struct kvm_guest_debug debug = {
		.control = KVM_GUESTDBG_ENABLE | KVM_GUESTDBG_SINGLESTEP,
	};
	struct kvm_sev_snp_launch_finish finish = {};
	struct kvm_vcpu *vcpus[2];
	struct kvm_vcpu *vcpu, *ap;
	struct kvm_vm *vm;
	struct direct_results *results;
	gva_t marker_gva;
	gpa_t vmsa_gpa;

	vm = create_direct_vmsa_vm(ARRAY_SIZE(vcpus), guest_legacy_entry, vcpus);
	vcpu = vcpus[0];
	ap = vcpus[1];
	/* Restore normal AP state after vm_vcpu_add() makes it runnable. */
	vcpu_mp_state_set(ap, &mp_state);
	marker_gva = vm_alloc_shared(vm, PAGE_SIZE, KVM_UTIL_MIN_VADDR,
				     MEM_REGION_TEST_DATA);
	results = addr_gva2hva(vm, marker_gva);
	vcpu_args_set(vcpu, 1, marker_gva);

	vmsa_gpa = ____vm_phy_pages_alloc(vm, 2, VMSA_MIN_GPA,
					vm->memslots[MEM_REGION_TEST_DATA], true, false);
	TEST_ASSERT(vmsa_gpa & (VMSA_PMD_SIZE - 1), "unsafe VMSA GPA");
	vmsas = aligned_alloc(PAGE_SIZE, 2 * PAGE_SIZE);
	TEST_ASSERT(vmsas, "Failed to allocate VMSA source pages");
	selected_vmsa = (void *)vmsas + PAGE_SIZE;
	snp_prepare_vmsa(vcpu, &vmsas[0], guest_legacy_entry);
	snp_prepare_vmsa(vcpu, selected_vmsa, guest_direct_entry);

	snp_vm_launch_start(vm, snp_default_policy());
	vm_mem_set_private(vm, vmsa_gpa, 2 * PAGE_SIZE);
	expect_launch_update_vmsa_error(vm, vmsa_gpa, vmsas, 2 * PAGE_SIZE);

	vmsas[0].vmpl = 1;
	expect_launch_update_vmsa_error(vm, vmsa_gpa, vmsas, PAGE_SIZE);
	vmsas[0].vmpl = 0;
	vmsas[0].sev_features = 0;
	expect_launch_update_vmsa_error(vm, vmsa_gpa, vmsas, PAGE_SIZE);
	vmsas[0].sev_features = SNP_ACTIVE_SEV_FEATURE;

	snp_launch_update_vmsa(vm, vmsa_gpa, vmsas);
	snp_launch_update_vmsa(vm, vmsa_gpa + PAGE_SIZE, selected_vmsa);
	exclude_from_normal_launch(vm, vmsa_gpa, 2);
	snp_vm_launch_update(vm);

	state.valid_fields = KVM_SEV_SNP_VCPU_STATE_VMSA_VALID;
	state.vmsa_gpa = vmsa_gpa;
	expect_vcpu_state_unavailable(vcpu, &state, EINVAL);
	memset(results, 0, sizeof(*results));
	assert_vcpu_entry_failed(vcpu);
	TEST_ASSERT_EQ(results->marker, 0);

	/* A debug-enabled AP must not cause partial protection of the BSP. */
	vcpu_ioctl(ap, KVM_SET_GUEST_DEBUG, &debug);
	TEST_ASSERT_EQ(__vm_sev_ioctl(vm, KVM_SEV_SNP_LAUNCH_FINISH, &finish), -1);
	TEST_ASSERT_EQ(errno, EINVAL);
	debug.control = 0;
	vcpu_ioctl(ap, KVM_SET_GUEST_DEBUG, &debug);
	snp_vm_launch_finish(vm);

	/* Rebind to the second VMSA and register a GHCB in the same request. */
	snp_set_vcpu_state(vcpu, vmsa_gpa);
	snp_get_vcpu_state(vcpu, &state);
	TEST_ASSERT_EQ(state.valid_fields, KVM_SEV_SNP_VCPU_STATE_VMSA_VALID);
	TEST_ASSERT_EQ(state.vmsa_gpa, vmsa_gpa);
	TEST_ASSERT_EQ(state.ghcb_gpa, 0);

	state.valid_fields |= KVM_SEV_SNP_VCPU_STATE_GHCB_VALID;
	state.vmsa_gpa = vmsa_gpa + PAGE_SIZE;
	state.ghcb_gpa = PAGE_SIZE;
	vcpu_sev_ioctl(vcpu, KVM_SEV_SNP_SET_VCPU_STATE, &state);
	snp_get_vcpu_state(vcpu, &state);
	TEST_ASSERT_EQ(state.valid_fields, KVM_SEV_SNP_VCPU_STATE_VMSA_VALID |
		       KVM_SEV_SNP_VCPU_STATE_GHCB_VALID);
	TEST_ASSERT_EQ(state.vmsa_gpa, vmsa_gpa + PAGE_SIZE);
	TEST_ASSERT_EQ(state.ghcb_gpa, PAGE_SIZE);

	vcpu_mp_state_get(ap, &mp_state);
	TEST_ASSERT_EQ(mp_state.mp_state, KVM_MP_STATE_UNINITIALIZED);
	assert_vcpu_terminated(vcpu);
	TEST_ASSERT_EQ(results->marker, DIRECT_MARKER);
	TEST_ASSERT_EQ(results->initial_ghcb_msr & GHCB_MSR_INFO_MASK,
		       GHCB_MSR_SEV_INFO_RESP);

	state.valid_fields = KVM_SEV_SNP_VCPU_STATE_GHCB_VALID;
	vcpu_sev_ioctl(vcpu, KVM_SEV_SNP_SET_VCPU_STATE, &state);
	snp_get_vcpu_state(vcpu, &state);
	TEST_ASSERT_EQ(state.valid_fields, KVM_SEV_SNP_VCPU_STATE_GHCB_VALID);
	TEST_ASSERT_EQ(state.vmsa_gpa, 0);
	TEST_ASSERT_EQ(state.ghcb_gpa, PAGE_SIZE);

	free(vmsas);
	kvm_vm_free(vm);
}

static void test_ghcb_registration(void)
{
	struct kvm_sev_snp_vcpu_state state = {};
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;

	vm = create_direct_vmsa_vm(1, guest_legacy_entry, &vcpu);
	snp_vm_launch_start(vm, snp_default_policy());
	snp_vm_launch_update(vm);
	snp_vm_launch_finish(vm);
	snp_get_vcpu_state(vcpu, &state);
	TEST_ASSERT_EQ(state.valid_fields, 0);

	state.valid_fields = KVM_SEV_SNP_VCPU_STATE_GHCB_VALID;
	state.ghcb_gpa = PAGE_SIZE;
	vcpu_sev_ioctl(vcpu, KVM_SEV_SNP_SET_VCPU_STATE, &state);
	memset(&state, 0, sizeof(state));
	snp_get_vcpu_state(vcpu, &state);
	TEST_ASSERT_EQ(state.valid_fields, KVM_SEV_SNP_VCPU_STATE_GHCB_VALID);
	TEST_ASSERT_EQ(state.ghcb_gpa, PAGE_SIZE);

	state.ghcb_gpa = 0;
	expect_set_vcpu_state_error(vcpu, &state, EINVAL);
	state.ghcb_gpa = GHCB_MSR_TERM_REQ;
	expect_set_vcpu_state_error(vcpu, &state, EINVAL);
	state.ghcb_gpa = BIT_ULL(63);
	expect_set_vcpu_state_error(vcpu, &state, EINVAL);
	snp_get_vcpu_state(vcpu, &state);
	TEST_ASSERT_EQ(state.valid_fields, KVM_SEV_SNP_VCPU_STATE_GHCB_VALID);
	TEST_ASSERT_EQ(state.ghcb_gpa, PAGE_SIZE);

	state.valid_fields = 0;
	vcpu_sev_ioctl(vcpu, KVM_SEV_SNP_SET_VCPU_STATE, &state);
	snp_get_vcpu_state(vcpu, &state);
	TEST_ASSERT_EQ(state.valid_fields, 0);
	TEST_ASSERT_EQ(state.ghcb_gpa, 0);
	kvm_vm_free(vm);
}

static void test_failed_launch_finish(void)
{
	struct kvm_sev_snp_vcpu_state state = {
		.valid_fields = KVM_SEV_SNP_VCPU_STATE_GHCB_VALID,
		.ghcb_gpa = PAGE_SIZE,
	};
	struct kvm_sev_snp_launch_finish finish = {
		.id_block_en = 1,
		.id_block_uaddr = -1ULL,
	};
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;

	vm = create_direct_vmsa_vm(1, guest_legacy_entry, &vcpu);
	snp_vm_launch_start(vm, snp_default_policy());
	snp_vm_launch_update(vm);

	/* Bad ID data fails after the vCPU has already been protected. */
	errno = 0;
	TEST_ASSERT_EQ(__vm_sev_ioctl(vm, KVM_SEV_SNP_LAUNCH_FINISH, &finish), -1);
	TEST_ASSERT_EQ(errno, EFAULT);
	expect_vcpu_state_unavailable(vcpu, &state, EINVAL);
	assert_vcpu_entry_failed(vcpu);
	kvm_vm_free(vm);
}

static void test_vmsa_memslot_replacement(void)
{
	const gpa_t gpa = BIT_ULL(32) + PAGE_SIZE;
	const u32 slot = 10;
	struct kvm_sev_snp_vcpu_state state;
	struct snp_test_vmsa *vmsa;
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;

	vm = create_direct_vmsa_vm(1, guest_legacy_entry, &vcpu);
	vmsa = aligned_alloc(PAGE_SIZE, PAGE_SIZE);
	TEST_ASSERT(vmsa, "Failed to allocate a VMSA source page");
	snp_prepare_vmsa(vcpu, vmsa, guest_legacy_entry);
	snp_vm_launch_start(vm, snp_default_policy());

	vm_userspace_mem_region_add(vm, VM_MEM_SRC_ANONYMOUS, gpa, slot, 1,
				    KVM_MEM_GUEST_MEMFD);
	snp_launch_update_vmsa(vm, gpa, vmsa);
	snp_vm_launch_update(vm);
	snp_vm_launch_finish(vm);
	snp_set_vcpu_state(vcpu, gpa);

	/* SET can fault in a new page after hole punching. */
	vm_guest_mem_punch_hole(vm, gpa, PAGE_SIZE);
	snp_set_vcpu_state(vcpu, gpa);
	assert_vcpu_entry_failed(vcpu);
	snp_get_vcpu_state(vcpu, &state);
	TEST_ASSERT_EQ(state.valid_fields, KVM_SEV_SNP_VCPU_STATE_VMSA_VALID);
	TEST_ASSERT_EQ(state.vmsa_gpa, gpa);

	vm_mem_region_delete(vm, slot);
	vm_userspace_mem_region_add(vm, VM_MEM_SRC_ANONYMOUS, gpa, slot, 1,
				    KVM_MEM_GUEST_MEMFD);
	vm_mem_set_private(vm, gpa, PAGE_SIZE);
	/* GET still reports the association while reload is pending. */
	snp_get_vcpu_state(vcpu, &state);
	TEST_ASSERT_EQ(state.valid_fields, KVM_SEV_SNP_VCPU_STATE_VMSA_VALID);
	TEST_ASSERT_EQ(state.vmsa_gpa, gpa);

	/* The replacement page is ordinary data and fails guest entry. */
	assert_vcpu_entry_failed(vcpu);
	snp_get_vcpu_state(vcpu, &state);
	TEST_ASSERT_EQ(state.valid_fields, KVM_SEV_SNP_VCPU_STATE_VMSA_VALID);
	TEST_ASSERT_EQ(state.vmsa_gpa, gpa);

	vm_mem_region_delete(vm, slot);
	expect_set_vcpu_state_error(vcpu, &state, EINVAL);
	/* With no slot to resolve, reload clears the tracked GPA. */
	assert_vcpu_entry_failed(vcpu);
	snp_get_vcpu_state(vcpu, &state);
	TEST_ASSERT_EQ(state.valid_fields, 0);
	TEST_ASSERT_EQ(state.vmsa_gpa, 0);

	free(vmsa);
	kvm_vm_free(vm);
}

static void test_invalid_requests(void)
{
	const gpa_t shared_gpa = BIT_ULL(32) + PAGE_SIZE;
	struct kvm_sev_snp_vcpu_state state = {
		.valid_fields = KVM_SEV_SNP_VCPU_STATE_VMSA_VALID,
	};
	struct kvm_sev_snp_launch_update update = {
		.len = PAGE_SIZE,
		.type = KVM_SEV_SNP_PAGE_TYPE_ZERO,
	};
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	gpa_t private_gpa;

	vm = vm_create_with_one_vcpu(&vcpu, guest_legacy_entry);
	expect_vcpu_state_unavailable(vcpu, &state, ENOTTY);
	kvm_vm_free(vm);

	vm = create_direct_vmsa_vm(1, guest_legacy_entry, &vcpu);
	snp_vm_launch_start(vm, snp_default_policy());
	private_gpa = ____vm_phy_pages_alloc(vm, 1, VMSA_MIN_GPA,
					    vm->memslots[MEM_REGION_TEST_DATA], true, false);
	TEST_ASSERT(private_gpa & (VMSA_PMD_SIZE - 1), "unsafe VMSA GPA");
	vm_mem_set_private(vm, private_gpa, PAGE_SIZE);
	update.gfn_start = private_gpa >> PAGE_SHIFT;
	vm_sev_ioctl(vm, KVM_SEV_SNP_LAUNCH_UPDATE, &update);
	exclude_from_normal_launch(vm, private_gpa, 1);
	snp_vm_launch_update(vm);
	snp_vm_launch_finish(vm);

	vm_userspace_mem_region_add(vm, VM_MEM_SRC_ANONYMOUS, shared_gpa, 10, 1, 0);

	state.vmsa_gpa = private_gpa;
	state.pad[4] = 1;
	expect_set_vcpu_state_error(vcpu, &state, EINVAL);
	state.pad[4] = 0;
	state.valid_fields |= BIT_ULL(2);
	expect_set_vcpu_state_error(vcpu, &state, EINVAL);
	state.valid_fields &= ~BIT_ULL(2);
	state.vmsa_gpa = private_gpa + 1;
	expect_set_vcpu_state_error(vcpu, &state, EINVAL);
	state.vmsa_gpa = VMSA_PMD_SIZE;
	expect_set_vcpu_state_error(vcpu, &state, EINVAL);
	state.vmsa_gpa = BIT_ULL(63) + PAGE_SIZE;
	expect_set_vcpu_state_error(vcpu, &state, EINVAL);

	/* Failed VMSA lookup must leave the GHCB registration unchanged. */
	state.vmsa_gpa = shared_gpa;
	state.ghcb_gpa = PAGE_SIZE;
	state.valid_fields |= KVM_SEV_SNP_VCPU_STATE_GHCB_VALID;
	expect_set_vcpu_state_error(vcpu, &state, EFAULT);

	snp_get_vcpu_state(vcpu, &state);
	TEST_ASSERT_EQ(state.valid_fields, 0);
	TEST_ASSERT_EQ(state.ghcb_gpa, 0);

	/* SET accepts existing data backing.  VMRUN checks the RMP VMSA bit. */
	snp_set_vcpu_state(vcpu, private_gpa);
	snp_get_vcpu_state(vcpu, &state);
	TEST_ASSERT_EQ(state.valid_fields, KVM_SEV_SNP_VCPU_STATE_VMSA_VALID);
	TEST_ASSERT_EQ(state.vmsa_gpa, private_gpa);
	assert_vcpu_entry_failed(vcpu);

	kvm_vm_free(vm);
}

static void test_direct_vmsa_capability(void)
{
	struct kvm_enable_cap cap = {
		.cap = KVM_CAP_SNP_DIRECT_VMSA,
	};
	struct vm_shape shape = {
		.mode = VM_MODE_DEFAULT,
		.type = KVM_X86_SNP_VM,
	};
	struct kvm_vm *vm;

	vm = vm_create_barebones();
	TEST_ASSERT_EQ(__vm_enable_cap(vm, KVM_CAP_SNP_DIRECT_VMSA, 0), -1);
	TEST_ASSERT_EQ(errno, EINVAL);
	kvm_vm_free(vm);

	vm = __vm_create(shape, 1, 0);
	TEST_ASSERT_EQ(__vm_enable_cap(vm, KVM_CAP_SNP_DIRECT_VMSA, 1), -1);
	TEST_ASSERT_EQ(errno, EINVAL);
	cap.args[3] = 1;
	TEST_ASSERT_EQ(__vm_ioctl(vm, KVM_ENABLE_CAP, &cap), -1);
	TEST_ASSERT_EQ(errno, EINVAL);
	cap.args[3] = 0;
	cap.flags = 1;
	TEST_ASSERT_EQ(__vm_ioctl(vm, KVM_ENABLE_CAP, &cap), -1);
	TEST_ASSERT_EQ(errno, EINVAL);
	vm_enable_cap(vm, KVM_CAP_SNP_DIRECT_VMSA, 0);
	vm_vcpu_add(vm, 0, guest_legacy_entry);
	TEST_ASSERT_EQ(__vm_enable_cap(vm, KVM_CAP_SNP_DIRECT_VMSA, 0), -1);
	TEST_ASSERT_EQ(errno, EINVAL);
	kvm_vm_free(vm);
}

static void test_legacy_launch(void)
{
	struct kvm_sev_snp_vcpu_state state;
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	gva_t marker_gva;
	u64 *marker;

	vm = vm_sev_create_with_one_vcpu(KVM_X86_SNP_VM, guest_legacy_entry, &vcpu);
	marker_gva = vm_alloc_shared(vm, PAGE_SIZE, KVM_UTIL_MIN_VADDR,
				     MEM_REGION_TEST_DATA);
	marker = addr_gva2hva(vm, marker_gva);
	vcpu_args_set(vcpu, 1, marker_gva);
	vm_sev_launch(vm, snp_default_policy(), NULL);
	snp_get_vcpu_state(vcpu, &state);
	TEST_ASSERT_EQ(state.valid_fields, 0);
	TEST_ASSERT_EQ(state.vmsa_gpa, 0);
	expect_set_vcpu_state_error(vcpu, &state, EINVAL);

	*marker = 0;
	assert_vcpu_terminated(vcpu);
	TEST_ASSERT_EQ(*marker, LEGACY_MARKER);
	kvm_vm_free(vm);
}

int main(int argc, char *argv[])
{
	TEST_REQUIRE(kvm_check_cap(KVM_CAP_SNP_VCPU_STATE));
	TEST_REQUIRE(kvm_check_cap(KVM_CAP_SNP_DIRECT_VMSA));
	TEST_ASSERT(sizeof(struct snp_test_vmsa) <= PAGE_SIZE, "VMSA structure is too large");

	test_direct_vmsa_capability();
	test_ghcb_registration();
	test_failed_launch_finish();
	test_vmsa_memslot_replacement();
	test_invalid_requests();
	test_direct_vmsa();
	test_legacy_launch();
	return 0;
}
