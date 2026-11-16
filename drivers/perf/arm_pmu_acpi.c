// SPDX-License-Identifier: GPL-2.0-only
/*
 * ACPI probing code for ARM performance counters.
 *
 * Copyright (C) 2017 ARM Ltd.
 */

#include <linux/acpi.h>
#include <linux/cpumask.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/irq.h>
#include <linux/irqdesc.h>
#include <linux/percpu.h>
#include <linux/perf/arm_pmu.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/slab.h>
#include <linux/string.h>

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

struct arm_pmu_acpi_device_info {
	const char *name;
	u8 len;
	u32 (*parse_gsi)(struct acpi_madt_generic_interrupt *gicc);
};

struct arm_pmu_acpi_irq_map {
	u32 gsi;
	int cpu;
	int irq;	/* Nonzero only for mappings created by this group */
};

struct arm_pmu_acpi_group {
	struct cpumask cpus;
	int nr_irqs;
	struct arm_pmu_acpi_irq_map irq_maps[];
};

static struct arm_pmu_acpi_group *
arm_acpi_alloc_pmu_group(struct arm_pmu_acpi_group **groups, int *nr_groups,
			 int cpu)
{
	struct arm_pmu_acpi_group *group;
	unsigned long midr;
	int i;

	midr = per_cpu(cpu_data, cpu).reg_midr;

	for (i = 0; i < *nr_groups; i++) {
		int other;

		group = groups[i];
		other = cpumask_first(&group->cpus);
		if (midr != per_cpu(cpu_data, other).reg_midr)
			continue;

		return group;
	}

	group = kzalloc_flex(*group, irq_maps, nr_cpu_ids, GFP_KERNEL);
	if (!group)
		return ERR_PTR(-ENOMEM);
	groups[(*nr_groups)++] = group;

	return group;
}

static void arm_acpi_free_pmu_groups(struct arm_pmu_acpi_group **groups,
				     int nr_groups)
{
	int i;

	for (i = 0; i < nr_groups; i++)
		kfree(groups[i]);

	kfree(groups);
}

static struct arm_pmu_acpi_group **
arm_acpi_alloc_pmu_groups(const struct arm_pmu_acpi_device_info *info,
			 int *nr_groups_out)
{
	struct arm_pmu_acpi_group **groups;
	int cpu, nr_groups = 0;

	*nr_groups_out = 0;

	groups = kcalloc(num_possible_cpus(), sizeof(*groups), GFP_KERNEL);
	if (!groups)
		return NULL;

	for_each_possible_cpu(cpu) {
		struct acpi_madt_generic_interrupt *gicc;
		struct arm_pmu_acpi_group *group;
		u32 gsi;

		/* CPUs that have never booted have no saved MIDR */
		if (!per_cpu(cpu_data, cpu).reg_midr)
			continue;

		gicc = acpi_cpu_get_madt_gicc(cpu);
		if (gicc->header.length < info->len) {
			pr_warn("ACPI: %s: miss GICC entries\n", info->name);
			goto out_free;
		}
		gsi = info->parse_gsi(gicc);
		/* CPU PMUs can count without an overflow interrupt */
		if (!gsi && strcmp(info->name, ARMV8_PMU_PDEV_NAME))
			continue;

		group = arm_acpi_alloc_pmu_group(groups, &nr_groups, cpu);
		if (IS_ERR(group))
			goto out_free;

		if (gsi) {
			struct arm_pmu_acpi_irq_map *map =
				&group->irq_maps[group->nr_irqs++];

			map->gsi = gsi;
			map->cpu = cpu;
		}
		cpumask_set_cpu(cpu, &group->cpus);
	}

	*nr_groups_out = nr_groups;
	return groups;

out_free:
	arm_acpi_free_pmu_groups(groups, nr_groups);
	return NULL;
}

static void arm_acpi_unregister_irq_resource(struct arm_pmu_acpi_group *group)
{
	int i;

	/* Leave mappings reused from another group or device intact */
	for (i = 0; i < group->nr_irqs; i++) {
		struct arm_pmu_acpi_irq_map *map = &group->irq_maps[i];

		if (!map->irq)
			continue;

		acpi_unregister_gsi(map->gsi);
		map->irq = 0;
	}
}

static bool arm_acpi_pmu_irq_matches(unsigned int irq, unsigned int other_irq)
{
	return irq == other_irq ||
		(!irq_is_percpu_devid(irq) && !irq_is_percpu_devid(other_irq));
}

static int arm_acpi_map_gsi_irq(u32 gsi, int *irq)
{
	unsigned int existing_irq;

	if (!acpi_gsi_to_irq(gsi, &existing_irq)) {
		*irq = existing_irq;
		return 0;
	}

	/* PMU overflow is level-sensitive; ignore the MADT edge flag */
	*irq = acpi_register_gsi(NULL, gsi, ACPI_LEVEL_SENSITIVE, ACPI_ACTIVE_HIGH);
	return *irq;
}

static int arm_acpi_register_irq_resource(struct platform_device *pdev,
					  struct arm_pmu_acpi_group *group)
{
	struct resource *res;
	int i, j, nr_irqs = group->nr_irqs, ret;

	if (!nr_irqs)
		return 0;

	res = kcalloc(nr_irqs, sizeof(*res), GFP_KERNEL);
	if (!res)
		return -ENOMEM;

	group->nr_irqs = 0;
	for (i = 0; i < nr_irqs; i++) {
		struct arm_pmu_acpi_irq_map map = group->irq_maps[i];
		int irq;

		/* Shared GSIs need one resource */
		for (j = 0; j < group->nr_irqs; j++) {
			if (group->irq_maps[j].gsi == map.gsi)
				break;
		}
		if (j < group->nr_irqs)
			continue;

		/*
		 * On success, irq contains the mapped IRQ, whether new or
		 * existing. The return value is positive for a new mapping
		 * and zero for reuse.
		 */
		ret = arm_acpi_map_gsi_irq(map.gsi, &irq);
		if (ret < 0)
			goto out_free;

		/* A group must use the same PPI or only SPIs */
		if (group->nr_irqs && !arm_acpi_pmu_irq_matches(irq, res[0].start)) {
			pr_warn("ACPI: %s: CPU%d has inconsistent PPI in group, ignoring CPU\n",
				pdev->name, map.cpu);
			cpumask_clear_cpu(map.cpu, &group->cpus);
			/* Leave reused mappings intact */
			if (ret > 0)
				acpi_unregister_gsi(map.gsi);
			continue;
		}

		map.irq = ret;
		group->irq_maps[group->nr_irqs] = map;
		res[group->nr_irqs++] = DEFINE_RES_IRQ(irq);
	}

	ret = platform_device_add_resources(pdev, res, group->nr_irqs);

out_free:
	kfree(res);
	return ret;
}

static int arm_acpi_register_sw_node_irq_affinity(struct platform_device *pdev,
						 struct arm_pmu_acpi_group *group)
{
	struct fwnode_handle *fwnode;
	struct resource *res;
	int i, ret;

	/* A MIDR group may span several processor containers */
	ret = device_create_managed_software_node(&pdev->dev, NULL, NULL);
	if (ret)
		return ret;
	fwnode = dev_fwnode(&pdev->dev);

	res = platform_get_resource(pdev, IORESOURCE_IRQ, 0);
	if (!res || irq_is_percpu_devid(res->start))
		return software_node_add_irq_affinity(fwnode, 0, &group->cpus);

	for (i = 0; i < group->nr_irqs; i++) {
		ret = software_node_add_irq_affinity(fwnode, i,
						     cpumask_of(group->irq_maps[i].cpu));
		if (ret)
			return ret;
	}

	return 0;
}

static int arm_acpi_register_pmu_device(struct arm_pmu_acpi_group *group,
					const char *name, int id)
{
	struct platform_device *pdev;
	int ret;

	pdev = platform_device_alloc(name, id);
	if (!pdev)
		return -ENOMEM;

	ret = arm_acpi_register_irq_resource(pdev, group);
	if (ret)
		goto out_put;

	ret = arm_acpi_register_sw_node_irq_affinity(pdev, group);
	if (ret)
		goto out_put;

	ret = platform_device_add(pdev);
	if (ret)
		goto out_put;

	return 0;

out_put:
	platform_device_put(pdev);
	arm_acpi_unregister_irq_resource(group);
	return ret;
}

static int __maybe_unused
arm_acpi_register_pmu_devices(const struct arm_pmu_acpi_device_info *info)
{
	struct arm_pmu_acpi_group **groups;
	int i, nr_groups, nr_devices = 0, last_err = 0, ret;

	groups = arm_acpi_alloc_pmu_groups(info, &nr_groups);
	if (!groups)
		return -ENOMEM;

	for (i = 0; i < nr_groups; i++) {
		if (!groups[i])
			continue;

		ret = arm_acpi_register_pmu_device(groups[i], info->name, i);
		if (ret) {
			pr_warn("ACPI: %s: %*pbl: add device failed (%d)\n",
				info->name, cpumask_pr_args(&groups[i]->cpus), ret);
			last_err = ret;
		} else {
			nr_devices++;
		}
	}

	arm_acpi_free_pmu_groups(groups, nr_groups);
	return nr_devices ? 0 : last_err;
}

#if IS_ENABLED(CONFIG_ARM_SPE_PMU)
static u32 arm_spe_parse_gsi(struct acpi_madt_generic_interrupt *gicc)
{
	return gicc->spe_interrupt;
}

static void arm_spe_acpi_register_device(void)
{
	static const struct arm_pmu_acpi_device_info info = {
		.name = ARMV8_SPE_PDEV_NAME,
		.len = ACPI_MADT_GICC_SPE,
		.parse_gsi = arm_spe_parse_gsi,
	};

	if (arm_acpi_register_pmu_devices(&info))
		pr_warn("ACPI: SPE: Unable to register device\n");
}
#else
static inline void arm_spe_acpi_register_device(void)
{
}
#endif /* CONFIG_ARM_SPE_PMU */

#if IS_ENABLED(CONFIG_CORESIGHT_TRBE)
static u32 arm_trbe_parse_gsi(struct acpi_madt_generic_interrupt *gicc)
{
	return gicc->trbe_interrupt;
}

static void arm_trbe_acpi_register_device(void)
{
	static const struct arm_pmu_acpi_device_info info = {
		.name = ARMV8_TRBE_PDEV_NAME,
		.len = ACPI_MADT_GICC_TRBE,
		.parse_gsi = arm_trbe_parse_gsi,
	};

	if (arm_acpi_register_pmu_devices(&info))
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
