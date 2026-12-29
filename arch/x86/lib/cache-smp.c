// SPDX-License-Identifier: GPL-2.0
#include <linux/smp.h>
#include <linux/export.h>
#include <linux/kvm_types.h>

static void __wbinvd(void *dummy)
{
	wbinvd();
}

/*
 * May run from a sched-in notifier, so it must not sleep or reuse the task's
 * IPI wait mask. Does not flush offline CPUs with deferred WBINVD.
 */
void wbinvd_on_cpu(int cpu)
{
	smp_call_function_single(cpu, __wbinvd, NULL, 1);
}
EXPORT_SYMBOL_FOR_KVM(wbinvd_on_cpu);

void wbinvd_on_all_cpus(void)
{
	smp_call_with_mwait_wbinvd(NULL, __wbinvd, NULL);
}
EXPORT_SYMBOL(wbinvd_on_all_cpus);

void wbinvd_on_cpus_mask(struct cpumask *cpus)
{
	smp_call_with_mwait_wbinvd(cpus, __wbinvd, NULL);
}
EXPORT_SYMBOL_FOR_KVM(wbinvd_on_cpus_mask);

static void __wbnoinvd(void *dummy)
{
	wbnoinvd();
}

void wbnoinvd_on_all_cpus(void)
{
	smp_call_with_mwait_wbinvd(NULL, __wbnoinvd, NULL);
}
EXPORT_SYMBOL_FOR_KVM(wbnoinvd_on_all_cpus);

void wbnoinvd_on_cpus_mask(struct cpumask *cpus)
{
	smp_call_with_mwait_wbinvd(cpus, __wbnoinvd, NULL);
}
EXPORT_SYMBOL_FOR_KVM(wbnoinvd_on_cpus_mask);
