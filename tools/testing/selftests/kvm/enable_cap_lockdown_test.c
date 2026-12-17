// SPDX-License-Identifier: GPL-2.0-only
/*
 * Verify that KVM_CAP_LOCK_ENABLE_CAP installs an allowlist of the
 * capabilities KVM_ENABLE_CAP still accepts, and enforces it afterwards.
 */
#include <errno.h>
#include <sys/mman.h>

#include "kvm_util.h"
#include "test_util.h"

#define ALLOWLIST_WORDS	(KVM_ENABLE_CAP_ALLOWLIST_BITS / 64)

/* The ioctl helpers return the raw ioctl() result, so errno carries the error. */
#define ASSERT_FAILS(expr, err)						\
do {									\
	int r_ = (expr);						\
									\
	TEST_ASSERT(r_ == -1 && errno == (err),				\
		    "want -1/" #err ", got %d/%d", r_, errno);		\
} while (0)

static void allow(u64 *allowlist, u32 cap)
{
	allowlist[cap / 64] |= 1ULL << (cap % 64);
}

static int lock_enable_cap(struct kvm_vm *vm, u64 *allowlist)
{
	return __vm_enable_cap(vm, KVM_CAP_LOCK_ENABLE_CAP, (u64)allowlist);
}

/* An empty allowlist denies everything, including a second lockdown. */
static void test_deny_all(void)
{
	u64 allowlist[ALLOWLIST_WORDS] = {};
	struct kvm_vm *vm = vm_create_barebones();

	TEST_ASSERT_EQ(lock_enable_cap(vm, allowlist), 0);
	ASSERT_FAILS(__vm_enable_cap(vm, KVM_CAP_HALT_POLL, 1), EPERM);
	ASSERT_FAILS(lock_enable_cap(vm, allowlist), EPERM);

	kvm_vm_free(vm);
}

/* An allowlisted capability stays enableable, everything else does not. */
static void test_allow_one(void)
{
	u64 allowlist[ALLOWLIST_WORDS] = {};
	struct kvm_vm *vm = vm_create_barebones();

	allow(allowlist, KVM_CAP_HALT_POLL);

	TEST_ASSERT_EQ(lock_enable_cap(vm, allowlist), 0);
	TEST_ASSERT_EQ(__vm_enable_cap(vm, KVM_CAP_HALT_POLL, 1), 0);
	ASSERT_FAILS(lock_enable_cap(vm, allowlist), EPERM);

	kvm_vm_free(vm);
}

/* Allowlisting the lock capability keeps the allowlist replaceable. */
static void test_relock(void)
{
	u64 allowlist[ALLOWLIST_WORDS] = {};
	struct kvm_vm *vm = vm_create_barebones();

	allow(allowlist, KVM_CAP_LOCK_ENABLE_CAP);

	TEST_ASSERT_EQ(lock_enable_cap(vm, allowlist), 0);
	ASSERT_FAILS(__vm_enable_cap(vm, KVM_CAP_HALT_POLL, 1), EPERM);

	allow(allowlist, KVM_CAP_HALT_POLL);

	TEST_ASSERT_EQ(lock_enable_cap(vm, allowlist), 0);
	TEST_ASSERT_EQ(__vm_enable_cap(vm, KVM_CAP_HALT_POLL, 1), 0);

	kvm_vm_free(vm);
}

/* A VM that never locks down behaves as it always has. */
static void test_unlocked(void)
{
	struct kvm_vm *vm = vm_create_barebones();

	TEST_ASSERT_EQ(__vm_enable_cap(vm, KVM_CAP_HALT_POLL, 1), 0);

	kvm_vm_free(vm);
}

static void test_bad_args(void)
{
	u64 allowlist[ALLOWLIST_WORDS] = {};
	struct kvm_vm *vm = vm_create_barebones();
	struct kvm_enable_cap cap = {
		.cap = KVM_CAP_LOCK_ENABLE_CAP,
		.args = { (u64)allowlist, 1 },
	};
	void *faulting;

	ASSERT_FAILS(__vm_ioctl(vm, KVM_ENABLE_CAP, &cap), EINVAL);

	faulting = mmap(NULL, getpagesize(), PROT_NONE,
			MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	TEST_ASSERT(faulting != MAP_FAILED, "mmap() failed");
	ASSERT_FAILS(lock_enable_cap(vm, faulting), EFAULT);
	munmap(faulting, getpagesize());

	/* Neither request may have installed an allowlist. */
	TEST_ASSERT_EQ(__vm_enable_cap(vm, KVM_CAP_HALT_POLL, 1), 0);

	kvm_vm_free(vm);
}

int main(void)
{
	TEST_REQUIRE(kvm_has_cap(KVM_CAP_LOCK_ENABLE_CAP));
	TEST_REQUIRE(kvm_has_cap(KVM_CAP_HALT_POLL));

	test_unlocked();
	test_deny_all();
	test_allow_one();
	test_relock();
	test_bad_args();

	return 0;
}
