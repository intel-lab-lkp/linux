/* SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2025 SiFive Inc.
 *
 * Authors:
 *   Nylon Chen <nylon.chen@sifive.com>
 *   Zong Li <zong.li@sifive.com>
 */

#ifndef _V_MISALIGNED_H
#define _V_MISALIGNED_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "../../kselftest.h"

#define __ASM_STR(x)	#x

#define CSR_VSTART	0x8
#define CSR_VLENB	0xc22

#define OFFSET		1

/*
 * Only the inline assembly may contain vector instructions. The rest is built
 * without V, so that the test can be skipped on systems lacking it, and so that
 * the compiler never uses the vector registers.
 */
#define V_PUSH		".option push\n\t.option arch, +v\n\t"
#define V_POP		".option pop\n\t"

#define csr_read(csr)						\
({								\
	register unsigned long __v;				\
	__asm__ __volatile__("csrr %0, " __ASM_STR(csr)		\
		: "=r" (__v)					\
		:						\
		: "memory");					\
	__v;							\
})

#define csr_write(csr, val)					\
({								\
	unsigned long __v = (unsigned long)(val);		\
	__asm__ __volatile__("csrw " __ASM_STR(csr) ", %0"	\
		:						\
		: "rK" (__v)					\
		: "memory");					\
})

static inline int check_result(const void *expected, const void *actual,
			       size_t element_size, size_t vec_len)
{
	const uint8_t *expected_bytes = (const uint8_t *)expected;
	const uint8_t *actual_bytes = (const uint8_t *)actual;

	for (size_t i = 0; i < vec_len; i++) {
		for (size_t j = 0; j < element_size; j++) {
			if (expected_bytes[i * element_size + j] !=
			    actual_bytes[i * element_size + j]) {
				fprintf(stderr,
					"Error: Expected 0x%02x, got 0x%02x at byte %zu of element %zu\n",
					expected_bytes[i * element_size + j],
					actual_bytes[i * element_size + j], j, i);
				return 0;
			}
		}
	}
	return 1;
}

/*
 * Macro to define strided load/store test functions
 */
#define DEFINE_STRIDED_TEST(bits, type, init_val, fill_val, stride_val)		\
void test_misaligned_strided_load_store_##bits(int VEC_LEN)			\
{										\
	ksft_print_msg("start\n");						\
	type *src_vec = (type *)calloc(VEC_LEN + OFFSET, sizeof(type));		\
	type *dst_vec = (type *)calloc(VEC_LEN + OFFSET, sizeof(type));		\
	if (!src_vec || !dst_vec) {						\
		ksft_test_result_fail("memory allocation failed\n");		\
		free(src_vec);							\
		free(dst_vec);							\
		return;								\
	}									\
	for (size_t i = 0; i < VEC_LEN; i++) {					\
		src_vec[i] = (init_val) + (i * (fill_val));			\
		dst_vec[i] = (type)-1;						\
	}									\
	type *misaligned_load_addr = (type *)((uint8_t *)src_vec + OFFSET);	\
	type *misaligned_store_addr = (type *)((uint8_t *)dst_vec + OFFSET);	\
	asm volatile(V_PUSH "vsetvli zero, %0, e" #bits ", m1\n\t"		\
		     "vlse" #bits ".v v1, (%1), %3\n\t"				\
		     "vsse" #bits ".v v1, (%2), %3\n\t" V_POP			\
		     :								\
		     : "r"(VEC_LEN), "r"(misaligned_load_addr),			\
		       "r"(misaligned_store_addr), "r"(stride_val)		\
		     : "memory");						\
	if (!check_result(misaligned_load_addr, misaligned_store_addr,		\
			  sizeof(type), VEC_LEN)) {				\
		ksft_test_result_fail("strided " #bits " fail\n");		\
		free(src_vec);							\
		free(dst_vec);							\
		return;								\
	}									\
	ksft_test_result_pass("strided " #bits " pass\n");			\
	free(src_vec);								\
	free(dst_vec);								\
}

/*
 * Macro to define unit-stride load/store test functions
 */
#define DEFINE_UNIT_STRIDE_TEST(bits, type, init_val, fill_val)			\
void test_misaligned_unit_stride_load_store_##bits(int VEC_LEN)			\
{										\
	ksft_print_msg("start\n");						\
	type *src_vec = (type *)calloc(VEC_LEN + OFFSET, sizeof(type));		\
	type *dst_vec = (type *)calloc(VEC_LEN + OFFSET, sizeof(type));		\
	if (!src_vec || !dst_vec) {						\
		ksft_test_result_fail("memory allocation failed\n");		\
		free(src_vec);							\
		free(dst_vec);							\
		return;								\
	}									\
	for (size_t i = 0; i < VEC_LEN; i++) {					\
		src_vec[i + OFFSET] = (init_val) + (i * (fill_val));		\
		dst_vec[i + OFFSET] = (type)-1;					\
	}									\
	type *misaligned_load_addr = (type *)((uint8_t *)src_vec + OFFSET);	\
	type *misaligned_store_addr = (type *)((uint8_t *)dst_vec + OFFSET);	\
	asm volatile(V_PUSH "vsetvli zero, %0, e" #bits ", m1\n\t"		\
		     "vle" #bits ".v v1, (%1)\n\t"				\
		     "vse" #bits ".v v1, (%2)\n\t" V_POP			\
		     :								\
		     : "r"(VEC_LEN), "r"(misaligned_load_addr),			\
		       "r"(misaligned_store_addr)				\
		     : "memory");						\
	if (!check_result(misaligned_load_addr, misaligned_store_addr,		\
			  sizeof(type), VEC_LEN)) {				\
		ksft_test_result_fail("unit_stride " #bits " fail\n");		\
		free(src_vec);							\
		free(dst_vec);							\
		return;								\
	}									\
	ksft_test_result_pass("unit_stride " #bits " pass\n");			\
	free(src_vec);								\
	free(dst_vec);								\
}

/*
 * Macro to define indexed ordered load/store test functions
 */
#define DEFINE_INDEXED_ORDERED_TEST(bits, type, init_val, fill_val, idx_mul)	\
void test_indexed_ordered_load_store_##bits(int VEC_LEN)			\
{										\
	ksft_print_msg("start\n");						\
	type *src_vec = (type *)calloc(VEC_LEN + OFFSET, sizeof(type));		\
	type *dst_vec = (type *)calloc(VEC_LEN + OFFSET, sizeof(type));		\
	type *index_vec = (type *)calloc(VEC_LEN, sizeof(type));		\
	if (!src_vec || !dst_vec || !index_vec) {				\
		ksft_test_result_fail("memory allocation failed\n");		\
		free(src_vec);							\
		free(dst_vec);							\
		free(index_vec);						\
		return;								\
	}									\
	for (size_t i = 0; i < VEC_LEN; i++) {					\
		src_vec[i] = (init_val) + (i * (fill_val));			\
		dst_vec[i] = (type)-1;						\
		index_vec[i] = i * (idx_mul);					\
	}									\
	type *misaligned_load_addr = (type *)((uint8_t *)src_vec + OFFSET);	\
	type *misaligned_store_addr = (type *)((uint8_t *)dst_vec + OFFSET);	\
	asm volatile(V_PUSH "vsetvli zero, %0, e" #bits ", m1\n\t"		\
		     "vle" #bits ".v v2, (%3)\n\t"				\
		     "vloxei" #bits ".v v1, (%1), v2\n\t"			\
		     "vsoxei" #bits ".v v1, (%2), v2\n\t" V_POP			\
		     :								\
		     : "r"(VEC_LEN), "r"(misaligned_load_addr),			\
		       "r"(misaligned_store_addr), "r"(index_vec)		\
		     : "memory");						\
	if (!check_result(misaligned_load_addr, misaligned_store_addr,		\
			  sizeof(type), VEC_LEN)) {				\
		ksft_test_result_fail("indexed_ordered " #bits " fail\n");	\
		free(src_vec);							\
		free(dst_vec);							\
		free(index_vec);						\
		return;								\
	}									\
	ksft_test_result_pass("indexed_ordered " #bits " pass\n");		\
	free(src_vec);								\
	free(dst_vec);								\
	free(index_vec);							\
}


/*
 * Macro to define indexed unordered load/store test functions
 */
#define DEFINE_INDEXED_UNORDERED_TEST(bits, type, init_val, fill_val, idx_mul)	\
void test_indexed_unordered_load_store_##bits(int VEC_LEN)			\
{										\
	ksft_print_msg("start\n");						\
	type *src_vec = (type *)calloc(VEC_LEN + OFFSET, sizeof(type));		\
	type *dst_vec = (type *)calloc(VEC_LEN + OFFSET, sizeof(type));		\
	type *index_vec = (type *)calloc(VEC_LEN, sizeof(type));		\
	if (!src_vec || !dst_vec || !index_vec) {				\
		ksft_test_result_fail("memory allocation failed\n");		\
		free(src_vec);							\
		free(dst_vec);							\
		free(index_vec);						\
		return;								\
	}									\
	for (size_t i = 0; i < VEC_LEN; i++) {					\
		src_vec[i] = (init_val) + (i * (fill_val));			\
		dst_vec[i] = (type)-1;						\
		index_vec[i] = i * (idx_mul);					\
	}									\
	type *misaligned_load_addr = (type *)((uint8_t *)src_vec + OFFSET);	\
	type *misaligned_store_addr = (type *)((uint8_t *)dst_vec + OFFSET);	\
	asm volatile(V_PUSH "vsetvli zero, %0, e" #bits ", m1\n\t"		\
		     "vle" #bits ".v v2, (%3)\n\t"				\
		     "vluxei" #bits ".v v1, (%1), v2\n\t"			\
		     "vsuxei" #bits ".v v1, (%2), v2\n\t" V_POP			\
		     :								\
		     : "r"(VEC_LEN), "r"(misaligned_load_addr),			\
		       "r"(misaligned_store_addr), "r"(index_vec)		\
		     : "memory");						\
	if (!check_result(misaligned_load_addr, misaligned_store_addr,		\
			  sizeof(type), VEC_LEN)) {				\
		ksft_test_result_fail("indexed_unordered " #bits " fail\n");	\
		free(src_vec);							\
		free(dst_vec);							\
		free(index_vec);						\
		return;								\
	}									\
	ksft_test_result_pass("indexed_unordered " #bits " pass\n");		\
	free(src_vec);								\
	free(dst_vec);								\
	free(index_vec);							\
}

/*
 * Macro to define fault-only-first load test functions
 */
#define DEFINE_FAULT_ONLY_FIRST_TEST(bits, type, init_val, fill_val)		\
void test_fault_only_first_load_##bits##_misaligned(int VEC_LEN)		\
{										\
	ksft_print_msg("start\n");						\
	type *src_vec = (type *)calloc(VEC_LEN + OFFSET, sizeof(type));		\
	type *dst_vec = (type *)calloc(VEC_LEN + OFFSET, sizeof(type));		\
	if (!src_vec || !dst_vec) {						\
		ksft_test_result_fail("memory allocation failed\n");		\
		free(src_vec);							\
		free(dst_vec);							\
		return;								\
	}									\
	for (size_t i = 0; i < VEC_LEN; i++) {					\
		src_vec[i + OFFSET] = (init_val) + (i * (fill_val));		\
		dst_vec[i + OFFSET] = (type)-1;					\
	}									\
	type *misaligned_load_addr = (type *)((uint8_t *)src_vec + OFFSET);	\
	type *misaligned_store_addr = (type *)((uint8_t *)dst_vec + OFFSET);	\
	asm volatile(V_PUSH "vsetvli zero, %0, e" #bits ", m1\n\t"		\
		     "vle" #bits "ff.v v1, (%1)\n\t"				\
		     "vse" #bits ".v v1, (%2)\n\t" V_POP			\
		     :								\
		     : "r"(VEC_LEN), "r"(misaligned_load_addr),			\
		       "r"(misaligned_store_addr)				\
		     : "memory");						\
	if (!check_result(misaligned_load_addr, misaligned_store_addr,		\
			  sizeof(type), VEC_LEN)) {				\
		ksft_test_result_fail("fault_only_first " #bits " fail\n");	\
		free(src_vec);							\
		free(dst_vec);							\
		return;								\
	}									\
	ksft_test_result_pass("fault_only_first " #bits " pass\n");		\
	free(src_vec);								\
	free(dst_vec);								\
}

/*
 * Macro to define unit-stride segment load/store test functions
 */
#define DEFINE_UNIT_STRIDE_SEGMENT_TEST(bits, nf_val)				\
void test_misaligned_unit_stride_segment_load_store_##bits##_##nf_val(int VEC_LEN) \
{										\
	ksft_print_msg("start\n");						\
	size_t eew = bits;							\
	size_t nf = nf_val;							\
	size_t element_size = eew / 8;						\
	size_t total_size = VEC_LEN * nf * element_size;			\
	uint8_t *src_vec = (uint8_t *)calloc(total_size + OFFSET, 1);		\
	uint8_t *dst_vec = (uint8_t *)calloc(total_size + OFFSET, 1);		\
	if (!src_vec || !dst_vec) {						\
		ksft_test_result_fail("memory allocation failed\n");		\
		free(src_vec);							\
		free(dst_vec);							\
		return;								\
	}									\
	for (size_t i = 0; i < total_size; i++) {				\
		src_vec[i + OFFSET] = (uint8_t)(i + 1);				\
		dst_vec[i + OFFSET] = 0xff;					\
	}									\
	uint8_t *misaligned_load_addr = src_vec + OFFSET;			\
	uint8_t *misaligned_store_addr = dst_vec + OFFSET;			\
	asm volatile(V_PUSH "vsetvli zero, %0, e" #bits ", m1\n\t"		\
		     "vlseg" #nf_val "e" #bits ".v v8, (%1)\n\t"			\
		     "vsseg" #nf_val "e" #bits ".v v8, (%2)\n\t" V_POP		\
		     :								\
		     : "r"(VEC_LEN), "r"(misaligned_load_addr),			\
		       "r"(misaligned_store_addr)				\
		     : "memory");						\
	if (!check_result(misaligned_load_addr, misaligned_store_addr,		\
			  element_size, VEC_LEN * nf)) {			\
		ksft_test_result_fail("unit_stride_segment " #bits "_" #nf_val " fail\n"); \
		free(src_vec);							\
		free(dst_vec);							\
		return;								\
	}									\
	ksft_test_result_pass("unit_stride_segment " #bits "_" #nf_val " pass\n"); \
	free(src_vec);								\
	free(dst_vec);								\
}

/*
 * Macro to define strided segment load/store test functions
 */
#define DEFINE_STRIDED_SEGMENT_TEST(bits, nf_val)				\
void test_misaligned_strided_segment_load_store_##bits##_##nf_val(int VEC_LEN)	\
{										\
	ksft_print_msg("start\n");						\
	size_t eew = bits;							\
	size_t nf = nf_val;							\
	size_t element_size = eew / 8;						\
	size_t total_size = VEC_LEN * nf * element_size;			\
	uint8_t *src_vec = (uint8_t *)calloc(total_size + OFFSET, 1);		\
	uint8_t *dst_vec = (uint8_t *)calloc(total_size + OFFSET, 1);		\
	if (!src_vec || !dst_vec) {						\
		ksft_test_result_fail("memory allocation failed\n");		\
		free(src_vec);							\
		free(dst_vec);							\
		return;								\
	}									\
	for (size_t i = 0; i < total_size; i++) {				\
		src_vec[i + OFFSET] = (uint8_t)(i + 1);				\
		dst_vec[i + OFFSET] = 0xff;					\
	}									\
	uint8_t *misaligned_load_addr = src_vec + OFFSET;			\
	uint8_t *misaligned_store_addr = dst_vec + OFFSET;			\
	size_t stride = nf * element_size;					\
	asm volatile(V_PUSH "vsetvli zero, %0, e" #bits ", m1\n\t"		\
		     "vlsseg" #nf_val "e" #bits ".v v8, (%1), %2\n\t"		\
		     "vssseg" #nf_val "e" #bits ".v v8, (%3), %2\n\t" V_POP	\
		     :								\
		     : "r"(VEC_LEN), "r"(misaligned_load_addr),			\
		       "r"(stride), "r"(misaligned_store_addr)			\
		     : "memory");						\
	if (!check_result(misaligned_load_addr, misaligned_store_addr,		\
			  element_size, VEC_LEN * nf)) {			\
		ksft_test_result_fail("strided_segment " #bits "_" #nf_val " fail\n"); \
		free(src_vec);							\
		free(dst_vec);							\
		return;								\
	}									\
	ksft_test_result_pass("strided_segment " #bits "_" #nf_val " pass\n"); \
	free(src_vec);								\
	free(dst_vec);								\
}


/*
 * Macro to define indexed unordered segment load/store test functions
 */
#define DEFINE_INDEXED_UNORDERED_SEGMENT_TEST(bits, nf_val, idx_type)		\
void test_misaligned_indexed_unordered_segment_load_store_##bits##_##nf_val(int VEC_LEN) \
{										\
	ksft_print_msg("start\n");						\
	size_t eew = bits;							\
	size_t nf = nf_val;							\
	size_t element_size = eew / 8;						\
	size_t total_size = VEC_LEN * nf * element_size;			\
	uint8_t *src_vec = (uint8_t *)calloc(total_size + OFFSET, 1);		\
	uint8_t *dst_vec = (uint8_t *)calloc(total_size + OFFSET, 1);		\
	idx_type *index_vec = (idx_type *)calloc(VEC_LEN, sizeof(idx_type));	\
	if (!src_vec || !dst_vec || !index_vec) {				\
		ksft_test_result_fail("memory allocation failed\n");		\
		free(src_vec);							\
		free(dst_vec);							\
		free(index_vec);						\
		return;								\
	}									\
	for (size_t i = 0; i < total_size; i++) {				\
		src_vec[i + OFFSET] = (uint8_t)(i + 1);				\
		dst_vec[i + OFFSET] = 0xff;					\
	}									\
	for (size_t i = 0; i < VEC_LEN; i++)					\
		index_vec[i] = i * nf * element_size;				\
	uint8_t *misaligned_load_addr = src_vec + OFFSET;			\
	uint8_t *misaligned_store_addr = dst_vec + OFFSET;			\
	asm volatile(V_PUSH "vsetvli zero, %0, e" #bits ", m1\n\t"		\
		     "vle" #bits ".v v16, (%3)\n\t"				\
		     "vluxseg" #nf_val "ei" #bits ".v v8, (%1), v16\n\t"		\
		     "vsuxseg" #nf_val "ei" #bits ".v v8, (%2), v16\n\t" V_POP	\
		     :								\
		     : "r"(VEC_LEN), "r"(misaligned_load_addr),			\
		       "r"(misaligned_store_addr), "r"(index_vec)		\
		     : "memory");						\
	if (!check_result(misaligned_load_addr, misaligned_store_addr,		\
			  element_size, VEC_LEN * nf)) {			\
		ksft_test_result_fail("indexed_unordered_segment " #bits "_" #nf_val " fail\n"); \
		free(src_vec);							\
		free(dst_vec);							\
		free(index_vec);						\
		return;								\
	}									\
	ksft_test_result_pass("indexed_unordered_segment " #bits "_" #nf_val " pass\n"); \
	free(src_vec);								\
	free(dst_vec);								\
	free(index_vec);							\
}

/*
 * Macro to define indexed ordered segment load/store test functions
 */
#define DEFINE_INDEXED_ORDERED_SEGMENT_TEST(bits, nf_val, idx_type)		\
void test_misaligned_indexed_ordered_segment_load_store_##bits##_##nf_val(int VEC_LEN) \
{										\
	ksft_print_msg("start\n");						\
	size_t eew = bits;							\
	size_t nf = nf_val;							\
	size_t element_size = eew / 8;						\
	size_t total_size = VEC_LEN * nf * element_size;			\
	uint8_t *src_vec = (uint8_t *)calloc(total_size + OFFSET, 1);		\
	uint8_t *dst_vec = (uint8_t *)calloc(total_size + OFFSET, 1);		\
	idx_type *index_vec = (idx_type *)calloc(VEC_LEN, sizeof(idx_type));	\
	if (!src_vec || !dst_vec || !index_vec) {				\
		ksft_test_result_fail("memory allocation failed\n");		\
		free(src_vec);							\
		free(dst_vec);							\
		free(index_vec);						\
		return;								\
	}									\
	for (size_t i = 0; i < total_size; i++) {				\
		src_vec[i + OFFSET] = (uint8_t)(i + 1);				\
		dst_vec[i + OFFSET] = 0xff;					\
	}									\
	for (size_t i = 0; i < VEC_LEN; i++)					\
		index_vec[i] = i * nf * element_size;				\
	uint8_t *misaligned_load_addr = src_vec + OFFSET;			\
	uint8_t *misaligned_store_addr = dst_vec + OFFSET;			\
	asm volatile(V_PUSH "vsetvli zero, %0, e" #bits ", m1\n\t"		\
		     "vle" #bits ".v v16, (%3)\n\t"				\
		     "vloxseg" #nf_val "ei" #bits ".v v8, (%1), v16\n\t"		\
		     "vsoxseg" #nf_val "ei" #bits ".v v8, (%2), v16\n\t" V_POP	\
		     :								\
		     : "r"(VEC_LEN), "r"(misaligned_load_addr),			\
		       "r"(misaligned_store_addr), "r"(index_vec)		\
		     : "memory");						\
	if (!check_result(misaligned_load_addr, misaligned_store_addr,		\
			  element_size, VEC_LEN * nf)) {			\
		ksft_test_result_fail("indexed_ordered_segment " #bits "_" #nf_val " fail\n"); \
		free(src_vec);							\
		free(dst_vec);							\
		free(index_vec);						\
		return;								\
	}									\
	ksft_test_result_pass("indexed_ordered_segment " #bits "_" #nf_val " pass\n"); \
	free(src_vec);								\
	free(dst_vec);								\
	free(index_vec);							\
}

/*
 * Macro to define whole register load/store test functions
 */
#define DEFINE_WHOLE_REG_TEST(bits, type)					\
void whole_reg_##bits(int VLEN)							\
{										\
	type *src = (type *)calloc(8 * VLEN + OFFSET, sizeof(type));		\
	type *dst = (type *)calloc(8 * VLEN + OFFSET, sizeof(type));		\
	if (!src || !dst) {							\
		ksft_test_result_fail("whole_reg " #bits " memory alloc fail\n"); \
		free(src);							\
		free(dst);							\
		return;								\
	}									\
	for (int i = 0; i < VLEN; i++)						\
		src[i] = i;							\
	type *misaligned_load_addr = (type *)((uint8_t *)src + OFFSET);		\
	type *misaligned_store_addr = (type *)((uint8_t *)dst + OFFSET);	\
	asm volatile(V_PUSH "vl1re" #bits ".v v1, (%0)\n\t"			\
		     "vs1r.v v1, (%1)\n\t" V_POP				\
		     :								\
		     : "r"(misaligned_load_addr), "r"(misaligned_store_addr)	\
		     : "memory");						\
	if (!check_result(misaligned_load_addr, misaligned_store_addr,		\
			  sizeof(type), VLEN / 8 / 2)) {			\
		ksft_test_result_fail("whole_reg " #bits " vl1re fail\n");	\
		free(src);							\
		free(dst);							\
		return;								\
	}									\
	asm volatile(V_PUSH "vl2re" #bits ".v v2, (%0)\n\t"			\
		     "vs2r.v v2, (%1)\n\t" V_POP				\
		     :								\
		     : "r"(misaligned_load_addr), "r"(misaligned_store_addr)	\
		     : "memory");						\
	if (!check_result(misaligned_load_addr, misaligned_store_addr,		\
			  sizeof(type), VLEN / 8)) {				\
		ksft_test_result_fail("whole_reg " #bits " vl2re fail\n");	\
		free(src);							\
		free(dst);							\
		return;								\
	}									\
	asm volatile(V_PUSH "vl4re" #bits ".v v4, (%0)\n\t"			\
		     "vs4r.v v4, (%1)\n\t" V_POP				\
		     :								\
		     : "r"(misaligned_load_addr), "r"(misaligned_store_addr)	\
		     : "memory");						\
	if (!check_result(misaligned_load_addr, misaligned_store_addr,		\
			  sizeof(type), VLEN / 4)) {				\
		ksft_test_result_fail("whole_reg " #bits " vl4re fail\n");	\
		free(src);							\
		free(dst);							\
		return;								\
	}									\
	asm volatile(V_PUSH "vl8re" #bits ".v v8, (%0)\n\t"			\
		     "vs8r.v v8, (%1)\n\t" V_POP				\
		     :								\
		     : "r"(misaligned_load_addr), "r"(misaligned_store_addr)	\
		     : "memory");						\
	if (!check_result(misaligned_load_addr, misaligned_store_addr,		\
			  sizeof(type), VLEN / 2)) {				\
		ksft_test_result_fail("whole_reg " #bits " vl8re fail\n");	\
		free(src);							\
		free(dst);							\
		return;								\
	}									\
	ksft_test_result_pass("whole_reg " #bits " pass\n");			\
	free(src);								\
	free(dst);								\
}

#endif /* _V_MISALIGNED_H */
