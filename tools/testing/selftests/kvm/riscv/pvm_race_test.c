#include <errno.h>
// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
/*
 * Exercise PVM memslot updates, dirty logging of heavily aliased guest
 * mappings, and concurrent SBI RFENCE, KVM_RUN re-entry, and mmu_notifier
 * invalidations.
 */
#include "kselftest.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <linux/kvm.h>
#include <sys/wait.h>
#include <asm/pvm_para.h>

#define RAM_SIZE	(320UL << 20)
#define RAM_BASE	0x80000000UL
#define CODE_OFF	0x100000UL
#define PT_OFF		0x200000UL
#define DATA_OFF	0x400000UL
#define DATA_GPA	(RAM_BASE + DATA_OFF)
#define NR_ALIASES	100

static int kvm_fd, vmfd;
static uint8_t *ram;
static int vfd[2];
static struct kvm_run *run[2];
static volatile int stop_flag;
static volatile int race_errors;
static volatile long rfence_runs, mmio_exits, run_calls0, run_calls1;

static void on_usr1(int sig)
{
	(void)sig;
}

static uint32_t rv_lui(int rd, uint32_t imm20)
{
	return (imm20 << 12) | (rd << 7) | 0x37;
}

static uint32_t rv_addi(int rd, int rs1, int imm)
{
	return ((uint32_t)(imm & 0xfff) << 20) | (rs1 << 15) | (rd << 7) | 0x13;
}

static uint32_t rv_ld(int rd, int rs1, int imm)
{
	return ((uint32_t)(imm & 0xfff) << 20) | (rs1 << 15) | (3 << 12) | (rd << 7) | 0x03;
}

static uint32_t rv_sd(int rs2, int rs1, int imm)
{
	uint32_t u = (uint32_t)imm & 0xfff;

	return ((u >> 5) << 25) | (rs2 << 20) | (rs1 << 15) | (3 << 12) |
	       ((u & 0x1f) << 7) | 0x23;
}

static void li32(uint32_t *c, int *n, int rd, uint32_t val)
{
	int32_t lo = (int32_t)(val << 20) >> 20;
	uint32_t hi = (uint32_t)((int32_t)(val - lo)) >> 12;

	c[(*n)++] = rv_lui(rd, hi);
	c[(*n)++] = rv_addi(rd, rd, lo);
	c[(*n)++] = (32U << 20) | (rd << 15) | (1 << 12) | (rd << 7) | 0x13;
	c[(*n)++] = (32U << 20) | (rd << 15) | (5 << 12) | (rd << 7) | 0x13;
}

static void emit_srst(uint32_t *c, int *n)
{
	li32(c, n, 17, 0x53525354);
	c[(*n)++] = rv_addi(16, 0, 0);
	c[(*n)++] = rv_addi(10, 0, 0);
	c[(*n)++] = rv_addi(11, 0, 0);
	c[(*n)++] = 0x00000073;
}

static int one_reg(int fd, int reg_id, uint64_t val, int set)
{
	struct kvm_one_reg r = {
		.id = KVM_REG_RISCV | KVM_REG_SIZE_U64 | reg_id,
		.addr = (uint64_t)&val,
	};

	return ioctl(fd, set ? KVM_SET_ONE_REG : KVM_GET_ONE_REG, &r);
}

static int csr_reg(int off)
{
	return KVM_REG_RISCV_CSR | KVM_REG_RISCV_CSR_GENERAL |
	       (off / sizeof(unsigned long));
}

static void setup_vm(void)
{
	struct kvm_userspace_memory_region mr = {0};

	vmfd = ioctl(kvm_fd, KVM_CREATE_VM, 0);
	{
		struct kvm_enable_cap cap = {
			.cap = KVM_CAP_MANUAL_DIRTY_LOG_PROTECT2,
			.args = { KVM_DIRTY_LOG_MANUAL_PROTECT_ENABLE },
		};
		ioctl(vmfd, KVM_ENABLE_CAP, &cap);
	}
	ram = mmap(NULL, RAM_SIZE, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	memset(ram, 0, RAM_SIZE);
	mr.slot = 0;
	mr.guest_phys_addr = RAM_BASE;
	mr.memory_size = RAM_SIZE;
	mr.userspace_addr = (uint64_t)ram;
	if (ioctl(vmfd, KVM_SET_USER_MEMORY_REGION, &mr)) {
		perror("KVM_SET_USER_MEMORY_REGION");
		exit(1);
	}
}

static void make_vcpu(int id, uint64_t pc)
{
	int sz = ioctl(kvm_fd, KVM_GET_VCPU_MMAP_SIZE, 0);

	vfd[id] = ioctl(vmfd, KVM_CREATE_VCPU, id);
	run[id] = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, vfd[id], 0);
	one_reg(vfd[id], KVM_REG_RISCV_CORE | KVM_REG_RISCV_CORE_REG(regs.pc), pc, 1);
}

static void test_memslot_updates(void)
{
	struct kvm_userspace_memory_region mr = {
		.slot = 0,
		.flags = KVM_MEM_LOG_DIRTY_PAGES,
		.guest_phys_addr = RAM_BASE,
		.memory_size = RAM_SIZE,
		.userspace_addr = (uint64_t)ram,
	};
	uint32_t *c;
	int n = 0, rc;

	setup_vm();
	mr.userspace_addr = (uint64_t)ram;
	make_vcpu(0, RAM_BASE + CODE_OFF);
	c = (uint32_t *)(ram + CODE_OFF);
	emit_srst(c, &n);
	ioctl(vfd[0], KVM_RUN, 0);

	/* Enable dirty logging on a populated slot, then delete the slot */
	rc = ioctl(vmfd, KVM_SET_USER_MEMORY_REGION, &mr);
	if (!rc) {
		memset(&mr, 0, sizeof(mr));
		mr.slot = 0;
		rc = ioctl(vmfd, KVM_SET_USER_MEMORY_REGION, &mr);
	}

	ksft_test_result(rc == 0, "memslot KVM_MR_FLAGS_ONLY and KVM_MR_DELETE\n");
	close(vfd[0]);
	close(vmfd);
	munmap(ram, RAM_SIZE);
}

static void test_many_aliases_dirtylog(void)
{
	struct kvm_userspace_memory_region mr = {
		.slot = 0,
		.flags = KVM_MEM_LOG_DIRTY_PAGES,
		.guest_phys_addr = RAM_BASE,
		.memory_size = RAM_SIZE,
		.userspace_addr = (uint64_t)ram,
	};
	uint64_t *pgd, *l1, *l1_hi;
	size_t bytes = ((RAM_SIZE >> 12) + 63) / 64 * 8;
	uint32_t *c;
	int n = 0, loop, ok = 1;
	int data_word = DATA_OFF >> 18;
	int data_bit = (DATA_OFF >> 12) & 63;

	setup_vm();
	mr.userspace_addr = (uint64_t)ram;
	make_vcpu(0, RAM_BASE + CODE_OFF);
	if (ioctl(vmfd, KVM_SET_USER_MEMORY_REGION, &mr)) {
		perror("KVM_SET_USER_MEMORY_REGION");
		exit(1);
	}

	/*
	 * Map DATA_GPA at NR_ALIASES distinct 4 KiB user GVAs so a single GFN
	 * overflows a single rmap hash bucket batch during dirty-log WP walks.
	 */
	pgd = (uint64_t *)(ram + PT_OFF);
	l1 = (uint64_t *)(ram + PT_OFF + 0x1000);
	pgd[0] = (((RAM_BASE + PT_OFF + 0x1000) >> 12) << 10) | 1;
	for (int x = 0; x < 4; x++) {
		uint64_t *l0 = (uint64_t *)(ram + PT_OFF + 0x2000 + x * 0x1000);

		l1[x] = (((RAM_BASE + PT_OFF + 0x2000 + x * 0x1000) >> 12) << 10) | 1;
		for (int j = 0; j < 512; j++)
			l0[j] = ((DATA_GPA >> 12) << 10) | 0xdf;
	}

	/* Map guest code at RAM_BASE via 2 MiB supervisor PMD leaves */
	l1_hi = (uint64_t *)(ram + PT_OFF + 0x6000);
	pgd[2] = (((RAM_BASE + PT_OFF + 0x6000) >> 12) << 10) | 1;
	for (int j = 0; j < 16; j++)
		l1_hi[j] = (((RAM_BASE + j * 0x200000UL) >> 12) << 10) | 0xcf;

	c = (uint32_t *)(ram + CODE_OFF);
	c[n++] = rv_addi(5, 0, 0);
	c[n++] = rv_addi(6, 0, NR_ALIASES);
	c[n++] = rv_addi(7, 0, 0x55);
	loop = n;
	c[n++] = rv_sd(7, 5, 0);
	c[n++] = rv_addi(5, 5, 0x700);
	c[n++] = rv_addi(5, 5, 0x700);
	c[n++] = rv_addi(5, 5, 0x200);
	c[n++] = rv_addi(6, 6, -1);
	{
		uint32_t off = (uint32_t)((loop - n) * 4);

		c[n++] = (((off >> 12) & 1) << 31) | (((off >> 5) & 0x3f) << 25) |
			 (0 << 20) | (6 << 15) | (1 << 12) |
			 (((off >> 1) & 0xf) << 8) | (((off >> 11) & 1) << 7) | 0x63;
	}
	emit_srst(c, &n);

	/* Enter guest supervisor mode (SPP=1) with Sv39 paging enabled */
	one_reg(vfd[0], csr_reg(offsetof(struct kvm_riscv_csr, sstatus)), (1UL << 8) | (1UL << 18), 1);
	one_reg(vfd[0], csr_reg(offsetof(struct kvm_riscv_csr, sepc)),
		RAM_BASE + CODE_OFF, 1);
	one_reg(vfd[0], csr_reg(offsetof(struct kvm_riscv_csr, satp)),
		(8UL << 60) | ((RAM_BASE + PT_OFF) >> 12), 1);

	for (int round = 0; round < 4; round++) {
		uint64_t *bmp = calloc(1, bytes);
		struct kvm_dirty_log dl = { .slot = 0, .dirty_bitmap = bmp };
		struct kvm_clear_dirty_log cl = {
			.slot = 0,
			.first_page = 0,
			.num_pages = RAM_SIZE >> 12,
			.dirty_bitmap = bmp,
		};

		one_reg(vfd[0], KVM_REG_RISCV_CORE | KVM_REG_RISCV_CORE_REG(regs.pc),
			RAM_BASE + CODE_OFF, 1);
		if (ioctl(vfd[0], KVM_RUN, 0)) {
			perror("KVM_RUN");
			exit(1);
		}
		if (ioctl(vmfd, KVM_GET_DIRTY_LOG, &dl) ||
		    !(bmp[data_word] & (1ULL << data_bit)))
			ok = 0;

		for (size_t i = 0; i < bytes / 8; i++)
			bmp[i] = ~0ULL;
		if (ioctl(vmfd, KVM_CLEAR_DIRTY_LOG, &cl)) {
			perror("KVM_CLEAR_DIRTY_LOG");
			exit(1);
		}
		free(bmp);
	}

	ksft_test_result(ok, "dirty logging with 100 GVA aliases of one GFN\n");
	close(vfd[0]);
	close(vmfd);
	munmap(ram, RAM_SIZE);
}

static void *vcpu0_rfence_worker(void *arg)
{
	(void)arg;
	while (!stop_flag) {
		__sync_fetch_and_add(&run_calls0, 1);
		if (ioctl(vfd[0], KVM_RUN, 0) < 0) {
			if (errno == EINTR)
				continue;
			race_errors++;
			break;
		}
		if (run[0]->exit_reason != KVM_EXIT_SYSTEM_EVENT) {
			race_errors++;
			break;
		}
		__sync_fetch_and_add(&rfence_runs, 1);
		one_reg(vfd[0], KVM_REG_RISCV_CORE | KVM_REG_RISCV_CORE_REG(regs.pc),
			RAM_BASE + CODE_OFF, 1);
	}
	return NULL;
}

static void *vcpu1_reenter_worker(void *arg)
{
	(void)arg;
	while (!stop_flag) {
		run[1]->immediate_exit = 0;
		__sync_fetch_and_add(&run_calls1, 1);
		if (ioctl(vfd[1], KVM_RUN, 0) < 0) {
			if (errno == EINTR)
				continue;
			race_errors++;
			break;
		}
		if (run[1]->exit_reason == KVM_EXIT_MMIO &&
		    run[1]->mmio.is_write && run[1]->mmio.len == 4) {
			uint32_t v;

			memcpy(&v, run[1]->mmio.data, 4);
			if (v != 0x1234) {
				race_errors++;
				break;
			}
			__sync_fetch_and_add(&mmio_exits, 1);
			one_reg(vfd[1], KVM_REG_RISCV_CORE | KVM_REG_RISCV_CORE_REG(regs.pc),
				RAM_BASE + CODE_OFF + 0x1000, 1);
		} else {
			race_errors++;
			break;
		}
	}
	return NULL;
}

static void test_concurrent_races(void)
{
	struct kvm_userspace_memory_region mr = {
		.slot = 0,
		.flags = KVM_MEM_LOG_DIRTY_PAGES,
		.guest_phys_addr = RAM_BASE,
		.memory_size = RAM_SIZE,
		.userspace_addr = (uint64_t)ram,
	};
	struct kvm_mp_state mp = { .mp_state = KVM_MP_STATE_RUNNABLE };
	struct sigaction sa = { .sa_handler = on_usr1, .sa_flags = 0 };
	size_t bmp_bytes = ((RAM_SIZE >> 12) + 63) / 64 * 8;
	uint64_t *bmp = malloc(bmp_bytes);
	uint32_t *c0, *c1;
	pthread_t t0, t1;
	int n = 0;

	stop_flag = 0;
	race_errors = 0;
	rfence_runs = mmio_exits = 0;
	setup_vm();
	mr.userspace_addr = (uint64_t)ram;
	make_vcpu(0, RAM_BASE + CODE_OFF);
	make_vcpu(1, RAM_BASE + CODE_OFF + 0x1000);
	if (ioctl(vmfd, KVM_SET_USER_MEMORY_REGION, &mr)) {
		perror("KVM_SET_USER_MEMORY_REGION");
		exit(1);
	}

	/* CPU0: SBI RFENCE(mask=3), store to RAM, SRST */
	c0 = (uint32_t *)(ram + CODE_OFF);
	li32(c0, &n, 17, 0x52464e43);
	c0[n++] = rv_addi(16, 0, 0);
	c0[n++] = rv_addi(10, 0, 3);
	c0[n++] = rv_addi(11, 0, 0);
	c0[n++] = rv_addi(12, 0, 0x700); /* non-zero start_addr in a2; fid must come from a6 */
	c0[n++] = rv_addi(13, 0, 0);
	c0[n++] = rv_addi(14, 0, 0);
	c0[n++] = 0x00000073;
	li32(c0, &n, 5, DATA_GPA + 32);
	c0[n++] = rv_sd(10, 5, 0); /* record RFENCE return value (expect 0) */
	li32(c0, &n, 5, RAM_BASE + 0x800000);
	c0[n++] = rv_addi(6, 0, 0x77);
	c0[n++] = rv_sd(6, 5, 0);
	emit_srst(c0, &n);

	/* CPU1: store to RAM, then MMIO store to exit and immediately re-enter */
	c1 = (uint32_t *)(ram + CODE_OFF + 0x1000);
	n = 0;
	li32(c1, &n, 5, RAM_BASE + 0x900000);
	c1[n++] = rv_addi(6, 0, 0x66);
	c1[n++] = rv_sd(6, 5, 0);
	li32(c1, &n, 5, 0x10000000);
	li32(c1, &n, 6, 0x1234);
	c1[n++] = (6 << 20) | (5 << 15) | (2 << 12) | 0x23;
	c1[n++] = 0x0000006f;

	sigaction(SIGUSR1, &sa, NULL);
	if (ioctl(vfd[1], KVM_SET_MP_STATE, &mp)) {
		perror("KVM_SET_MP_STATE");
		exit(1);
	}
	if (pthread_create(&t1, NULL, vcpu1_reenter_worker, NULL) ||
	    pthread_create(&t0, NULL, vcpu0_rfence_worker, NULL)) {
		perror("pthread_create");
		exit(1);
	}

	for (int iter = 0; iter < 40; iter++) {
		struct kvm_clear_dirty_log cl = {
			.slot = 0,
			.first_page = 0,
			.num_pages = RAM_SIZE >> 12,
			.dirty_bitmap = bmp,
		};

		madvise(ram + 0x800000, 4096, MADV_DONTNEED);
		if ((iter % 10) == 0)
			madvise(ram + 0x1000000, 64UL << 20, MADV_DONTNEED);
		mprotect(ram + 0x900000, 4096, PROT_READ);
		mprotect(ram + 0x900000, 4096, PROT_READ | PROT_WRITE);
		memset(bmp, 0xff, bmp_bytes);
		if (ioctl(vmfd, KVM_CLEAR_DIRTY_LOG, &cl)) {
			perror("KVM_CLEAR_DIRTY_LOG");
			race_errors++;
			break;
		}
		usleep(1000);
	}
	for (int w = 0; w < 1000 && (rfence_runs < 5 || mmio_exits < 5); w++)
		usleep(10000);
	stop_flag = 1;
	pthread_kill(t0, SIGUSR1);
	pthread_kill(t1, SIGUSR1);
	pthread_join(t0, NULL);
	pthread_join(t1, NULL);
	free(bmp);

	ksft_test_result(race_errors == 0 && rfence_runs > 0 && mmio_exits > 0 &&
			 *(uint64_t *)(ram + DATA_OFF + 32) == 0,
			 "concurrent RFENCE, KVM_RUN re-entry, and mmu_notifier invalidations\n");
	close(vfd[0]);
	close(vfd[1]);
	close(vmfd);
	munmap(ram, RAM_SIZE);
}

/*
 * A read fault pins the host page without FOLL_WRITE, so the shadow mapping
 * must be installed read-only and upgraded on the first store fault. Verify
 * that a guest read followed by a write cannot modify the parent process's
 * private COW page after fork().
 */
static void test_fork_cow_isolation(void)
{
	size_t sz = 8UL << 20;
	uint8_t *mem = mmap(NULL, sz, PROT_READ | PROT_WRITE,
			    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	volatile uint64_t *data = (volatile uint64_t *)(mem + DATA_OFF);
	pid_t pid;
	int status = 0, ok;

	memset(mem, 0, sz);
	*data = 0x1111111111111111ULL;
	pid = fork();
	if (pid == 0) {
		struct kvm_userspace_memory_region mr = {0};
		struct kvm_one_reg pc = {
			.id = KVM_REG_RISCV | KVM_REG_SIZE_U64 | KVM_REG_RISCV_CORE,
			.addr = (uint64_t)&(uint64_t){RAM_BASE + 0x80000},
		};
		uint32_t *c = (uint32_t *)(mem + 0x80000);
		int vm, vcpu, n = 0;

		vm = ioctl(kvm_fd, KVM_CREATE_VM, 0);
		mr.guest_phys_addr = RAM_BASE;
		mr.memory_size = sz;
		mr.userspace_addr = (uint64_t)mem;
		ioctl(vm, KVM_SET_USER_MEMORY_REGION, &mr);
		vcpu = ioctl(vm, KVM_CREATE_VCPU, 0);
		li32(c, &n, 5, DATA_GPA);
		li32(c, &n, 6, RAM_BASE + 0x300000);
		c[n++] = rv_ld(7, 5, 0);
		c[n++] = rv_sd(7, 6, 0);
		li32(c, &n, 8, 0x22222222);
		c[n++] = rv_sd(8, 5, 0);
		emit_srst(c, &n);
		ioctl(vcpu, KVM_SET_ONE_REG, &pc);
		if (ioctl(vcpu, KVM_RUN, 0))
			_exit(1);
		_exit(*(uint64_t *)(mem + 0x300000) == 0x1111111111111111ULL ? 0 : 2);
	}
	waitpid(pid, &status, 0);
	ok = WIFEXITED(status) && WEXITSTATUS(status) == 0 &&
	     *data == 0x1111111111111111ULL;
	munmap(mem, sz);
	ksft_test_result(ok, "fork COW isolation across guest read-then-write faults\n");
}

/*
 * Guest TLB_INVLPG hypercalls must only walk guest shadow slots and must
 * never descend into the host-aliased upper PGD slots.
 */
#define LOW_USR_CODE	0x300000UL
#define LOW_SUP_VA	0x600000UL
#define LOW_USR_VA	0x800000UL
#define SUP_PVCS_VA	0xffffffc000200000UL
#define TRAP_GPA	(RAM_BASE + 0x700000UL)

static void rv_csrw(uint32_t *c, int *n, int csr, int rs)
{
	c[(*n)++] = ((uint32_t)csr << 20) | (rs << 15) | (1 << 12) | 0x73;
}

static void rv_csrr(uint32_t *c, int *n, int rd, int csr)
{
	c[(*n)++] = ((uint32_t)csr << 20) | (2 << 12) | (rd << 7) | 0x73;
}

static void rv_csrs(uint32_t *c, int *n, int csr, int rs)
{
	c[(*n)++] = ((uint32_t)csr << 20) | (rs << 15) | (2 << 12) | 0x73;
}

/*
 * Sv39 table at PT_OFF:
 *  - PGD[2]:   16 x 2M supervisor leaves covering RAM_BASE..RAM_BASE+32M (code, trap, data)
 *  - PGD[0]:   0x200000 (U code alias), 0x600000 (S page), 0x800000 (U page -> DATA_GPA)
 *  - PGD[256]: 0xffffffc000200000 (S 4K PVCS page)
 */
static void build_priv_pagetable(void)
{
	uint64_t *pgd = (uint64_t *)(ram + PT_OFF);
	uint64_t *l1_lo = (uint64_t *)(ram + PT_OFF + 0x1000);
	uint64_t *l1_hi = (uint64_t *)(ram + PT_OFF + 0x2000);
	uint64_t *l0_hi = (uint64_t *)(ram + PT_OFF + 0x3000);
	uint64_t *l1_code = (uint64_t *)(ram + PT_OFF + 0x4000);

	*(uint64_t *)(ram + DATA_OFF) = 0xfeedfacecafebeefULL;
	pgd[2] = (((RAM_BASE + PT_OFF + 0x4000) >> 12) << 10) | 1;
	for (int j = 0; j < 16; j++)
		l1_code[j] = (((RAM_BASE + j * 0x200000UL) >> 12) << 10) | 0xcf;

	pgd[0] = (((RAM_BASE + PT_OFF + 0x1000) >> 12) << 10) | 1;
	l1_lo[1] = (((RAM_BASE + 0x200000UL) >> 12) << 10) | 0xdf;
	l1_lo[3] = (((RAM_BASE + 0x600000UL) >> 12) << 10) | 0xcf;
	l1_lo[4] = (((RAM_BASE + 0x400000UL) >> 12) << 10) | 0xdf;

	pgd[256] = (((RAM_BASE + PT_OFF + 0x2000) >> 12) << 10) | 1;
	l1_hi[1] = (((RAM_BASE + PT_OFF + 0x3000) >> 12) << 10) | 1;
	l0_hi[0] = (((RAM_BASE + 0x600000UL) >> 12) << 10) | 0xcf;
}

static void set_guest_sv39(uint64_t pc, uint64_t sstatus)
{
	one_reg(vfd[0], csr_reg(offsetof(struct kvm_riscv_csr, sstatus)), sstatus, 1);
	one_reg(vfd[0], csr_reg(offsetof(struct kvm_riscv_csr, sepc)), pc, 1);
	one_reg(vfd[0], csr_reg(offsetof(struct kvm_riscv_csr, satp)),
		(8UL << 60) | ((RAM_BASE + PT_OFF) >> 12), 1);
}

static void test_pvcs_invlpg_bounds(void)
{
	uint32_t *c;
	int n = 0;

	setup_vm();
	make_vcpu(0, RAM_BASE + CODE_OFF);
	build_priv_pagetable();
	c = (uint32_t *)(ram + CODE_OFF);

	/* Probe PVM_HC_FEATURES in bare mode */
	li32(c, &n, 17, PVM_HC_FEATURES);
	c[n++] = 0x00000073;
	li32(c, &n, 5, DATA_GPA);
	c[n++] = rv_sd(10, 5, 0);
	c[n++] = rv_sd(11, 5, 8);

	/* Register PVCS at a supervisor-half VA, then try TLB_INVLPG on host slot 511 */
	li32(c, &n, 10, 0x00200000);
	c[n++] = rv_addi(6, 0, -1);
	c[n++] = (38U << 20) | (6 << 15) | (1 << 12) | (6 << 7) | 0x13; /* slli t1,t1,38 */
	c[n++] = (6 << 20) | (10 << 15) | (6 << 12) | (10 << 7) | 0x33; /* or a0,a0,t1 */
	li32(c, &n, 17, PVM_HC_SET_PVCS);
	c[n++] = 0x00000073;
	li32(c, &n, 5, DATA_GPA);
	c[n++] = rv_sd(10, 5, 16);

	c[n++] = rv_addi(10, 0, -1);
	li32(c, &n, 17, PVM_HC_TLB_INVLPG);
	c[n++] = 0x00000073;
	li32(c, &n, 5, DATA_GPA);
	c[n++] = rv_sd(10, 5, 24);
	emit_srst(c, &n);

	set_guest_sv39(RAM_BASE + CODE_OFF, 1UL << 8);
	if (ioctl(vfd[0], KVM_RUN, 0)) {
		perror("KVM_RUN");
		exit(1);
	}
	uint64_t *out = (uint64_t *)(ram + DATA_OFF);
	ksft_test_result(out[0] == PVM_RISCV_MAGIC && out[2] == 0 && out[3] == 0 &&
			 run[0]->exit_reason == KVM_EXIT_SYSTEM_EVENT,
			 "PVCS registration in supervisor half and TLB_INVLPG bounds check\n");
	close(vfd[0]);
	close(vmfd);
	munmap(ram, RAM_SIZE);
}

static void test_u_to_s_and_sum_faults(void)
{
	uint32_t *c, *th, *uc;
	int n = 0, tn = 0, un = 0, after_u;
	uint32_t beq_ecall;

	setup_vm();
	make_vcpu(0, RAM_BASE + CODE_OFF);
	build_priv_pagetable();
	c = (uint32_t *)(ram + CODE_OFF);

	/* Trap handler at TRAP_GPA (supervisor 2M leaf): count, save scause, skip 4 */
	th = (uint32_t *)(ram + 0x700000);
	rv_csrr(th, &tn, 5, 0x142);
	li32(th, &tn, 7, DATA_GPA + 64);
	th[tn++] = rv_ld(28, 7, 0);
	th[tn++] = rv_addi(28, 28, 1);
	th[tn++] = rv_sd(28, 7, 0);
	th[tn++] = rv_sd(5, 7, 8);
	th[tn++] = rv_addi(28, 0, 8);
	beq_ecall = tn;
	th[tn++] = 0;
	rv_csrr(th, &tn, 28, 0x141);
	th[tn++] = rv_addi(28, 28, 4);
	rv_csrw(th, &tn, 0x141, 28);
	th[tn++] = 0x10200073;
	{
		uint32_t off = (uint32_t)((tn - beq_ecall) * 4);
		th[beq_ecall] = (((off >> 12) & 1) << 31) | (((off >> 5) & 0x3f) << 25) |
				(28 << 20) | (5 << 15) | (0 << 12) |
				(((off >> 1) & 0xf) << 8) | (((off >> 11) & 1) << 7) | 0x63;
	}
	rv_csrw(th, &tn, 0x141, 10); /* sepc = a0 (S-mode continuation) */
	th[tn++] = rv_addi(28, 0, 1);
	th[tn++] = (8U << 20) | (28 << 15) | (1 << 12) | (28 << 7) | 0x13;
	rv_csrs(th, &tn, 0x100, 28);
	th[tn++] = 0x10200073;

	/* U-mode stub at RAM_BASE + 0x300000 (LOW_USR_CODE) */
	after_u = 48;
	uc = (uint32_t *)(ram + 0x300000);
	li32(uc, &un, 5, LOW_SUP_VA);
	uc[un++] = rv_ld(6, 5, 0); /* U->S load: must fault with scause 13 */
	li32(uc, &un, 10, RAM_BASE + CODE_OFF + after_u * 4);
	uc[un++] = 0x00000073;     /* ecall(a0 = S-mode continuation) */

	/* S-mode main flow */
	li32(c, &n, 5, TRAP_GPA);
	rv_csrw(c, &n, 0x105, 5);
	li32(c, &n, 5, LOW_USR_CODE);
	rv_csrw(c, &n, 0x141, 5);
	rv_csrw(c, &n, 0x100, 0); /* SPP=0, SUM=0 */
	c[n++] = 0x10200073;      /* sret to U-mode */
	while (n < after_u)
		c[n++] = 0x00000013;

	/* S-mode continuation: SUM=0 load from U page must fault; SUM=1 must succeed */
	li32(c, &n, 5, LOW_USR_VA);
	c[n++] = rv_ld(6, 5, 0);
	li32(c, &n, 6, 1U << 18);
	rv_csrs(c, &n, 0x100, 6);
	li32(c, &n, 5, LOW_USR_VA);
	c[n++] = rv_ld(7, 5, 0);
	li32(c, &n, 5, DATA_GPA + 64);
	c[n++] = rv_sd(7, 5, 16);
	emit_srst(c, &n);

	set_guest_sv39(RAM_BASE + CODE_OFF, 1UL << 8);
	if (ioctl(vfd[0], KVM_RUN, 0)) {
		perror("KVM_RUN");
		exit(1);
	}
	uint64_t *out = (uint64_t *)(ram + DATA_OFF + 64);
	ksft_test_result(out[0] == 3 && out[1] == 13 && out[2] == 0xfeedfacecafebeefULL,
			 "U->S page fault injection and S->U SUM enforcement\n");
	close(vfd[0]);
	close(vmfd);
	munmap(ram, RAM_SIZE);
}

static void test_onereg_list_sweep(void)
{
	struct kvm_reg_list *list;
	int n, bad = 0;

	setup_vm();
	make_vcpu(0, RAM_BASE + CODE_OFF);
	n = 1024;
	list = calloc(1, sizeof(*list) + n * sizeof(uint64_t));
	list->n = n;
	if (ioctl(vfd[0], KVM_GET_REG_LIST, list)) {
		bad++;
	} else {
		for (unsigned int i = 0; i < list->n; i++) {
			uint64_t buf[2] = {0};
			struct kvm_one_reg r = { .id = list->reg[i], .addr = (uint64_t)buf };

			if (ioctl(vfd[0], KVM_GET_ONE_REG, &r)) {
				fprintf(stderr, "GET_ONE_REG failed for id 0x%llx (errno %d)\n",
					(unsigned long long)r.id, errno);
				bad++;
			}
		}
	}
	ksft_test_result(bad == 0, "KVM_GET_REG_LIST -> KVM_GET_ONE_REG sweep (%d regs)", n);
	free(list);
	close(vfd[0]);
	close(vmfd);
	munmap(ram, RAM_SIZE);
}

int main(void)
{
	alarm(60);
	ksft_print_header();
	ksft_set_plan(7);

	kvm_fd = open("/dev/kvm", O_RDWR);
	if (kvm_fd < 0)
		ksft_exit_skip("/dev/kvm not available\n");
	if (access("/sys/module/kvm_pvm", F_OK) != 0)
		ksft_exit_skip("kvm-pvm backend not loaded\n");

	test_memslot_updates();
	test_many_aliases_dirtylog();
	test_concurrent_races();
	test_fork_cow_isolation();
	test_pvcs_invlpg_bounds();
	test_u_to_s_and_sum_faults();
	test_onereg_list_sweep();
	close(kvm_fd);
	ksft_finished();
	return 0;
}
