// SPDX-License-Identifier: GPL-2.0
/* Collect physical memory access samples from perf for DAMON. */
#define pr_fmt(fmt) "damon-perf-source: " fmt

#include <linux/atomic.h>
#include <linux/cpu.h>
#include <linux/cpumask.h>
#include <linux/damon.h>
#include <linux/err.h>
#include <linux/kernel.h>
#include <linux/percpu.h>
#include <linux/perf_event.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <linux/workqueue.h>

#include "perf_source.h"

static unsigned long dps_sample_addr(const struct perf_sample_data *data)
{
	if (!(data->sample_flags & PERF_SAMPLE_PHYS_ADDR) ||
	    data->phys_addr > ULONG_MAX - PAGE_SIZE)
		return 0;
	return data->phys_addr;
}

static bool dps_sample_is_write(const struct perf_sample_data *data)
{
	return (data->sample_flags & PERF_SAMPLE_DATA_SRC) &&
	       (data->data_src.mem_op & PERF_MEM_OP_STORE);
}

static void dps_perf_overflow(struct perf_event *event,
			      struct perf_sample_data *data,
			      struct pt_regs *regs)
{
	struct damon_perf_producer *p = event->overflow_handler_context;
	struct dps_ring *r;
	unsigned long phys;
	unsigned int head, next, tail, used;

	if (!p || !p->rings)
		return;

	/*
	 * Populate derived sample fields such as PERF_SAMPLE_PHYS_ADDR (for
	 * PMUs like Intel PEBS that provide linear addresses) and default
	 * PERF_SAMPLE_DATA_SRC while preserving PMU-supplied values.
	 */
	perf_prepare_sample(data, event, regs);

	phys = dps_sample_addr(data);
	if (!phys) {
		atomic_long_inc(&p->no_addr);
		return;
	}

	r = p->rings[smp_processor_id()];
	if (!r) {
		atomic_long_inc(&p->no_ring);
		return;
	}
	head = r->head;
	next = (head + 1) % DPS_RING_SIZE;
	/* Pairs with smp_store_release(&r->tail) in dps_drain_one_cpu(). */
	tail = smp_load_acquire(&r->tail);
	if (next == tail) {
		WRITE_ONCE(r->dropped, r->dropped + 1);
		return;
	}
	r->entries[head].is_write = dps_sample_is_write(data);
	r->entries[head].phys_addr = phys;
	r->entries[head].cpu = smp_processor_id();
	/* Pairs with smp_load_acquire(&r->head) in dps_drain_one_cpu(). */
	smp_store_release(&r->head, next);

	used = (next - tail) % DPS_RING_SIZE;
	if (used > r->hwm)
		WRITE_ONCE(r->hwm, used);
}

static unsigned long dps_drain_one_cpu(struct damon_perf_producer *p, int cpu)
{
	struct dps_ring *r = p->rings[cpu];
	unsigned int head, tail;
	unsigned long drained = 0;

	if (!r)
		return 0;

	/* Pairs with smp_store_release(&r->head) in dps_perf_overflow(). */
	head = smp_load_acquire(&r->head);
	tail = r->tail;

	while (tail != head) {
		unsigned long start = r->entries[tail].phys_addr & PAGE_MASK;
		struct damon_report report = {
			.type = DAMON_REPORT_TYPE_HW_SAMPLE,
			.size = 0,
			.producer_id = p->producer_id,
			.addr_range = {
				.start = start,
				.end = start + PAGE_SIZE,
			},
			.cpu = r->entries[tail].cpu,
			.is_write = r->entries[tail].is_write,
		};
		int rc = damon_submit_report(&report);

		if (rc == 0)
			atomic_long_inc(&p->submit_ok);
		else if (rc == -EBUSY)
			atomic_long_inc(&p->submit_busy);
		else
			atomic_long_inc(&p->submit_inval);

		tail = (tail + 1) % DPS_RING_SIZE;
		drained++;
	}
	/* Pairs with smp_load_acquire(&r->tail) in dps_perf_overflow(). */
	smp_store_release(&r->tail, tail);
	return drained;
}

static void dps_drain_work_fn(struct work_struct *work)
{
	struct damon_perf_producer *p =
		container_of(to_delayed_work(work),
			     struct damon_perf_producer, drain_work);
	int cpu;

	for_each_possible_cpu(cpu)
		dps_drain_one_cpu(p, cpu);

	if (READ_ONCE(p->armed))
		schedule_delayed_work(&p->drain_work,
				      msecs_to_jiffies(DPS_DRAIN_INTERVAL_MS));
}

static void dps_free_rings(struct damon_perf_producer *p)
{
	int cpu;

	if (!p->rings)
		return;
	for_each_possible_cpu(cpu)
		kfree(p->rings[cpu]);
	kfree(p->rings);
	p->rings = NULL;
}

static int dps_alloc_rings(struct damon_perf_producer *p)
{
	int cpu;

	p->rings = kcalloc(nr_cpu_ids, sizeof(*p->rings), GFP_KERNEL);
	if (!p->rings)
		return -ENOMEM;

	/*
	 * For single_instance PMUs, allocate rings for all possible CPUs so
	 * PMU context migration across CPUs never hits a NULL ring while
	 * keeping each ring lock-free single-producer (the single event fires
	 * on one CPU at a time).  For per-CPU mode, counters and rings cover
	 * CPUs online at arm time; newly onlined CPUs require disarm/re-arm,
	 * and any overflow on an unmapped CPU increments no_ring.
	 */
	for_each_possible_cpu(cpu) {
		if (!p->single_instance && !p->events[cpu])
			continue;
		p->rings[cpu] = kzalloc_node(sizeof(*p->rings[cpu]),
					     GFP_KERNEL, cpu_to_node(cpu));
		if (!p->rings[cpu]) {
			dps_free_rings(p);
			return -ENOMEM;
		}
	}
	return 0;
}

static void dps_release_events(struct damon_perf_producer *p)
{
	int cpu;

	if (!p->events)
		return;
	for_each_possible_cpu(cpu) {
		struct perf_event *e = p->events[cpu];

		if (!e)
			continue;
		perf_event_disable(e);
		perf_event_release_kernel(e);
		p->events[cpu] = NULL;
	}
	kfree(p->events);
	p->events = NULL;
}

static int dps_validate_cfg(const struct damon_perf_producer_cfg *cfg)
{
	if (cfg->sample_phys_addr != 1 || cfg->freq > 1 ||
	    cfg->precise_ip > 3 || cfg->exclude_kernel > 1 ||
	    cfg->exclude_hv > 1 || cfg->single_instance > 1)
		return -EINVAL;
	if (cfg->freq) {
		if (!cfg->sample_freq ||
		    cfg->sample_freq > sysctl_perf_event_sample_rate)
			return -EINVAL;
	} else {
		if (cfg->sample_period < DPS_MIN_SAMPLE_PERIOD ||
		    (cfg->sample_period & (1ULL << 63)))
			return -EINVAL;
	}
	return 0;
}

static void dps_init_attr(struct perf_event_attr *attr,
			  const struct damon_perf_producer_cfg *cfg)
{
	memset(attr, 0, sizeof(*attr));
	attr->size = sizeof(*attr);
	attr->type = cfg->type;
	attr->config = cfg->config;
	attr->config1 = cfg->config1;
	attr->config2 = cfg->config2;
	if (cfg->freq) {
		attr->freq = 1;
		attr->sample_freq = cfg->sample_freq;
	} else {
		attr->sample_period = cfg->sample_period;
	}
	attr->sample_type = PERF_SAMPLE_PHYS_ADDR | PERF_SAMPLE_DATA_SRC;
	attr->precise_ip = cfg->precise_ip;
	/*
	 * Ensure wakeup_events >= 1 with watermark = 0 so Intel PEBS does not
	 * enable PERF_X86_EVENT_LARGE_PEBS and bypass dps_perf_overflow() via
	 * direct perf_event_output().
	 */
	attr->watermark = 0;
	attr->wakeup_events = cfg->wakeup_events ? : 1;
	attr->exclude_kernel = cfg->exclude_kernel;
	attr->exclude_hv = cfg->exclude_hv;
	attr->disabled = 1;
}

int damon_perf_producer_arm(struct damon_perf_producer **prod,
			    const struct damon_perf_producer_cfg *cfg,
			    u64 producer_id)
{
	struct perf_event_attr attr;
	struct damon_perf_producer *p;
	int cpu, armed = 0, err = 0;

	if (*prod)
		return -EBUSY;

	err = dps_validate_cfg(cfg);
	if (err)
		return err;

	p = kzalloc_obj(*p, GFP_KERNEL);
	if (!p)
		return -ENOMEM;

	p->producer_id = producer_id;
	p->single_instance = !!cfg->single_instance;
	INIT_DELAYED_WORK(&p->drain_work, dps_drain_work_fn);

	p->events = kcalloc(nr_cpu_ids, sizeof(*p->events), GFP_KERNEL);
	if (!p->events) {
		err = -ENOMEM;
		goto err_free_p;
	}

	dps_init_attr(&attr, cfg);

	cpus_read_lock();
	if (p->single_instance) {
		struct perf_event *e;

		cpu = cpumask_first(cpu_online_mask);
		if (cpu >= nr_cpu_ids) {
			err = -ENODEV;
		} else {
			e = perf_event_create_kernel_counter(&attr, cpu, NULL,
							     dps_perf_overflow,
							     p);
			if (IS_ERR(e)) {
				err = PTR_ERR(e);
			} else if (e->pmu->capabilities &
				   PERF_PMU_CAP_NO_INTERRUPT) {
				perf_event_release_kernel(e);
				err = -EOPNOTSUPP;
			} else {
				p->single_cpu = (e->cpu >= 0 &&
						 e->cpu < nr_cpu_ids) ?
						e->cpu : cpu;
				p->events[p->single_cpu] = e;
				armed = 1;
			}
		}
	} else {
		for_each_online_cpu(cpu) {
			struct perf_event *e;

			e = perf_event_create_kernel_counter(&attr, cpu, NULL,
							     dps_perf_overflow,
							     p);
			if (IS_ERR(e)) {
				err = PTR_ERR(e);
				break;
			}
			if (e->pmu->capabilities & PERF_PMU_CAP_NO_INTERRUPT) {
				perf_event_release_kernel(e);
				err = -EOPNOTSUPP;
				break;
			}
			p->events[cpu] = e;
			armed++;
		}
	}
	if (!err && armed)
		err = dps_alloc_rings(p);
	if (!err && armed) {
		WRITE_ONCE(p->armed, true);
		for_each_possible_cpu(cpu) {
			if (p->events[cpu])
				perf_event_enable(p->events[cpu]);
		}
	}
	cpus_read_unlock();

	if (err || !armed) {
		dps_release_events(p);
		dps_free_rings(p);
		err = err ? err : -ENODEV;
		goto err_free_p;
	}

	schedule_delayed_work(&p->drain_work,
			      msecs_to_jiffies(DPS_DRAIN_INTERVAL_MS));

	*prod = p;
	pr_debug("producer %llu armed on %d CPUs (type=%u config=0x%llx)\n",
		 producer_id, armed, cfg->type, cfg->config);
	return 0;

err_free_p:
	kfree(p);
	return err;
}

void damon_perf_producer_disarm(struct damon_perf_producer **prod)
{
	struct damon_perf_producer *p = *prod;
	int cpu;

	if (!p)
		return;
	*prod = NULL;
	WRITE_ONCE(p->armed, false);
	dps_release_events(p);
	cancel_delayed_work_sync(&p->drain_work);
	if (p->rings) {
		for_each_possible_cpu(cpu)
			dps_drain_one_cpu(p, cpu);
		dps_free_rings(p);
	}
	kfree(p);
}

void damon_perf_producer_get_stats(struct damon_perf_producer *prod,
				   struct damon_perf_producer_stats *stats)
{
	int cpu;

	memset(stats, 0, sizeof(*stats));
	if (!prod)
		return;
	stats->submit_ok = atomic_long_read(&prod->submit_ok);
	stats->submit_busy = atomic_long_read(&prod->submit_busy);
	stats->submit_inval = atomic_long_read(&prod->submit_inval);
	stats->no_addr = atomic_long_read(&prod->no_addr);
	stats->no_ring = atomic_long_read(&prod->no_ring);
	if (prod->events) {
		for_each_possible_cpu(cpu) {
			struct perf_event *e = prod->events[cpu];

			if (e && READ_ONCE(e->state) >=
			    PERF_EVENT_STATE_INACTIVE)
				stats->cpus_armed++;
		}
	}
	if (!prod->rings)
		return;
	for_each_possible_cpu(cpu) {
		struct dps_ring *r = prod->rings[cpu];
		unsigned int hwm;

		if (!r)
			continue;
		hwm = READ_ONCE(r->hwm);
		stats->ring_dropped += READ_ONCE(r->dropped);
		if (hwm > stats->ring_hwm_max)
			stats->ring_hwm_max = hwm;
	}
}
