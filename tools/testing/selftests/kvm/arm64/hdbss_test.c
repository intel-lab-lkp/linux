// SPDX-License-Identifier: GPL-2.0-only
/*
 * Test the KVM_CAP_ARM_HDBSS_BUFFER_SIZE ioctl interface: query
 * semantics, accepted/rejected sizes, and the interaction with the
 * dirty ring. Does not run guest code.
 *
 * Copyright (C) 2026 Huawei Technologies Co., Ltd
 * Author: Tian Zheng <zhengtian10@huawei.com>
 */

#include <errno.h>
#include <linux/sizes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "kvm_util.h"
#include "test_util.h"

/*
 * The kernel default is PAGE_SIZE (derived from the running kernel for
 * 16KB/64KB page systems); the kernel minimum is SZ_4K, independent of
 * the page size.
 */
#define HDBSS_DEFAULT_SIZE	((u64)getpagesize())
#define HDBSS_MIN_SIZE		SZ_4K
#define HDBSS_MAX_SIZE		SZ_2M

static bool hdbss_supported(void)
{
	return kvm_check_cap(KVM_CAP_ARM_HDBSS_BUFFER_SIZE) > 0;
}

static long hdbss_global_query(void)
{
	return (long)kvm_check_cap(KVM_CAP_ARM_HDBSS_BUFFER_SIZE);
}

static long hdbss_vm_query(struct kvm_vm *vm)
{
	return (long)vm_check_cap(vm, KVM_CAP_ARM_HDBSS_BUFFER_SIZE);
}

static int hdbss_set(struct kvm_vm *vm, u64 size)
{
	return __vm_enable_cap(vm, KVM_CAP_ARM_HDBSS_BUFFER_SIZE, size);
}

static void test_global_query(void)
{
	long ret;

	ret = hdbss_global_query();
	TEST_ASSERT(ret == HDBSS_MAX_SIZE,
		    "Global HDBSS query returned %ld (0x%lx), expected %d (0x%x)",
		    ret, ret, HDBSS_MAX_SIZE, HDBSS_MAX_SIZE);
	pr_info("Global HDBSS max size: %ld bytes\n", ret);
}

static void test_vm_query_default(void)
{
	struct kvm_vm *vm;
	long ret;

	vm = vm_create_barebones();
	ret = hdbss_vm_query(vm);
	TEST_ASSERT(ret == HDBSS_DEFAULT_SIZE,
		    "Per-VM HDBSS query (unconfigured) returned %ld, expected %ld",
		    ret, (long)HDBSS_DEFAULT_SIZE);
	pr_info("Default HDBSS buffer size: %ld bytes\n", ret);
	kvm_vm_free(vm);
}

static void test_vm_query_after_set(u64 set_size)
{
	struct kvm_vm *vm;
	long ret;

	vm = vm_create_barebones();
	TEST_ASSERT_EQ(hdbss_set(vm, set_size), 0);
	ret = hdbss_vm_query(vm);
	TEST_ASSERT(ret == (long)set_size,
		    "Per-VM HDBSS query after set returned %ld, expected %lld",
		    ret, (unsigned long long)set_size);
	kvm_vm_free(vm);
}

static void test_set_valid(u64 size)
{
	struct kvm_vm *vm;
	int ret;

	vm = vm_create_barebones();
	ret = hdbss_set(vm, size);
	TEST_ASSERT(ret == 0,
		    "Setting HDBSS buffer size to %lld (0x%llx) failed: %d (%s)",
		    (unsigned long long)size, (unsigned long long)size,
		    ret, strerror(errno));
	pr_info("Set HDBSS buffer size to %lld bytes: OK\n",
		(unsigned long long)size);
	kvm_vm_free(vm);
}

static void test_set_invalid(u64 size, int expected_errno)
{
	struct kvm_vm *vm;
	int ret;

	vm = vm_create_barebones();
	ret = hdbss_set(vm, size);
	TEST_ASSERT(ret == -1 && errno == expected_errno,
		    "HDBSS buffer size set to %lld (0x%llx) should fail with %d, got ret=%d errno=%d (%s)",
		    (unsigned long long)size, (unsigned long long)size,
		    expected_errno, ret, errno, strerror(errno));
	kvm_vm_free(vm);
}

static void test_set_after_vcpu(void)
{
	struct kvm_vm *vm;
	int ret;

	vm = vm_create_barebones();
	__vm_vcpu_add(vm, 0);
	ret = hdbss_set(vm, SZ_64K);
	TEST_ASSERT(ret == 0,
		    "Setting HDBSS buffer size after vCPU creation (no buffers allocated) failed: %d (%s)",
		    ret, strerror(errno));
	pr_info("Set HDBSS after vCPU creation (no enable yet): allowed\n");
	kvm_vm_free(vm);
}

/*
 * With HDBSS enabled the per-vCPU buffers are allocated, so a
 * different size is rejected with -EBUSY and setting the current
 * size is allowed.  An invalid size still returns -EINVAL, as the
 * validation runs first.
 *
 * The buffers are freed only when a vCPU processes the stage-2
 * reload request in its run loop, so clearing the dirty-logging
 * flag without running the vCPU keeps the -EBUSY answer in place.
 */
static void test_set_after_enable(void)
{
	struct kvm_vm *vm;
	int ret;

	vm = vm_create_barebones();
	__vm_vcpu_add(vm, 0);
	vm_userspace_mem_region_add(vm, VM_MEM_SRC_ANONYMOUS, 0x10000000,
				    1, 64, 0);
	vm_mem_region_set_flags(vm, 1, KVM_MEM_LOG_DIRTY_PAGES);

	ret = hdbss_set(vm, HDBSS_DEFAULT_SIZE);
	TEST_ASSERT(ret == 0,
		    "Setting the current size with HDBSS enabled should be allowed, got ret=%d errno=%d (%s)",
		    ret, errno, strerror(errno));
	pr_info("Set same size with HDBSS enabled: allowed\n");

	ret = hdbss_set(vm, HDBSS_DEFAULT_SIZE * 2);
	TEST_ASSERT(ret == -1 && errno == EBUSY,
		    "Setting a different size with HDBSS enabled should fail with EBUSY, got ret=%d errno=%d",
		    ret, errno);
	pr_info("Set different size with HDBSS enabled: correctly rejected\n");

	/* Validation runs before the EBUSY check. */
	ret = hdbss_set(vm, 3);
	TEST_ASSERT(ret == -1 && errno == EINVAL,
		    "An invalid size with HDBSS enabled should fail with EINVAL, got ret=%d errno=%d (%s)",
		    ret, errno, strerror(errno));
	pr_info("Invalid size with HDBSS enabled: EINVAL wins over EBUSY\n");

	/* The vCPU never processes the reload, so the buffers stay held. */
	vm_mem_region_set_flags(vm, 1, 0);
	ret = hdbss_set(vm, HDBSS_DEFAULT_SIZE * 2);
	TEST_ASSERT(ret == -1 && errno == EBUSY,
		    "Setting a different size after clearing the dirty-logging flag with the vCPU idle should fail with EBUSY, got ret=%d errno=%d",
		    ret, errno);
	pr_info("Set different size after disable with idle vCPU: still EBUSY\n");

	kvm_vm_free(vm);
}

static void test_set_repeatable(void)
{
	struct kvm_vm *vm;

	/* Repeatable while no vCPU exists and HDBSS is not active. */
	vm = vm_create_barebones();
	TEST_ASSERT_EQ(hdbss_set(vm, HDBSS_DEFAULT_SIZE), 0);
	TEST_ASSERT_EQ(hdbss_set(vm, HDBSS_DEFAULT_SIZE * 2), 0);
	TEST_ASSERT_EQ(hdbss_set(vm, HDBSS_MAX_SIZE), 0);
	pr_info("HDBSS set is repeatable before vCPU creation\n");
	kvm_vm_free(vm);
}

static void test_mutex_dirty_ring_then_hdbss(void)
{
	struct kvm_vm *vm;
	int ret;

	vm = vm_create_barebones();

	/* 256KiB: above the one-page floor on any arm64 page size. */
	vm_enable_dirty_ring(vm, 16384 * sizeof(struct kvm_dirty_gfn));

	ret = hdbss_set(vm, HDBSS_DEFAULT_SIZE);
	TEST_ASSERT(ret == -1 && errno == EINVAL,
		    "Setting HDBSS after dirty ring should fail with EINVAL, got ret=%d errno=%d",
		    ret, errno);
	pr_info("HDBSS after dirty ring: correctly rejected\n");
	kvm_vm_free(vm);
}

/*
 * Ring mode derives the buffer size from the ring size at vCPU
 * creation: half the ring's entries, clamped to [SZ_4K, SZ_2M].
 * A size set by the ioctl before the ring is irrelevant.  Rings
 * smaller than the clamped size keep the 4KB minimum (the usable
 * range shrinks via the producer offset, not the size).
 */
static void test_ring_derives_size(long ring_entries, u64 derived)
{
	struct kvm_vm *vm;
	long ret;

	vm = vm_create_barebones();
	vm_enable_dirty_ring(vm, ring_entries * sizeof(struct kvm_dirty_gfn));
	__vm_vcpu_add(vm, 0);
	ret = hdbss_vm_query(vm);
	TEST_ASSERT(ret == (long)derived,
		    "Ring of %ld entries should derive a %lld byte buffer, got %ld",
		    ring_entries, (unsigned long long)derived, ret);
	pr_info("Ring of %ld entries derives a %lld byte buffer\n",
		ring_entries, (unsigned long long)derived);
	kvm_vm_free(vm);
}

static void test_ioctl_superseded_by_ring(void)
{
	struct kvm_vm *vm;
	long ret;

	vm = vm_create_barebones();

	/* A size set before the ring is superseded by the derivation. */
	TEST_ASSERT_EQ(hdbss_set(vm, SZ_256K), 0);
	vm_enable_dirty_ring(vm, 8192 * sizeof(struct kvm_dirty_gfn));
	__vm_vcpu_add(vm, 0);
	ret = hdbss_vm_query(vm);
	TEST_ASSERT(ret == (long)SZ_32K,
		    "Ring of 8192 entries should derive 32K regardless of the prior ioctl setting, got %ld",
		    ret);
	pr_info("Prior ioctl setting superseded by ring derivation\n");
	kvm_vm_free(vm);
}

int main(void)
{
	TEST_REQUIRE(hdbss_supported());

	pr_info("Starting HDBSS ioctl interface tests\n\n");

	test_global_query();
	test_vm_query_default();
	test_vm_query_after_set(SZ_16K);
	test_vm_query_after_set(HDBSS_MAX_SIZE);

	/* The minimum is SZ_4K on any page size. */
	test_set_valid(HDBSS_MIN_SIZE);
	test_set_valid(SZ_8K);
	test_set_valid(SZ_64K);
	test_set_valid(HDBSS_DEFAULT_SIZE);
	test_set_valid(HDBSS_MAX_SIZE);

	test_set_invalid(0, EINVAL);
	test_set_invalid(3, EINVAL);
	test_set_invalid(HDBSS_MIN_SIZE - 1, EINVAL);
	test_set_invalid(HDBSS_MIN_SIZE + 1, EINVAL);
	test_set_invalid(HDBSS_MAX_SIZE * 2, EINVAL);

	test_set_after_vcpu();
	test_set_after_enable();
	test_set_repeatable();
	test_mutex_dirty_ring_then_hdbss();

	/*
	 * Ring-mode derivation: 1/2 of the ring, clamped.  The ring is
	 * capped at 1MiB (KVM_DIRTY_RING_MAX_ENTRIES), which bounds the
	 * derivation at 256K: the SZ_2M clamp leg is reachable only
	 * through the ioctl.
	 *
	 * The tiny-ring cases (the 4KB minimum kept via the producer
	 * offset) run only on 4K pages: the ring must be at least one
	 * page, so on 16KB/64KB page systems the smallest legal ring
	 * already derives at or above the minimum.
	 */
	if (getpagesize() == SZ_4K) {
		test_ring_derives_size(256, SZ_4K);
		test_ring_derives_size(512, SZ_4K);
	}
	test_ring_derives_size(8192, SZ_32K);
	test_ring_derives_size(65536, SZ_256K);	/* 1MiB ring: the cap */
	test_ioctl_superseded_by_ring();

	pr_info("\nAll HDBSS ioctl interface tests passed!\n");
	return 0;
}
