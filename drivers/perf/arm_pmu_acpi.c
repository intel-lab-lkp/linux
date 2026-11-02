// SPDX-License-Identifier: GPL-2.0-only
/*
 * ACPI probing code for ARM performance counters.
 *
 * Copyright (C) 2017 ARM Ltd.
 */

#include <linux/acpi.h>
#include <linux/cpumask.h>
#include <linux/init.h>
#include <linux/irq.h>
#include <linux/irqdesc.h>
#include <linux/percpu.h>
#include <linux/perf/arm_pmu.h>
#include <linux/platform_device.h>
#include <linux/slab.h>

#include <asm/cpu.h>
#include <asm/cputype.h>

static DEFINE_PER_CPU(struct arm_pmu *, probed_pmus);
static DEFINE_PER_CPU(int, pmu_irqs);

static int arm_pmu_acpi_register_irq(int cpu)
{
	struct acpi_madt_generic_interrupt *gicc;
	int gsi;

	gicc = acpi_cpu_get_madt_gicc(cpu);

	gsi = gicc->performance_interrupt;

	/*
	 * Per the ACPI spec, the MADT cannot describe a PMU that doesn't
	 * have an interrupt. QEMU advertises this by using a GSI of zero,
	 * which is not known to be valid on any hardware despite being
	 * valid per the spec. Take the pragmatic approach and reject a
	 * GSI of zero for now.
	 */
	if (!gsi)
		return 0;

	/*
	 * Helpfully, the MADT GICC doesn't have a polarity flag for the
	 * "performance interrupt". Luckily, on compliant GICs the polarity is
	 * a fixed value in HW (for both SPIs and PPIs) that we cannot change
	 * from SW.
	 *
	 * Here we pass in ACPI_ACTIVE_HIGH to keep the core code happy. This
	 * may not match the real polarity, but that should not matter.
	 *
	 * Other interrupt controllers are not supported with ACPI.
	 *
	 * The spec also indicates that the PMU interrupt can be edge
	 * triggered, which doesn't make any sense (SW needs to clear the
	 * interrupt condition for the level to drop). Ignore the silly flag.
	 */
	return acpi_register_gsi(NULL, gsi, ACPI_LEVEL_SENSITIVE, ACPI_ACTIVE_HIGH);
}

static void arm_pmu_acpi_unregister_irq(int cpu)
{
	struct acpi_madt_generic_interrupt *gicc;
	int gsi;

	gicc = acpi_cpu_get_madt_gicc(cpu);

	gsi = gicc->performance_interrupt;
	if (gsi)
		acpi_unregister_gsi(gsi);
}

struct arm_pmu_acpi_group {
	int hetid;
	u16 gsi;
	bool registered;
	struct cpumask cpus;
};

static int arm_acpi_find_group(struct arm_pmu_acpi_group **groups,
			       int nr_groups, int hetid, u16 gsi)
{
	int i;

	for (i = 0; i < nr_groups; i++) {
		if (groups[i]->hetid == hetid && groups[i]->gsi == gsi)
			return i;
	}

	return -1;
}

static bool arm_acpi_gsi_in_use(struct arm_pmu_acpi_group **groups,
				int nr_groups, int idx)
{
	int i;

	for (i = 0; i < nr_groups; i++) {
		if (i == idx)
			continue;
		if (groups[i]->registered && groups[i]->gsi == groups[idx]->gsi)
			return true;
	}

	return false;
}

static int arm_acpi_register_group(struct arm_pmu_acpi_group *group,
				   const char *name)
{
	struct arm_pmu_acpi_dev_data data = { };
	struct platform_device *pdev;
	struct resource res;
	int irq, ret;

	irq = acpi_register_gsi(NULL, group->gsi, ACPI_LEVEL_SENSITIVE,
				ACPI_ACTIVE_HIGH);
	if (irq < 0)
		return irq;

	pdev = platform_device_alloc(name, PLATFORM_DEVID_AUTO);
	if (!pdev)
		return -ENOMEM;

	res = DEFINE_RES_IRQ(irq);
	data.cpus = group->cpus;

	ret = platform_device_add_resources(pdev, &res, 1);
	if (ret)
		goto err_put;

	ret = platform_device_add_data(pdev, &data, sizeof(data));
	if (ret)
		goto err_put;

	ret = platform_device_add(pdev);
	if (!ret)
		return 0;

err_put:
	platform_device_put(pdev);
	return ret;
}

static int __maybe_unused
arm_acpi_register_pmu_devices(const char *name, u8 len,
			      u16 (*parse_gsi)(struct acpi_madt_generic_interrupt *))
{
	struct arm_pmu_acpi_group **groups;
	int cpu, i, nr_cpus = 0, nr_groups = 0, nr_devices = 0;
	int nr_full = 0, nr_short = 0, last_err = 0, ret;

	/*
	 * The firmware describes the interrupt for every CPU on ACPI 6.3
	 * (SPE) or 6.5 (TRBE) and later, and for none of them on earlier
	 * revisions, where the field does not exist. A mix means the MADT
	 * cannot be trusted, so create no device at all.
	 */
	for_each_possible_cpu(cpu) {
		struct acpi_madt_generic_interrupt *gicc;

		gicc = acpi_cpu_get_madt_gicc(cpu);
		if (gicc->header.length < len) {
			nr_short++;
			continue;
		}

		nr_full++;
		if (parse_gsi(gicc))
			nr_cpus++;
	}

	if (nr_short && nr_full) {
		pr_warn("ACPI: %s: inconsistent GICC entries\n", name);
		return -ENXIO;
	}

	if (!nr_cpus)
		return 0;

	groups = kcalloc(nr_cpus, sizeof(*groups), GFP_KERNEL);
	if (!groups)
		return -ENOMEM;

	for_each_possible_cpu(cpu) {
		struct arm_pmu_acpi_group *group;
		struct acpi_madt_generic_interrupt *gicc;
		int hetid;
		u16 gsi;

		gicc = acpi_cpu_get_madt_gicc(cpu);
		gsi = parse_gsi(gicc);
		if (!gsi)
			continue;

		hetid = find_acpi_cpu_topology_hetero_id(cpu);
		i = arm_acpi_find_group(groups, nr_groups, hetid, gsi);
		if (i < 0) {
			group = kzalloc_obj(*group, GFP_KERNEL);
			if (!group) {
				ret = -ENOMEM;
				goto err_free;
			}

			group->hetid = hetid;
			group->gsi = gsi;
			groups[nr_groups] = group;
			i = nr_groups++;
		}

		cpumask_set_cpu(cpu, &groups[i]->cpus);
	}

	for (i = 0; i < nr_groups; i++) {
		ret = arm_acpi_register_group(groups[i], name);
		if (ret) {
			pr_warn("ACPI: %s: %*pbl: add device failed (%d)\n",
				name, cpumask_pr_args(&groups[i]->cpus), ret);
			last_err = ret;
			continue;
		}

		groups[i]->registered = true;
		nr_devices++;
	}

	/*
	 * acpi_register_gsi() does not reference count the GSI mapping, so
	 * release a shared GSI only once no successfully registered device
	 * uses it any more.
	 */
	for (i = 0; i < nr_groups; i++) {
		if (groups[i]->registered)
			continue;
		if (arm_acpi_gsi_in_use(groups, nr_groups, i))
			continue;
		acpi_unregister_gsi(groups[i]->gsi);
	}

	ret = nr_devices ? 0 : last_err;

err_free:
	for (i = 0; i < nr_groups; i++)
		kfree(groups[i]);
	kfree(groups);

	return ret;
}

#if IS_ENABLED(CONFIG_ARM_SPE_PMU)
static u16 arm_spe_parse_gsi(struct acpi_madt_generic_interrupt *gicc)
{
	return gicc->spe_interrupt;
}

static void arm_spe_acpi_register_device(void)
{
	int ret;

	ret = arm_acpi_register_pmu_devices(ARMV8_SPE_PDEV_NAME,
					    ACPI_MADT_GICC_SPE,
					    arm_spe_parse_gsi);
	if (ret)
		pr_warn("ACPI: SPE: Unable to register device\n");
}
#else
static inline void arm_spe_acpi_register_device(void)
{
}
#endif /* CONFIG_ARM_SPE_PMU */

#if IS_ENABLED(CONFIG_CORESIGHT_TRBE)
static u16 arm_trbe_parse_gsi(struct acpi_madt_generic_interrupt *gicc)
{
	return gicc->trbe_interrupt;
}

static void arm_trbe_acpi_register_device(void)
{
	int ret;

	ret = arm_acpi_register_pmu_devices(ARMV8_TRBE_PDEV_NAME,
					    ACPI_MADT_GICC_TRBE,
					    arm_trbe_parse_gsi);
	if (ret)
		pr_warn("ACPI: TRBE: Unable to register device\n");
}
#else
static inline void arm_trbe_acpi_register_device(void)
{

}
#endif /* CONFIG_CORESIGHT_TRBE */

static int arm_pmu_acpi_parse_irqs(void)
{
	int irq, cpu, irq_cpu, err;

	for_each_possible_cpu(cpu) {
		irq = arm_pmu_acpi_register_irq(cpu);
		if (irq < 0) {
			err = irq;
			pr_warn("Unable to parse ACPI PMU IRQ for CPU%d: %d\n",
				cpu, err);
			goto out_err;
		} else if (irq == 0) {
			pr_warn("No ACPI PMU IRQ for CPU%d\n", cpu);
		}

		/*
		 * Log and request the IRQ so the core arm_pmu code can manage
		 * it. We'll have to sanity-check IRQs later when we associate
		 * them with their PMUs.
		 */
		per_cpu(pmu_irqs, cpu) = irq;
		err = armpmu_request_irq(&probed_pmus, irq, cpu);
		if (err)
			goto out_err;
	}

	return 0;

out_err:
	for_each_possible_cpu(cpu) {
		irq = per_cpu(pmu_irqs, cpu);
		if (!irq)
			continue;

		arm_pmu_acpi_unregister_irq(cpu);

		/*
		 * Blat all copies of the IRQ so that we only unregister the
		 * corresponding GSI once (e.g. when we have PPIs).
		 */
		for_each_possible_cpu(irq_cpu) {
			if (per_cpu(pmu_irqs, irq_cpu) == irq)
				per_cpu(pmu_irqs, irq_cpu) = 0;
		}
	}

	return err;
}

static struct arm_pmu *arm_pmu_acpi_find_pmu(void)
{
	unsigned long cpuid = read_cpuid_id();
	struct arm_pmu *pmu;
	int cpu;

	for_each_possible_cpu(cpu) {
		pmu = per_cpu(probed_pmus, cpu);
		if (!pmu || pmu->acpi_cpuid != cpuid)
			continue;

		return pmu;
	}

	return NULL;
}

/*
 * Check whether the new IRQ is compatible with those already associated with
 * the PMU (e.g. we don't have mismatched PPIs).
 */
static bool pmu_irq_matches(struct arm_pmu *pmu, int irq)
{
	struct pmu_hw_events __percpu *hw_events = pmu->hw_events;
	int cpu;

	if (!irq)
		return true;

	for_each_cpu(cpu, &pmu->supported_cpus) {
		int other_irq = per_cpu(hw_events->irq, cpu);
		if (!other_irq)
			continue;

		if (irq == other_irq)
			continue;
		if (!irq_is_percpu_devid(irq) && !irq_is_percpu_devid(other_irq))
			continue;

		pr_warn("mismatched PPIs detected\n");
		return false;
	}

	return true;
}

static void arm_pmu_acpi_associate_pmu_cpu(struct arm_pmu *pmu,
					   unsigned int cpu)
{
	int irq = per_cpu(pmu_irqs, cpu);

	per_cpu(probed_pmus, cpu) = pmu;

	if (pmu_irq_matches(pmu, irq)) {
		struct pmu_hw_events __percpu *hw_events;
		hw_events = pmu->hw_events;
		per_cpu(hw_events->irq, cpu) = irq;
	}

	cpumask_set_cpu(cpu, &pmu->supported_cpus);
}

/*
 * This must run before the common arm_pmu hotplug logic, so that we can
 * associate a CPU and its interrupt before the common code tries to manage the
 * affinity and so on.
 *
 * Note that hotplug events are serialized, so we cannot race with another CPU
 * coming up. The perf core won't open events while a hotplug event is in
 * progress.
 */
static int arm_pmu_acpi_cpu_starting(unsigned int cpu)
{
	struct arm_pmu *pmu;

	/* If we've already probed this CPU, we have nothing to do */
	if (per_cpu(probed_pmus, cpu))
		return 0;

	pmu = arm_pmu_acpi_find_pmu();
	if (!pmu) {
		pr_warn_ratelimited("Unable to associate CPU%d with a PMU\n",
				    cpu);
		return 0;
	}

	arm_pmu_acpi_associate_pmu_cpu(pmu, cpu);
	return 0;
}

static void arm_pmu_acpi_probe_matching_cpus(struct arm_pmu *pmu,
					     unsigned long cpuid)
{
	int cpu;

	for_each_online_cpu(cpu) {
		unsigned long cpu_cpuid = per_cpu(cpu_data, cpu).reg_midr;

		if (cpu_cpuid == cpuid)
			arm_pmu_acpi_associate_pmu_cpu(pmu, cpu);
	}
}

int arm_pmu_acpi_probe(armpmu_init_fn init_fn)
{
	int pmu_idx = 0;
	unsigned int cpu;
	int ret;

	ret = arm_pmu_acpi_parse_irqs();
	if (ret)
		return ret;

	ret = cpuhp_setup_state_nocalls(CPUHP_AP_PERF_ARM_ACPI_STARTING,
					"perf/arm/pmu_acpi:starting",
					arm_pmu_acpi_cpu_starting, NULL);
	if (ret)
		return ret;

	/*
	 * Initialise and register the set of PMUs which we know about right
	 * now. Ideally we'd do this in arm_pmu_acpi_cpu_starting() so that we
	 * could handle late hotplug, but this may lead to deadlock since we
	 * might try to register a hotplug notifier instance from within a
	 * hotplug notifier.
	 *
	 * There's also the problem of having access to the right init_fn,
	 * without tying this too deeply into the "real" PMU driver.
	 *
	 * For the moment, as with the platform/DT case, we need at least one
	 * of a PMU's CPUs to be online at probe time.
	 */
	for_each_online_cpu(cpu) {
		struct arm_pmu *pmu = per_cpu(probed_pmus, cpu);
		unsigned long cpuid;
		char *base_name;

		/* If we've already probed this CPU, we have nothing to do */
		if (pmu)
			continue;

		pmu = armpmu_alloc();
		if (!pmu) {
			pr_warn("Unable to allocate PMU for CPU%d\n",
				cpu);
			return -ENOMEM;
		}

		cpuid = per_cpu(cpu_data, cpu).reg_midr;
		pmu->acpi_cpuid = cpuid;

		arm_pmu_acpi_probe_matching_cpus(pmu, cpuid);

		ret = init_fn(pmu);
		if (ret == -ENODEV) {
			/* PMU not handled by this driver, or not present */
			continue;
		} else if (ret) {
			pr_warn("Unable to initialise PMU for CPU%d\n", cpu);
			return ret;
		}

		base_name = pmu->name;
		pmu->name = kasprintf(GFP_KERNEL, "%s_%d", base_name, pmu_idx++);
		if (!pmu->name) {
			pr_warn("Unable to allocate PMU name for CPU%d\n", cpu);
			return -ENOMEM;
		}

		ret = armpmu_register(pmu);
		if (ret) {
			pr_warn("Failed to register PMU for CPU%d\n", cpu);
			kfree(pmu->name);
			return ret;
		}
	}

	return ret;
}

static int arm_pmu_acpi_init(void)
{
	if (acpi_disabled)
		return 0;

	arm_spe_acpi_register_device();
	arm_trbe_acpi_register_device();

	return 0;
}
subsys_initcall(arm_pmu_acpi_init)
