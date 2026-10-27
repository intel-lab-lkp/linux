// SPDX-License-Identifier: GPL-2.0-only
/*
 * Test edge cases and race conditions in kvm_recalculate_apic_map().
 */

#include <sys/ioctl.h>
#include <pthread.h>
#include <time.h>

#include "processor.h"
#include "test_util.h"
#include "kvm_util.h"
#include "apic.h"

#define TIMEOUT		5	/* seconds */

#define LAPIC_DISABLED	0
#define LAPIC_X2APIC	(MSR_IA32_APICBASE_ENABLE | X2APIC_ENABLE)
#define MAX_XAPIC_ID	0xff

#define ALIAS_LOW_VCPU_ID	29
#define ALIAS_HIGH_VCPU_ID	(ALIAS_LOW_VCPU_ID | 0x100)
#define ALIAS_VECTOR		0xe1
#define X86_MSI_BASE_ADDRESS	0xfee00000

static void assert_lapic_xapic_mode(struct kvm_vcpu *vcpu)
{
	u64 apicbase = vcpu_get_msr(vcpu, MSR_IA32_APICBASE);

	TEST_ASSERT(apicbase & MSR_IA32_APICBASE_ENABLE,
		    "vCPU %u local APIC is not enabled, APICBASE=%#lx",
		    vcpu->id, (unsigned long)apicbase);
	TEST_ASSERT(!(apicbase & X2APIC_ENABLE),
		    "vCPU %u unexpectedly entered x2APIC mode, APICBASE=%#lx",
		    vcpu->id, (unsigned long)apicbase);
}

static void lapic_sw_enable(struct kvm_vcpu *vcpu)
{
	struct kvm_lapic_state lapic;

	vcpu_ioctl(vcpu, KVM_GET_LAPIC, &lapic);
	*((u32 *)&lapic.regs[APIC_SPIV]) |= APIC_SPIV_APIC_ENABLED;
	vcpu_ioctl(vcpu, KVM_SET_LAPIC, &lapic);
}

static bool lapic_irr_has_vector(struct kvm_vcpu *vcpu, u32 vector)
{
	struct kvm_lapic_state lapic;
	u32 irr;

	vcpu_ioctl(vcpu, KVM_GET_LAPIC, &lapic);
	irr = *((u32 *)&lapic.regs[APIC_IRR + APIC_VECTOR_TO_REG_OFFSET(vector)]);

	return irr & (1u << APIC_VECTOR_TO_BIT_NUMBER(vector));
}

static void signal_msi(struct kvm_vm *vm, u32 dest_id, u8 vector)
{
	struct kvm_msi msi = {
		.address_lo	= X86_MSI_BASE_ADDRESS | (dest_id << 12),
		.address_hi	= 0,
		.data		= vector,
	};
	int r;

	r = __vm_ioctl(vm, KVM_SIGNAL_MSI, &msi);
	TEST_ASSERT(r == 1, "KVM_SIGNAL_MSI should deliver 1 IRQ, got %d", r);
}

static void test_xapic_alias_lowest_vcpu_id(void)
{
	struct kvm_vcpu *high, *low;
	struct kvm_vm *vm;
	bool high_has_irq;
	bool low_has_irq;

	TEST_REQUIRE(kvm_check_cap(KVM_CAP_X2APIC_API) &
		     KVM_X2APIC_API_USE_32BIT_IDS);
	TEST_REQUIRE(kvm_has_cap(KVM_CAP_SIGNAL_MSI));
	TEST_REQUIRE(kvm_check_cap(KVM_CAP_MAX_VCPU_ID) > ALIAS_HIGH_VCPU_ID);

	vm = vm_create(2);
	vm_enable_cap(vm, KVM_CAP_X2APIC_API, KVM_X2APIC_API_USE_32BIT_IDS);

	/*
	 * Reproduce hotplug ordering where the vCPU with x2APIC ID 0x11d is
	 * created before the vCPU with x2APIC ID 0x1d.  In xAPIC mode they
	 * alias to physical APIC ID 0x1d.  With KVM_X2APIC_API_USE_32BIT_IDS,
	 * KVM's ABI says aliased physical APIC events are delivered only to
	 * the lowest vCPU ID.
	 */
	high = vm_vcpu_add(vm, ALIAS_HIGH_VCPU_ID, NULL);
	low = vm_vcpu_add(vm, ALIAS_LOW_VCPU_ID, NULL);

	assert_lapic_xapic_mode(high);
	assert_lapic_xapic_mode(low);

	lapic_sw_enable(high);
	lapic_sw_enable(low);

	signal_msi(vm, ALIAS_LOW_VCPU_ID, ALIAS_VECTOR);

	high_has_irq = lapic_irr_has_vector(high, ALIAS_VECTOR);
	low_has_irq = lapic_irr_has_vector(low, ALIAS_VECTOR);

	TEST_ASSERT(!high_has_irq && low_has_irq,
		    "Aliased xAPIC IRQ delivered to wrong vCPU: high vCPU %u IRR=%u, low vCPU %u IRR=%u",
		    ALIAS_HIGH_VCPU_ID, high_has_irq,
		    ALIAS_LOW_VCPU_ID, low_has_irq);

	kvm_vm_free(vm);
}

static void *race(void *arg)
{
	struct kvm_lapic_state lapic = {};
	struct kvm_vcpu *vcpu = arg;

	while (1) {
		/* Trigger kvm_recalculate_apic_map(). */
		vcpu_ioctl(vcpu, KVM_SET_LAPIC, &lapic);
		pthread_testcancel();
	}

	return NULL;
}

int main(void)
{
	struct kvm_vcpu *vcpus[KVM_MAX_VCPUS];
	struct kvm_vcpu *vcpuN;
	struct kvm_vm *vm;
	pthread_t thread;
	time_t t;
	int i;

	kvm_static_assert(KVM_MAX_VCPUS > MAX_XAPIC_ID);
	kvm_static_assert(ALIAS_HIGH_VCPU_ID > MAX_XAPIC_ID);
	kvm_static_assert((ALIAS_HIGH_VCPU_ID & MAX_XAPIC_ID) == ALIAS_LOW_VCPU_ID);

	test_xapic_alias_lowest_vcpu_id();

	/*
	 * Create the max number of vCPUs supported by selftests so that KVM
	 * has decent amount of work to do when recalculating the map, i.e. to
	 * make the problematic window large enough to hit.
	 */
	vm = vm_create_with_vcpus(KVM_MAX_VCPUS, NULL, vcpus);

	/*
	 * Enable x2APIC on all vCPUs so that KVM doesn't bail from the recalc
	 * due to vCPUs having aliased xAPIC IDs (truncated to 8 bits).
	 */
	for (i = 0; i < KVM_MAX_VCPUS; i++)
		vcpu_set_msr(vcpus[i], MSR_IA32_APICBASE, LAPIC_X2APIC);

	kvm_pthread_create(&thread, NULL, race, vcpus[0]);

	vcpuN = vcpus[KVM_MAX_VCPUS - 1];
	for (t = time(NULL) + TIMEOUT; time(NULL) < t;) {
		vcpu_set_msr(vcpuN, MSR_IA32_APICBASE, LAPIC_X2APIC);
		vcpu_set_msr(vcpuN, MSR_IA32_APICBASE, LAPIC_DISABLED);
	}

	kvm_pthread_cancel_join(thread);

	kvm_vm_free(vm);

	return 0;
}
