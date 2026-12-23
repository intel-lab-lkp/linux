// SPDX-License-Identifier: GPL-2.0
/*
 * Test that an EPT misconfig/NPF raised while the guest is delivering an
 * event (with the IDT in an MMIO page) exits to userspace with
 * KVM_INTERNAL_ERROR_DELIVERY_EV instead of looping in KVM_RUN.
 *
 * Two events are covered: a hardware exception (#UD from UD2) and an
 * external interrupt (raised by a guest xAPIC self-IPI).  The latter
 * exercises the SVM EXITINTINFO type-0 predicate fix.
 */
#include <errno.h>
#include <signal.h>
#include <unistd.h>

#include "apic.h"
#include "kvm_util.h"
#include "processor.h"
#include "test_util.h"
#include "kselftest.h"

#define MMIO_GPA	0x700000000ULL
#define MMIO_GVA	MMIO_GPA
#define IDT_LIMIT	(256 * sizeof(struct idt_entry) - 1)
#define EXT_IRQ_VECTOR	0x20
#define TIMEOUT_SECS	5
#define TIMEOUT_MSG	"KVM_RUN timed out during %s (EPT misconfig/NPF vectoring loop)\n"

static volatile sig_atomic_t timed_out;
static struct kvm_run *run;

static void alarm_handler(int sig)
{
	timed_out = 1;
	run->immediate_exit = 1;
}

static void prime_mmio(void)
{
	u8 dummy;

	/* Trigger a single one-byte MMIO exit so KVM installs an MMIO SPTE. */
	asm volatile("movb (%1), %0" : "=q"(dummy) : "r"((u64)MMIO_GVA)
		     : "memory");
	(void)dummy;
}

static void guest_code_ud(void)
{
	const struct desc_ptr idt_desc = {
		.address = MMIO_GVA,
		.size = IDT_LIMIT,
	};

	prime_mmio();
	set_idt(&idt_desc);
	asm volatile("ud2");
}

static void guest_code_ext_irq(void)
{
	const struct desc_ptr idt_desc = {
		.address = MMIO_GVA,
		.size = IDT_LIMIT,
	};

	xapic_enable();
	prime_mmio();
	set_idt(&idt_desc);
	xapic_write_reg(APIC_ICR, APIC_DEST_SELF | APIC_DM_FIXED | EXT_IRQ_VECTOR);
	asm volatile("sti" ::: "memory");
	for (;;)
		asm volatile("pause");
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
	struct kvm_run *r = vcpu->run;
	u32 ndata;

	TEST_ASSERT_KVM_EXIT_REASON(vcpu, KVM_EXIT_INTERNAL_ERROR);
	ndata = r->internal.ndata;
	TEST_ASSERT(ndata >= 4, "unexpected ndata %u", ndata);
	TEST_ASSERT_EQ(r->internal.suberror, KVM_INTERNAL_ERROR_DELIVERY_EV);
	TEST_ASSERT_EQ(r->internal.data[3], expected_gpa);
	ksft_print_msg("suberror=%u ndata=%u data[0..3]=%llx/%llx/%llx/%llx\n",
		       r->internal.suberror, ndata,
		       (unsigned long long)r->internal.data[0],
		       (unsigned long long)r->internal.data[1],
		       (unsigned long long)r->internal.data[2],
		       (unsigned long long)r->internal.data[3]);
}

static void run_case(bool ext_irq)
{
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	sigset_t alarm_set;
	gpa_t expected_gpa;
	unsigned int nr_mmio = 0;
	const char *phase;
	int rc;

	expected_gpa = MMIO_GPA +
		(ext_irq ? EXT_IRQ_VECTOR : UD_VECTOR) * sizeof(struct idt_entry);

	sigemptyset(&alarm_set);
	sigaddset(&alarm_set, SIGALRM);
	sigprocmask(SIG_BLOCK, &alarm_set, NULL);

	vm = vm_create_with_one_vcpu(&vcpu,
		ext_irq ? guest_code_ext_irq : guest_code_ud);
	virt_map(vm, MMIO_GVA, MMIO_GPA, 1);
	if (ext_irq)
		virt_pg_map(vm, APIC_DEFAULT_GPA,
			    APIC_DEFAULT_GPA);
	run = vcpu->run;

	phase = ext_irq ? "external interrupt: MMIO priming run" :
			  "#UD: MMIO priming run";
	for (;;) {
		rc = vcpu_run_with_timeout(vcpu, &alarm_set);
		if (rc == -ETIMEDOUT) {
			ksft_test_result_fail(TIMEOUT_MSG, phase);
			kvm_vm_free(vm);
			return;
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
			phase = ext_irq ? "external interrupt: self-IPI/vectoring run" :
					  "#UD: EPT misconfig/NPF run";
			continue;
		}

		TEST_ASSERT_EQ(nr_mmio, 1);
		check_delivery_ev(vcpu, expected_gpa);
		ksft_test_result_pass("%s\n",
			ext_irq ? "EPT_MISCONFIG_VECTORING_EXT_IRQ_RESULT=PASS" :
				  "EPT_MISCONFIG_VECTORING_RESULT=PASS");
		kvm_vm_free(vm);
		return;
	}
}

int main(void)
{
	struct sigaction sa = {};

	TEST_REQUIRE(host_cpu_is_intel_compatible || host_cpu_is_amd_compatible);
	TEST_REQUIRE(kvm_is_tdp_enabled());
	TEST_REQUIRE(get_kvm_param_bool("mmio_caching"));

	sa.sa_handler = alarm_handler;
	sigemptyset(&sa.sa_mask);
	TEST_ASSERT(!sigaction(SIGALRM, &sa, NULL), "sigaction failed");

	ksft_print_header();
	ksft_set_plan(2);

	run_case(false);
	run_case(true);

	ksft_finished();
}
