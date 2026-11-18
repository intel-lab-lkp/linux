// SPDX-License-Identifier: GPL-2.0-only
/*
 * Measure whether AMO instructions are faster than the equivalent LR/SC
 * sequence. They are not on a CPU that traps them into firmware and
 * emulates them there, such as MIPS P8700, where an AMO costs hundreds of
 * cycles and LR/SC tens. The result goes to userspace through hwprobe,
 * so code that can choose between the two knows which one to use.
 */

#include <linux/cpu.h>
#include <linux/smp.h>
#include <linux/timekeeping.h>
#include <asm/cpufeature.h>
#include <asm/hwprobe.h>
#include <asm/insn-def.h>
#include <asm/timex.h>

/* Time window for each measurement, and atomics per sample within it */
#define AMO_SPEED_NS		8000000
#define AMO_SPEED_ITERS		1024

DEFINE_PER_CPU(long, amo_speed) = RISCV_HWPROBE_AMO_UNKNOWN;

static DEFINE_PER_CPU_ALIGNED(u32, amo_speed_word);
static long amo_speed_param = RISCV_HWPROBE_AMO_UNKNOWN;

static void amo_speed_amo(u32 *word, unsigned long n)
{
	unsigned long tmp;

	asm volatile(
		"1:\n"
		AMOADD_W(%[tmp], %[word], %[one])
		"	addi %[n], %[n], -1\n"
		"	bnez %[n], 1b\n"
		: [tmp] "=&r" (tmp), [n] "+&r" (n), "+m" (*word)
		: [word] "r" (word), [one] "r" (1UL)
		: "memory");
}

static void amo_speed_lrsc(u32 *word, unsigned long n)
{
	unsigned long tmp;

	asm volatile(
		"1:	lr.w %[tmp], (%[word])\n"
		"	addi %[tmp], %[tmp], 1\n"
		"	sc.w %[tmp], %[tmp], (%[word])\n"
		"	bnez %[tmp], 1b\n"
		"	addi %[n], %[n], -1\n"
		"	bnez %[n], 1b\n"
		: [tmp] "=&r" (tmp), [n] "+&r" (n), "+m" (*word)
		: [word] "r" (word)
		: "memory");
}

/*
 * For a fixed amount of time, repeatedly run func and take the best time
 * in cycles as the measurement.
 */
static u64 amo_speed_measure(void (*func)(u32 *word, unsigned long n),
			     u32 *word)
{
	u64 start_cycles, end_cycles, cycles = -1ULL;
	u64 start_ns;

	/* Do a warmup. */
	func(word, AMO_SPEED_ITERS);

	preempt_disable();

	start_ns = ktime_get_mono_fast_ns();
	while (ktime_get_mono_fast_ns() < start_ns + AMO_SPEED_NS) {
		start_cycles = get_cycles64();
		/* Ensure the CSR read can't reorder WRT to the atomics. */
		mb();
		func(word, AMO_SPEED_ITERS);
		/* Ensure the atomics end before the end time is snapped. */
		mb();
		end_cycles = get_cycles64();
		if ((end_cycles - start_cycles) < cycles)
			cycles = end_cycles - start_cycles;
	}

	preempt_enable();

	return cycles;
}

/*
 * Settle the speed of one CPU: unsupported without Zaamo, the command
 * line value if one was given, otherwise measure. Runs on that CPU.
 */
static void check_amo_speed(void *unused)
{
	int cpu = smp_processor_id();
	u32 *word = this_cpu_ptr(&amo_speed_word);
	u64 amo_cycles, lrsc_cycles;
	long speed;
	int ratio;

	if (per_cpu(amo_speed, cpu) != RISCV_HWPROBE_AMO_UNKNOWN)
		return;

	if (!riscv_cpu_has_extension_unlikely(cpu, RISCV_ISA_EXT_ZAAMO)) {
		per_cpu(amo_speed, cpu) = RISCV_HWPROBE_AMO_UNSUPPORTED;
		return;
	}

	if (amo_speed_param != RISCV_HWPROBE_AMO_UNKNOWN) {
		per_cpu(amo_speed, cpu) = amo_speed_param;
		return;
	}

	amo_cycles = amo_speed_measure(amo_speed_amo, word);
	lrsc_cycles = amo_speed_measure(amo_speed_lrsc, word);

	/* Don't divide by zero. */
	if (!amo_cycles || !lrsc_cycles) {
		pr_warn("cpu%d: rdtime lacks granularity needed to measure AMO speed\n",
			cpu);
		return;
	}

	if (amo_cycles <= lrsc_cycles)
		speed = RISCV_HWPROBE_AMO_FAST;
	else
		speed = RISCV_HWPROBE_AMO_SLOW;

	ratio = div64_u64(lrsc_cycles * 100, amo_cycles);
	pr_info("cpu%d: AMO speed is %d.%02dx LR/SC speed (%s)\n",
		cpu, ratio / 100, ratio % 100,
		speed == RISCV_HWPROBE_AMO_FAST ? "fast" : "slow");

	per_cpu(amo_speed, cpu) = speed;

	if (speed == RISCV_HWPROBE_AMO_SLOW && IS_ENABLED(CONFIG_RISCV_ISA_ZAAMO))
		pr_warn_once("AMO is slow but kernel atomics use it, consider disabling RISCV_ISA_ZAAMO\n");
}

static int amo_speed_online_cpu(unsigned int cpu)
{
	check_amo_speed(NULL);
	return 0;
}

static int __init set_amo_speed_param(char *str)
{
	if (!strcmp(str, "slow"))
		amo_speed_param = RISCV_HWPROBE_AMO_SLOW;
	else if (!strcmp(str, "fast"))
		amo_speed_param = RISCV_HWPROBE_AMO_FAST;
	else
		return 0;

	return 1;
}
__setup("amo_speed=", set_amo_speed_param);

static int __init check_amo_speed_all_cpus(void)
{
	if (amo_speed_param != RISCV_HWPROBE_AMO_UNKNOWN)
		pr_info("AMO speed set to '%s' (%lu) by command line\n",
			amo_speed_param == RISCV_HWPROBE_AMO_FAST ? "fast" : "slow",
			amo_speed_param);

	on_each_cpu(check_amo_speed, NULL, 1);

	cpuhp_setup_state_nocalls(CPUHP_AP_ONLINE_DYN, "riscv:amo_speed",
				  amo_speed_online_cpu, NULL);

	/* The vDSO was filled before the probe ran; give it the result. */
	riscv_hwprobe_update_vdso_data();

	return 0;
}

/*
 * Same level as the unaligned access probe: after clocksource_done_booting()
 * so that amo_speed_measure() uses a stable clocksource, but before
 * rootfs_initcall() enables usermode helpers that can reach hwprobe.
 */
fs_initcall_sync(check_amo_speed_all_cpus);
