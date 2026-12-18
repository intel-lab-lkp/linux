// SPDX-License-Identifier: GPL-2.0-only
/*
 * Multiplex several IPIs over a single HW IPI.
 *
 * Copyright (c) 2022 Ventana Micro Systems Inc.
 */

#define pr_fmt(fmt) "riscv: " fmt
#include <linux/cpu.h>
#include <linux/init.h>
#include <linux/irq.h>
#include <linux/irqchip/chained_irq.h>
#include <asm/sbi.h>
#include <asm/smp.h>

DEFINE_STATIC_KEY_FALSE(riscv_sbi_for_rfence);
EXPORT_SYMBOL_GPL(riscv_sbi_for_rfence);

static void sbi_ipi_handle(struct irq_desc *desc)
{
	struct irq_chip *chip = irq_desc_get_chip(desc);

	chained_irq_enter(chip, desc);

	csr_clear(CSR_IP, IE_SIE);
	ipi_mux_process();

	chained_irq_exit(chip, desc);
}

static int sbi_ipi_starting_cpu(unsigned int cpu, int irq)
{
	enable_percpu_irq(irq, irq_get_trigger_type(irq));
	return 0;
}

static void __init sbi_ipi_post_setup(bool selected)
{
	if (!selected)
		return;

	/*
	 * Use the SBI remote fence extension to avoid
	 * the extra context switch needed to handle IPIs.
	 */
	static_branch_enable(&riscv_sbi_for_rfence);
}

static struct riscv_ipi_device sbi_ipi_device __ro_after_init = {
	.name		= "SBI IPI",
	.priority	= 0,
	.nr_ipi		= IPI_MAX,
	.irq		= RV_IRQ_SOFT,
	.startup	= sbi_ipi_starting_cpu,
	.mux_send	= sbi_send_ipi,
	/*
	 * Don't disable IPI when CPU goes offline because
	 * the masking/unmasking of virtual IPIs is done
	 * via generic IPI-Mux
	 */
	.teardown	= NULL,
	.handle		= sbi_ipi_handle,
	.post_setup	= sbi_ipi_post_setup,
};

void __init sbi_ipi_init(void)
{
	if (IS_ENABLED(CONFIG_RISCV_SBI_V01) ||
	    (!sbi_spec_is_0_1() && sbi_probe_extension(SBI_EXT_IPI))) {
		riscv_ipi_register(&sbi_ipi_device);
		pr_info("Register SBI IPI device\n");
	}
}
