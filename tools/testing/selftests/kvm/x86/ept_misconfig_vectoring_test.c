// SPDX-License-Identifier: GPL-2.0
/*
 * Test that an EPT misconfig/NPF raised while the guest is delivering an
 * event (here, #UD from UD2 with the IDT in an MMIO page) exits to userspace
 * with KVM_INTERNAL_ERROR_DELIVERY_EV instead of looping in KVM_RUN.
 */
#include <errno.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>

#include "kvm_util.h"
#include "processor.h"
#include "svm_util.h"
#include "test_util.h"
#include "vmx.h"
#include "kselftest.h"

#define MMIO_GPA	0x700000000ULL
#define MMIO_GVA	MMIO_GPA
#define IDT_LIMIT	(256 * sizeof(struct idt_entry) - 1)
#define TIMEOUT_SECS	5
#define TIMEOUT_MSG	"KVM_RUN timed out during %s (EPT misconfig/NPF vectoring loop)\n"

/* VMX VM-EXIT INTR INFO / IDT-vectoring info fields (private asm/vmx.h). */
#define VMX_VECTORING_VALID		(1ULL << 31)
#define VMX_VECTORING_VECTOR_MASK	0xff
#define VMX_VECTORING_TYPE_MASK		0x700
#define VMX_INTR_TYPE_HARD_EXCEPTION	(3ULL << 8)

static volatile sig_atomic_t timed_out;
static struct kvm_run *run;
static bool is_vmx;

static void alarm_handler(int sig)
{
	timed_out = 1;
	run->immediate_exit = 1;
}

static void guest_code(void)
{
	const struct desc_ptr idt_desc = {
		.address = MMIO_GVA,
		.size = IDT_LIMIT,
	};
	u8 dummy;

	/* Trigger a single one-byte MMIO exit so KVM installs an MMIO SPTE. */
	asm volatile("movb (%1), %0" : "=q"(dummy) : "r"((u64)MMIO_GVA)
		     : "memory");
	(void)dummy;

	set_idt(&idt_desc);
	asm volatile("ud2");
}

static int vcpu_run_with_timeout(struct kvm_vcpu *vcpu, sigset_t *alarm_set)
{
	int rc, saved_errno;

	timed_out = 0;
	vcpu->run->immediate_exit = 0;
	alarm(TIMEOUT_SECS);
	sigprocmask(SIG_UNBLOCK, alarm_set, NULL);
	rc = __vcpu_run(vcpu);
	saved_errno = errno;
	alarm(0);
	sigprocmask(SIG_BLOCK, alarm_set, NULL);
	errno = saved_errno;

	if (rc == -1 && errno == EINTR && timed_out)
		return -ETIMEDOUT;
	return rc;
}

static void check_delivery_ev(struct kvm_vcpu *vcpu, gpa_t expected_gpa)
{
	struct kvm_run *run = vcpu->run;
	u32 ndata;

	TEST_ASSERT_KVM_EXIT_REASON(vcpu, KVM_EXIT_INTERNAL_ERROR);
	ndata = run->internal.ndata;
	TEST_ASSERT(ndata >= 4, "unexpected ndata %u", ndata);
	TEST_ASSERT_EQ(run->internal.suberror, KVM_INTERNAL_ERROR_DELIVERY_EV);
	TEST_ASSERT_EQ(run->internal.data[3], expected_gpa);
	if (is_vmx) {
		TEST_ASSERT_EQ(run->internal.data[1] & 0xffff,
			       EXIT_REASON_EPT_MISCONFIG);
		TEST_ASSERT(run->internal.data[0] & VMX_VECTORING_VALID,
			    "missing VMX vectoring info: 0x%llx",
			    run->internal.data[0]);
		TEST_ASSERT_EQ(run->internal.data[0] & VMX_VECTORING_VECTOR_MASK,
			       UD_VECTOR);
		TEST_ASSERT_EQ(run->internal.data[0] & VMX_VECTORING_TYPE_MASK,
			       VMX_INTR_TYPE_HARD_EXCEPTION);
	} else {
		TEST_ASSERT_EQ(run->internal.data[1], SVM_EXIT_NPF);
		TEST_ASSERT(run->internal.data[2] & PFERR_RSVD_MASK,
			    "NPF error code 0x%llx lacks RSVD",
			    (unsigned long long)run->internal.data[2]);
		TEST_ASSERT_EQ(run->internal.data[0], expected_gpa);
	}
	ksft_print_msg("KVM_EXIT_INTERNAL_ERROR suberror=%u ndata=%u data[1]=0x%llx data[3]=0x%llx\n",
		       run->internal.suberror, ndata,
		       (unsigned long long)run->internal.data[1],
		       (unsigned long long)run->internal.data[3]);
}

int main(void)
{
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	struct sigaction sa = {};
	sigset_t alarm_set;
	gpa_t expected_gpa = MMIO_GPA + UD_VECTOR * sizeof(struct idt_entry);
	unsigned int nr_mmio = 0;
	const char *phase;
	int rc;

	TEST_REQUIRE(host_cpu_is_intel_compatible || host_cpu_is_amd_compatible);
	TEST_REQUIRE(kvm_is_tdp_enabled());
	TEST_REQUIRE(get_kvm_param_bool("mmio_caching"));
	is_vmx = host_cpu_is_intel_compatible;

	sigemptyset(&alarm_set);
	sigaddset(&alarm_set, SIGALRM);
	sigprocmask(SIG_BLOCK, &alarm_set, NULL);
	sa.sa_handler = alarm_handler;
	sigemptyset(&sa.sa_mask);
	TEST_ASSERT(!sigaction(SIGALRM, &sa, NULL), "sigaction failed");

	ksft_print_header();
	ksft_set_plan(1);

	vm = vm_create_with_one_vcpu(&vcpu, guest_code);
	virt_map(vm, MMIO_GVA, MMIO_GPA, 1);
	run = vcpu->run;

	phase = "MMIO priming run";
	for (;;) {
		rc = vcpu_run_with_timeout(vcpu, &alarm_set);
		if (rc == -ETIMEDOUT) {
			ksft_test_result_fail(TIMEOUT_MSG, phase);
			kvm_vm_free(vm);
			ksft_finished();
		}
		if (rc == -1 && errno == EINTR)
			continue;
		TEST_ASSERT(!rc, "KVM_RUN failed rc=%d errno=%d", rc, errno);

		if (run->exit_reason == KVM_EXIT_MMIO) {
			TEST_ASSERT_EQ(nr_mmio, 0);
			TEST_ASSERT(!run->mmio.is_write, "expected MMIO read");
			TEST_ASSERT_EQ(run->mmio.len, 1);
			TEST_ASSERT_EQ(run->mmio.phys_addr, MMIO_GPA);
			run->mmio.data[0] = 0;
			nr_mmio++;
			phase = "EPT misconfig/NPF run";
			continue;
		}

		TEST_ASSERT_EQ(nr_mmio, 1);
		check_delivery_ev(vcpu, expected_gpa);
		ksft_test_result_pass("EPT_MISCONFIG_VECTORING_RESULT=PASS\n");
		kvm_vm_free(vm);
		ksft_finished();
	}
}
