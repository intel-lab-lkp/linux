// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026, Google LLC.
 */
#include <linux/perf_event.h>
#include <sched.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <x86intrin.h>

#include "apic.h"
#include "kvm_syscalls.h"
#include "kvm_util.h"
#include "pmu.h"
#include "processor.h"
#include "test_util.h"

#define PMI_VECTOR		0xe2

#define TEST_GP_PMC		0
#define TEST_FIXED_PMC		0

#define HOST_LOOP_ITERS		20000

/*
 * Incremented by guest_pmi_handler() and polled by the main guest loop;
 * READ_ONCE/WRITE_ONCE prevents compiler hoisting across wait loops.
 */
static u32 guest_nr_pmis;
static bool guest_wait_for_host_events;
static bool guest_in_spin;
static bool guest_stop_spin;

/* Each iteration retires 1 instruction and takes >= 1 cycle. */
static __always_inline void run_loop(u64 iters)
{
	__asm__ __volatile__("loop ." : "+c"(iters));
}

static void guest_wait_for_pmi(void)
{
	unsigned int i;

	for (i = 0; i < PMI_WAIT_USEC; i++) {
		if (READ_ONCE(guest_nr_pmis) >= 1)
			break;
		udelay(1);
	}
}

static void guest_pmi_handler(struct ex_regs *regs)
{
	u64 global_ctrl, status;

	global_ctrl = rdmsr(pmu_global_ctrl_msr());
	wrmsr(pmu_global_ctrl_msr(), 0);

	/* Intel auto-masks LVTPC on PMI delivery; AMD leaves it unmasked. */
	GUEST_ASSERT_EQ(!!(x2apic_read_reg(APIC_LVTPC) & APIC_LVT_MASKED),
			pmu_info.lvtpc_masked_on_pmi);

	status = rdmsr(pmu_global_status_msr());
	wrmsr(pmu_global_status_clr_msr(), status);
	GUEST_ASSERT_EQ(status, global_ctrl);

	/* Unmask LVTPC for subsequent PMIs. */
	if (pmu_info.lvtpc_masked_on_pmi)
		x2apic_write_reg(APIC_LVTPC, PMI_VECTOR);

	WRITE_ONCE(guest_nr_pmis, READ_ONCE(guest_nr_pmis) + 1);
	x2apic_write_reg(APIC_EOI, 0);
}

/* Retire instructions across exits to userspace (GUEST_SYNC). */
static void guest_test_exit_counting(u32 pmc)
{
	const u64 count_base = 0x10000ul;
	const unsigned int sync_iters = 8;
	u32 pmc_msr = guest_pmc_msr(pmc);
	unsigned int i;
	u64 delta;

	wrmsr(pmu_global_ctrl_msr(), 0);
	wrmsr(pmc_msr, count_base);
	wrmsr(pmu_global_ctrl_msr(), BIT_ULL(pmc));

	for (i = 0; i < sync_iters; i++)
		GUEST_SYNC(0);

	wrmsr(pmu_global_ctrl_msr(), 0);

	delta = rdmsr(pmc_msr) - count_base;
	__GUEST_ASSERT(delta >= sync_iters && delta < count_base,
		       "Expected delta in [%u, %lu), got %lu",
		       sync_iters, count_base, delta);
}

/*
 * Each hardware PMI triggers a VM-Exit and full mediated-PMU context switch
 * while host events are open.
 */
static void guest_test_pmis(u32 pmc)
{
	const unsigned int nr_pmis = 8;
	const u64 preload = 64;
	const u64 loops = 128;
	u32 pmc_msr = guest_pmc_msr(pmc);
	unsigned int i;

	for (i = 0; i < nr_pmis; i++) {
		WRITE_ONCE(guest_nr_pmis, 0);
		wrmsr(pmu_global_ctrl_msr(), 0);
		wrmsr(pmu_global_status_clr_msr(), rdmsr(pmu_global_status_msr()));
		wrmsr(pmc_msr, -preload & pmu_counter_mask(pmc));

		wrmsr(pmu_global_ctrl_msr(), BIT_ULL(pmc));
		run_loop(loops);

		guest_wait_for_pmi();
		wrmsr(pmu_global_ctrl_msr(), 0);

		GUEST_ASSERT_EQ(READ_ONCE(guest_nr_pmis), 1);
		GUEST_ASSERT_EQ(rdmsr(pmu_global_status_msr()), 0);
	}
}

static void guest_test_counter(u32 pmc)
{
	guest_test_exit_counting(pmc);
	guest_test_pmis(pmc);
}

static void guest_spin_until_stopped(u32 pmc)
{
	u32 pmc_msr = guest_pmc_msr(pmc);
	u64 iters = 0, insns;

	wrmsr(pmc_msr, 0);
	wrmsr(pmu_global_ctrl_msr(), BIT_ULL(pmc));
	WRITE_ONCE(guest_in_spin, true);
	while (!READ_ONCE(guest_stop_spin))
		iters++;
	wrmsr(pmu_global_ctrl_msr(), 0);

	insns = rdmsr(pmc_msr);
	__GUEST_ASSERT(insns >= iters,
		       "Expected >= %lu instructions during spin, got %lu",
		       iters, insns);
}

static void guest_code(void)
{
	wrmsr(pmu_global_ctrl_msr(), 0);
	wrmsr(pmu_global_status_clr_msr(), rdmsr(pmu_global_status_msr()));

	wrmsr(guest_eventsel_msr(TEST_GP_PMC),
	      ARCH_PERFMON_EVENTSEL_ENABLE | ARCH_PERFMON_EVENTSEL_OS |
	      ARCH_PERFMON_EVENTSEL_INT | pmu_info.INSTRUCTIONS_RETIRED);
	if (this_pmu_has(X86_PMU_FEATURE_INSNS_RETIRED_FIXED))
		wrmsr(MSR_CORE_PERF_FIXED_CTR_CTRL,
		      FIXED_PMC_CTRL(TEST_FIXED_PMC,
				     FIXED_PMC_KERNEL | FIXED_PMC_ENABLE_PMI));

	x2apic_enable();
	x2apic_write_reg(APIC_LVTPC, PMI_VECTOR);
	sti();

	if (READ_ONCE(guest_wait_for_host_events))
		guest_spin_until_stopped(TEST_GP_PMC);

	guest_test_counter(TEST_GP_PMC);
	if (this_pmu_has(X86_PMU_FEATURE_INSNS_RETIRED_FIXED))
		guest_test_counter(PMU_FIXED_PMC(TEST_FIXED_PMC));

	GUEST_DONE();
}

static int __open_host_event(u64 config, pid_t pid, int cpu,
			     bool exclude_kernel)
{
	struct perf_event_attr attr = {
		.type = PERF_TYPE_HARDWARE,
		.size = sizeof(attr),
		.config = config,
		.exclude_guest = 1,
		.exclude_kernel = exclude_kernel ? 1 : 0,
	};

	return kvm_perf_event_open(&attr, pid, cpu, -1, 0);
}

static int open_host_task_event(u64 config, pid_t pid)
{
	return __open_host_event(config, pid, -1, true);
}

static int open_host_cpu_event(u64 config, int cpu)
{
	return __open_host_event(config, -1, cpu, false);
}

static u64 read_count(int fd)
{
	u64 count = 0;

	kvm_read(fd, &count, sizeof(count));
	return count;
}

static void host_verify_counts(int task_fd, int cpu_fd)
{
	u64 insns_before, insns_after, insns_delta;
	u64 cycles_before, cycles_after, cycles_delta;

	insns_before = read_count(task_fd);
	cycles_before = read_count(cpu_fd);
	run_loop(HOST_LOOP_ITERS);
	insns_after = read_count(task_fd);
	cycles_after = read_count(cpu_fd);

	/*
	 * Userspace-only per-task instructions counts only run_loop() plus the
	 * read() wrappers, so [HOST_LOOP_ITERS, 2 * HOST_LOOP_ITERS) catches
	 * both undercounting and counter clobbering.
	 */
	insns_delta = insns_after - insns_before;
	TEST_ASSERT(insns_after >= insns_before &&
		    insns_delta >= HOST_LOOP_ITERS &&
		    insns_delta < 2 * HOST_LOOP_ITERS,
		    "Host task instructions delta %lu out of [%u, %u) (before %lu, after %lu)",
		    insns_delta, HOST_LOOP_ITERS, 2 * HOST_LOOP_ITERS,
		    insns_before, insns_after);

	cycles_delta = cycles_after - cycles_before;
	TEST_ASSERT(cycles_after >= cycles_before &&
		    cycles_delta >= HOST_LOOP_ITERS,
		    "Host CPU cycles delta %lu < %u (before %lu, after %lu)",
		    cycles_delta, HOST_LOOP_ITERS, cycles_before, cycles_after);
}

/*
 * Verify that host NMI sampling still fires on @cpu after the guest used its
 * LVTPC, i.e. that restoring the host PMU restored the host's LVTPC.
 */
static void host_verify_sampling(int cpu)
{
	const u64 sample_period = 100000;
	const u64 iters = 500000;
	struct perf_event_attr attr = {
		.type = PERF_TYPE_HARDWARE,
		.size = sizeof(attr),
		.config = PERF_COUNT_HW_CPU_CYCLES,
		.sample_period = sample_period,
		.sample_type = PERF_SAMPLE_IP,
		.disabled = 1,
		.exclude_kernel = 1,
		.exclude_guest = 1,
	};
	int fd = kvm_perf_event_open(&attr, -1, cpu, -1, 0);
	struct perf_event_mmap_page *pc;

	/*
	 * Start disabled and exclude kernel execution so samples only fire
	 * during run_loop(), after the ring buffer is mapped.  Otherwise NMIs
	 * firing during kvm_mmap() are missed and can throttle the event before
	 * any samples reach the ring buffer.
	 */
	pc = kvm_mmap(2 * PAGE_SIZE, PROT_READ, MAP_SHARED, fd);
	TEST_ASSERT_EQ(ioctl(fd, PERF_EVENT_IOC_ENABLE, 0), 0);
	run_loop(iters);

	/*
	 * Each hardware PMI NMI writes a sample record and advances data_head,
	 * proving the host's LVTPC was restored after the guest used PMIs.
	 */
	TEST_ASSERT(READ_ONCE(pc->data_head) > 0,
		    "Host sampling event recorded no samples after VM-Exit");

	kvm_munmap(pc, 2 * PAGE_SIZE);
	kvm_close(fd);
}

/* Run @vcpu until an exit to userspace on UCALL_SYNC or UCALL_DONE. */
static unsigned long run_vcpu(struct kvm_vcpu *vcpu)
{
	struct ucall uc;

	vcpu_run(vcpu);
	TEST_ASSERT_KVM_EXIT_REASON(vcpu, KVM_EXIT_IO);

	switch (get_ucall(vcpu, &uc)) {
	case UCALL_SYNC:
	case UCALL_DONE:
		return uc.cmd;
	case UCALL_ABORT:
		REPORT_GUEST_ASSERT(uc);
		break;
	default:
		TEST_FAIL("Unexpected ucall: %lu", uc.cmd);
	}
	return 0;
}

struct host_events {
	struct kvm_vm *vm;
	int vcpu_cpu;
	pid_t vcpu_tid;
	int task_fd;
	int cpu_fd;
	pthread_t thr;
};

static void __open_host_events(struct host_events *ev)
{
	ev->cpu_fd = open_host_cpu_event(PERF_COUNT_HW_CPU_CYCLES,
					 ev->vcpu_cpu);
	ev->task_fd = open_host_task_event(PERF_COUNT_HW_INSTRUCTIONS,
					   ev->vcpu_tid);
}

static void *open_host_events_thread(void *arg)
{
	struct host_events *ev = arg;

	while (!SYNC_FROM_GUEST_AND_READ(ev->vm, guest_in_spin))
		cpu_relax();

	__open_host_events(ev);
	write_guest_global(ev->vm, guest_stop_spin, true);
	return NULL;
}

static void open_host_events(struct host_events *ev, struct kvm_vm *vm,
			     int vcpu_cpu, int setup_cpu)
{
	*ev = (struct host_events){
		.vm = vm,
		.vcpu_cpu = vcpu_cpu,
		.vcpu_tid = kvm_gettid(),
	};

	if (setup_cpu < 0) {
		__open_host_events(ev);
	} else {
		/*
		 * Pin to setup_cpu before spawning the helper so it inherits
		 * setup_cpu rather than vcpu_cpu (where it could preempt the
		 * vCPU before migrating).
		 */
		pin_self_to_cpu(setup_cpu);
		write_guest_global(vm, guest_wait_for_host_events, true);
		kvm_pthread_create(&ev->thr, NULL, open_host_events_thread, ev);
	}
	pin_self_to_cpu(vcpu_cpu);
}

static void wait_host_events(struct host_events *ev)
{
	if (ev->thr) {
		kvm_pthread_join(ev->thr, NULL);
		ev->thr = 0;
	}
}

static void __test_host_events(int vcpu_cpu, int setup_cpu)
{
	struct host_events ev;
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	cpu_set_t orig_mask;
	unsigned long cmd;

	kvm_sched_getaffinity(0, sizeof(orig_mask), &orig_mask);
	vm = vm_create_with_one_vcpu(&vcpu, guest_code);
	vm_install_exception_handler(vm, PMI_VECTOR, guest_pmi_handler);

	open_host_events(&ev, vm, vcpu_cpu, setup_cpu);

	do {
		cmd = run_vcpu(vcpu);
		wait_host_events(&ev);
		host_verify_counts(ev.task_fd, ev.cpu_fd);
		host_verify_sampling(vcpu_cpu);
	} while (cmd != UCALL_DONE);

	kvm_vm_free(vm);
	kvm_close(ev.task_fd);
	kvm_close(ev.cpu_fd);
	kvm_sched_setaffinity(0, sizeof(orig_mask), &orig_mask);
}

static void test_host_events(void)
{
	__test_host_events(sched_getcpu(), -1);
}

static void test_host_events_async(void)
{
	int cpus[2];

	if (kvm_pick_random_cpus(cpus, 2) < 2) {
		pr_info("Skipping %s: < 2 online CPUs\n", __func__);
		return;
	}

	__test_host_events(cpus[0], cpus[1]);
}

/*
 * Bit 31 is clear so legacy 32-bit PERFCTR writes do not sign-extend when
 * poisoning guest counters.
 */
#define PMC_POISON_VAL		0x12345678ul

static void guest_poison_pmcs_code(void)
{
	u8 nr_fixed_counters = this_cpu_property(X86_PROPERTY_PMU_NR_FIXED_COUNTERS);
	u8 nr_gp_counters = this_pmu_nr_gp_counters();
	u8 i;

	/*
	 * KVM must zero non-zero guest counters when putting the guest PMU,
	 * even if they're disabled.
	 */
	wrmsr(pmu_global_ctrl_msr(), 0);
	for (i = 0; i < nr_gp_counters; i++)
		wrmsr(guest_pmc_msr(i), PMC_POISON_VAL);
	for (i = 0; i < nr_fixed_counters; i++)
		wrmsr(guest_pmc_msr(PMU_FIXED_PMC(i)), PMC_POISON_VAL);

	GUEST_DONE();
}

/*
 * Verify that guest PMC values are scrubbed after VM-Exit so host userspace
 * cannot read them via RDPMC.  Assumes no other host-wide perf user is active
 * on this CPU.
 */
static void test_guest_pmc_scrub_on_exit(void)
{
	u8 nr_fixed_counters = kvm_cpu_property(X86_PROPERTY_PMU_NR_FIXED_COUNTERS);
	u8 nr_gp_counters = kvm_pmu_nr_gp_counters();
	struct perf_event_attr attr = {
		.type = PERF_TYPE_HARDWARE,
		.size = sizeof(attr),
		.config = PERF_COUNT_HW_CPU_CYCLES,
		.disabled = 1,
		.exclude_guest = 1,
		.exclude_kernel = 1,
	};
	struct perf_event_mmap_page *pc;
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	cpu_set_t orig_mask;
	int task_fd;
	u8 i;

	kvm_sched_getaffinity(0, sizeof(orig_mask), &orig_mask);
	pin_self_to_cpu(sched_getcpu());

	/*
	 * Open disabled so mmap() enables userspace RDPMC without scheduling a
	 * host counter, leaving every hardware PMC expected to read back zero.
	 */
	task_fd = kvm_perf_event_open(&attr, 0, -1, -1, 0);
	pc = kvm_mmap(PAGE_SIZE, PROT_READ, MAP_SHARED, task_fd);
	if (!pc->cap_user_rdpmc) {
		pr_info("Skipping %s: user RDPMC not supported\n", __func__);
		goto out;
	}

	vm = vm_create_with_one_vcpu(&vcpu, guest_poison_pmcs_code);
	TEST_ASSERT_EQ(run_vcpu(vcpu), UCALL_DONE);

	for (i = 0; i < nr_gp_counters; i++)
		TEST_ASSERT_EQ(_rdpmc(i), 0);
	for (i = 0; i < nr_fixed_counters; i++)
		TEST_ASSERT_EQ(_rdpmc(INTEL_RDPMC_FIXED | i), 0);

	kvm_vm_free(vm);
out:
	kvm_munmap(pc, PAGE_SIZE);
	kvm_close(task_fd);
	kvm_sched_setaffinity(0, sizeof(orig_mask), &orig_mask);
}

int main(int argc, char *argv[])
{
	TEST_REQUIRE(kvm_is_pmu_enabled());
	TEST_REQUIRE(kvm_is_mediated_pmu_enabled());
	TEST_REQUIRE(kvm_pmu_has_global_ctrl());
	TEST_REQUIRE(kvm_pmu_nr_gp_counters() >= 3);
	TEST_REQUIRE(kvm_pmu_has_insns_retired());
	TEST_REQUIRE(host_can_open_perf_event(sched_getcpu()));

	test_host_events();
	test_host_events_async();
	test_guest_pmc_scrub_on_exit();

	return 0;
}
