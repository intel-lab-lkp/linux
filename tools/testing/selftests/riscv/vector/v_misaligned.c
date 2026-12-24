// SPDX-License-Identifier: BSD-2-Clause
/*
 * Copyright (c) 2025 SiFive Inc.
 *
 * Authors:
 *   Nylon Chen <nylon.chen@sifive.com>
 *   Zong Li <zong.li@sifive.com>
 */

#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>

#include "v_misaligned.h"
#include "../hwprobe/hwprobe.h"

#ifndef RISCV_HWPROBE_MISALIGNED_VECTOR_EMULATED
#define RISCV_HWPROBE_MISALIGNED_VECTOR_EMULATED	1
#endif

/*
 * Misaligned vector accesses only work if they are either handled by the
 * hardware (SLOW/FAST) or emulated by the kernel (EMULATED). Otherwise they
 * raise SIGBUS, which is the expected behavior and not something to test.
 */
static bool vector_misaligned_works(void)
{
	struct riscv_hwprobe pair = {
		.key = RISCV_HWPROBE_KEY_MISALIGNED_VECTOR_PERF,
	};

	if (riscv_hwprobe(&pair, 1, 0, NULL, 0) || pair.key < 0)
		return false;

	return pair.value == RISCV_HWPROBE_MISALIGNED_VECTOR_EMULATED ||
	       pair.value == RISCV_HWPROBE_MISALIGNED_VECTOR_SLOW ||
	       pair.value == RISCV_HWPROBE_MISALIGNED_VECTOR_FAST;
}

/* Strided load/store tests (16/32/64-bit) */
DEFINE_STRIDED_TEST(16, uint16_t, 0x1234, 0x1111, 2)
DEFINE_STRIDED_TEST(32, uint32_t, 0x12345678, 0x11111111, 4)
DEFINE_STRIDED_TEST(64, uint64_t, 0x1234567890abcdefULL, 0x1111111111111111ULL, 8)

/* Unit-stride load/store tests (16/32/64-bit) */
DEFINE_UNIT_STRIDE_TEST(16, uint16_t, 0x1234, 0x1111)
DEFINE_UNIT_STRIDE_TEST(32, uint32_t, 0x12345678, 0x11111111)
DEFINE_UNIT_STRIDE_TEST(64, uint64_t, 0x1234567890abcdefULL, 0x1111111111111111ULL)

/* Indexed ordered load/store tests (16/32/64-bit) */
DEFINE_INDEXED_ORDERED_TEST(16, uint16_t, 0x1234, 0x1111, 2)
DEFINE_INDEXED_ORDERED_TEST(32, uint32_t, 0x12345678, 0x11111111, 4)
DEFINE_INDEXED_ORDERED_TEST(64, uint64_t, 0x1234567890abcdefULL, 0x1111111111111111ULL, 8)

/* Indexed unordered load/store tests (16/32/64-bit) */
DEFINE_INDEXED_UNORDERED_TEST(16, uint16_t, 0x1234, 0x1111, 2)
DEFINE_INDEXED_UNORDERED_TEST(32, uint32_t, 0x12345678, 0x11111111, 4)
DEFINE_INDEXED_UNORDERED_TEST(64, uint64_t, 0x1234567890abcdefULL, 0x1111111111111111ULL, 8)

/* Fault-only-first load tests (16/32/64-bit) */
DEFINE_FAULT_ONLY_FIRST_TEST(16, uint16_t, 0x1234, 0x1111)
DEFINE_FAULT_ONLY_FIRST_TEST(32, uint32_t, 0x12345678, 0x11111111)
DEFINE_FAULT_ONLY_FIRST_TEST(64, uint64_t, 0x1234567890abcdefULL, 0x1111111111111111ULL)

/* Whole register load/store tests (16/32/64-bit) */
DEFINE_WHOLE_REG_TEST(16, uint16_t)
DEFINE_WHOLE_REG_TEST(32, uint32_t)
DEFINE_WHOLE_REG_TEST(64, uint64_t)

/* Strided segment load/store tests (eew x nf combinations) */
DEFINE_STRIDED_SEGMENT_TEST(16, 2)
DEFINE_STRIDED_SEGMENT_TEST(16, 4)
DEFINE_STRIDED_SEGMENT_TEST(16, 8)
DEFINE_STRIDED_SEGMENT_TEST(32, 2)
DEFINE_STRIDED_SEGMENT_TEST(32, 4)
DEFINE_STRIDED_SEGMENT_TEST(32, 8)
DEFINE_STRIDED_SEGMENT_TEST(64, 2)
DEFINE_STRIDED_SEGMENT_TEST(64, 4)
DEFINE_STRIDED_SEGMENT_TEST(64, 8)

/* Unit-stride segment load/store tests (eew x nf combinations) */
DEFINE_UNIT_STRIDE_SEGMENT_TEST(16, 2)
DEFINE_UNIT_STRIDE_SEGMENT_TEST(16, 4)
DEFINE_UNIT_STRIDE_SEGMENT_TEST(16, 8)
DEFINE_UNIT_STRIDE_SEGMENT_TEST(32, 2)
DEFINE_UNIT_STRIDE_SEGMENT_TEST(32, 4)
DEFINE_UNIT_STRIDE_SEGMENT_TEST(32, 8)
DEFINE_UNIT_STRIDE_SEGMENT_TEST(64, 2)
DEFINE_UNIT_STRIDE_SEGMENT_TEST(64, 4)
DEFINE_UNIT_STRIDE_SEGMENT_TEST(64, 8)

/* Indexed unordered segment load/store tests (eew x nf combinations) */
DEFINE_INDEXED_UNORDERED_SEGMENT_TEST(16, 2, uint16_t)
DEFINE_INDEXED_UNORDERED_SEGMENT_TEST(16, 4, uint16_t)
DEFINE_INDEXED_UNORDERED_SEGMENT_TEST(16, 8, uint16_t)
DEFINE_INDEXED_UNORDERED_SEGMENT_TEST(32, 2, uint32_t)
DEFINE_INDEXED_UNORDERED_SEGMENT_TEST(32, 4, uint32_t)
DEFINE_INDEXED_UNORDERED_SEGMENT_TEST(32, 8, uint32_t)
DEFINE_INDEXED_UNORDERED_SEGMENT_TEST(64, 2, uint64_t)
DEFINE_INDEXED_UNORDERED_SEGMENT_TEST(64, 4, uint64_t)
DEFINE_INDEXED_UNORDERED_SEGMENT_TEST(64, 8, uint64_t)

/* Indexed ordered segment load/store tests (eew x nf combinations) */
DEFINE_INDEXED_ORDERED_SEGMENT_TEST(16, 2, uint16_t)
DEFINE_INDEXED_ORDERED_SEGMENT_TEST(16, 4, uint16_t)
DEFINE_INDEXED_ORDERED_SEGMENT_TEST(16, 8, uint16_t)
DEFINE_INDEXED_ORDERED_SEGMENT_TEST(32, 2, uint32_t)
DEFINE_INDEXED_ORDERED_SEGMENT_TEST(32, 4, uint32_t)
DEFINE_INDEXED_ORDERED_SEGMENT_TEST(32, 8, uint32_t)
DEFINE_INDEXED_ORDERED_SEGMENT_TEST(64, 2, uint64_t)
DEFINE_INDEXED_ORDERED_SEGMENT_TEST(64, 4, uint64_t)
DEFINE_INDEXED_ORDERED_SEGMENT_TEST(64, 8, uint64_t)

/* Strided accesses with x0 as stride: all elements use the same address */
#define DEFINE_ZERO_STRIDE_TEST(bits, type)					\
static void test_zero_stride_##bits(void)					\
{										\
	uint8_t src[sizeof(type) + OFFSET], dst[sizeof(type) + OFFSET];		\
	type elem[4];								\
	bool ok = true;								\
										\
	for (size_t i = 0; i < sizeof(src); i++)				\
		src[i] = i + 1;							\
	memset(dst, 0, sizeof(dst));						\
	asm volatile(V_PUSH "vsetivli zero, 4, e" #bits ", m2, ta, ma\n\t"	\
		     "vlse" #bits ".v v2, (%0), zero\n\t"			\
		     "vse" #bits ".v v2, (%1)\n\t"				\
		     "vsse" #bits ".v v2, (%2), zero\n\t" V_POP			\
		     :								\
		     : "r"(src + OFFSET), "r"(elem), "r"(dst + OFFSET)		\
		     : "memory");						\
	for (int i = 0; i < 4; i++)						\
		ok &= !memcmp(&elem[i], src + OFFSET, sizeof(type));		\
	ok &= !memcmp(dst + OFFSET, src + OFFSET, sizeof(type));		\
	ksft_test_result(ok, "zero_stride " #bits "\n");			\
}

DEFINE_ZERO_STRIDE_TEST(16, uint16_t)
DEFINE_ZERO_STRIDE_TEST(32, uint32_t)
DEFINE_ZERO_STRIDE_TEST(64, uint64_t)

/* 8-bit indexes with wider data: only the data is misaligned */
#define DEFINE_INDEX8_TEST(bits, type)						\
static void test_index8_##bits(void)						\
{										\
	static const uint8_t index[4] = { 16, 0, 24, 8 };			\
	uint8_t src[32 + OFFSET], dst[32 + OFFSET];				\
	type elem[4];								\
	bool ok = true;								\
										\
	for (size_t i = 0; i < sizeof(src); i++)				\
		src[i] = i + 1;							\
	memset(dst, 0, sizeof(dst));						\
	asm volatile(V_PUSH "vsetivli zero, 4, e8, mf4, ta, ma\n\t"		\
		     "vle8.v v1, (%3)\n\t"					\
		     "vsetivli zero, 4, e" #bits ", m2, ta, ma\n\t"		\
		     "vluxei8.v v2, (%0), v1\n\t"				\
		     "vse" #bits ".v v2, (%1)\n\t"				\
		     "vsuxei8.v v2, (%2), v1\n\t" V_POP				\
		     :								\
		     : "r"(src + OFFSET), "r"(elem), "r"(dst + OFFSET),		\
		       "r"(index)						\
		     : "memory");						\
	for (int i = 0; i < 4; i++) {						\
		ok &= !memcmp(&elem[i], src + OFFSET + index[i], sizeof(type));	\
		ok &= !memcmp(dst + OFFSET + index[i],				\
			      src + OFFSET + index[i], sizeof(type));		\
	}									\
	ksft_test_result(ok, "index8 " #bits "\n");				\
}

DEFINE_INDEX8_TEST(16, uint16_t)
DEFINE_INDEX8_TEST(32, uint32_t)
DEFINE_INDEX8_TEST(64, uint64_t)

/* Inactive elements must be left alone, in registers and in memory */
static void test_masked(void)
{
	const uint8_t mask = 0xa;	/* elements 1 and 3 */
	const uint32_t old[4] = { 1, 2, 3, 4 };
	uint8_t src[16 + OFFSET], dst[16 + OFFSET], want[16 + OFFSET];
	uint32_t elem[4], want_elem[4];

	for (size_t i = 0; i < sizeof(src); i++)
		src[i] = i + 0x10;
	memset(dst, 0xff, sizeof(dst));
	memset(want, 0xff, sizeof(want));
	memcpy(want_elem, old, sizeof(old));
	for (int i = 1; i < 4; i += 2) {
		memcpy(&want_elem[i], src + OFFSET + i * 4, 4);
		memcpy(want + OFFSET + i * 4, src + OFFSET + i * 4, 4);
	}

	asm volatile(V_PUSH "vsetivli zero, 4, e32, m1, ta, mu\n\t"
		     "vlm.v v0, (%3)\n\t"
		     "vle32.v v1, (%4)\n\t"
		     "vle32.v v1, (%0), v0.t\n\t"
		     "vse32.v v1, (%1)\n\t"
		     "vse32.v v1, (%2), v0.t\n\t" V_POP
		     :
		     : "r"(src + OFFSET), "r"(elem), "r"(dst + OFFSET),
		       "r"(&mask), "r"(old)
		     : "memory");
	ksft_test_result(!memcmp(elem, want_elem, sizeof(elem)) &&
			 !memcmp(dst, want, sizeof(dst)), "masked\n");
}

/*
 * Only elements 2 and 3 are misaligned, so the access may trap with a non-zero
 * vstart. It must be zero again once the instruction has completed.
 */
static void test_vstart_reset(void)
{
	static const uint32_t index[4] = { 0, 4, 9, 13 };
	static uint64_t buf[4];
	unsigned long vstart_load, vstart_store;

	asm volatile(V_PUSH "vsetivli zero, 4, e32, m1, ta, ma\n\t"
		     "vle32.v v2, (%3)\n\t"
		     "vluxei32.v v1, (%2), v2\n\t"
		     "csrr %0, vstart\n\t"
		     "csrw vstart, zero\n\t"
		     "vsuxei32.v v1, (%2), v2\n\t"
		     "csrr %1, vstart\n\t"
		     "csrw vstart, zero\n\t" V_POP
		     : "=&r"(vstart_load), "=&r"(vstart_store)
		     : "r"(buf), "r"(index)
		     : "memory");
	ksft_test_result(!vstart_load && !vstart_store, "vstart reset\n");
}

/* Element 2 crosses into an inaccessible page: vl must be trimmed */
static void test_fault_only_first_trim(void)
{
	size_t page = sysconf(_SC_PAGESIZE);
	unsigned long vl;
	uint32_t elem[4];
	uint8_t *buf, *src;

	buf = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (buf == MAP_FAILED || mprotect(buf + page, page, PROT_NONE)) {
		ksft_test_result_fail("fault_only_first trim: mmap failed\n");
		return;
	}

	src = buf + page - 9;
	for (int i = 0; i < 9; i++)
		src[i] = i + 1;

	asm volatile(V_PUSH "vsetivli zero, 4, e32, m1, ta, ma\n\t"
		     "vle32ff.v v1, (%1)\n\t"
		     "csrr %0, vl\n\t"
		     "vse32.v v1, (%2)\n\t" V_POP
		     : "=&r"(vl)
		     : "r"(src), "r"(elem)
		     : "memory");
	/* Implementations may trim vl further, but not to zero */
	ksft_test_result(vl >= 1 && vl <= 2 && !memcmp(elem, src, vl * 4),
			 "fault_only_first trim\n");
	munmap(buf, 2 * page);
}

/* The access crosses into a valid page that is not populated yet */
static void test_unpopulated_page(void)
{
	size_t page = sysconf(_SC_PAGESIZE);
	uint8_t want[16] = {}, elem[16];
	uint8_t *buf, *addr;
	bool ok;

	buf = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (buf == MAP_FAILED) {
		ksft_test_result_fail("unpopulated page: mmap failed\n");
		return;
	}

	addr = buf + page - 7;
	memset(addr, 0x5a, 7);
	memset(want, 0x5a, 7);
	asm volatile(V_PUSH "vsetivli zero, 4, e32, m1, ta, ma\n\t"
		     "vle32.v v1, (%0)\n\t"
		     "vse32.v v1, (%1)\n\t" V_POP
		     :
		     : "r"(addr), "r"(elem)
		     : "memory");
	ok = !memcmp(elem, want, sizeof(want));

	ok &= !madvise(buf + page, page, MADV_DONTNEED);
	memset(want, 0xa5, sizeof(want));
	asm volatile(V_PUSH "vsetivli zero, 4, e32, m1, ta, ma\n\t"
		     "vle32.v v1, (%1)\n\t"
		     "vse32.v v1, (%0)\n\t" V_POP
		     :
		     : "r"(addr), "r"(want)
		     : "memory");
	ok &= !memcmp(addr, want, sizeof(want));
	ksft_test_result(ok, "unpopulated page\n");
	munmap(buf, 2 * page);
}

static sigjmp_buf test_env;

static void signal_handler(int sig)
{
	siglongjmp(test_env, sig);
}

/* Each test reports one result. Turn unexpected signals into a failure. */
#define RUN_TEST(fn, ...)						\
do {									\
	int sig = sigsetjmp(test_env, 1);				\
									\
	if (sig)							\
		ksft_test_result_fail("%s: %s\n", #fn, strsignal(sig));	\
	else								\
		fn(__VA_ARGS__);					\
} while (0)

int main(void)
{
	ksft_print_header();

	if (!vector_misaligned_works())
		ksft_exit_skip("misaligned vector accesses are not supported or emulated\n");

	ksft_set_plan(64);

	signal(SIGBUS, signal_handler);
	signal(SIGSEGV, signal_handler);
	signal(SIGILL, signal_handler);

	int VLEN = csr_read(CSR_VLENB);
	int VEC_LEN = VLEN / 8;

	/* stride */
	RUN_TEST(test_misaligned_strided_load_store_16, VEC_LEN);
	RUN_TEST(test_misaligned_strided_load_store_32, VEC_LEN);
	RUN_TEST(test_misaligned_strided_load_store_64, VEC_LEN);

	/* unit-stride  */
	RUN_TEST(test_misaligned_unit_stride_load_store_16, VEC_LEN);
	RUN_TEST(test_misaligned_unit_stride_load_store_32, VEC_LEN);
	RUN_TEST(test_misaligned_unit_stride_load_store_64, VEC_LEN);

	/* indexed_ordered  */
	RUN_TEST(test_indexed_ordered_load_store_16, VEC_LEN);
	RUN_TEST(test_indexed_ordered_load_store_32, VEC_LEN);
	RUN_TEST(test_indexed_ordered_load_store_64, VEC_LEN);

	/* indexed_unordered  */
	RUN_TEST(test_indexed_unordered_load_store_16, VEC_LEN);
	RUN_TEST(test_indexed_unordered_load_store_32, VEC_LEN);
	RUN_TEST(test_indexed_unordered_load_store_64, VEC_LEN);

	/* fault_only_first */
	RUN_TEST(test_fault_only_first_load_16_misaligned, VEC_LEN);
	RUN_TEST(test_fault_only_first_load_32_misaligned, VEC_LEN);
	RUN_TEST(test_fault_only_first_load_64_misaligned, VEC_LEN);

	/* whole_reg  */
	RUN_TEST(whole_reg_16, VLEN);
	RUN_TEST(whole_reg_32, VLEN);
	RUN_TEST(whole_reg_64, VLEN);

	/* unit-stride segment */
	RUN_TEST(test_misaligned_unit_stride_segment_load_store_16_2, VEC_LEN);
	RUN_TEST(test_misaligned_unit_stride_segment_load_store_16_4, VEC_LEN);
	RUN_TEST(test_misaligned_unit_stride_segment_load_store_16_8, VEC_LEN);
	RUN_TEST(test_misaligned_unit_stride_segment_load_store_32_2, VEC_LEN);
	RUN_TEST(test_misaligned_unit_stride_segment_load_store_32_4, VEC_LEN);
	RUN_TEST(test_misaligned_unit_stride_segment_load_store_32_8, VEC_LEN);
	RUN_TEST(test_misaligned_unit_stride_segment_load_store_64_2, VEC_LEN);
	RUN_TEST(test_misaligned_unit_stride_segment_load_store_64_4, VEC_LEN);
	RUN_TEST(test_misaligned_unit_stride_segment_load_store_64_8, VEC_LEN);

	/* strided segment */
	RUN_TEST(test_misaligned_strided_segment_load_store_16_2, VEC_LEN);
	RUN_TEST(test_misaligned_strided_segment_load_store_16_4, VEC_LEN);
	RUN_TEST(test_misaligned_strided_segment_load_store_16_8, VEC_LEN);
	RUN_TEST(test_misaligned_strided_segment_load_store_32_2, VEC_LEN);
	RUN_TEST(test_misaligned_strided_segment_load_store_32_4, VEC_LEN);
	RUN_TEST(test_misaligned_strided_segment_load_store_32_8, VEC_LEN);
	RUN_TEST(test_misaligned_strided_segment_load_store_64_2, VEC_LEN);
	RUN_TEST(test_misaligned_strided_segment_load_store_64_4, VEC_LEN);
	RUN_TEST(test_misaligned_strided_segment_load_store_64_8, VEC_LEN);

	/* indexed unordered segment */
	RUN_TEST(test_misaligned_indexed_unordered_segment_load_store_16_2, VEC_LEN);
	RUN_TEST(test_misaligned_indexed_unordered_segment_load_store_16_4, VEC_LEN);
	RUN_TEST(test_misaligned_indexed_unordered_segment_load_store_16_8, VEC_LEN);
	RUN_TEST(test_misaligned_indexed_unordered_segment_load_store_32_2, VEC_LEN);
	RUN_TEST(test_misaligned_indexed_unordered_segment_load_store_32_4, VEC_LEN);
	RUN_TEST(test_misaligned_indexed_unordered_segment_load_store_32_8, VEC_LEN);
	RUN_TEST(test_misaligned_indexed_unordered_segment_load_store_64_2, VEC_LEN);
	RUN_TEST(test_misaligned_indexed_unordered_segment_load_store_64_4, VEC_LEN);
	RUN_TEST(test_misaligned_indexed_unordered_segment_load_store_64_8, VEC_LEN);

	/* indexed ordered segment */
	RUN_TEST(test_misaligned_indexed_ordered_segment_load_store_16_2, VEC_LEN);
	RUN_TEST(test_misaligned_indexed_ordered_segment_load_store_16_4, VEC_LEN);
	RUN_TEST(test_misaligned_indexed_ordered_segment_load_store_16_8, VEC_LEN);
	RUN_TEST(test_misaligned_indexed_ordered_segment_load_store_32_2, VEC_LEN);
	RUN_TEST(test_misaligned_indexed_ordered_segment_load_store_32_4, VEC_LEN);
	RUN_TEST(test_misaligned_indexed_ordered_segment_load_store_32_8, VEC_LEN);
	RUN_TEST(test_misaligned_indexed_ordered_segment_load_store_64_2, VEC_LEN);
	RUN_TEST(test_misaligned_indexed_ordered_segment_load_store_64_4, VEC_LEN);
	RUN_TEST(test_misaligned_indexed_ordered_segment_load_store_64_8, VEC_LEN);

	RUN_TEST(test_zero_stride_16);
	RUN_TEST(test_zero_stride_32);
	RUN_TEST(test_zero_stride_64);
	RUN_TEST(test_index8_16);
	RUN_TEST(test_index8_32);
	RUN_TEST(test_index8_64);
	RUN_TEST(test_masked);
	RUN_TEST(test_vstart_reset);
	RUN_TEST(test_fault_only_first_trim);
	RUN_TEST(test_unpopulated_page);

	ksft_finished();
}
