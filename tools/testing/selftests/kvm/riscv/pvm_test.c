// SPDX-License-Identifier: GPL-2.0
/*
 * RISC-V KVM PVM (Pagetable-based Virtual Machine) selftest.
 * Exercises the PVM backend without requiring the hardware Hypervisor (H)
 * extension:
 *   1. Bare-mode bootstrap, virtual S-CSR mediation, and SBI SRST exit.
 *   2. KVM dirty logging (KVM_GET/CLEAR_DIRTY_LOG) with shadow write-protect.
 *   3. mmu_notifier / rmap shadow invalidation on madvise(MADV_DONTNEED).
 *   4. SMEP and reserved Sv39 PTE fault delivery (no host lockup).
 *   5. 2-vCPU SMP bring-up via SBI HSM + SBI IPI/RFENCE shootdown.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>

#include "kvm_util.h"
#include "test_util.h"

#define REG_RISCV_PC	(KVM_REG_RISCV | KVM_REG_SIZE_U64 | KVM_REG_RISCV_CORE | 0)
#define RAM_BASE	0x80000000UL
#define RAM_SIZE	(8UL << 20)
#define NPAGES		(RAM_SIZE / 4096)
#define BM_WORDS	(NPAGES / 64)
#define CODE_OFF	0x200000UL

static uint32_t rv_lui(int rd, uint32_t imm20)
{
	return (imm20 << 12) | (rd << 7) | 0x37;
}

static uint32_t rv_addi(int rd, int rs1, int imm)
{
	return (((uint32_t)imm & 0xfff) << 20) | (rs1 << 15) | (rd << 7) | 0x13;
}

static uint32_t rv_ld(int rd, int rs1, int imm)
{
	return (((uint32_t)imm & 0xfff) << 20) | (rs1 << 15) | (3 << 12) | (rd << 7) | 0x03;
}

static uint32_t rv_sd(int rs2, int rs1, int imm)
{
	uint32_t u = (uint32_t)imm & 0xfff;

	return ((u >> 5) << 25) | (rs2 << 20) | (rs1 << 15) | (3 << 12) |
	       ((u & 0x1f) << 7) | 0x23;
}

static uint32_t rv_csrrw(int rd, int csr, int rs1)
{
	return (csr << 20) | (rs1 << 15) | (1 << 12) | (rd << 7) | 0x73;
}

static uint32_t rv_csrrs(int rd, int csr, int rs1)
{
	return (csr << 20) | (rs1 << 15) | (2 << 12) | (rd << 7) | 0x73;
}

static void rv_li32(uint32_t *code, int *n, int rd, uint32_t val)
{
	int32_t lo = (int32_t)(val << 20) >> 20; /* sign-extended low 12 bits */
	uint32_t hi = (uint32_t)((int64_t)val - lo) >> 12;

	code[(*n)++] = rv_lui(rd, hi);
	code[(*n)++] = rv_addi(rd, rd, lo);
}

static int kvm_fd;

static int pvm_create_vm(uint8_t **ram_out, uint32_t mem_flags)
{
	uint8_t *ram;
	struct kvm_userspace_memory_region mem = {
		.slot = 0,
		.flags = mem_flags,
		.guest_phys_addr = RAM_BASE,
		.memory_size = RAM_SIZE,
	};
	int vmfd;

	vmfd = ioctl(kvm_fd, KVM_CREATE_VM, 0);
	{
		struct kvm_enable_cap cap = {
			.cap = KVM_CAP_MANUAL_DIRTY_LOG_PROTECT2,
			.args = { KVM_DIRTY_LOG_MANUAL_PROTECT_ENABLE },
		};
		ioctl(vmfd, KVM_ENABLE_CAP, &cap);
	}
	TEST_ASSERT(vmfd >= 0, "KVM_CREATE_VM failed: %d", errno);

	ram = mmap(NULL, RAM_SIZE, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	TEST_ASSERT(ram != MAP_FAILED, "mmap failed");
	memset(ram, 0, RAM_SIZE);
	mem.userspace_addr = (uintptr_t)ram;
	TEST_ASSERT(!ioctl(vmfd, KVM_SET_USER_MEMORY_REGION, &mem),
		    "KVM_SET_USER_MEMORY_REGION failed: %d", errno);
	*ram_out = ram;
	return vmfd;
}

static int pvm_create_vcpu(int vmfd, int id, unsigned long pc, struct kvm_run **run_out)
{
	struct kvm_one_reg reg = { .id = REG_RISCV_PC, .addr = (uintptr_t)&pc };
	int vfd, sz;
	struct kvm_run *run;

	vfd = ioctl(vmfd, KVM_CREATE_VCPU, id);
	TEST_ASSERT(vfd >= 0, "KVM_CREATE_VCPU(%d) failed: %d", id, errno);
	sz = ioctl(kvm_fd, KVM_GET_VCPU_MMAP_SIZE, 0);
	run = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, vfd, 0);
	TEST_ASSERT(run != MAP_FAILED, "vcpu mmap failed");
	TEST_ASSERT(!ioctl(vfd, KVM_SET_ONE_REG, &reg), "SET pc failed: %d", errno);
	*run_out = run;
	return vfd;
}

static void emit_srst(uint32_t *code, int *n)
{
	rv_li32(code, n, 17, 0x53525354);
	code[(*n)++] = rv_addi(16, 0, 0);
	code[(*n)++] = rv_addi(10, 0, 0);
	code[(*n)++] = rv_addi(11, 0, 0);
	code[(*n)++] = 0x00000073;
}

static void run_until_shutdown(int vfd, struct kvm_run *run)
{
	TEST_ASSERT(!ioctl(vfd, KVM_RUN, 0), "KVM_RUN failed: %d", errno);
	TEST_ASSERT(run->exit_reason == KVM_EXIT_SYSTEM_EVENT,
		    "Expected KVM_EXIT_SYSTEM_EVENT, got %d", run->exit_reason);
	TEST_ASSERT(run->system_event.type == KVM_SYSTEM_EVENT_SHUTDOWN,
		    "Expected SHUTDOWN event, got %u", run->system_event.type);
}

/* 1. Bare-mode bootstrap, virtual S-CSR read/write, and SRST shutdown */
static void test_bootstrap_csr_srst(void)
{
	uint8_t *ram;
	uint32_t *code;
	int vmfd, vfd, n = 0;
	struct kvm_run *run;

	vmfd = pvm_create_vm(&ram, 0);
	code = (uint32_t *)(ram + CODE_OFF);
	vfd = pvm_create_vcpu(vmfd, 0, RAM_BASE + CODE_OFF, &run);

	/* t0 = 0x80201000 (zero-extended); csrw stvec, t0; csrr t1, stvec; sd t1, 0(t0) */
	code[n++] = rv_lui(5, 0x80021); code[n++] = 0x02029293; code[n++] = 0x0202d293;
	code[n++] = rv_csrrw(0, 0x105, 5);
	code[n++] = rv_csrrs(6, 0x105, 0);
	code[n++] = rv_sd(6, 5, 0);
	emit_srst(code, &n);

	run_until_shutdown(vfd, run);
	TEST_ASSERT(*(uint64_t *)(ram + 0x21000) == RAM_BASE + 0x21000,
		    "Virtual stvec readback mismatch: 0x%lx", *(uint64_t *)(ram + 0x21000));
	close(vfd); close(vmfd); munmap(ram, RAM_SIZE);
}

/* 2. KVM dirty logging across two rounds of KVM_GET/CLEAR_DIRTY_LOG */
static void test_dirty_logging(void)
{
	uint8_t *ram;
	uint32_t *code;
	int vmfd, vfd;
	struct kvm_run *run;

	vmfd = pvm_create_vm(&ram, KVM_MEM_LOG_DIRTY_PAGES);
	code = (uint32_t *)(ram + CODE_OFF);
	vfd = pvm_create_vcpu(vmfd, 0, RAM_BASE + CODE_OFF, &run);

	for (int round = 1; round <= 2; round++) {
		int pages[2] = { round == 1 ? 0x21 : 0x22, round == 1 ? 0x23 : 0x24 };
		uint64_t bm[BM_WORDS] = { 0 };
		struct kvm_dirty_log log = { .slot = 0, .dirty_bitmap = bm };

		struct kvm_clear_dirty_log clr = {
			.slot = 0, .num_pages = NPAGES, .first_page = 0, .dirty_bitmap = bm,
		};
		unsigned long pc = RAM_BASE + CODE_OFF;
		struct kvm_one_reg reg = { .id = REG_RISCV_PC, .addr = (uintptr_t)&pc };
		int n = 0;

		for (int i = 0; i < 2; i++) {
			code[n++] = rv_lui(5, 0x80000 + pages[i]);
			code[n++] = 0x02029293; code[n++] = 0x0202d293;
			code[n++] = rv_addi(6, 0, 0x55);
			code[n++] = rv_sd(6, 5, 0);
		}
		emit_srst(code, &n);
		TEST_ASSERT(!ioctl(vfd, KVM_SET_ONE_REG, &reg), "SET pc failed");
		run_until_shutdown(vfd, run);

		TEST_ASSERT(!ioctl(vmfd, KVM_GET_DIRTY_LOG, &log), "KVM_GET_DIRTY_LOG failed");
		for (int i = 0; i < 2; i++)
			TEST_ASSERT(bm[pages[i] / 64] & (1ULL << (pages[i] % 64)),
				    "Round %d: page 0x%x not logged dirty", round, pages[i]);
		TEST_ASSERT(!ioctl(vmfd, KVM_CLEAR_DIRTY_LOG, &clr), "KVM_CLEAR_DIRTY_LOG failed");
		memset(bm, 0, sizeof(bm));
		TEST_ASSERT(!ioctl(vmfd, KVM_GET_DIRTY_LOG, &log), "KVM_GET_DIRTY_LOG failed");
		for (int w = 0; w < BM_WORDS; w++)
			TEST_ASSERT(bm[w] == 0, "Dirty bitmap not cleared at word %d", w);
	}
	close(vfd); close(vmfd); munmap(ram, RAM_SIZE);
}

/* 3. mmu_notifier / rmap invalidation on madvise(MADV_DONTNEED) */
static void test_mmu_notifier_rmap(void)
{
	uint8_t *ram;
	uint32_t *code;
	int vmfd, vfd;
	struct kvm_run *run;

	vmfd = pvm_create_vm(&ram, 0);
	code = (uint32_t *)(ram + CODE_OFF);
	vfd = pvm_create_vcpu(vmfd, 0, RAM_BASE + CODE_OFF, &run);

	for (int round = 1; round <= 2; round++) {
		int out_page = 0x22 + round;
		unsigned long pc = RAM_BASE + CODE_OFF;
		struct kvm_one_reg reg = { .id = REG_RISCV_PC, .addr = (uintptr_t)&pc };
		uint64_t expected = (round == 1) ? 0xAA : 0xBB;
		int n = 0;

		*(uint64_t *)(ram + 0x21000) = expected;
		*(uint64_t *)(ram + ((unsigned long)out_page << 12)) = 0;

		code[n++] = rv_lui(5, 0x80021); code[n++] = 0x02029293; code[n++] = 0x0202d293;
		code[n++] = rv_lui(6, 0x80000 + out_page); code[n++] = 0x02031313; code[n++] = 0x02035313;
		code[n++] = rv_ld(7, 5, 0);
		code[n++] = rv_sd(7, 6, 0);
		code[n++] = rv_sd(7, 5, 8); /* pin writable mapping too */
		emit_srst(code, &n);

		TEST_ASSERT(!ioctl(vfd, KVM_SET_ONE_REG, &reg), "SET pc failed");
		run_until_shutdown(vfd, run);
		TEST_ASSERT(*(uint64_t *)(ram + ((unsigned long)out_page << 12)) == expected,
			    "Round %d: stale shadow mapping after madvise", round);
		if (round == 1)
			TEST_ASSERT(!madvise(ram + 0x21000, 0x1000, MADV_DONTNEED),
				    "madvise(MADV_DONTNEED) failed");
	}
	close(vfd); close(vmfd); munmap(ram, RAM_SIZE);
}

/* 4. SMEP and reserved Sv39 PTE must fault to the guest, never lock the host */
static void test_smep_reserved_pte(void)
{
	uint8_t *ram;
	uint32_t *code;
	uint64_t *pgd, *l1_low, *l0, *l1_hi;
	unsigned long pc = RAM_BASE + CODE_OFF;
	struct kvm_one_reg reg = { .id = REG_RISCV_PC, .addr = (uintptr_t)&pc };
	int vmfd, vfd, n = 0, a0, f1, a1, f2, trap_idx, bne_idx, skip_idx;
	struct kvm_run *run;
	unsigned long s11 = 0, t3 = 0;

	vmfd = pvm_create_vm(&ram, 0);
	vfd = pvm_create_vcpu(vmfd, 0, pc, &run);
	code = (uint32_t *)(ram + CODE_OFF);
	pgd = (uint64_t *)(ram + 0x300000);
	l1_low = (uint64_t *)(ram + 0x301000);
	l0 = (uint64_t *)(ram + 0x302000);
	l1_hi = (uint64_t *)(ram + 0x303000);

	pgd[2] = ((0x80000000UL >> 12) << 10) | 0x0f;
	pgd[0] = (((RAM_BASE + 0x301000) >> 12) << 10) | 1;
	l1_low[0] = (((RAM_BASE + 0x302000) >> 12) << 10) | 1;
	l0[0x10] = (((RAM_BASE + 0x304000) >> 12) << 10) | 0x1f; /* U|R|X|V */
	l0[0x20] = (((RAM_BASE + 0x305000) >> 12) << 10) | 0x05; /* V|W (reserved) */
	pgd[256] = (((RAM_BASE + 0x303000) >> 12) << 10) | 1;
	l1_hi[1] = (((RAM_BASE + 0x200000) >> 12) << 10) | 0x0f;
	*(uint32_t *)(ram + 0x304000) = 0x00008067;

	a0 = n; code[n++] = 0x00000297;
	f1 = n; code[n++] = rv_addi(5, 5, 0); code[n++] = rv_ld(5, 5, 0);
	code[n++] = rv_csrrw(0, 0x105, 5);
	code[n++] = rv_addi(27, 0, 0);
	a1 = n; code[n++] = 0x00000297;
	f2 = n; code[n++] = rv_addi(5, 5, 0); code[n++] = rv_ld(5, 5, 0);
	code[n++] = rv_csrrw(0, 0x180, 5);
	code[n++] = 0x12000073; /* sfence.vma */

	/* SMEP: S-mode fetch from user VA 0x10000 */
	code[n++] = rv_addi(5, 0, 0x10); code[n++] = 0x00c29293; code[n++] = 0x000280e7;
	/* Reserved PTE store to VA 0x20000 */
	code[n++] = rv_addi(5, 0, 0x20); code[n++] = 0x00c29293; code[n++] = rv_sd(27, 5, 0);
	emit_srst(code, &n);

	trap_idx = n;
	code[n++] = rv_csrrs(28, 0x142, 0);
	code[n++] = rv_addi(27, 27, 1);
	code[n++] = rv_csrrs(29, 0x141, 0);
	code[n++] = rv_addi(29, 29, 4);
	code[n++] = rv_addi(30, 0, 1);
	bne_idx = n; code[n++] = 0;
	code[n++] = rv_lui(29, 0x80200);
	code[n++] = 0x020e9e93; code[n++] = 0x020ede93;
	code[n++] = rv_addi(29, 29, 0x34);
	skip_idx = n;
	{
		uint32_t imm = (skip_idx - bne_idx) * 4;

		code[bne_idx] = (((imm >> 12) & 1) << 31) | (((imm >> 5) & 0x3f) << 25) |
				(30 << 20) | (27 << 15) | (1 << 12) |
				(((imm >> 1) & 0xf) << 8) | (((imm >> 11) & 1) << 7) | 0x63;
	}
	code[n++] = rv_csrrw(0, 0x141, 29);
	code[n++] = 0x10200073; /* sret */

	*(uint64_t *)(ram + CODE_OFF + 0x100) = 0xffffffc000200000UL + trap_idx * 4;
	*(uint64_t *)(ram + CODE_OFF + 0x108) = (8ULL << 60) | ((RAM_BASE + 0x300000) >> 12);
	code[f1] = rv_addi(5, 5, 0x100 - a0 * 4);
	code[f2] = rv_addi(5, 5, 0x108 - a1 * 4);

	run_until_shutdown(vfd, run);
	reg.id = REG_RISCV_PC + 27; reg.addr = (uintptr_t)&s11;
	ioctl(vfd, KVM_GET_ONE_REG, &reg);
	reg.id = REG_RISCV_PC + 28; reg.addr = (uintptr_t)&t3;
	ioctl(vfd, KVM_GET_ONE_REG, &reg);
	TEST_ASSERT(s11 == 2 && t3 == 15, "Expected 2 guest faults (last=15), got %lu/%lu", s11, t3);
	close(vfd); close(vmfd); munmap(ram, RAM_SIZE);
}

struct smp_ctx {
	int vfd[2];

	uint8_t *ram;
};

static void *smp_vcpu_thread(void *arg)
{
	struct smp_ctx *ctx = arg;
	struct kvm_run *run;
	int sz = ioctl(kvm_fd, KVM_GET_VCPU_MMAP_SIZE, 0);

	run = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, ctx->vfd[1], 0);
	while (1) {
		if (ioctl(ctx->vfd[1], KVM_RUN, 0) < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (run->exit_reason == KVM_EXIT_SYSTEM_EVENT)
			break;
	}
	return NULL;
}

static void on_usr1(int sig) { (void)sig; }

/* 5. 2-vCPU SMP: HSM hart_start + shared counter + SBI IPI/RFENCE */
static void test_smp_hsm_ipi_rfence(void)
{
	struct sigaction sa = { .sa_handler = on_usr1, .sa_flags = 0 };
	struct smp_ctx ctx;
	struct kvm_run *run0;

	pthread_t th;
	uint32_t *c0, *c1;

	volatile uint64_t *shared;
	int vmfd, n;

	sigemptyset(&sa.sa_mask);
	sigaction(SIGUSR1, &sa, NULL);

	vmfd = pvm_create_vm(&ctx.ram, 0);
	shared = (volatile uint64_t *)(ctx.ram + 0x300000);
	shared[0] = 0;
	shared[1] = 0;

	/* CPU0: hart_start(1, 0x80201000, 0); wait shared[1]>=1; RFENCE+IPI; wait shared[1]>=64; SRST */
	c0 = (uint32_t *)(ctx.ram + CODE_OFF);
	n = 0;
	rv_li32(c0, &n, 17, 0x48534d);
	c0[n++] = rv_addi(16, 0, 0); c0[n++] = rv_addi(10, 0, 1);
	c0[n++] = rv_lui(11, 0x80201); c0[n++] = 0x02059593; c0[n++] = 0x0205d593;
	c0[n++] = rv_addi(12, 0, 0); c0[n++] = 0x00000073;
	c0[n++] = rv_lui(5, 0x80300); c0[n++] = 0x02029293; c0[n++] = 0x0202d293;
	c0[n++] = rv_sd(10, 5, 0); /* shared[0] = hart_start sbiret.error */
	c0[n++] = rv_ld(6, 5, 8);
	c0[n++] = 0x00031463; /* bne t1, zero, +8 -> falls through when shared[1]!=0 */
	c0[n++] = 0xff5ff06f; /* j w1 */
	for (int i = 0; i < 32; i++) {
		/* SBI RFENCE(mask=3, base=0) */
		rv_li32(c0, &n, 17, 0x52464e43);
		c0[n++] = rv_addi(16, 0, 0); c0[n++] = rv_addi(10, 0, 3); c0[n++] = rv_addi(11, 0, 0);
		c0[n++] = 0x00000073;
		/* SBI IPI(mask=3, base=0) */
		rv_li32(c0, &n, 17, 0x735049);
		c0[n++] = rv_addi(16, 0, 0); c0[n++] = rv_addi(10, 0, 3); c0[n++] = rv_addi(11, 0, 0);
		c0[n++] = 0x00000073;
	}
	/* Bounded wait until AP has written shared[1] >= 65 */
	c0[n++] = rv_addi(7, 0, 64);
	rv_li32(c0, &n, 28, 2000000);
	int w2 = n;
	c0[n++] = rv_ld(6, 5, 8);
	int bge_idx = n; c0[n++] = 0;

	c0[n++] = rv_addi(28, 28, -1);
	{
		uint32_t off = (uint32_t)((w2 - n) * 4);

		c0[n++] = (((off >> 12) & 1) << 31) | (((off >> 5) & 0x3f) << 25) |
			  (0 << 20) | (28 << 15) | (1 << 12) |
			  (((off >> 1) & 0xf) << 8) | (((off >> 11) & 1) << 7) | 0x63;
	}
	int done_idx = n;

	{
		uint32_t off1 = (done_idx - bge_idx) * 4;

		c0[bge_idx] = (((off1 >> 12) & 1) << 31) | (((off1 >> 5) & 0x3f) << 25) |
			      (7 << 20) | (6 << 15) | (5 << 12) |
			      (((off1 >> 1) & 0xf) << 8) | (((off1 >> 11) & 1) << 7) | 0x63;
	}
	emit_srst(c0, &n);

	/* CPU1: write shared[1] 1..64 */
	c1 = (uint32_t *)(ctx.ram + CODE_OFF + 0x1000);
	n = 0;
	c1[n++] = rv_lui(5, 0x80300); c1[n++] = 0x02029293; c1[n++] = 0x0202d293;
	c1[n++] = rv_addi(6, 0, 1);
	int l1 = n;

	c1[n++] = rv_sd(6, 5, 8);
	c1[n++] = rv_addi(6, 6, 1);
	c1[n++] = rv_addi(7, 0, 65);
	/* blt t1, t2, l1 */
	{
		uint32_t off = (uint32_t)((l1 - n) * 4);

		c1[n++] = (((off >> 12) & 1) << 31) | (((off >> 5) & 0x3f) << 25) |
			  (7 << 20) | (6 << 15) | (4 << 12) |
			  (((off >> 1) & 0xf) << 8) | (((off >> 11) & 1) << 7) | 0x63;
	}
	emit_srst(c1, &n);

	ctx.vfd[0] = pvm_create_vcpu(vmfd, 0, RAM_BASE + CODE_OFF, &run0);
	ctx.vfd[1] = pvm_create_vcpu(vmfd, 1, RAM_BASE + CODE_OFF + 0x1000, &run0);
	TEST_ASSERT(!pthread_create(&th, NULL, smp_vcpu_thread, &ctx), "pthread_create failed");

	run0 = mmap(NULL, ioctl(kvm_fd, KVM_GET_VCPU_MMAP_SIZE, 0), PROT_READ | PROT_WRITE, MAP_SHARED, ctx.vfd[0], 0);
	for (int i = 0; i < 1000; i++) {
		TEST_ASSERT(!ioctl(ctx.vfd[0], KVM_RUN, 0), "CPU0 KVM_RUN failed: %d", errno);
		if (run0->exit_reason == KVM_EXIT_SYSTEM_EVENT)
			break;
	}
	TEST_ASSERT(shared[1] == 64, "AP did not execute via HSM hart_start (shared=%lu)", shared[1]);
	pthread_kill(th, SIGUSR1);
	pthread_join(th, NULL);
	close(ctx.vfd[0]); close(ctx.vfd[1]); close(vmfd); munmap(ctx.ram, RAM_SIZE);
}

int main(void)
{
	kvm_fd = open("/dev/kvm", O_RDWR);
	if (kvm_fd < 0)
		ksft_exit_skip("/dev/kvm not available\n");
	if (!kvm_has_cap(KVM_CAP_MANUAL_DIRTY_LOG_PROTECT2))
		ksft_exit_skip("RISC-V PVM backend not loaded\n");

	alarm(3);
	ksft_print_header();
	ksft_set_plan(5);

	test_bootstrap_csr_srst();
	ksft_test_result_pass("bootstrap_csr_srst\n");
	test_dirty_logging();
	ksft_test_result_pass("dirty_logging\n");
	test_mmu_notifier_rmap();
	ksft_test_result_pass("mmu_notifier_rmap\n");
	test_smep_reserved_pte();
	ksft_test_result_pass("smep_reserved_pte\n");
	test_smp_hsm_ipi_rfence();
	ksft_test_result_pass("smp_hsm_ipi_rfence\n");

	close(kvm_fd);
	ksft_finished();
	return 0;
}
