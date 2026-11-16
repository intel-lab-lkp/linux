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
#include <linux/perf/arm_pmu.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/slab.h>
#include <linux/string.h>

#include <asm/cpu.h>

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

#if IS_ENABLED(CONFIG_ARM_PMUV3)
static u32 arm_pmu_parse_gsi(struct acpi_madt_generic_interrupt *gicc)
{
	return gicc->performance_interrupt;
}

static void arm_pmu_acpi_register_device(void)
{
	static const struct arm_pmu_acpi_device_info info = {
		.name = ARMV8_PMU_PDEV_NAME,
		.len = ACPI_MADT_GICC_PMU,
		.parse_gsi = arm_pmu_parse_gsi,
	};

	if (arm_acpi_register_pmu_devices(&info))
		pr_warn("ACPI: CPU PMU: Unable to register device\n");
}
#else
static inline void arm_pmu_acpi_register_device(void)
{
}
#endif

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

static int arm_pmu_acpi_init(void)
{
	if (acpi_disabled)
		return 0;

	arm_pmu_acpi_register_device();
	arm_spe_acpi_register_device();
	arm_trbe_acpi_register_device();

	return 0;
}
subsys_initcall(arm_pmu_acpi_init)
