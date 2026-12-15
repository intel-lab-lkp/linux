// SPDX-License-Identifier: GPL-2.0-only
/*
 * nv_s2_fill_race_test - Check that a stage-2 TLBI from a guest hypervisor
 * (L1) can't be overtaken by a shadow stage-2 fault of its guest (L2).
 *
 * KVM fills the shadow stage-2 on an L2 fault: it walks the L1's stage-2,
 * looks up the host page and then installs the shadow entry.  If the L1
 * removes the entry and issues a stage-2 TLBI after the walk and before the
 * shadow entry is installed, the fault must be retried.  Otherwise the L2
 * keeps a mapping of a page that the L1 has taken back.
 *
 * Two vcpus, both L1s at vEL2.  vcpu 0 runs an L2 that reads one page over
 * and over.  The page behind it is in a memslot registered with userfaultfd,
 * so the shadow fault blocks while the host looks up the page.  While it is
 * blocked, vcpu 1 clears the L1's stage-2 descriptor of the page and issues
 * the TLBI (and TLBI VMALLE1IS).  Then the host supplies the page and writes
 * new data into it, as an L1 reusing the page would.  The L2 must not read
 * the new data.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <linux/bitfield.h>
#include <linux/sizes.h>
#include <linux/userfaultfd.h>

#include <asm/sysreg.h>

#include "kvm_util.h"
#include "processor.h"
#include "test_util.h"
#include "ucall.h"

#include "kselftest_harness.h"

#define DATA_SLOT		10
#define TEST_IPA		0xc0000000UL	/* the L2's IPA of the page */
#define DATA_GPA		0x100000000UL	/* the L1's IPA of the page */
#define L1_IPA_BITS		32
#define TEST_VMID		1UL

#define OLD_TAG			0x01d01d01d01d01d0UL	/* the page as the L2 had it */
#define REUSED_TAG		0x5ec2e75ec2e75ec2UL	/* the L1's data after the TLBI */

/* Normal Write-Back memory, read/write, Inner Shareable, AF set. */
#define S2_ATTRS		((0xfUL << 2) | (3UL << 6) | (3UL << 8) | BIT(10))
#define S2_BLOCK		(S2_ATTRS | BIT(0))
#define S2_PAGE			(S2_ATTRS | BIT(0) | BIT(1))
#define S2_TABLE		(BIT(0) | BIT(1))

/* A 4K stage-2 with a 32-bit IPA space starts at level 1 (SL0 1). */
#define S2_START_LEVEL		1
#define VTCR_PS_40		2UL

#define HVC_REUSED		1

enum l1_tlbi {
	L1_TLBI_IPAS2E1IS,
	L1_TLBI_RIPAS2E1IS,
	L1_TLBI_VMALLS12E1IS,
	L1_TLBI_ALLE1IS,
};

/* Set up by the host. */
static u64 l2_stack_top;
static u64 test_vtcr;
static u64 test_vttbr;
static u64 *leaf;		/* the L1's stage-2 descriptor of the page */
static u64 tlbi_op;

/* Counted by the L1 on vcpu 0, read by the host. */
static u64 l2_aborts;

static void l2_code(void)
{
	for (;;) {
		u64 v = READ_ONCE(*(u64 *)TEST_IPA);

		if (v == REUSED_TAG) {
			register u64 x0 asm("x0") = HVC_REUSED;
			register u64 x1 asm("x1") = v;

			asm volatile("hvc #0" : "+r"(x0) : "r"(x1) : "memory");
		}
	}
}

/* The L1's stage-2 has no entry for the page: let the L2 try again. */
static void l1_dabt_handler(struct ex_regs *regs)
{
	WRITE_ONCE(l2_aborts, l2_aborts + 1);
}

static void l1_hvc_handler(struct ex_regs *regs)
{
	GUEST_ASSERT_EQ(regs->regs[0], HVC_REUSED);
	GUEST_SYNC_ARGS(HVC_REUSED, regs->regs[1], 0, 0, 0);
}

/* vcpu 0: enter the L2 at vEL1 on the test's stage-1. */
static void l1_run_l2(void)
{
	GUEST_ASSERT_EQ(get_current_el(), 2);

	write_sysreg_s(read_sysreg(sctlr_el1), SYS_SCTLR_EL12);
	write_sysreg_s(read_sysreg(tcr_el1), SYS_TCR_EL12);
	write_sysreg_s(read_sysreg(ttbr0_el1), SYS_TTBR0_EL12);
	write_sysreg_s(read_sysreg(mair_el1), SYS_MAIR_EL12);
	write_sysreg_s(read_sysreg(cpacr_el1), SYS_CPACR_EL12);
	write_sysreg_s(read_sysreg(vbar_el1), SYS_VBAR_EL12);
	write_sysreg(l2_stack_top, sp_el1);

	write_sysreg(test_vtcr, vtcr_el2);
	write_sysreg(test_vttbr, vttbr_el2);
	isb();
	write_sysreg((read_sysreg(hcr_el2) & ~HCR_EL2_TGE) | HCR_EL2_VM, hcr_el2);
	isb();

	write_sysreg(PSR_MODE_EL1h | PSR_F_BIT | PSR_I_BIT | PSR_A_BIT |
		     PSR_D_BIT, spsr_el2);
	write_sysreg((u64)l2_code, elr_el2);
	asm volatile("eret");

	GUEST_FAIL("eret to L2 returned");
}

static void issue_tlbi(void)
{
	/* TG 4K, SCALE 0, NUM 0: two pages from TEST_IPA. */
	u64 range = (1UL << 46) | (TEST_IPA >> 12);

	switch (tlbi_op) {
	case L1_TLBI_IPAS2E1IS:
		asm volatile("tlbi ipas2e1is, %0" : : "r"(TEST_IPA >> 12) : "memory");
		break;
	case L1_TLBI_RIPAS2E1IS:
		asm volatile("sys #4, c8, c0, #2, %0" : : "r"(range) : "memory");
		break;
	case L1_TLBI_VMALLS12E1IS:
		asm volatile("tlbi vmalls12e1is" : : : "memory");
		break;
	case L1_TLBI_ALLE1IS:
		asm volatile("tlbi alle1is" : : : "memory");
		break;
	default:
		GUEST_FAIL("Unknown TLBI %lu", tlbi_op);
	}
}

/*
 * vcpu 1: each time the host runs it, remove the page from the L1's
 * stage-2 the way an L1 must before it reuses the page.
 */
static void l1_unmap_page(void)
{
	GUEST_ASSERT_EQ(get_current_el(), 2);

	/* The TLBIs by VMID use the current VTTBR_EL2. */
	write_sysreg(test_vttbr, vttbr_el2);
	isb();

	for (;;) {
		GUEST_SYNC(0);

		WRITE_ONCE(*leaf, 0);
		dsb(ishst);
		issue_tlbi();
		dsb(ish);
		asm volatile("tlbi vmalle1is" : : : "memory");
		dsb(ish);
		isb();
	}
}

static u64 get_id_reg(struct kvm_vcpu *vcpu, u64 id)
{
	return vcpu_get_reg(vcpu, KVM_ARM64_SYS_REG(id));
}

/* A zeroed, page-aligned 4K stage-2 table in guest memory. */
static u64 *alloc_s2_table(struct kvm_vm *vm, gpa_t *gpa, gva_t *gva)
{
	gva_t va = vm_alloc(vm, 2 * SZ_4K, KVM_UTIL_MIN_VADDR);
	gpa_t pa = addr_gva2gpa(vm, va);
	u64 off = ((pa + SZ_4K - 1) & ~(SZ_4K - 1UL)) - pa;
	u64 *table = addr_gpa2hva(vm, pa + off);

	memset(table, 0, SZ_4K);
	*gpa = pa + off;
	*gva = va + off;
	return table;
}

static unsigned int s2_index(int level, u64 ipa)
{
	return (ipa >> (12 + (3 - level) * 9)) & 511;
}

/*
 * The L1's stage-2 maps IPA 0 to TEST_IPA 1:1 with 1G blocks, for the L2's
 * code, stack, page tables and counters, and TEST_IPA to DATA_GPA with a
 * page.  Returns the host's pointer to the page's descriptor.
 */
static u64 *build_l1_stage2(struct kvm_vm *vm)
{
	gpa_t table_gpa, next_gpa;
	gva_t table_gva, next_gva;
	u64 *table, *next;
	int level;
	u64 ipa;

	table = alloc_s2_table(vm, &table_gpa, &table_gva);
	test_vttbr = table_gpa | (TEST_VMID << 48);

	for (ipa = 0; ipa < TEST_IPA; ipa += SZ_1G)
		table[s2_index(S2_START_LEVEL, ipa)] = ipa | S2_BLOCK;

	for (level = S2_START_LEVEL; level < 3; level++) {
		next = alloc_s2_table(vm, &next_gpa, &next_gva);
		table[s2_index(level, TEST_IPA)] = next_gpa | S2_TABLE;
		table = next;
		table_gva = next_gva;
	}

	leaf = (u64 *)(table_gva + 8 * s2_index(3, TEST_IPA));

	test_vtcr = (64 - L1_IPA_BITS) | (1UL << 6) | (1UL << 8) | (1UL << 10) |
		    (3UL << 12) | (0UL << 14) | (VTCR_PS_40 << 16) | BIT(31);

	sync_global_to_guest(vm, test_vttbr);
	sync_global_to_guest(vm, test_vtcr);
	sync_global_to_guest(vm, leaf);

	return &table[s2_index(3, TEST_IPA)];
}

static bool l1_has_4k_s2(struct kvm_vcpu *vcpu)
{
	u64 mmfr0 = get_id_reg(vcpu, SYS_ID_AA64MMFR0_EL1);
	u64 tgran_2 = FIELD_GET(ID_AA64MMFR0_EL1_TGRAN4_2_MASK, mmfr0);
	u64 tgran = FIELD_GET(ID_AA64MMFR0_EL1_TGRAN4_MASK, mmfr0);

	if (tgran_2 == ID_AA64MMFR0_EL1_TGRAN4_2_TGRAN4)
		return tgran != ID_AA64MMFR0_EL1_TGRAN4_NI;
	return tgran_2 != ID_AA64MMFR0_EL1_TGRAN4_2_NI;
}

static bool l1_has_tlbirange(struct kvm_vcpu *vcpu)
{
	return FIELD_GET(ID_AA64ISAR0_EL1_TLB_MASK,
			 get_id_reg(vcpu, SYS_ID_AA64ISAR0_EL1)) >= ID_AA64ISAR0_EL1_TLB_RANGE;
}

/* The userfaultfd side: hold the L2's fault until the host says so. */
struct uffd_state {
	int uffd;
	u64 page_size;
	void *src;
	bool armed;
	sem_t faulted;		/* the shadow fault is blocked on the page */
	sem_t release;		/* the host says supply the page */
	sem_t supplied;
};

static void *uffd_thread(void *arg)
{
	struct uffd_state *u = arg;

	for (;;) {
		struct pollfd pfd = { .fd = u->uffd, .events = POLLIN };
		struct uffdio_copy copy;
		struct uffd_msg msg;
		u64 addr;

		if (poll(&pfd, 1, -1) < 0)
			continue;
		if (read(u->uffd, &msg, sizeof(msg)) != sizeof(msg))
			continue;
		if (msg.event != UFFD_EVENT_PAGEFAULT)
			continue;

		addr = msg.arg.pagefault.address & ~(u->page_size - 1);

		if (READ_ONCE(u->armed)) {
			WRITE_ONCE(u->armed, false);
			sem_post(&u->faulted);
			sem_wait(&u->release);
		}

		copy = (struct uffdio_copy) {
			.dst = addr,
			.src = (u64)u->src,
			.len = u->page_size,
		};
		if (ioctl(u->uffd, UFFDIO_COPY, &copy) && errno == EEXIST) {
			struct uffdio_range range = { addr, u->page_size };

			ioctl(u->uffd, UFFDIO_WAKE, &range);
		}
		sem_post(&u->supplied);
	}
	return NULL;
}

/* The vcpu running the L2. */
struct l2_runner {
	struct kvm_vcpu *vcpu;
	bool stop;
	u64 reused_reads;
	u64 value;
	bool failed;
};

static void kick_handler(int sig)
{
}

static void *l2_thread(void *arg)
{
	struct l2_runner *r = arg;
	struct ucall uc;

	while (!READ_ONCE(r->stop)) {
		if (__vcpu_run(r->vcpu)) {
			if (errno == EINTR)
				continue;
			WRITE_ONCE(r->failed, true);
			break;
		}

		switch (get_ucall(r->vcpu, &uc)) {
		case UCALL_SYNC:
			WRITE_ONCE(r->value, uc.args[2]);
			WRITE_ONCE(r->reused_reads, r->reused_reads + 1);
			break;
		case UCALL_ABORT:
			REPORT_GUEST_ASSERT(uc);
			WRITE_ONCE(r->failed, true);
			return NULL;
		default:
			WRITE_ONCE(r->failed, true);
			return NULL;
		}
	}
	return NULL;
}

static u64 now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static bool sem_wait_ms(sem_t *sem, u64 ms)
{
	u64 end = now_ms() + ms;

	while (sem_trywait(sem)) {
		if (now_ms() > end)
			return false;
		usleep(100);
	}
	return true;
}

#define ROUND_TIMEOUT_MS	60000
#define ABORTS_AFTER_REUSE	3

FIXTURE(nv_s2_fill_race) {
	struct kvm_vm *vm;
	struct kvm_vcpu *vcpus[2];
	struct uffd_state u;
	struct l2_runner runner;
	pthread_t uffd_tid, l2_tid;
	u64 *leaf_hva, leaf_desc;
	u64 *page_hva;
	u64 *aborts_hva;
};

FIXTURE_VARIANT(nv_s2_fill_race) {
	enum l1_tlbi op;
	int rounds;
};

FIXTURE_VARIANT_ADD(nv_s2_fill_race, ipas2e1is) {
	.op = L1_TLBI_IPAS2E1IS,
	.rounds = 20,
};

FIXTURE_VARIANT_ADD(nv_s2_fill_race, ripas2e1is) {
	.op = L1_TLBI_RIPAS2E1IS,
	.rounds = 20,
};

/* These unmap the whole of each shadow stage-2, which is slow under emulation. */
FIXTURE_VARIANT_ADD(nv_s2_fill_race, vmalls12e1is) {
	.op = L1_TLBI_VMALLS12E1IS,
	.rounds = 5,
};

FIXTURE_VARIANT_ADD(nv_s2_fill_race, alle1is) {
	.op = L1_TLBI_ALLE1IS,
	.rounds = 5,
};

FIXTURE_SETUP(nv_s2_fill_race)
{
	struct uffdio_register reg;
	struct uffdio_api api = { .api = UFFD_API };
	struct kvm_vcpu_init init;
	struct sigaction sa = { .sa_handler = kick_handler };
	void *guest_code[2] = { l1_run_l2, l1_unmap_page };
	struct kvm_vm *vm;
	u64 page_size;
	gva_t stack;
	int i;

	if (!test_supports_el2())
		SKIP(return, "no nested virtualization (boot with kvm-arm.mode=nested)");

	self->vm = vm_create(2);
	vm = self->vm;
	kvm_get_default_vcpu_target(vm, &init);
	init.features[0] |= BIT(KVM_ARM_VCPU_HAS_EL2);
	for (i = 0; i < 2; i++)
		self->vcpus[i] = aarch64_vcpu_add(vm, i, &init, guest_code[i]);

	if (!l1_has_4k_s2(self->vcpus[0]))
		SKIP(return, "the L1 can't use a 4K stage-2 granule");
	if (FIELD_GET(ID_AA64MMFR0_EL1_PARANGE_MASK,
		      get_id_reg(self->vcpus[0], SYS_ID_AA64MMFR0_EL1)) < VTCR_PS_40)
		SKIP(return, "the L1's PA range is smaller than 40 bits");
	if (variant->op == L1_TLBI_RIPAS2E1IS && !l1_has_tlbirange(self->vcpus[0]))
		SKIP(return, "the L1 doesn't have FEAT_TLBIRANGE");

	kvm_arch_vm_finalize_vcpus(vm);
	vm_init_descriptor_tables(vm);
	for (i = 0; i < 2; i++)
		vcpu_init_descriptor_tables(self->vcpus[i]);
	vm_install_sync_handler(vm, VECTOR_SYNC_LOWER_64, ESR_ELx_EC_HVC64,
				l1_hvc_handler);
	vm_install_sync_handler(vm, VECTOR_SYNC_LOWER_64, ESR_ELx_EC_DABT_LOW,
				l1_dabt_handler);

	stack = vm_alloc(vm, 4 * vm->page_size, KVM_UTIL_MIN_VADDR);
	l2_stack_top = stack + 4 * vm->page_size;
	sync_global_to_guest(vm, l2_stack_top);

	tlbi_op = variant->op;
	sync_global_to_guest(vm, tlbi_op);

	page_size = getpagesize();
	vm_userspace_mem_region_add(vm, VM_MEM_SRC_ANONYMOUS, DATA_GPA, DATA_SLOT,
				    page_size / vm->page_size, 0);
	virt_map(vm, TEST_IPA, TEST_IPA, 1);
	self->page_hva = addr_gpa2hva(vm, DATA_GPA);

	self->leaf_hva = build_l1_stage2(vm);
	self->leaf_desc = DATA_GPA | S2_PAGE;

	self->aborts_hva = addr_gva2hva(vm, (gva_t)&l2_aborts);

	/* The page is missing until the uffd thread supplies it. */
	self->u.page_size = page_size;
	self->u.uffd = syscall(__NR_userfaultfd, O_CLOEXEC | O_NONBLOCK);
	if (self->u.uffd < 0)
		SKIP(return, "no userfaultfd: %s", strerror(errno));
	TEST_ASSERT(!ioctl(self->u.uffd, UFFDIO_API, &api), "UFFDIO_API");
	reg = (struct uffdio_register) {
		.range = { (u64)self->page_hva, page_size },
		.mode = UFFDIO_REGISTER_MODE_MISSING,
	};
	TEST_ASSERT(!ioctl(self->u.uffd, UFFDIO_REGISTER, &reg), "UFFDIO_REGISTER");
	TEST_ASSERT(!madvise(self->page_hva, page_size, MADV_DONTNEED), "MADV_DONTNEED");

	self->u.src = aligned_alloc(page_size, page_size);
	for (i = 0; i < page_size / 8; i++)
		((u64 *)self->u.src)[i] = OLD_TAG;
	sem_init(&self->u.faulted, 0, 0);
	sem_init(&self->u.release, 0, 0);
	sem_init(&self->u.supplied, 0, 0);
	pthread_create(&self->uffd_tid, NULL, uffd_thread, &self->u);

	sigaction(SIGUSR1, &sa, NULL);
}

FIXTURE_TEARDOWN(nv_s2_fill_race)
{
	/* The L2's vcpu may still be in KVM_RUN: let the process exit free the VM. */
}

TEST_F_TIMEOUT(nv_s2_fill_race, tlbi_beats_shadow_fault, 1800)
{
	struct ucall uc;
	int round, stale = 0;

	/* vcpu 1 waits for the first round. */
	vcpu_run(self->vcpus[1]);
	ASSERT_EQ(get_ucall(self->vcpus[1], &uc), UCALL_SYNC);

	self->runner.vcpu = self->vcpus[0];
	pthread_create(&self->l2_tid, NULL, l2_thread, &self->runner);

	for (round = 0; round < variant->rounds; round++) {
		u64 reused_before = READ_ONCE(self->runner.reused_reads);
		u64 aborts, end;

		/* Make the page missing again and let the L1's stage-2 map it. */
		WRITE_ONCE(self->u.armed, true);
		ASSERT_EQ(madvise(self->page_hva, self->u.page_size, MADV_DONTNEED), 0);
		WRITE_ONCE(*self->leaf_hva, self->leaf_desc);

		/* The L2's shadow fault has walked the L1's stage-2 and is blocked. */
		if (!sem_wait_ms(&self->u.faulted, ROUND_TIMEOUT_MS)) {
			TH_LOG("round %d: the L2 never faulted on the page", round);
			ASSERT_TRUE(false);
		}

		/* The L1 removes the page and issues the TLBI. */
		vcpu_run(self->vcpus[1]);
		ASSERT_EQ(get_ucall(self->vcpus[1], &uc), UCALL_SYNC);
		ASSERT_EQ(READ_ONCE(*self->leaf_hva), 0);

		/* Finish the shadow fault, then reuse the page. */
		sem_post(&self->u.release);
		ASSERT_TRUE(sem_wait_ms(&self->u.supplied, ROUND_TIMEOUT_MS));
		aborts = READ_ONCE(*self->aborts_hva);
		WRITE_ONCE(*self->page_hva, REUSED_TAG);

		/* The L2 must keep taking stage-2 aborts and never read the new data. */
		end = now_ms() + ROUND_TIMEOUT_MS;
		while (READ_ONCE(self->runner.reused_reads) == reused_before &&
		       READ_ONCE(*self->aborts_hva) < aborts + ABORTS_AFTER_REUSE &&
		       !READ_ONCE(self->runner.failed) && now_ms() < end)
			usleep(100);

		ASSERT_FALSE(READ_ONCE(self->runner.failed));
		if (READ_ONCE(self->runner.reused_reads) != reused_before) {
			stale++;
			TH_LOG("round %d: after the TLBI the L2 read 0x%lx from the reused page",
			       round, READ_ONCE(self->runner.value));
		} else if (READ_ONCE(*self->aborts_hva) < aborts + ABORTS_AFTER_REUSE) {
			TH_LOG("round %d: the L2 neither read the page nor faulted", round);
			ASSERT_TRUE(false);
		}
	}

	TH_LOG("%d rounds, the L2 kept a stale mapping in %d", variant->rounds, stale);
	EXPECT_EQ(stale, 0);

	WRITE_ONCE(self->runner.stop, true);
	pthread_kill(self->l2_tid, SIGUSR1);
}

TEST_HARNESS_MAIN
