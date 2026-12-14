// SPDX-License-Identifier: GPL-2.0
/*
 * pkvm_mem_share - MEM_SHARE, MEM_UNSHARE and HYP_MEMINFO, and EL2 zeroing a
 * protected VM's private pages at teardown.
 *
 * Copyright (C) 2025 Google LLC
 * Author: Fuad Tabba <fuad.tabba@linux.dev>
 */

#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>

#include <linux/arm-smccc.h>

#include "kvm_util.h"
#include "pkvm.h"
#include "processor.h"
#include "test_util.h"

/* A page here is a host page, which is the granule of MEM_SHARE. */
static u64 granule;

#define GUEST_MEMSLOT	(PKVM_IDMAP_MEMSLOT + 1)
#define GPA_BASE	BIT_ULL(30)
#define GVA_BASE	GPA_BASE
#define GPA_PAGES	16
#define GPA_SIZE	((size_t)GPA_PAGES * granule)

/* Each case uses its own pages of the guest memslot. */
#define P_SHARE			0
#define P_SHARED_AT_TEARDOWN	1

/* Recognizable value the host must still see in a page that isn't zeroed. */
#define DIRTY_VAL		0x0badf00ddeadbeefUL

/* An aligned IPA outside every memslot. */
#define OUTSIDE_IPA		BIT_ULL(31)

/* What one last-level stage-2 table maps, e.g., 2M on a 4K host. */
#define BLOCK_SIZE		(granule / 8 * granule)

#define PRESSURE_MEMSLOT	(GUEST_MEMSLOT + 1)
#define PRESSURE_PAGES		64
#define PRESSURE_SIZE		((u64)PRESSURE_PAGES * BLOCK_SIZE)
#define PRESSURE_GPA		BIT_ULL(32)
#define PRESSURE_GVA		BIT_ULL(32)

enum guest_cmd {
	CMD_HOST_INC_SHARED = 1,
	CMD_HOST_ACCESS_PRIVATE,
};

#define HOST_CMD(cmd, idx)	GUEST_SYNC_ARGS(cmd, idx, 0, 0, 0)

static u64 page_ipa(int idx)
{
	return GPA_BASE + (u64)idx * granule;
}

static volatile u64 *page_va(int idx)
{
	return (volatile u64 *)(GVA_BASE + (u64)idx * granule);
}

static unsigned long hvc_share(u64 ipa, u64 arg2, u64 arg3)
{
	return pkvm_hvc(ARM_SMCCC_VENDOR_HYP_KVM_MEM_SHARE_FUNC_ID, ipa, arg2, arg3);
}

static unsigned long hvc_unshare(u64 ipa, u64 arg2, u64 arg3)
{
	return pkvm_hvc(ARM_SMCCC_VENDOR_HYP_KVM_MEM_UNSHARE_FUNC_ID, ipa, arg2, arg3);
}

static void test_meminfo(void)
{
	u32 meminfo = ARM_SMCCC_VENDOR_HYP_KVM_HYP_MEMINFO_FUNC_ID;

	GUEST_ASSERT_EQ(pkvm_hvc(meminfo, 0, 0, 0), granule);

	GUEST_ASSERT_EQ(pkvm_hvc(meminfo, 1, 0, 0), SMCCC_RET_INVALID_PARAMETER);
	GUEST_ASSERT_EQ(pkvm_hvc(meminfo, 0, 1, 0), SMCCC_RET_INVALID_PARAMETER);
	GUEST_ASSERT_EQ(pkvm_hvc(meminfo, 0, 0, 1), SMCCC_RET_INVALID_PARAMETER);
}

static void test_arg_validation(void)
{
	u64 ipa = page_ipa(P_SHARE);

	/* Non-zero arg2 or arg3, and an unaligned IPA, are rejected before any page walk. */
	GUEST_ASSERT_EQ(hvc_share(ipa, 1, 0), SMCCC_RET_INVALID_PARAMETER);
	GUEST_ASSERT_EQ(hvc_share(ipa, 0, 1), SMCCC_RET_INVALID_PARAMETER);
	GUEST_ASSERT_EQ(hvc_share(ipa + 0x80, 0, 0), SMCCC_RET_INVALID_PARAMETER);
	GUEST_ASSERT_EQ(hvc_unshare(ipa, 1, 0), SMCCC_RET_INVALID_PARAMETER);
	GUEST_ASSERT_EQ(hvc_unshare(ipa, 0, 1), SMCCC_RET_INVALID_PARAMETER);
	GUEST_ASSERT_EQ(hvc_unshare(ipa + 0x80, 0, 0), SMCCC_RET_INVALID_PARAMETER);
}

static void test_share_unshare(void)
{
	volatile u64 *val = page_va(P_SHARE);
	u64 ipa = page_ipa(P_SHARE);

	*val = 42;

	HOST_CMD(CMD_HOST_ACCESS_PRIVATE, P_SHARE);
	GUEST_ASSERT_EQ(*val, 42);

	GUEST_ASSERT_EQ(hvc_share(ipa, 0, 0), SMCCC_RET_SUCCESS);
	GUEST_ASSERT_EQ(hvc_share(ipa, 0, 0), SMCCC_RET_INVALID_PARAMETER);

	HOST_CMD(CMD_HOST_INC_SHARED, P_SHARE);
	GUEST_ASSERT_EQ(*val, 43);

	GUEST_ASSERT_EQ(hvc_unshare(ipa, 0, 0), SMCCC_RET_SUCCESS);
	GUEST_ASSERT_EQ(hvc_unshare(ipa, 0, 0), SMCCC_RET_INVALID_PARAMETER);

	HOST_CMD(CMD_HOST_ACCESS_PRIVATE, P_SHARE);
	GUEST_ASSERT_EQ(*val, 43);
}

static void guest_code(void)
{
	volatile u64 *p = (volatile u64 *)GVA_BASE;
	size_t i;

	pkvm_guest_init();

	test_meminfo();
	test_arg_validation();
	test_share_unshare();

	/* Dirty every page, so that a page that reads 0 after teardown is one EL2 zeroed. */
	for (i = 0; i < GPA_SIZE / sizeof(*p); i++)
		p[i] = DIRTY_VAL;

	/* Teardown doesn't zero a page the guest left shared. */
	GUEST_ASSERT_EQ(hvc_share(page_ipa(P_SHARED_AT_TEARDOWN), 0, 0), SMCCC_RET_SUCCESS);

	GUEST_DONE();
}

static void expect_sea_handler(struct ex_regs *regs)
{
	u64 esr = read_sysreg(esr_el1);

	GUEST_ASSERT_EQ(ESR_ELx_EC(esr), ESR_ELx_EC_DABT_CUR);
	GUEST_ASSERT_EQ(esr & ESR_ELx_FSC, ESR_ELx_FSC_EXTABT);

	GUEST_DONE();
}

static void guest_share_outside(void)
{
	pkvm_guest_init();

	hvc_share(OUTSIDE_IPA, 0, 0);
	GUEST_FAIL("MEM_SHARE of an IPA outside every memslot returned to the guest");
}

/* Each fault requires a new stage-2 last-level table. */
static void guest_memcache_pressure(void)
{
	volatile u64 *p = (volatile u64 *)PRESSURE_GVA;
	int i;

	pkvm_guest_init();

	for (i = 0; i < PRESSURE_PAGES; i++)
		p[i * granule / sizeof(*p)] = i + 1;
	for (i = 0; i < PRESSURE_PAGES; i++)
		GUEST_ASSERT_EQ(p[i * granule / sizeof(*p)], i + 1);

	GUEST_DONE();
}

static void guest_touch_one_page(void)
{
	pkvm_guest_init();

	*page_va(0) = 1;

	GUEST_DONE();
}

static sigjmp_buf sigsegv_jmpbuf;
static volatile void *sigsegv_expected;

/* The test maps the guest memslot itself, so it can read the memory after the VM is freed. */
static u64 *guest_mem;

static u64 *host_page(int idx)
{
	return guest_mem + (size_t)idx * granule / sizeof(*guest_mem);
}

static void sigsegv_handler(int sig, siginfo_t *si, void *ctx)
{
	TEST_ASSERT(si->si_addr == sigsegv_expected,
		    "SIGSEGV at %p, expected %p", si->si_addr, sigsegv_expected);
	siglongjmp(sigsegv_jmpbuf, 1);
}

static void host_access_private(int idx)
{
	struct sigaction old, sa = {
		.sa_sigaction	= sigsegv_handler,
		.sa_flags	= SA_SIGINFO,
	};
	volatile bool read_faulted = false, write_faulted = false;
	volatile u64 *p = host_page(idx);

	sigsegv_expected = (void *)p;
	sigaction(SIGSEGV, &sa, &old);
	if (sigsetjmp(sigsegv_jmpbuf, 1) == 0)
		(void)*p;
	else
		read_faulted = true;
	if (sigsetjmp(sigsegv_jmpbuf, 1) == 0)
		*p = DIRTY_VAL;
	else
		write_faulted = true;
	sigaction(SIGSEGV, &old, NULL);

	TEST_ASSERT(read_faulted, "Host read private guest memory without faulting");
	TEST_ASSERT(write_faulted, "Host wrote private guest memory without faulting");
}

static void on_sync(struct kvm_vcpu *vcpu, struct ucall *uc)
{
	u64 *p = host_page(uc->args[2]);

	switch (uc->args[1]) {
	case CMD_HOST_INC_SHARED:
		(*p)++;
		break;
	case CMD_HOST_ACCESS_PRIVATE:
		host_access_private(uc->args[2]);
		break;
	default:
		TEST_FAIL("Unexpected guest command %lu", uc->args[1]);
	}
}

static void test_run(void)
{
	const char *name = "share/unshare, and teardown zeroing";
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	size_t j;
	int i;

	vm = pkvm_vm_create_with_one_vcpu(&vcpu, guest_code);
	guest_mem = kvm_mmap(GPA_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1);
	vm_set_user_memory_region2(vm, GUEST_MEMSLOT, 0, GPA_BASE, GPA_SIZE, guest_mem, -1, 0);
	virt_map(vm, GVA_BASE, GPA_BASE, GPA_SIZE / vm->page_size);
	write_guest_global(vm, granule, granule);

	pkvm_run_loop(vcpu, on_sync);
	kvm_vm_free(vm);

	for (i = 0; i < GPA_PAGES; i++) {
		u64 want = i == P_SHARED_AT_TEARDOWN ? DIRTY_VAL : 0;
		u64 *p = host_page(i);

		for (j = 0; j < granule / sizeof(*p); j++)
			TEST_ASSERT(p[j] == want,
				    "Guest page %d holds 0x%lx, not 0x%lx, after teardown",
				    i, p[j], want);
	}
	kvm_munmap(guest_mem, GPA_SIZE);

	ksft_test_result_pass("%s\n", name);
}

/*
 * EL2 reports the share to the host as a stage-2 translation fault on the IPA with ISV clear.
 * The host doesn't find a memslot for the IPA, and injects an external abort.
 */
static void test_share_outside_memslot(void)
{
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;

	vm = pkvm_vm_create_with_one_vcpu(&vcpu, guest_share_outside);
	vm_install_sync_handler(vm, VECTOR_SYNC_CURRENT, ESR_ELx_EC_DABT_CUR, expect_sea_handler);

	pkvm_run_loop(vcpu, NULL);
	kvm_vm_free(vm);

	ksft_test_result_pass("share of an IPA outside every memslot takes an external abort\n");
}

static void test_memcache_pressure(void)
{
	const char *name = "faults that each require new stage-2 tables";
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	void *mem;
	int i;

	vm = pkvm_vm_create_with_one_vcpu(&vcpu, guest_memcache_pressure);

	/* 32G on a 64K host, of which the guest touches one page per block. */
	mem = kvm_mmap(PRESSURE_SIZE, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1);
	if (thp_configured())
		kvm_madvise(mem, PRESSURE_SIZE, MADV_NOHUGEPAGE);
	vm_set_user_memory_region2(vm, PRESSURE_MEMSLOT, 0, PRESSURE_GPA, PRESSURE_SIZE,
				   mem, -1, 0);
	for (i = 0; i < PRESSURE_PAGES; i++)
		virt_pg_map(vm, PRESSURE_GVA + i * granule, PRESSURE_GPA + i * BLOCK_SIZE);
	write_guest_global(vm, granule, granule);

	pkvm_run_loop(vcpu, NULL);
	kvm_vm_free(vm);
	kvm_munmap(mem, PRESSURE_SIZE);

	ksft_test_result_pass("%s\n", name);
}

static unsigned long hugetlb_free_pages(void)
{
	unsigned long free = 0, rsvd = 0;
	char line[64];
	FILE *f;

	f = fopen("/proc/meminfo", "r");
	TEST_ASSERT(f, "fopen /proc/meminfo");

	while (fgets(line, sizeof(line), f)) {
		if (sscanf(line, "HugePages_Free: %lu", &free) == 1)
			continue;
		if (sscanf(line, "HugePages_Rsvd: %lu", &rsvd) == 1)
			break;
	}
	fclose(f);

	return free > rsvd ? free - rsvd : 0;
}

/* A protected guest's pages must be swap-backed, so the first fault on a hugetlb page fails. */
static void test_hugetlb_refused(const char *name)
{
	size_t hpage_size = get_backing_src_pagesz(VM_MEM_SRC_ANONYMOUS_HUGETLB);
	gpa_t gpa = align_up(GPA_BASE, hpage_size);
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	int ret;

	vm = pkvm_vm_create_with_one_vcpu(&vcpu, guest_touch_one_page);
	if (gpa + hpage_size > pkvm_idmap_gpa(vm)) {
		kvm_vm_free(vm);
		ksft_test_result_skip("%s: default hugepage doesn't fit in IPA space\n", name);
		return;
	}

	vm_userspace_mem_region_add(vm, VM_MEM_SRC_ANONYMOUS_HUGETLB, gpa, GUEST_MEMSLOT,
				    hpage_size / vm->page_size, 0);
	virt_map(vm, GVA_BASE, gpa, 1);

	ret = _vcpu_run(vcpu);
	TEST_ASSERT(ret == -1 && errno == EIO,
		    "hugetlb-backed memslot: KVM_RUN rc %d errno %d", ret, errno);

	kvm_vm_free(vm);

	ksft_test_result_pass("%s\n", name);
}

int main(void)
{
	const char *hugetlb = "hugetlb memory rejected for a protected VM";

	TEST_REQUIRE(pkvm_supported());
	granule = getpagesize();

	ksft_print_header();
	ksft_set_plan(4);

	test_run();

	if (hugetlb_free_pages())
		test_hugetlb_refused(hugetlb);
	else
		ksft_test_result_skip("%s: no hugetlb pages free\n", hugetlb);

	test_share_outside_memslot();
	test_memcache_pressure();

	ksft_finished();
}
