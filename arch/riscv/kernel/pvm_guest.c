// SPDX-License-Identifier: GPL-2.0
/*
 * RISC-V PVM guest paravirtualization: per-CPU PVCS setup.
 */
#include <linux/init.h>
#include <linux/memblock.h>
#include <linux/printk.h>
#include <linux/cpumask.h>
#include <linux/percpu.h>
#include <linux/preempt.h>
#include <linux/pgtable.h>
#include <asm/fixmap.h>
#include <uapi/asm/pvm_para.h>
#include <linux/export.h>
#include <asm/pvm_pvcs.h>

static bool pvm_disabled;
static bool pvm_detected;

static int __init pvm_nopvcs_setup(char *str)
{
	pvm_disabled = true;
	return 1;
}
early_param("nopvcs", pvm_nopvcs_setup);

bool pvm_pvcs_available __ro_after_init;
u8 pvm_pvcs_actives[NR_CPUS];
unsigned long pvm_pvcs_vas[NR_CPUS];

bool pvm_pvcs_cpu_active(void)
{
	return READ_ONCE(pvm_pvcs_actives[raw_smp_processor_id()]) != 0;
}

/*
 * Single lookup helper: returns NULL if PVCS is not active on this CPU.
 * Uses raw_smp_processor_id() because irqflags helpers run in both
 * preemptible (IF=1) and non-preemptible (IF=0) contexts.
 */
struct pvm_riscv_vcpu_struct *pvm_pvcs(void)
{
	unsigned int cpu = raw_smp_processor_id();

	if (!READ_ONCE(pvm_pvcs_actives[cpu]))
		return NULL;
	return (struct pvm_riscv_vcpu_struct *)READ_ONCE(pvm_pvcs_vas[cpu]);
}

void pvm_cpu_init(unsigned int cpu)
{
	if (!pvm_detected)
		return;

	if (pvm_hypercall1(PVM_HC_SET_PVCS, pvm_pvcs_vas[cpu]))
		return;
	if (pvm_hypercall1(PVM_HC_SET_EVENT_ENTRY, (unsigned long)pvm_event_entry))
		return;
	if (pvm_hypercall1(PVM_HC_SET_SYSCALL_ENTRY, (unsigned long)pvm_syscall_entry))
		return;

	WRITE_ONCE(pvm_pvcs_actives[cpu], 1);
	pr_info_once("pvm: PVCS fast event path enabled\n");
}

void __init pvm_guest_init(void)
{
	BUILD_BUG_ON(FIX_PVCS <= FIX_FDT);

	int cpu;

	if (pvm_disabled || !pvm_detect())
		return;

	for_each_possible_cpu(cpu) {
		void *pvcs_page = memblock_alloc(PAGE_SIZE, PAGE_SIZE);

		if (!pvcs_page)
			return;
		memset(pvcs_page, 0, PAGE_SIZE);
		set_fixmap(FIX_PVCS + cpu, __pa(pvcs_page));
		pvm_pvcs_vas[cpu] = (unsigned long)__fix_to_virt(FIX_PVCS + cpu);
	}

	pvm_detected = true;
	pvm_pvcs_available = true;
	pvm_cpu_init(0);
}

/*
 * Preempt-safe per-CPU PVCS irqflag helpers: pin preemption across the
 * per-CPU PVCS lookup, event_flags RMW, and IRQ_WIN check so a task
 * migrating between CPUs (when IF=1) never updates the wrong CPU's PVCS.
 */
notrace int pvm_pvcs_save_flags(unsigned long *flags)
{
	struct pvm_riscv_vcpu_struct *p;

	preempt_disable_notrace();
	p = pvm_pvcs();
	if (p)
		*flags = (READ_ONCE(p->event_flags) & PVM_EVENT_FLAGS_IF) ? SR_IE : 0;
	preempt_enable_no_resched();
	return p != NULL;
}

notrace int pvm_pvcs_irq_enable(void)
{
	struct pvm_riscv_vcpu_struct *p;
	bool pending;

	preempt_disable_notrace();
	p = pvm_pvcs();
	if (!p) {
		preempt_enable_no_resched();
		return 0;
	}
	set_bit(PVM_EVENT_FLAGS_IF_BIT, (unsigned long *)&p->event_flags);
	pvm_pvcs_fence();
	pending = (READ_ONCE(p->event_flags) & PVM_EVENT_FLAGS_IP) != 0;
	/*
	 * Drop the preempt-disable reference before PVM_HC_IRQ_WIN: the host
	 * may synchronously vector into the guest IRQ handler, which must run
	 * with normal preemption state.
	 */
	preempt_enable();
	if (pending)
		pvm_hypercall0(PVM_HC_IRQ_WIN);
	return 1;
}

notrace bool pvm_pvcs_irq_disable(void)
{
	struct pvm_riscv_vcpu_struct *p;

	preempt_disable_notrace();
	p = pvm_pvcs();
	if (p) {
		clear_bit(PVM_EVENT_FLAGS_IF_BIT, (unsigned long *)&p->event_flags);
		pvm_pvcs_fence();
	}
	preempt_enable_no_resched();
	return p != NULL;
}

notrace bool pvm_pvcs_irq_save(unsigned long *flags)
{
	struct pvm_riscv_vcpu_struct *p;

	preempt_disable_notrace();
	p = pvm_pvcs();
	if (!p) {
		preempt_enable_no_resched();
		return false;
	}
	*flags = (READ_ONCE(p->event_flags) & PVM_EVENT_FLAGS_IF) ? SR_IE : 0;
	clear_bit(PVM_EVENT_FLAGS_IF_BIT, (unsigned long *)&p->event_flags);
	pvm_pvcs_fence();
	preempt_enable_no_resched();
	return true;
}

int pvm_pvcs_irqs_disabled(void)
{
	struct pvm_riscv_vcpu_struct *p;
	int disabled = 0;

	preempt_disable_notrace();
	p = pvm_pvcs();
	if (p)
		disabled = !(READ_ONCE(p->event_flags) & PVM_EVENT_FLAGS_IF);
	preempt_enable_no_resched();
	return p ? disabled : -1;
}

EXPORT_SYMBOL_GPL(pvm_pvcs_available);
EXPORT_SYMBOL_GPL(pvm_pvcs_cpu_active);
EXPORT_SYMBOL_GPL(pvm_pvcs_irq_enable);
EXPORT_SYMBOL_GPL(pvm_pvcs_irq_disable);
EXPORT_SYMBOL_GPL(pvm_pvcs_irq_save);
EXPORT_SYMBOL_GPL(pvm_pvcs_save_flags);
EXPORT_SYMBOL_GPL(pvm_pvcs_irqs_disabled);
