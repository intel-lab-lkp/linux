// SPDX-License-Identifier: GPL-2.0-only
/*
 * RISC-V KVM G-stage binary stats test.
 *
 * Verify that per-VM G-stage page table and leaf mapping statistics
 * (pgtable_pages, pages_4k, pages_2m, pages_1g) stay accurate across
 * 4K mapping, write-protection, huge-page splitting, and memslot removal.
 */
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "kvm_util.h"
#include "kselftest.h"
#include "test_util.h"

#define TEST_SLOT		1
#define TEST_GPA		0x10000000ULL
#define TEST_NR_4K_PAGES	16

#define TEST_HUGE_SLOT		2
#define TEST_HUGE_GPA		0x20000000ULL
#define SZ_2M			(2ULL * 1024 * 1024)
#define TEST_NR_2M_PAGES	(SZ_2M / 4096)

static void pre_fault_range(struct kvm_vcpu *vcpu, u64 gpa, u64 size)
{
	struct kvm_pre_fault_memory range = {
		.gpa = gpa,
		.size = size,
		.flags = 0,
	};

	while (range.size) {
		int ret = __vcpu_ioctl(vcpu, KVM_PRE_FAULT_MEMORY, &range);

		TEST_ASSERT(!ret, "KVM_PRE_FAULT_MEMORY failed: %d (gpa=0x%llx, rem=0x%llx)",
			    ret, (unsigned long long)range.gpa,
			    (unsigned long long)range.size);
	}
}

static void test_4k_lifecycle(void)
{
	struct kvm_vm *vm;
	struct kvm_vcpu *vcpu;
	u64 pgtable_init, pgtable_mapped;
	u64 expected_root_pages = 16384 / getpagesize();
	void *hva;

	vm = vm_create_barebones();
	vcpu = __vm_vcpu_add(vm, 0);

	pgtable_init = vm_get_stat(vm, pgtable_pages);
	TEST_ASSERT_EQ(pgtable_init, expected_root_pages);
	TEST_ASSERT_EQ(vm_get_stat(vm, pages_4k), 0);
	TEST_ASSERT_EQ(vm_get_stat(vm, pages_2m), 0);
	TEST_ASSERT_EQ(vm_get_stat(vm, pages_1g), 0);

	vm_userspace_mem_region_add(vm, VM_MEM_SRC_ANONYMOUS, TEST_GPA,
				    TEST_SLOT, TEST_NR_4K_PAGES, 0);
	hva = addr_gpa2hva(vm, TEST_GPA);
	memset(hva, 0x5a, TEST_NR_4K_PAGES * 4096);

	pre_fault_range(vcpu, TEST_GPA, TEST_NR_4K_PAGES * 4096);

	pgtable_mapped = vm_get_stat(vm, pgtable_pages);
	TEST_ASSERT(pgtable_mapped > pgtable_init,
		    "Expected pgtable_pages (%llu) > initial (%llu)",
		    (unsigned long long)pgtable_mapped,
		    (unsigned long long)pgtable_init);
	TEST_ASSERT_EQ(vm_get_stat(vm, pages_4k), TEST_NR_4K_PAGES);
	TEST_ASSERT_EQ(vm_get_stat(vm, pages_2m), 0);
	TEST_ASSERT_EQ(vm_get_stat(vm, pages_1g), 0);

	/* Re-faulting and write-protecting must not drift leaf counts. */
	pre_fault_range(vcpu, TEST_GPA, TEST_NR_4K_PAGES * 4096);
	TEST_ASSERT_EQ(vm_get_stat(vm, pages_4k), TEST_NR_4K_PAGES);

	vm_mem_region_set_flags(vm, TEST_SLOT, KVM_MEM_LOG_DIRTY_PAGES);
	TEST_ASSERT_EQ(vm_get_stat(vm, pages_4k), TEST_NR_4K_PAGES);

	pre_fault_range(vcpu, TEST_GPA, TEST_NR_4K_PAGES * 4096);
	TEST_ASSERT_EQ(vm_get_stat(vm, pages_4k), TEST_NR_4K_PAGES);

	vm_mem_region_delete(vm, TEST_SLOT);
	TEST_ASSERT_EQ(vm_get_stat(vm, pages_4k), 0);
	TEST_ASSERT_EQ(vm_get_stat(vm, pages_2m), 0);
	TEST_ASSERT_EQ(vm_get_stat(vm, pages_1g), 0);

	kvm_vm_free(vm);
	ksft_test_result_pass("4k_mapping_and_unmap\n");
}

static void test_2m_split_lifecycle(void)
{
	struct kvm_vm *vm;
	struct kvm_vcpu *vcpu;
	u64 pgtable_before_split, pages_2m_mapped, pages_4k_mapped;
	void *hva;

	vm = vm_create_barebones();
	vcpu = __vm_vcpu_add(vm, 0);

	vm_userspace_mem_region_add(vm, VM_MEM_SRC_ANONYMOUS_THP, TEST_HUGE_GPA,
				    TEST_HUGE_SLOT, TEST_NR_2M_PAGES, 0);
	hva = addr_gpa2hva(vm, TEST_HUGE_GPA);
	madvise(hva, SZ_2M, MADV_HUGEPAGE);
	memset(hva, 0xa5, SZ_2M);

	pre_fault_range(vcpu, TEST_HUGE_GPA, SZ_2M);

	pages_2m_mapped = vm_get_stat(vm, pages_2m);
	pages_4k_mapped = vm_get_stat(vm, pages_4k);
	pgtable_before_split = vm_get_stat(vm, pgtable_pages);

	if (pages_2m_mapped == 1) {
		TEST_ASSERT_EQ(pages_4k_mapped, 0);

		if (get_kvm_param_bool("eager_page_split")) {
			/* Enabling dirty logging eagerly splits the 2M leaf into 512 4K leaves. */
			vm_mem_region_set_flags(vm, TEST_HUGE_SLOT, KVM_MEM_LOG_DIRTY_PAGES);
			TEST_ASSERT_EQ(vm_get_stat(vm, pages_2m), 0);
			TEST_ASSERT_EQ(vm_get_stat(vm, pages_4k), TEST_NR_2M_PAGES);
			TEST_ASSERT_EQ(vm_get_stat(vm, pgtable_pages), pgtable_before_split + 1);
		}

		vm_mem_region_delete(vm, TEST_HUGE_SLOT);
		TEST_ASSERT_EQ(vm_get_stat(vm, pages_4k), 0);
		TEST_ASSERT_EQ(vm_get_stat(vm, pages_2m), 0);
		ksft_test_result_pass("2m_thp_and_dirty_log_split\n");
	} else {
		TEST_ASSERT_EQ(pages_2m_mapped, 0);
		TEST_ASSERT_EQ(pages_4k_mapped, TEST_NR_2M_PAGES);

		vm_mem_region_delete(vm, TEST_HUGE_SLOT);
		TEST_ASSERT_EQ(vm_get_stat(vm, pages_4k), 0);
		ksft_test_result_pass("2m_slot_4k_fallback_and_unmap\n");
	}

	kvm_vm_free(vm);
}

int main(void)
{
	ksft_print_header();

	TEST_REQUIRE(kvm_has_cap(KVM_CAP_BINARY_STATS_FD));
	TEST_REQUIRE(kvm_has_cap(KVM_CAP_PRE_FAULT_MEMORY));

	ksft_set_plan(2);

	test_4k_lifecycle();
	test_2m_split_lifecycle();

	ksft_finished();
}
