// SPDX-License-Identifier: BSD-2-Clause
/*
 * Copyright (c) 2025 SiFive Inc.
 *
 * Authors:
 *   Nylon Chen <nylon.chen@sifive.com>
 *   Zong Li <zong.li@sifive.com>
 */

#include "v_misaligned.h"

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

int main(void)
{
	ksft_print_header();
	ksft_set_plan(54);

	int VLEN = csr_read(CSR_VLENB);
	int VEC_LEN = VLEN / 8;

	/* stride */
	test_misaligned_strided_load_store_16(VEC_LEN);
	test_misaligned_strided_load_store_32(VEC_LEN);
	test_misaligned_strided_load_store_64(VEC_LEN);

	/* unit-stride  */
	test_misaligned_unit_stride_load_store_16(VEC_LEN);
	test_misaligned_unit_stride_load_store_32(VEC_LEN);
	test_misaligned_unit_stride_load_store_64(VEC_LEN);

	/* indexed_ordered  */
	test_indexed_ordered_load_store_16(VEC_LEN);
	test_indexed_ordered_load_store_32(VEC_LEN);
	test_indexed_ordered_load_store_64(VEC_LEN);

	/* indexed_unordered  */
	test_indexed_unordered_load_store_16(VEC_LEN);
	test_indexed_unordered_load_store_32(VEC_LEN);
	test_indexed_unordered_load_store_64(VEC_LEN);

	/* fault_only_first */
	test_fault_only_first_load_16_misaligned(VEC_LEN);
	test_fault_only_first_load_32_misaligned(VEC_LEN);
	test_fault_only_first_load_64_misaligned(VEC_LEN);

	/* whole_reg  */
	whole_reg_16(VLEN);
	whole_reg_32(VLEN);
	whole_reg_64(VLEN);

	/* unit-stride segment */
	test_misaligned_unit_stride_segment_load_store_16_2(VEC_LEN);
	test_misaligned_unit_stride_segment_load_store_16_4(VEC_LEN);
	test_misaligned_unit_stride_segment_load_store_16_8(VEC_LEN);
	test_misaligned_unit_stride_segment_load_store_32_2(VEC_LEN);
	test_misaligned_unit_stride_segment_load_store_32_4(VEC_LEN);
	test_misaligned_unit_stride_segment_load_store_32_8(VEC_LEN);
	test_misaligned_unit_stride_segment_load_store_64_2(VEC_LEN);
	test_misaligned_unit_stride_segment_load_store_64_4(VEC_LEN);
	test_misaligned_unit_stride_segment_load_store_64_8(VEC_LEN);

	/* strided segment */
	test_misaligned_strided_segment_load_store_16_2(VEC_LEN);
	test_misaligned_strided_segment_load_store_16_4(VEC_LEN);
	test_misaligned_strided_segment_load_store_16_8(VEC_LEN);
	test_misaligned_strided_segment_load_store_32_2(VEC_LEN);
	test_misaligned_strided_segment_load_store_32_4(VEC_LEN);
	test_misaligned_strided_segment_load_store_32_8(VEC_LEN);
	test_misaligned_strided_segment_load_store_64_2(VEC_LEN);
	test_misaligned_strided_segment_load_store_64_4(VEC_LEN);
	test_misaligned_strided_segment_load_store_64_8(VEC_LEN);

	/* indexed unordered segment */
	test_misaligned_indexed_unordered_segment_load_store_16_2(VEC_LEN);
	test_misaligned_indexed_unordered_segment_load_store_16_4(VEC_LEN);
	test_misaligned_indexed_unordered_segment_load_store_16_8(VEC_LEN);
	test_misaligned_indexed_unordered_segment_load_store_32_2(VEC_LEN);
	test_misaligned_indexed_unordered_segment_load_store_32_4(VEC_LEN);
	test_misaligned_indexed_unordered_segment_load_store_32_8(VEC_LEN);
	test_misaligned_indexed_unordered_segment_load_store_64_2(VEC_LEN);
	test_misaligned_indexed_unordered_segment_load_store_64_4(VEC_LEN);
	test_misaligned_indexed_unordered_segment_load_store_64_8(VEC_LEN);

	/* indexed ordered segment */
	test_misaligned_indexed_ordered_segment_load_store_16_2(VEC_LEN);
	test_misaligned_indexed_ordered_segment_load_store_16_4(VEC_LEN);
	test_misaligned_indexed_ordered_segment_load_store_16_8(VEC_LEN);
	test_misaligned_indexed_ordered_segment_load_store_32_2(VEC_LEN);
	test_misaligned_indexed_ordered_segment_load_store_32_4(VEC_LEN);
	test_misaligned_indexed_ordered_segment_load_store_32_8(VEC_LEN);
	test_misaligned_indexed_ordered_segment_load_store_64_2(VEC_LEN);
	test_misaligned_indexed_ordered_segment_load_store_64_4(VEC_LEN);
	test_misaligned_indexed_ordered_segment_load_store_64_8(VEC_LEN);

	ksft_finished();
}
