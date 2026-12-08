// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2018 Nuvoton Technology corporation.
// Copyright 2018 Google, Inc.

#define pr_fmt(fmt) "nuvoton,npcm7xx-smp: " fmt

#include <linux/delay.h>
#include <linux/smp.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <asm/cacheflush.h>
#include <asm/idmap.h>
#include <asm/irqflags.h>
#include <asm/proc-fns.h>
#include <asm/smp.h>
#include <asm/smp_plat.h>
#include <asm/smp_scu.h>

#define NPCM7XX_SCRPAD_REG 0x13c

/* The boot ROM is mapped at the high vectors and holds the reset vector. */
#define NPCM7XX_ROM_RESET_VECTOR 0xffff0000

extern void npcm7xx_secondary_startup(void);
#ifdef CONFIG_HOTPLUG_CPU
extern void __noreturn npcm7xx_cpu_park(unsigned long phys_reset,
					unsigned long rom_addr);
#endif

static void __iomem *gcr_base;

static int npcm7xx_smp_boot_secondary(unsigned int cpu,
				      struct task_struct *idle)
{
	if (!gcr_base)
		return -ENODEV;

	/* give boot ROM kernel start address. */
	iowrite32(__pa_symbol(npcm7xx_secondary_startup), gcr_base +
		  NPCM7XX_SCRPAD_REG);
	/* make sure the previous write is seen by all observers. */
	dsb_sev();

	return 0;
}

static void __init npcm7xx_smp_prepare_cpus(unsigned int max_cpus)
{
	struct device_node *gcr_np;
	struct device_node *scu_np;
	void __iomem *scu_base;

	scu_np = of_find_compatible_node(NULL, NULL, "arm,cortex-a9-scu");
	if (!scu_np) {
		pr_err("no scu device node\n");
		return;
	}
	scu_base = of_iomap(scu_np, 0);
	of_node_put(scu_np);
	if (!scu_base) {
		pr_err("could not iomap scu");
		return;
	}

	scu_enable(scu_base);

	iounmap(scu_base);

	gcr_np = of_find_compatible_node(NULL, NULL, "nuvoton,npcm750-gcr");
	if (!gcr_np) {
		pr_err("no gcr device node\n");
		return;
	}
	gcr_base = of_iomap(gcr_np, 0);
	of_node_put(gcr_np);
	if (!gcr_base)
		pr_err("could not iomap gcr\n");
}

#ifdef CONFIG_HOTPLUG_CPU
/*
 * The dying CPU moves to this stack before it takes the identity mapping,
 * because its vmapped idle stack is not guaranteed to be mapped there. One
 * stack is enough: CPU hotplug is serialised and npcm7xx_cpu_kill() waits
 * for the CPU to leave the kernel.
 */
static u64 npcm7xx_cpu_die_stack[64];

/*
 * The SoC cannot reset or power down a single core, so hand the core back
 * to the boot ROM instead. Entered through the reset vector with the MMU
 * and caches off, the ROM parks a secondary core the same way it does
 * after a real reset: it overwrites SCRPAD and waits in WFE for
 * npcm7xx_smp_boot_secondary(). The core no longer executes from RAM.
 */
static void __noreturn npcm7xx_cpu_reset(void)
{
	unsigned long phys_reset = virt_to_idmap(cpu_reset);

	setup_mm_for_reboot();
	npcm7xx_cpu_park(phys_reset, NPCM7XX_ROM_RESET_VECTOR);
}

static void npcm7xx_cpu_die(unsigned int cpu)
{
	u64 *stack = npcm7xx_cpu_die_stack +
		     ARRAY_SIZE(npcm7xx_cpu_die_stack);

	local_fiq_disable();

	asm volatile("mov\tsp, %0\n\t"
		     "mov\tfp, #0\n\t"
		     "bx\t%1"
		     :
		     : "r" (stack), "r" (npcm7xx_cpu_reset)
		     : "memory");

	unreachable();
}

static int npcm7xx_cpu_kill(unsigned int cpu)
{
	u32 val;

	if (!gcr_base)
		return 0;

	/*
	 * The boot ROM overwrites the kernel entry point left in SCRPAD once
	 * the core is parked, so wait for that before declaring it dead.
	 */
	return !readl_poll_timeout(gcr_base + NPCM7XX_SCRPAD_REG, val,
				   val != __pa_symbol(npcm7xx_secondary_startup),
				   100, 100 * USEC_PER_MSEC);
}
#endif

static struct smp_operations npcm7xx_smp_ops __initdata = {
	.smp_prepare_cpus = npcm7xx_smp_prepare_cpus,
	.smp_boot_secondary = npcm7xx_smp_boot_secondary,
#ifdef CONFIG_HOTPLUG_CPU
	.cpu_die = npcm7xx_cpu_die,
	.cpu_kill = npcm7xx_cpu_kill,
#endif
};

CPU_METHOD_OF_DECLARE(npcm7xx_smp, "nuvoton,npcm750-smp", &npcm7xx_smp_ops);
