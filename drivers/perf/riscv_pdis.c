// SPDX-License-Identifier: GPL-2.0-only
/* Experimental RV64 PDIS CSR-output PMU for an explicitly matching model. */

#include <linux/bitfield.h>
#include <linux/cpu.h>
#include <linux/cpu_pm.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/of.h>
#include <linux/perf_event.h>
#include <linux/percpu.h>

#include <asm/asm-extable.h>
#include <asm/cpufeature.h>
#include <asm/csr.h>
#include <asm/ptrace.h>

#include "riscv_pdis.h"

/* Draft spdis.adoc at 2de60e18118ce78e2da82ec33296345c94d8560c. */
#define RISCV_PDIS_ISELECT		0x60
#define RISCV_PDIS_COUNTER_BIT		BIT(1)
/* Local experimental encodings, not architectural CSR allocations. */
#define RISCV_PDIS_CSR_CTL		0x5e0
#define RISCV_PDIS_CSR_COUNTER		0x5e1
#define RISCV_PDIS_CSR_EVMASK		0x5e2
#define RISCV_PDIS_CSR_EVMATCH		0x5e3
#define RISCV_PDIS_CSR_FILTER		0x5e4
#define RISCV_PDIS_CSR_VSCTL		0x6d0
#define RISCV_PDIS_STATEEN		BIT_ULL(55)
#define RISCV_PDIS_CTL_OF		BIT_ULL(63)
#define RISCV_PDIS_CTL_SEL		GENMASK_ULL(2, 0)
#define RISCV_PDIS_CTL_ACC		BIT_ULL(33)
#define RISCV_PDIS_CTL_U		BIT_ULL(60)
#define RISCV_PDIS_CTL_S		BIT_ULL(61)

enum riscv_pdis_select {
	RISCV_PDIS_SELECT_ALL,
	RISCV_PDIS_SELECT_LOAD,
	RISCV_PDIS_SELECT_STORE,
	RISCV_PDIS_SELECT_LOAD_STORE,
	RISCV_PDIS_SELECT_CONTROL,
};

#define RISCV_PDIS_HDR_TYPE		GENMASK_ULL(2, 0)
#define RISCV_PDIS_HDR_FMT		GENMASK_ULL(63, 61)

#define RISCV_PDIS_SAMPLE_TYPES (PERF_SAMPLE_IP | PERF_SAMPLE_TID | \
				 PERF_SAMPLE_TIME | PERF_SAMPLE_ID | \
				 PERF_SAMPLE_STREAM_ID | PERF_SAMPLE_CPU | \
				 PERF_SAMPLE_PERIOD | PERF_SAMPLE_IDENTIFIER)

/* A policy limit for the experiment, not an architectural minimum period. */
#define PDIS_MIN_PERIOD	4096

/* prev_count holds the 32-bit position and the overflow accounting bit. */
#define PDIS_OF_ACCOUNTED	BIT_ULL(32)

struct pdis_cpu {
	struct perf_event *event;
	bool ready;
	bool counter_valid;
	bool irq_running;
	bool switching;
	bool pm_resume;
};

static DEFINE_PER_CPU(struct pdis_cpu, pdis_cpu);
static cpumask_t pdis_cpus;
static bool pdis_test;
static struct pmu pdis_pmu;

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
	pcpu->counter_valid = false;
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

static void pdis_clear_accounted(struct perf_event *event)
{
	local64_t *prev_count;
	s64 prev;

	if (!event)
		return;
	prev_count = &event->hw.prev_count;
	prev = local64_read(prev_count);
	while (prev & PDIS_OF_ACCOUNTED) {
		if (local64_try_cmpxchg(prev_count, &prev, (u32)prev))
			break;
	}
}

static void pdis_quiesce(void)
{
	csr_set(CSR_SCOUNTINHIBIT, RISCV_PDIS_COUNTER_BIT);
	/* The test-model contract requires this to cancel in-flight selections. */
	csr_write(RISCV_PDIS_CSR_CTL, 0);
	pdis_clear_accounted(this_cpu_ptr(&pdis_cpu)->event);
}

static int pdis_check_period(struct perf_event *event, u64 period)
{
	return period >= PDIS_MIN_PERIOD && period <= U32_MAX ? 0 : -EINVAL;
}

static int pdis_event_init(struct perf_event *event)
{
	struct perf_event *sibling;
	u64 mode;
	int ret;

	if (event->attr.type != pdis_pmu.type)
		return -ENOENT;
	if (event->cpu < 0 || event->attach_state & PERF_ATTACH_TASK ||
	    event->attr.inherit || event->attr.freq || event->attr.exclusive ||
	    event->attr.aux_output ||
	    !is_sampling_event(event))
		return -EOPNOTSUPP;
	if (!cpumask_test_cpu(event->cpu, &pdis_cpus))
		return -ENODEV;
	if (event->attr.config > RISCV_PDIS_SELECT_CONTROL ||
	    event->attr.config1 || event->attr.config2)
		return -EINVAL;
	/* Discovery requires host-only execution; an explicit H is optional. */
	if (event->attr.sample_type & ~RISCV_PDIS_SAMPLE_TYPES ||
	    event->attr.exclude_host ||
	    event->attr.exclude_idle || event->attr.precise_ip ||
	    event->attr.exclude_user == event->attr.exclude_kernel)
		return -EOPNOTSUPP;
	if (event->group_leader != event && event->group_leader->pmu == event->pmu)
		return -EINVAL;
	for_each_sibling_event(sibling, event->group_leader) {
		if (sibling != event && sibling->pmu == event->pmu)
			return -EINVAL;
	}
	ret = pdis_check_period(event, event->attr.sample_period);
	if (ret)
		return ret;
	mode = event->attr.exclude_kernel ? RISCV_PDIS_CTL_U : RISCV_PDIS_CTL_S;
	event->hw.config = FIELD_PREP(RISCV_PDIS_CTL_SEL, event->attr.config) | mode;
	event->hw.idx = -1;
	event->attach_state |= PERF_ATTACH_SCHED_CB;
	return 0;
}

/* COUNT is frozen by the caller; OF is sticky until acknowledged. */
static void pdis_event_update(struct perf_event *event)
{
	struct hw_perf_event *hwc = &event->hw;
	u64 period = hwc->last_period;
	s64 prev = local64_read(&hwc->prev_count);
	s64 delta, next, step;
	u32 progress;

	do {
		u32 count = csr_read(RISCV_PDIS_CSR_COUNTER);
		bool pending = csr_read(CSR_SCOUNTOVF) & RISCV_PDIS_COUNTER_BIT;
		bool accounted = prev & PDIS_OF_ACCOUNTED;

		progress = count + (u32)period;
		/* COUNT may have overflowed without reloading yet. */
		if (progress >= period)
			return;

		/* OF can reveal one wrap; multiple unseen wraps cannot be recovered. */
		step = (s64)progress - (u32)prev;
		delta = step;
		if (step < 0 || (pending && !accounted))
			delta += period;
		next = progress;
		if (accounted || pending || step < 0)
			next |= PDIS_OF_ACCOUNTED;
	} while (!local64_try_cmpxchg(&hwc->prev_count, &prev, next));

	local64_add(delta, &event->count);
	/* Apply the position change without overwriting a nested update. */
	local64_sub(step, &hwc->period_left);
}

static void pdis_update_and_quiesce(struct perf_event *event)
{
	csr_set(CSR_SCOUNTINHIBIT, RISCV_PDIS_COUNTER_BIT);
	pdis_event_update(event);
	pdis_quiesce();
}

static int pdis_program(struct perf_event *event, bool reload)
{
	struct pdis_cpu *pcpu = this_cpu_ptr(&pdis_cpu);
	struct hw_perf_event *hwc = &event->hw;
	u64 period = hwc->sample_period;
	u64 left = local64_read(&hwc->period_left);
	u64 counter = 0;
	unsigned long actual;

	pdis_quiesce();
	if (reload) {
		u32 initval = -(u32)period;
		u32 count;

		if (!left || left > period)
			left = period;
		count = -(u32)left;
		counter = (u64)initval << 32 | count;
		csr_write(RISCV_PDIS_CSR_COUNTER, counter);
	}
	csr_write(RISCV_PDIS_CSR_CTL, hwc->config);
	actual = csr_read(RISCV_PDIS_CSR_CTL);
	if ((actual & ~RISCV_PDIS_CTL_ACC) != hwc->config ||
	    (reload && csr_read(RISCV_PDIS_CSR_COUNTER) != counter)) {
		pcpu->counter_valid = false;
		pdis_quiesce();
		return -EOPNOTSUPP;
	}
	if (reload) {
		hwc->last_period = period;
		local64_set(&hwc->prev_count, period - left);
		local64_set(&hwc->period_left, left);
		pcpu->counter_valid = true;
	}
	return 0;
}

static void pdis_enable(struct perf_event *event)
{
	struct pdis_cpu *pcpu = this_cpu_ptr(&pdis_cpu);

	event->hw.state = 0;
	if (!pcpu->switching)
		csr_clear(CSR_SCOUNTINHIBIT, RISCV_PDIS_COUNTER_BIT);
	perf_event_update_userpage(event);
}

static void pdis_start(struct perf_event *event, int flags)
{
	struct pdis_cpu *pcpu = this_cpu_ptr(&pdis_cpu);
	bool reload = (flags & PERF_EF_RELOAD) || !pcpu->counter_valid;

	if (!pcpu->ready || pcpu->event != event ||
	    !(event->hw.state & PERF_HES_STOPPED))
		return;
	if (!pdis_program(event, reload))
		pdis_enable(event);
}

static void pdis_stop(struct perf_event *event, int flags)
{
	struct pdis_cpu *pcpu = this_cpu_ptr(&pdis_cpu);

	if (event->hw.state & PERF_HES_STOPPED)
		return;
	/* Save progress even on a stop for throttling. */
	if (pcpu->ready && pcpu->counter_valid)
		pdis_update_and_quiesce(event);
	event->hw.state = PERF_HES_STOPPED | PERF_HES_UPTODATE;
	perf_event_update_userpage(event);
}

static int pdis_add(struct perf_event *event, int flags)
{
	struct pdis_cpu *pcpu = this_cpu_ptr(&pdis_cpu);
	int ret;

	if (!pcpu->ready)
		return -ENODEV;
	if (pcpu->event)
		return -EAGAIN;
	ret = pdis_program(event, true);
	if (ret)
		return ret;
	pcpu->event = event;
	event->hw.state = PERF_HES_STOPPED | PERF_HES_UPTODATE;
	perf_sched_cb_inc(event->pmu);
	if (flags & PERF_EF_START) {
		pdis_enable(event);
	} else {
		pdis_quiesce();
		perf_event_update_userpage(event);
	}
	return 0;
}

static void pdis_del(struct perf_event *event, int flags)
{
	struct pdis_cpu *pcpu = this_cpu_ptr(&pdis_cpu);

	pdis_stop(event, PERF_EF_UPDATE);
	pcpu->event = NULL;
	pcpu->counter_valid = false;
	perf_sched_cb_dec(event->pmu);
}

static void pdis_read(struct perf_event *event)
{
	struct pdis_cpu *pcpu = this_cpu_ptr(&pdis_cpu);
	unsigned long inhibit;

	if (!pcpu->ready || !pcpu->counter_valid || pcpu->event != event ||
	    (event->hw.state & PERF_HES_STOPPED))
		return;
	inhibit = csr_read_set(CSR_SCOUNTINHIBIT, RISCV_PDIS_COUNTER_BIT);
	pdis_event_update(event);
	if (!(inhibit & RISCV_PDIS_COUNTER_BIT))
		csr_clear(CSR_SCOUNTINHIBIT, RISCV_PDIS_COUNTER_BIT);
}

/* Drop pending selections before changing the task used for sample metadata. */
static void pdis_sched_task(struct perf_event_pmu_context *ctx,
			   struct task_struct *task, bool sched_in)
{
	struct pdis_cpu *pcpu = this_cpu_ptr(&pdis_cpu);
	struct perf_event *event = pcpu->event;

	pcpu->switching = !sched_in;
	if (!pcpu->ready || !event || (event->hw.state & PERF_HES_STOPPED))
		return;
	if (!sched_in) {
		pdis_update_and_quiesce(event);
		return;
	}

	/* Restore selection without resetting the counter. */
	if (pdis_program(event, false))
		pdis_stop(event, PERF_EF_UPDATE);
	else
		csr_clear(CSR_SCOUNTINHIBIT, RISCV_PDIS_COUNTER_BIT);
}

/* Called with local IRQs disabled and the PDIS counter inhibited. */
static int pdis_overflow(struct perf_event *event)
{
	struct perf_sample_data data;
	struct pt_regs regs = {};
	unsigned long selector, header, pc;

	selector = csr_swap(CSR_SISELECT, RISCV_PDIS_ISELECT);
	header = csr_read(CSR_SIREG);
	pc = csr_read(CSR_SIREG2);
	csr_write(CSR_SISELECT, selector);

	if (FIELD_GET(RISCV_PDIS_HDR_FMT, header) ||
	    FIELD_GET(RISCV_PDIS_HDR_TYPE, header) > 4)
		return perf_event_account_interrupt(event);

	/* The draft record has no privilege field. Only one mode is enabled. */
	regs.epc = pc;
	if (event->hw.config & RISCV_PDIS_CTL_S)
		regs.status = SR_SPP;
	perf_sample_data_init(&data, 0, event->hw.last_period);
	data.ip = pc;
	data.sample_flags |= PERF_SAMPLE_IP;
	return perf_event_overflow(event, &data, &regs);
}

bool riscv_pdis_irq_prepare(void)
{
	struct pdis_cpu *pcpu = this_cpu_ptr(&pdis_cpu);
	struct perf_event *event = pcpu->event;
	bool pending;

	if (!pcpu->ready)
		return false;
	pcpu->irq_running = event && !(event->hw.state & PERF_HES_STOPPED);
	csr_set(CSR_SCOUNTINHIBIT, RISCV_PDIS_COUNTER_BIT);
	pending = csr_read(CSR_SCOUNTOVF) & RISCV_PDIS_COUNTER_BIT;
	if (pending && pcpu->irq_running && !pcpu->switching) {
		pdis_event_update(event);
		if (pdis_overflow(event))
			pdis_stop(event, PERF_EF_UPDATE);
	}
	csr_clear(RISCV_PDIS_CSR_CTL, RISCV_PDIS_CTL_OF);
	if (pending)
		pdis_clear_accounted(event);
	return pending;
}

void riscv_pdis_irq_finish(void)
{
	struct pdis_cpu *pcpu = this_cpu_ptr(&pdis_cpu);

	if (pcpu->ready && pcpu->irq_running && pcpu->event &&
	    !pcpu->switching && !(pcpu->event->hw.state & PERF_HES_STOPPED))
		csr_clear(CSR_SCOUNTINHIBIT, RISCV_PDIS_COUNTER_BIT);
	pcpu->irq_running = false;
}

void riscv_pdis_cpu_dying(void)
{
	struct pdis_cpu *pcpu = this_cpu_ptr(&pdis_cpu);

	if (pcpu->ready) {
		if (pcpu->event)
			pdis_stop(pcpu->event, PERF_EF_UPDATE);
		else
			pdis_quiesce();
	}
	pcpu->ready = false;
	cpumask_clear_cpu(smp_processor_id(), &pdis_cpus);
}

static int pdis_cpu_pm_notify(struct notifier_block *nb, unsigned long cmd, void *v)
{
	struct pdis_cpu *pcpu = this_cpu_ptr(&pdis_cpu);
	struct perf_event *event = pcpu->event;

	if (!pcpu->ready)
		return NOTIFY_DONE;
	if (cmd == CPU_PM_ENTER) {
		pcpu->pm_resume = event && !(event->hw.state & PERF_HES_STOPPED);
		if (event)
			pdis_stop(event, PERF_EF_UPDATE);
		else
			pdis_quiesce();
	} else if (cmd == CPU_PM_EXIT || cmd == CPU_PM_ENTER_FAILED) {
		riscv_pdis_cpu_starting();
		if (pcpu->pm_resume && pcpu->ready && event)
			pdis_start(event, PERF_EF_RELOAD);
		pcpu->pm_resume = false;
	}
	return NOTIFY_OK;
}

static struct notifier_block pdis_cpu_pm_nb = {
	.notifier_call = pdis_cpu_pm_notify,
};

PMU_FORMAT_ATTR(select, "config:0-2");
static struct attribute *pdis_format_attrs[] = { &format_attr_select.attr, NULL };
static const struct attribute_group pdis_format_group = {
	.name = "format",
	.attrs = pdis_format_attrs,
};

static ssize_t cpumask_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%*pbl\n", cpumask_pr_args(&pdis_cpus));
}
static DEVICE_ATTR_RO(cpumask);
static struct attribute *pdis_attrs[] = { &dev_attr_cpumask.attr, NULL };
static const struct attribute_group pdis_group = { .attrs = pdis_attrs };
static const struct attribute_group *pdis_groups[] = {
	&pdis_format_group, &pdis_group, NULL,
};

static struct pmu pdis_pmu = {
	.task_ctx_nr = perf_invalid_context,
	.capabilities = PERF_PMU_CAP_NO_NMI,
	.attr_groups = pdis_groups,
	.event_init = pdis_event_init,
	.add = pdis_add,
	.del = pdis_del,
	.start = pdis_start,
	.stop = pdis_stop,
	.read = pdis_read,
	.check_period = pdis_check_period,
	.sched_task = pdis_sched_task,
};

int riscv_pdis_register(struct device *parent)
{
	int ret;

	if (cpumask_empty(&pdis_cpus)) {
		if (pdis_test)
			dev_info(parent, "PDIS test PMU unavailable on all online CPUs\n");
		return -ENODEV;
	}
	ret = cpu_pm_register_notifier(&pdis_cpu_pm_nb);
	if (ret)
		return ret;
	pdis_pmu.parent = parent;
	ret = perf_pmu_register(&pdis_pmu, "riscv_pdis_test", -1);
	if (ret)
		cpu_pm_unregister_notifier(&pdis_cpu_pm_nb);
	return ret;
}
