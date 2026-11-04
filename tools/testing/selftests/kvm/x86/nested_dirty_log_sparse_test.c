// SPDX-License-Identifier: GPL-2.0
/*
 * Dirty logging of memory that L2 maps sparsely.
 *
 * KVM allocates shadow MMU rmaps in chunks that cover 2 MiB of guest memory
 * at the 4 KiB level, and only for chunks that hold a mapped gfn.  L2 writes
 * pages at both ends of a chunk, in the next chunk, and in chunks separated
 * by unallocated ones.  Enabling dirty logging write-protects the memslot by
 * walking its rmaps, so a mapped page that the walk misses stays writable,
 * and L2's next write to it is missing from the dirty log.
 *
 * A second test maps the memory with 2 MiB pages in L1's TDP page tables and
 * verifies that eager page splitting splits the nested huge pages when
 * dirty logging is enabled, and that the 4 KiB SPTEs it creates are logged.
 */
#include <stdio.h>
#include <stdlib.h>
#include <linux/bitmap.h>
#include <linux/bitops.h>
#include <linux/sizes.h>

#include "test_util.h"
#include "kvm_util.h"
#include "processor.h"
#include "svm_util.h"
#include "vmx.h"

#define TEST_MEM_SLOT		1
#define TEST_MEM_BASE		0xc0000000ULL

/* 64 MiB, i.e. 32 rmap chunks at the 4 KiB level. */
#define SPARSE_MEM_PAGES	(SZ_64M / PAGE_SIZE)

/* 4 huge pages for the eager page splitting test. */
#define HUGE_MEM_PAGES		(4 * SZ_2M / PAGE_SIZE)
#define HUGE_PAGES_PER_2M	(SZ_2M / PAGE_SIZE)

/*
 * Page indices L2 writes in the sparse test: both ends of the first two
 * chunks, both ends of a chunk surrounded by unallocated chunks, and the
 * last page of the memslot.
 */
static const u64 sparse_pages[] = { 0, 511, 512, 1023, 8192, 8703,
				     SPARSE_MEM_PAGES - 1 };

#define NR_SPARSE_PAGES		ARRAY_SIZE(sparse_pages)

enum test_stage {
	STAGE_POPULATE = 1,	/* L2 maps the pages, dirty logging is off */
	STAGE_ALL,		/* L2 rewrites every page */
	STAGE_SUBSET,		/* L2 rewrites every other page */
};

static bool huge_test;

static void l2_write(u64 page, u64 val)
{
	WRITE_ONCE(*(u64 *)(TEST_MEM_BASE + page * PAGE_SIZE), val);
}

static u64 nr_test_pages(void)
{
	return huge_test ? HUGE_MEM_PAGES / HUGE_PAGES_PER_2M : NR_SPARSE_PAGES;
}

/* One page in each huge page in the huge test, the sparse pages otherwise. */
static u64 test_page(u64 i)
{
	return huge_test ? i * HUGE_PAGES_PER_2M + 1 : sparse_pages[i];
}

static void l2_guest_code(void)
{
	u64 i;

	for (i = 0; i < nr_test_pages(); i++)
		l2_write(test_page(i), STAGE_POPULATE);
	GUEST_SYNC(STAGE_POPULATE);

	for (i = 0; i < nr_test_pages(); i++)
		l2_write(test_page(i), STAGE_ALL);
	GUEST_SYNC(STAGE_ALL);

	for (i = 0; i < nr_test_pages(); i += 2)
		l2_write(test_page(i), STAGE_SUBSET);
	GUEST_SYNC(STAGE_SUBSET);

	vmcall();
}

static void l1_vmx_code(struct vmx_pages *vmx)
{
	prepare_for_vmx_operation(vmx);
	load_vmcs(vmx);
	prepare_vmcs(vmx, l2_guest_code);

	vmlaunch();
	GUEST_ASSERT_EQ(vmread(VM_EXIT_REASON), EXIT_REASON_VMCALL);
	GUEST_DONE();
}

static void l1_svm_code(struct svm_test_data *svm)
{
	generic_svm_setup(svm, l2_guest_code);

	run_guest(svm->vmcb, svm->vmcb_gpa);
	GUEST_ASSERT_EQ(svm->vmcb->control.exit_code, SVM_EXIT_VMMCALL);
	GUEST_DONE();
}

static void l1_guest_code(void *data)
{
	if (this_cpu_has(X86_FEATURE_VMX))
		l1_vmx_code(data);
	else
		l1_svm_code(data);
}

/* Returns true if L2 wrote @page in @stage. */
static bool page_written(u64 page, enum test_stage stage)
{
	u64 i;

	for (i = 0; i < nr_test_pages(); i++)
		if (test_page(i) == page)
			return stage != STAGE_SUBSET || !(i % 2);

	return false;
}

static void check_dirty_log(struct kvm_vm *vm, u64 npages,
			    enum test_stage stage, unsigned long *bmap)
{
	u64 page;

	kvm_vm_get_dirty_log(vm, TEST_MEM_SLOT, bmap);

	for (page = 0; page < npages; page++) {
		bool written = page_written(page, stage);

		TEST_ASSERT(test_bit(page, bmap) == written,
			    "Stage %d: page %lu incorrectly reported %s",
			    stage, page, written ? "clean" : "dirty");
		if (written)
			TEST_ASSERT_EQ(*(u64 *)addr_gpa2hva(vm, TEST_MEM_BASE + page * PAGE_SIZE),
				       stage);
	}
}

static void test_dirty_log(bool nested_tdp, bool huge)
{
	u64 npages = huge ? HUGE_MEM_PAGES : SPARSE_MEM_PAGES;
	enum vm_mem_backing_src_type src;
	u64 pages_2m = 0, pages_4k = 0;
	gva_t nested_gva = 0;
	struct kvm_vcpu *vcpu;
	unsigned long *bmap;
	struct kvm_vm *vm;
	struct ucall uc;

	pr_info("Nested TDP: %s, L1 TDP page size: %s\n",
		nested_tdp ? "enabled" : "disabled", huge ? "2M" : "4K");

	/* Room for L1's page tables and TDP page tables of the test memory. */
	vm = __vm_create_with_one_vcpu(&vcpu, 2 * (npages / 512 + 16),
				       l1_guest_code);
	if (nested_tdp)
		vm_enable_tdp(vm);

	if (kvm_cpu_has(X86_FEATURE_VMX))
		vcpu_alloc_vmx(vm, &nested_gva);
	else
		vcpu_alloc_svm(vm, &nested_gva);
	vcpu_args_set(vcpu, 1, nested_gva);

	src = huge ? VM_MEM_SRC_ANONYMOUS_HUGETLB : VM_MEM_SRC_ANONYMOUS;
	vm_userspace_mem_region_add(vm, src, TEST_MEM_BASE, TEST_MEM_SLOT,
				    npages, 0);
	virt_map(vm, TEST_MEM_BASE, TEST_MEM_BASE, npages);

	if (nested_tdp) {
		tdp_identity_map_default_memslots(vm);
		__tdp_map(vm, TEST_MEM_BASE, TEST_MEM_BASE, npages * PAGE_SIZE,
			  huge ? PG_LEVEL_2M : PG_LEVEL_4K);
	}

	huge_test = huge;
	sync_global_to_guest(vm, huge_test);

	bmap = bitmap_zalloc(npages);

	for (;;) {
		vcpu_run(vcpu);
		TEST_ASSERT_KVM_EXIT_REASON(vcpu, KVM_EXIT_IO);

		switch (get_ucall(vcpu, &uc)) {
		case UCALL_ABORT:
			REPORT_GUEST_ASSERT(uc);
			/* NOT REACHED */
		case UCALL_SYNC:
			break;
		case UCALL_DONE:
			goto done;
		default:
			TEST_FAIL("Unknown ucall %lu", uc.cmd);
		}

		if (uc.args[1] != STAGE_POPULATE) {
			check_dirty_log(vm, npages, uc.args[1], bmap);
			continue;
		}

		if (huge) {
			pages_2m = vm_get_stat(vm, pages_2m);
			pages_4k = vm_get_stat(vm, pages_4k);
		}

		/* Write-protect the memslot by walking its rmaps. */
		vm_mem_region_set_flags(vm, TEST_MEM_SLOT, KVM_MEM_LOG_DIRTY_PAGES);

		/*
		 * Only L2 maps the test memslot, so eager page splitting must
		 * have split exactly the nested huge pages L2 populated.
		 */
		if (huge) {
			u64 nr_huge = npages / HUGE_PAGES_PER_2M;
			u64 split = pages_2m - vm_get_stat(vm, pages_2m);

			TEST_ASSERT(split == nr_huge,
				    "Split %lu nested 2M pages, expected %lu",
				    split, nr_huge);
			TEST_ASSERT_EQ(vm_get_stat(vm, pages_4k),
				       pages_4k + nr_huge * HUGE_PAGES_PER_2M);
		}
	}

done:
	free(bmap);
	kvm_vm_free(vm);
}

static u64 free_2m_hugepages(void)
{
	u64 nr = 0;
	FILE *f;

	f = fopen("/sys/kernel/mm/hugepages/hugepages-2048kB/free_hugepages", "r");
	if (!f)
		return 0;
	if (fscanf(f, "%lu", &nr) != 1)
		nr = 0;
	fclose(f);

	return nr;
}

int main(int argc, char *argv[])
{
	TEST_REQUIRE(kvm_cpu_has(X86_FEATURE_VMX) || kvm_cpu_has(X86_FEATURE_SVM));

	test_dirty_log(/*nested_tdp=*/false, /*huge=*/false);

	if (!kvm_cpu_has_tdp())
		return 0;

	test_dirty_log(/*nested_tdp=*/true, /*huge=*/false);

	if (free_2m_hugepages() >= HUGE_MEM_PAGES / HUGE_PAGES_PER_2M &&
	    get_kvm_param_bool("tdp_mmu") && get_kvm_param_bool("eager_page_split"))
		test_dirty_log(/*nested_tdp=*/true, /*huge=*/true);
	else
		pr_info("Skipping eager page splitting test, needs 4 free 2M hugepages, tdp_mmu and eager_page_split\n");

	return 0;
}
