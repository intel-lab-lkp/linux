// SPDX-License-Identifier: GPL-2.0-only
/*
 * Multiplex several IPIs over a single HW IPI.
 *
 * Copyright (c) 2022 Ventana Micro Systems Inc.
 */

#define pr_fmt(fmt) "riscv: ipi: " fmt
#include <linux/cpu.h>
#include <linux/init.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/list.h>
#include <asm/smp.h>

static __ro_after_init HLIST_HEAD(ipi_devices);
static struct riscv_ipi_device *ipi_candidate __initdata;
static const struct riscv_ipi_device *device __ro_after_init;
static int ipi_virq __ro_after_init;

void __init riscv_ipi_register(struct riscv_ipi_device *ipi_device)
{
	if (!hlist_unhashed(&ipi_device->node))
		return;

	hlist_add_head(&ipi_device->node, &ipi_devices);
	if (!ipi_candidate || ipi_device->priority > ipi_candidate->priority)
		ipi_candidate = ipi_device;
}

static int ipi_starting_cpu(unsigned int cpu)
{
	return device->startup(cpu, ipi_virq);
}

static int ipi_dying_cpu(unsigned int cpu)
{
	return device->teardown(cpu, ipi_virq);
}

void __init ipi_init(void)
{
	struct riscv_ipi_device *ipi_device = ipi_candidate;
	struct irq_domain *domain;
	int virq = 0, ret;

	if (!ipi_device) {
		/* At least CLINT is always registered in M mode */
		if (!IS_ENABLED(CONFIG_RISCV_M_MODE))
			pr_err("unable to find available IPI devices\n");
		return;
	}

	/* Find parent domain and register chained handler */
	domain = irq_find_matching_fwnode(riscv_get_intc_hwnode(), DOMAIN_BUS_ANY);
	if (!domain) {
		pr_err("unable to find INTC IRQ domain\n");
		goto notify;
	}

	ipi_virq = irq_create_mapping(domain, ipi_device->irq);
	if (!ipi_virq) {
		pr_err("unable to create INTC IRQ mapping\n");
		goto notify;
	}

	virq = ipi_mux_create(ipi_device->nr_ipi, ipi_device->mux_send);
	if (virq <= 0) {
		pr_err("unable to create muxed IPIs\n");
		goto notify;
	}

	device = ipi_device;

	/* Setup chained handler to the parent domain interrupt */
	irq_set_chained_handler(ipi_virq, ipi_device->handle);

notify:
	hlist_for_each_entry(ipi_device, &ipi_devices, node) {
		if (ipi_device->post_setup)
			ipi_device->post_setup(ipi_device == device);
	}

	if (!device)
		return;

	ret = cpuhp_setup_state(CPUHP_AP_IRQ_RISCV_IPI_MUX_STARTING,
				"irqchip/riscv-ipi-mux:starting", ipi_starting_cpu,
				device->teardown ? ipi_dying_cpu : NULL);
	if (ret) {
		pr_err("failed to register IPI hotplug callbacks: %d\n", ret);
		irq_set_chained_handler(ipi_virq, NULL);
		device = NULL;
		return;
	}

	/* Set vIRQ range */
	riscv_ipi_set_virq_range(virq, device->nr_ipi);

	/* Announce which device is providing IPIs */
	pr_info("providing IPIs using interrupt %d with device %s (priority %d)\n",
		device->irq, device->name, device->priority);
}
