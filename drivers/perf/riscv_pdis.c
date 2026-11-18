// SPDX-License-Identifier: GPL-2.0-only
/* Experimental RV64 PDIS CSR-output PMU for an explicitly matching model. */

#include <linux/bits.h>
#include <linux/cpu.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/of.h>
#include <linux/percpu.h>

#include <asm/asm-extable.h>
#include <asm/cpufeature.h>
#include <asm/csr.h>

#include "riscv_pdis.h"

/* Draft spdis.adoc at 2de60e18118ce78e2da82ec33296345c94d8560c. */
#define RISCV_PDIS_COUNTER_BIT		BIT(1)
/* Local experimental encodings, not architectural CSR allocations. */
#define RISCV_PDIS_CSR_CTL		0x5e0
#define RISCV_PDIS_CSR_COUNTER		0x5e1
#define RISCV_PDIS_CSR_EVMASK		0x5e2
#define RISCV_PDIS_CSR_EVMATCH		0x5e3
#define RISCV_PDIS_CSR_FILTER		0x5e4
#define RISCV_PDIS_CSR_VSCTL		0x6d0
#define RISCV_PDIS_STATEEN		BIT_ULL(55)
#define RISCV_PDIS_CTL_ACC		BIT_ULL(33)

struct pdis_cpu {
	bool ready;
};

static DEFINE_PER_CPU(struct pdis_cpu, pdis_cpu);
static cpumask_t pdis_cpus;
static bool pdis_test;

static int __init pdis_test_setup(char *str)
{
	return kstrtobool(str, &pdis_test);
}
early_param("riscv_pdis_test", pdis_test_setup);

/* Private test DT marker, not a binding for architectural PDIS. */
static bool pdis_test_model_matches(unsigned int cpu)
{
	struct device_node *node = of_cpu_device_node_get(cpu);
	const char *model;
	bool matches;

	matches = !of_property_read_string(node, "riscv,pdis-test-model", &model) &&
		  !strcmp(model, "csr-v1");
	of_node_put(node);
	return matches;
}

/* Used only during opt-in probing; missing/unauthorized CSRs must not oops. */
static __always_inline int pdis_read_csr(unsigned int csr, unsigned long *value)
{
	asm goto("1: csrr %[value], %[csr]\n"
		 _ASM_EXTABLE(1b, %l[fault])
		 : [value] "=r" (*value) : [csr] "i" (csr) : "memory" : fault);
	return 0;
fault:
	*value = 0;
	return -ENODEV;
}

static __always_inline int pdis_write_csr(unsigned int csr, unsigned long value)
{
	asm goto("1: csrw %[csr], %[value]\n"
		 _ASM_EXTABLE(1b, %l[fault])
		 : : [value] "r" (value), [csr] "i" (csr) : "memory" : fault);
	return 0;
fault:
	return -ENODEV;
}

void riscv_pdis_cpu_starting(void)
{
	struct pdis_cpu *pcpu = this_cpu_ptr(&pdis_cpu);
	unsigned long ctl, inhibit, value;
	unsigned int cpu = smp_processor_id();

	pcpu->ready = false;
	cpumask_clear_cpu(cpu, &pdis_cpus);
	if (!pdis_test || IS_ENABLED(CONFIG_KVM) ||
	    !riscv_cpu_has_extension_unlikely(cpu, RISCV_ISA_EXT_SSPDIS) ||
	    !riscv_cpu_has_extension_unlikely(cpu, RISCV_ISA_EXT_SSCOFPMF) ||
	    !riscv_cpu_has_extension_unlikely(cpu, RISCV_ISA_EXT_SSCSRIND) ||
	    !pdis_test_model_matches(cpu))
		return;

	if (pdis_read_csr(RISCV_PDIS_CSR_CTL, &ctl) ||
	    ctl & ~RISCV_PDIS_CTL_ACC ||
	    pdis_read_csr(CSR_SCOUNTINHIBIT, &inhibit) ||
	    !(inhibit & RISCV_PDIS_COUNTER_BIT))
		return;
	if (pdis_write_csr(RISCV_PDIS_CSR_CTL, 0) ||
	    pdis_write_csr(RISCV_PDIS_CSR_EVMASK, 0) ||
	    pdis_write_csr(RISCV_PDIS_CSR_EVMATCH, 0) ||
	    pdis_write_csr(RISCV_PDIS_CSR_FILTER, 0))
		return;
	if (pdis_read_csr(RISCV_PDIS_CSR_EVMASK, &value) || value ||
	    pdis_read_csr(RISCV_PDIS_CSR_EVMATCH, &value) || value ||
	    pdis_read_csr(RISCV_PDIS_CSR_FILTER, &value) || value)
		return;
	/* The first version requires all 32 COUNT and INITVAL bits. */
	if (pdis_write_csr(RISCV_PDIS_CSR_COUNTER, ~0UL) ||
	    pdis_read_csr(RISCV_PDIS_CSR_COUNTER, &value) || value != ~0UL ||
	    pdis_write_csr(RISCV_PDIS_CSR_COUNTER, 0))
		return;
	if (riscv_cpu_has_extension_unlikely(cpu, RISCV_ISA_EXT_H)) {
		if (pdis_read_csr(RISCV_PDIS_CSR_VSCTL, &value) ||
		    value & ~RISCV_PDIS_CTL_ACC ||
		    pdis_read_csr(CSR_HSTATEEN0, &value) || value & RISCV_PDIS_STATEEN)
			return;
	}
	pcpu->ready = true;
	cpumask_set_cpu(cpu, &pdis_cpus);
}

static void pdis_quiesce(void)
{
	csr_set(CSR_SCOUNTINHIBIT, RISCV_PDIS_COUNTER_BIT);
	/* The test-model contract requires this to cancel in-flight selections. */
	csr_write(RISCV_PDIS_CSR_CTL, 0);
}

void riscv_pdis_cpu_dying(void)
{
	struct pdis_cpu *pcpu = this_cpu_ptr(&pdis_cpu);

	if (pcpu->ready)
		pdis_quiesce();
	pcpu->ready = false;
	cpumask_clear_cpu(smp_processor_id(), &pdis_cpus);
}
