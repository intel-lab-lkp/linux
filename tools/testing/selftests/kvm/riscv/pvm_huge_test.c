// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
/*
 * Verify 2 MiB PVM shadow hugepages: creation on THP-backed memory,
 * on-demand 4 KiB splitting for dirty logging, and page-granular
 * mmu_notifier invalidation of a 2 MiB shadow leaf.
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
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <linux/kvm.h>

#define RAM_SIZE	(16UL << 20)
#define RAM_BASE	0x80000000UL
#define CODE_OFF	0x100000UL
#define RES_OFF		0x200000UL
#define DATA_OFF	0x400000UL

static int kvm_fd, vmfd, vfd, stats_fd;
static uint8_t *ram;
static struct kvm_run *run;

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
	/* Zero-extend the 32-bit value sign-extended by lui on RV64 */
	c[(*n)++] = (32U << 20) | (rd << 15) | (1 << 12) | (rd << 7) | 0x13;
	c[(*n)++] = (32U << 20) | (rd << 15) | (5 << 12) | (rd << 7) | 0x13;
}

/* s1 = t0 + offset, built with 12-bit signed immediates */
static void emit_add_off(uint32_t *c, int *n, unsigned int offset)
{
	while (offset >= 2048) {
		c[(*n)++] = rv_addi(9, 9, 0x7ff);
		c[(*n)++] = rv_addi(9, 9, 1);
		offset -= 2048;
	}
	if (offset)
		c[(*n)++] = rv_addi(9, 9, offset);
}

static void emit_srst(uint32_t *c, int *n)
{
	li32(c, n, 17, 0x53525354);
	c[(*n)++] = rv_addi(16, 0, 0);
	c[(*n)++] = rv_addi(10, 0, 0);
	c[(*n)++] = rv_addi(11, 0, 0);
	c[(*n)++] = 0x00000073;
}

static int one_reg(int reg_id, uint64_t val, int set)
{
	struct kvm_one_reg r = {
		.id = KVM_REG_RISCV | KVM_REG_SIZE_U64 | reg_id,
		.addr = (uint64_t)&val,
	};

	return ioctl(vfd, set ? KVM_SET_ONE_REG : KVM_GET_ONE_REG, &r);
}

static void run_guest(void)
{
	if (ioctl(vfd, KVM_RUN, 0) < 0) {
		perror("KVM_RUN");
		exit(1);
	}
	if (run->exit_reason != KVM_EXIT_SYSTEM_EVENT) {
		fprintf(stderr, "unexpected exit reason %d\n", run->exit_reason);
		exit(1);
	}
}

static void read_vm_stats(int stats_fd, const char *key_mapped, const char *key_split,
			  long long *mapped, long long *split)
{
	struct kvm_stats_header hdr;
	struct kvm_stats_desc descs[64];
	uint64_t values[64];
	size_t desc_sz;

	*mapped = *split = 0;
	if (stats_fd < 0)
		return;
	if (pread(stats_fd, &hdr, sizeof(hdr), 0) != sizeof(hdr))
		return;
	if (hdr.num_desc > 64)
		return;
	desc_sz = sizeof(struct kvm_stats_desc) + hdr.name_size;
	if (pread(stats_fd, descs, hdr.num_desc * desc_sz, hdr.desc_offset) < 0)
		return;
	if (pread(stats_fd, values, hdr.num_desc * sizeof(uint64_t), hdr.data_offset) < 0)
		return;
	for (unsigned int i = 0; i < hdr.num_desc; i++) {
		const char *name = (const char *)descs + i * desc_sz +
				   offsetof(struct kvm_stats_desc, name);

		if (!strcmp(name, key_mapped))
			*mapped = values[i];
		else if (!strcmp(name, key_split))
			*split = values[i];
	}
}

static void setup_vm(void)
{
	struct kvm_userspace_memory_region mr = {0};
	int mmap_sz;

	vmfd = ioctl(kvm_fd, KVM_CREATE_VM, 0);
	ram = mmap(NULL, RAM_SIZE, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	madvise(ram, RAM_SIZE, MADV_HUGEPAGE);
	memset(ram, 0, RAM_SIZE);
	/* Synchronously collapse into THPs so the test does not depend on defrag */
	(void)madvise(ram, RAM_SIZE, MADV_COLLAPSE);
	memset(ram + DATA_OFF, 0x11, 2UL << 20);
	mr.slot = 0;
	mr.guest_phys_addr = RAM_BASE;
	mr.memory_size = RAM_SIZE;
	mr.userspace_addr = (uint64_t)ram;
	if (ioctl(vmfd, KVM_SET_USER_MEMORY_REGION, &mr)) {
		perror("KVM_SET_USER_MEMORY_REGION");
		exit(1);
	}
	stats_fd = ioctl(vmfd, KVM_GET_STATS_FD, 0);
	vfd = ioctl(vmfd, KVM_CREATE_VCPU, 0);
	mmap_sz = ioctl(kvm_fd, KVM_GET_VCPU_MMAP_SIZE, 0);
	run = mmap(NULL, mmap_sz, PROT_READ | PROT_WRITE, MAP_SHARED, vfd, 0);
	one_reg(KVM_REG_RISCV_CORE | KVM_REG_RISCV_CORE_REG(regs.pc),
		RAM_BASE + CODE_OFF, 1);
}

static void teardown_vm(void)
{
	close(stats_fd);
	close(vfd);
	close(vmfd);
	munmap(ram, RAM_SIZE);
}

/* Emit guest code reading DATA_OFF + read_off into res[res_idx] */
static void emit_read(uint32_t *c, int *n, unsigned int read_off, int res_idx)
{
	li32(c, n, 5, RAM_BASE + DATA_OFF);
	li32(c, n, 6, RAM_BASE + RES_OFF);
	c[(*n)++] = rv_addi(9, 5, 0);
	emit_add_off(c, n, read_off);
	c[(*n)++] = rv_ld(7, 9, 0);
	c[(*n)++] = rv_sd(7, 6, res_idx * 8);
	emit_srst(c, n);
}

static void test_huge_dirty_split(long long m0, long long s0)
{
	struct kvm_userspace_memory_region mr = {
		.slot = 0,
		.flags = KVM_MEM_LOG_DIRTY_PAGES,
		.guest_phys_addr = RAM_BASE,
		.memory_size = RAM_SIZE,
		.userspace_addr = (uint64_t)ram,
	};
	uint64_t dwords[64] = {0};
	struct kvm_dirty_log log = { .slot = 0, .dirty_bitmap = dwords };
	volatile uint64_t *res;
	long long m1, s1;
	uint32_t *c;
	int n = 0, total_dirty = 0;
	int data_word = (DATA_OFF + 0x1000) >> 18;
	int data_bit = ((DATA_OFF + 0x1000) >> 12) & 63;

	setup_vm();
	mr.userspace_addr = (uint64_t)ram;
	res = (volatile uint64_t *)(ram + RES_OFF);
	c = (uint32_t *)(ram + CODE_OFF);

	/*
	 * Map the 2 MiB data block read-only via dirty logging, then store to
	 * DATA_OFF + 0x1000 to force an on-demand split of the 2 MiB leaf.
	 */
	li32(c, &n, 5, RAM_BASE + DATA_OFF);
	li32(c, &n, 6, RAM_BASE + RES_OFF);
	c[n++] = rv_ld(7, 5, 0);
	c[n++] = rv_sd(7, 6, 0);
	li32(c, &n, 8, 0xdead);
	c[n++] = rv_addi(9, 5, 0);
	emit_add_off(c, &n, 0x1000);
	c[n++] = rv_sd(8, 9, 0);
	emit_srst(c, &n);

	if (ioctl(vmfd, KVM_SET_USER_MEMORY_REGION, &mr)) {
		perror("KVM_SET_USER_MEMORY_REGION");
		exit(1);
	}
	run_guest();
	read_vm_stats(stats_fd, "pvm_shadow_huge_mapped", "pvm_shadow_huge_split", &m1, &s1);

	if (ioctl(vmfd, KVM_GET_DIRTY_LOG, &log)) {
		perror("KVM_GET_DIRTY_LOG");
		exit(1);
	}
	for (int i = 0; i < 64; i++)
		total_dirty += __builtin_popcountll(dwords[i]);

	ksft_test_result(m1 > m0 && s1 > s0 &&
			 (dwords[data_word] & (1ULL << data_bit)) &&
			 total_dirty == 2 && res[0] == 0x1111111111111111ULL,
			 "2 MiB shadow hugepage dirty logging and 4 KiB split\n");
	teardown_vm();
}

static void test_huge_madvise_split(long long m0, long long s0)
{
	volatile uint64_t *res;
	long long m1 = 0, s1 = 0, m2, s2, m3, s3;
	uint64_t first;
	uint32_t *c;
	int n = 0;

	read_vm_stats(stats_fd, "pvm_shadow_huge_mapped", "pvm_shadow_huge_split", &m1, &s1);
	setup_vm();
	res = (volatile uint64_t *)(ram + RES_OFF);
	c = (uint32_t *)(ram + CODE_OFF);

	/* Without dirty logging, the store maps a writable 2 MiB shadow leaf */
	li32(c, &n, 5, RAM_BASE + DATA_OFF);
	li32(c, &n, 6, RAM_BASE + RES_OFF);
	c[n++] = rv_addi(9, 5, 0);
	emit_add_off(c, &n, 0x2000);
	c[n++] = rv_addi(8, 0, 0x55);
	c[n++] = rv_sd(8, 9, 0);
	emit_add_off(c, &n, 0x1000);
	c[n++] = rv_ld(7, 9, 0);
	c[n++] = rv_sd(7, 6, 0);
	emit_srst(c, &n);

	*(uint64_t *)(ram + DATA_OFF + 0x3000) = 0xaa;
	run_guest();
	read_vm_stats(stats_fd, "pvm_shadow_huge_mapped", "pvm_shadow_huge_split", &m2, &s2);
	first = res[0];

	/* A 4 KiB invalidation inside the 2 MiB leaf splits it on demand */
	madvise(ram + DATA_OFF + 0x3000, 4096, MADV_DONTNEED);
	*(uint64_t *)(ram + DATA_OFF + 0x3000) = 0xbb;

	n = 0;
	emit_read(c, &n, 0x3000, 1);
	one_reg(KVM_REG_RISCV_CORE | KVM_REG_RISCV_CORE_REG(regs.pc),
		RAM_BASE + CODE_OFF, 1);
	run_guest();
	read_vm_stats(stats_fd, "pvm_shadow_huge_mapped", "pvm_shadow_huge_split", &m3, &s3);

	ksft_test_result(first == 0xaa && res[1] == 0xbb &&
			 m2 > m1 && s3 > s2,
			 "mmu_notifier 4 KiB invalidation of a 2 MiB shadow leaf\n");
	teardown_vm();
}

int main(void)
{
	long long m0 = 0, s0 = 0;

	alarm(60);
	ksft_print_header();
	ksft_set_plan(2);

	kvm_fd = open("/dev/kvm", O_RDWR);
	if (kvm_fd < 0)
		ksft_exit_skip("/dev/kvm not available\n");
	if (access("/sys/module/kvm_pvm", F_OK) != 0)
		ksft_exit_skip("kvm-pvm backend not loaded\n");

	if (access("/sys/kernel/mm/transparent_hugepage/enabled", R_OK) != 0)
		ksft_exit_skip("transparent hugepages not available\n");

	test_huge_dirty_split(m0, s0);
	test_huge_madvise_split(m0, s0);
	close(kvm_fd);
	ksft_finished();
	return 0;
}
