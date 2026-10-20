// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026, Google LLC.
 *
 * Verify that changes to userspace MSR filters take effect for MSRs that KVM
 * has already passed through to the guest, i.e. that KVM refreshes its MSR
 * bitmaps on filter changes even if its desired interception hasn't changed.
 *
 * Intel PT MSRs aren't covered, as KVM passes them through only while the
 * guest is tracing (RTIT_CTL.TraceEn=1), which requires valid output setup.
 */
#include "kvm_util.h"
#include "processor.h"

#define ACC_R	KVM_MSR_FILTER_READ
#define ACC_W	KVM_MSR_FILTER_WRITE
#define ACC_RW	(ACC_R | ACC_W)

struct test_msr {
	u32 index;
	const char *name;
	/* Accesses to perform; never write MSRs where doing so is unsafe. */
	u8 access;
	/* Value to write for write-only MSRs. */
	u64 write_val;
};

/* Stringify in the outer macros, before the MSR name is macro-expanded. */
#define __MSR(msr, str, acc, val)					\
	{ .index = msr, .name = str, .access = acc, .write_val = val }
#define MSR_R(msr)		__MSR(msr, #msr, ACC_R, 0)
#define MSR_W(msr, val)		__MSR(msr, #msr, ACC_W, val)
#define MSR_RW(msr)		__MSR(msr, #msr, ACC_RW, 0)

/*
 * MSRs that KVM may pass through to the guest on Intel and/or AMD.  MSRs that
 * don't exist on the host, or that KVM doesn't support for the guest, are
 * still useful: denied accesses must exit to userspace regardless of whether
 * KVM would have emulated or rejected them.
 */
static const struct test_msr msrs[] = {
	MSR_R(MSR_IA32_TSC),
	MSR_RW(MSR_IA32_SPEC_CTRL),
	MSR_W(MSR_IA32_PRED_CMD, PRED_CMD_IBPB),
	MSR_W(MSR_IA32_FLUSH_CMD, L1D_FLUSH),
	MSR_RW(MSR_IA32_SYSENTER_CS),
	MSR_RW(MSR_IA32_SYSENTER_ESP),
	MSR_RW(MSR_IA32_SYSENTER_EIP),
	MSR_R(MSR_IA32_APERF),
	MSR_R(MSR_IA32_MPERF),
	MSR_R(MSR_CORE_C1_RES),
	MSR_R(MSR_CORE_C3_RESIDENCY),
	MSR_R(MSR_CORE_C6_RESIDENCY),
	MSR_R(MSR_CORE_C7_RESIDENCY),
	MSR_RW(MSR_IA32_XFD),
	MSR_RW(MSR_IA32_XFD_ERR),

	/* LBRs: AMD LBR virtualization, and Intel's legacy LBR stack. */
	MSR_RW(MSR_IA32_DEBUGCTLMSR),
	MSR_RW(MSR_IA32_LASTBRANCHFROMIP),
	MSR_RW(MSR_IA32_LASTBRANCHTOIP),
	MSR_RW(MSR_IA32_LASTINTFROMIP),
	MSR_RW(MSR_IA32_LASTINTTOIP),
	MSR_RW(MSR_LBR_SELECT),
	MSR_RW(MSR_LBR_TOS),
	MSR_RW(MSR_LBR_CORE_FROM),
	MSR_RW(MSR_LBR_CORE_TO),
	MSR_RW(MSR_LBR_NHM_FROM),
	MSR_RW(MSR_LBR_NHM_TO),
	MSR_RW(MSR_LBR_INFO_0),

	/* CET. */
	MSR_RW(MSR_IA32_U_CET),
	MSR_RW(MSR_IA32_S_CET),
	MSR_RW(MSR_IA32_PL0_SSP),
	MSR_RW(MSR_IA32_PL1_SSP),
	MSR_RW(MSR_IA32_PL2_SSP),
	MSR_RW(MSR_IA32_PL3_SSP),

	/* Mediated PMU, Intel. */
	MSR_RW(MSR_IA32_PERFCTR0),
	MSR_RW(MSR_IA32_PMC0),
	MSR_RW(MSR_CORE_PERF_FIXED_CTR0),
	MSR_R(MSR_CORE_PERF_GLOBAL_STATUS),
	MSR_RW(MSR_CORE_PERF_GLOBAL_CTRL),
	MSR_W(MSR_CORE_PERF_GLOBAL_OVF_CTRL, 0),

	/* Mediated PMU, AMD. */
	MSR_RW(MSR_K7_PERFCTR0),
	MSR_RW(MSR_F15H_PERF_CTR),
	MSR_R(MSR_AMD64_PERF_CNTR_GLOBAL_STATUS),
	MSR_RW(MSR_AMD64_PERF_CNTR_GLOBAL_CTL),
	MSR_W(MSR_AMD64_PERF_CNTR_GLOBAL_STATUS_CLR, 0),
	MSR_W(MSR_AMD64_PERF_CNTR_GLOBAL_STATUS_SET, 0),

	MSR_RW(MSR_STAR),
	MSR_RW(MSR_LSTAR),
	MSR_RW(MSR_CSTAR),
	MSR_RW(MSR_SYSCALL_MASK),
	MSR_RW(MSR_FS_BASE),
	MSR_RW(MSR_GS_BASE),
	MSR_RW(MSR_KERNEL_GS_BASE),
};

#define NR_MSRS ARRAY_SIZE(msrs)

/*
 * Accesses denied by the filter in each phase.  The sequence covers every
 * possible transition between the four filter states (allow all, deny reads,
 * deny writes, deny both), to catch KVM failing to propagate filter changes
 * from any prior state.
 */
static const u8 phases[] = {
	0, ACC_RW, 0, ACC_R, 0, ACC_W, ACC_R, ACC_RW, ACC_W, ACC_RW, ACC_R,
	ACC_W, 0,
};

/* MSR filter ranges, which must cover every MSR in msrs[]. */
static const u32 filter_bases[] = { 0x00000000, 0xc0000000, 0xc0010000 };
#define FILTER_NR_MSRS	(KVM_MSR_FILTER_MAX_BITMAP_SIZE * BITS_PER_BYTE)

/* All zeroes, i.e. deny everything in the range. */
static u8 deny_bitmap[KVM_MSR_FILTER_MAX_BITMAP_SIZE];

/* Guest-only: the last value read from each MSR with no filter in place. */
static u64 guest_vals[NR_MSRS];
static bool guest_val_valid[NR_MSRS];

/* Host-only: userspace exits observed during the current phase. */
static int nr_read_exits[NR_MSRS];
static int nr_write_exits[NR_MSRS];

/*
 * Get KVM to pass through as many MSRs as possible.  Failures are expected
 * and ignored, e.g. if the relevant feature isn't supported.
 */
static void guest_prime_passthrough(void)
{
	static const u64 spec_ctrl_vals[] = {
		SPEC_CTRL_IBRS, SPEC_CTRL_STIBP, SPEC_CTRL_SSBD,
	};
	int i;

	/*
	 * Enabling LBRs activates LBR virtualization on AMD, and creates a
	 * guest LBR perf event (and thus passes through the LBR stack) on
	 * Intel.
	 */
	wrmsr_safe(MSR_IA32_DEBUGCTLMSR, DEBUGCTLMSR_LBR);

	/* KVM passes through SPEC_CTRL once the guest sets a non-zero value. */
	for (i = 0; i < ARRAY_SIZE(spec_ctrl_vals); i++) {
		if (!wrmsr_safe(MSR_IA32_SPEC_CTRL, spec_ctrl_vals[i]))
			break;
	}

	/* VMX passes through XFD once the guest sets a non-zero value. */
	wrmsr_safe(MSR_IA32_XFD, XFEATURE_MASK_XTILE_DATA);
}

static void guest_access_msrs(u8 deny)
{
	u64 val;
	int i;

	for (i = 0; i < NR_MSRS; i++) {
		const struct test_msr *msr = &msrs[i];

		/*
		 * Denied reads are handled by userspace, so only record the
		 * value if the read is allowed (and doesn't #GP).
		 */
		if (msr->access & ACC_R) {
			if (!rdmsr_safe(msr->index, &val) && !(deny & ACC_R)) {
				guest_vals[i] = val;
				guest_val_valid[i] = true;
			}
		}

		if (!(msr->access & ACC_W))
			continue;

		if (!(msr->access & ACC_R))
			val = msr->write_val;
		else if (guest_val_valid[i])
			val = guest_vals[i];
		else if (deny & ACC_W)
			val = 0;
		else
			continue;

		/*
		 * Writes that are allowed only ever write the MSR's current
		 * (or a benign) value.  Denied writes are dropped by userspace.
		 */
		wrmsr_safe(msr->index, val);
	}
}

static void guest_code(void)
{
	int i;

	guest_prime_passthrough();

	for (i = 0; i < ARRAY_SIZE(phases); i++) {
		guest_access_msrs(phases[i]);
		GUEST_SYNC(i);
	}

	GUEST_DONE();
}

static void set_msr_filter(struct kvm_vm *vm, u8 deny)
{
	struct kvm_msr_filter filter = {
		.flags = KVM_MSR_FILTER_DEFAULT_ALLOW,
	};
	int i;

	/* No ranges, i.e. disable filtering, if nothing is denied. */
	if (deny) {
		for (i = 0; i < ARRAY_SIZE(filter_bases); i++) {
			filter.ranges[i].flags = deny;
			filter.ranges[i].base = filter_bases[i];
			filter.ranges[i].nmsrs = FILTER_NR_MSRS;
			filter.ranges[i].bitmap = deny_bitmap;
		}
	}

	vm_ioctl(vm, KVM_X86_SET_MSR_FILTER, &filter);
}

static int find_msr(u32 index)
{
	int i;

	for (i = 0; i < NR_MSRS; i++) {
		if (msrs[i].index == index)
			return i;
	}

	TEST_FAIL("Unexpected userspace exit for MSR 0x%x", index);
	return -1;
}

static void handle_msr_exit(struct kvm_vcpu *vcpu)
{
	struct kvm_run *run = vcpu->run;
	int i = find_msr(run->msr.index);

	TEST_ASSERT(run->msr.reason == KVM_MSR_EXIT_REASON_FILTER,
		    "Wanted KVM_MSR_EXIT_REASON_FILTER for %s, got reason %u",
		    msrs[i].name, run->msr.reason);

	if (run->exit_reason == KVM_EXIT_X86_RDMSR) {
		nr_read_exits[i]++;
		run->msr.data = 0;
	} else {
		nr_write_exits[i]++;
	}
	run->msr.error = 0;
}

static int check_exits(const char *type, const char *name, int nr_exits,
		       bool denied, int phase)
{
	int expected = denied;

	if (nr_exits == expected)
		return 0;

	pr_info("Phase %d: %s %s: wanted %d userspace exit(s), got %d\n",
		phase, name, type, expected, nr_exits);
	return 1;
}

static void verify_phase(int phase)
{
	u8 deny = phases[phase];
	int i, nr_failures = 0;

	for (i = 0; i < NR_MSRS; i++) {
		nr_failures += check_exits("RDMSR", msrs[i].name,
					   nr_read_exits[i],
					   msrs[i].access & deny & ACC_R, phase);
		nr_failures += check_exits("WRMSR", msrs[i].name,
					   nr_write_exits[i],
					   msrs[i].access & deny & ACC_W, phase);
	}

	TEST_ASSERT(!nr_failures,
		    "Phase %d (deny =%s%s): %d MSR filter failure(s), see above",
		    phase, deny & ACC_R ? " RDMSR" : "",
		    deny & ACC_W ? " WRMSR" : "", nr_failures);
}

static void run_phase(struct kvm_vcpu *vcpu, int phase)
{
	struct ucall uc;

	memset(nr_read_exits, 0, sizeof(nr_read_exits));
	memset(nr_write_exits, 0, sizeof(nr_write_exits));

	set_msr_filter(vcpu->vm, phases[phase]);

	for (;;) {
		vcpu_run(vcpu);

		if (vcpu->run->exit_reason == KVM_EXIT_X86_RDMSR ||
		    vcpu->run->exit_reason == KVM_EXIT_X86_WRMSR) {
			handle_msr_exit(vcpu);
			continue;
		}

		TEST_ASSERT_KVM_EXIT_REASON(vcpu, KVM_EXIT_IO);

		switch (get_ucall(vcpu, &uc)) {
		case UCALL_SYNC:
			TEST_ASSERT_EQ(uc.args[1], phase);
			verify_phase(phase);
			return;
		case UCALL_ABORT:
			REPORT_GUEST_ASSERT(uc);
		default:
			TEST_FAIL("Unexpected ucall %lu", uc.cmd);
		}
	}
}

int main(int argc, char *argv[])
{
	u64 disable_exits;
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	struct ucall uc;
	int i, j;

	TEST_REQUIRE(kvm_has_cap(KVM_CAP_X86_USER_SPACE_MSR));
	TEST_REQUIRE(kvm_has_cap(KVM_CAP_X86_MSR_FILTER));

	for (i = 0; i < NR_MSRS; i++) {
		for (j = 0; j < i; j++)
			TEST_ASSERT(msrs[i].index != msrs[j].index,
				    "%s (0x%x) is listed more than once",
				    msrs[i].name, msrs[i].index);

		for (j = 0; j < ARRAY_SIZE(filter_bases); j++) {
			if (msrs[i].index - filter_bases[j] < FILTER_NR_MSRS)
				break;
		}
		TEST_ASSERT(j < ARRAY_SIZE(filter_bases),
			    "%s (0x%x) isn't covered by the MSR filter",
			    msrs[i].name, msrs[i].index);
	}

	/*
	 * Request permission to expose AMX to the guest, if possible, so that
	 * the guest can set XFD.  Ignore failure, as KVM omits AMX (and thus
	 * support for non-zero XFD values) from the supported CPUID if
	 * permission isn't granted, and priming XFD is done on a best effort
	 * basis.
	 */
	vm_xsave_request_permission(XFEATURE_MASK_XTILE_DATA);

	vm = vm_create(1);

	/*
	 * Pass through APERF/MPERF and the C-state residency MSRs if allowed.
	 * This must be done before creating vCPUs.
	 */
	disable_exits = vm_check_cap(vm, KVM_CAP_X86_DISABLE_EXITS) &
			(KVM_X86_DISABLE_EXITS_APERFMPERF |
			 KVM_X86_DISABLE_EXITS_CSTATE);
	if (disable_exits)
		vm_enable_cap(vm, KVM_CAP_X86_DISABLE_EXITS, disable_exits);

	/* Userspace exits must be enabled before installing any filters. */
	vm_enable_cap(vm, KVM_CAP_X86_USER_SPACE_MSR, KVM_MSR_EXIT_REASON_FILTER);

	vcpu = vm_vcpu_add(vm, 0, guest_code);

	for (i = 0; i < ARRAY_SIZE(phases); i++)
		run_phase(vcpu, i);

	vcpu_run(vcpu);
	TEST_ASSERT_KVM_EXIT_REASON(vcpu, KVM_EXIT_IO);
	TEST_ASSERT_EQ(get_ucall(vcpu, &uc), UCALL_DONE);

	kvm_vm_free(vm);
	return 0;
}
