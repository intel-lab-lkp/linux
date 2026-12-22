// SPDX-License-Identifier: GPL-2.0-only
/*
 * Verify that KVM's async #PF worker faults in memory with the access type of
 * the guest access, i.e. that a guest read isn't a write fault in the host.
 * Use userfaultfd to force the fault down the async path, and to observe both
 * the access type and the task that triggered the fault.
 */
#include <fcntl.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <linux/sizes.h>
#include <linux/userfaultfd.h>

#include "kvm_util.h"
#include "processor.h"
#include "test_util.h"

#define TEST_SLOT	10
#define TEST_GPA	SZ_4G
#define NR_PAGES	2
#define TIMEOUT_SECS	10

static pid_t vcpu_tid;

static void guest_code(u64 *read_gva, u64 *write_gva)
{
	/* KVM does async #PF, or its halt fallback, only with IRQs enabled. */
	sti_nop();

	READ_ONCE(*read_gva);
	WRITE_ONCE(*write_gva, 1);
	GUEST_DONE();
}

static void *vcpu_thread(void *vcpu)
{
	WRITE_ONCE(vcpu_tid, kvm_gettid());

	vcpu_run(vcpu);
	TEST_ASSERT_EQ(get_ucall(vcpu, NULL), UCALL_DONE);
	return NULL;
}

static void handle_fault(int uffd, void *hva, size_t size, bool write)
{
	struct uffdio_zeropage zeropage = {
		.range = { .start = (u64)hva, .len = size },
	};
	struct uffd_msg msg;

	TEST_ASSERT(read(uffd, &msg, sizeof(msg)) == sizeof(msg),
		    "read() of the userfault failed");
	TEST_ASSERT_EQ(msg.event, UFFD_EVENT_PAGEFAULT);
	TEST_ASSERT_EQ(msg.arg.pagefault.address, (u64)hva);

	TEST_ASSERT(msg.arg.pagefault.feat.ptid != READ_ONCE(vcpu_tid),
		    "Fault triggered by the vCPU, not by the async #PF worker");
	TEST_ASSERT(!!(msg.arg.pagefault.flags & UFFD_PAGEFAULT_FLAG_WRITE) == write,
		    "Guest %s was a %s fault in the host",
		    write ? "write" : "read", write ? "read" : "write");

	TEST_ASSERT(!ioctl(uffd, UFFDIO_ZEROPAGE, &zeropage),
		    "UFFDIO_ZEROPAGE failed");
}

int main(void)
{
	struct uffdio_register reg = { .mode = UFFDIO_REGISTER_MODE_MISSING };
	struct uffdio_api api = {
		.api = UFFD_API,
		.features = UFFD_FEATURE_THREAD_ID,
	};
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	pthread_t thread;
	size_t size;
	void *hva;
	gva_t gva;
	int uffd;

	uffd = syscall(__NR_userfaultfd, O_CLOEXEC);
	__TEST_REQUIRE(uffd >= 0 && !ioctl(uffd, UFFDIO_API, &api),
		       "userfaultfd with UFFD_FEATURE_THREAD_ID not available");

	vm = vm_create_with_one_vcpu(&vcpu, guest_code);
	size = vm->page_size;

	vm_userspace_mem_region_add(vm, VM_MEM_SRC_ANONYMOUS, TEST_GPA,
				    TEST_SLOT, NR_PAGES, 0);
	hva = addr_gpa2hva(vm, TEST_GPA);

	gva = vm_unused_gva_gap(vm, NR_PAGES * size, KVM_UTIL_MIN_VADDR);
	virt_map(vm, gva, TEST_GPA, NR_PAGES);
	vcpu_args_set(vcpu, 2, gva, gva + size);

	reg.range.start = (u64)hva;
	reg.range.len = NR_PAGES * size;
	TEST_ASSERT(!ioctl(uffd, UFFDIO_REGISTER, &reg), "UFFDIO_REGISTER failed");

	/* Fail, don't hang, if a fault or a wakeup is lost. */
	alarm(TIMEOUT_SECS);
	kvm_pthread_create(&thread, NULL, vcpu_thread, vcpu);
	handle_fault(uffd, hva, size, false);
	handle_fault(uffd, hva + size, size, true);
	kvm_pthread_join(thread, NULL);

	kvm_close(uffd);
	kvm_vm_free(vm);
	return 0;
}
