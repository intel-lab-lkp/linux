// SPDX-License-Identifier: GPL-2.0
#include <linux/ftrace.h>
#include <linux/tracepoint.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/init.h>
#include <linux/percpu.h>
#include <linux/rv.h>
#include <rv/instrumentation.h>

#define MODULE_NAME "rb_head"

#include <trace/events/ring_buffer.h>
#include <rv_trace.h>
#include <monitors/tracing/tracing.h>

#define RV_MON_TYPE RV_MON_PER_CPU
/* rb_head_page_set() already disables IRQs and preemption, and can run in NMI */
#define da_implicit_guard()
#include "rb_head.h"
#include <rv/ha_monitor.h>

/* Must match kernel/trace/ring_buffer.c */
#define RB_PAGE_NORMAL		0UL
#define RB_PAGE_HEAD		1UL
#define RB_PAGE_UPDATE		2UL
#define RB_PAGE_HEAD_UPDATE	(RB_PAGE_HEAD | RB_PAGE_UPDATE)

/*
 * Per-CPU state for the monitored head-page update cycle:
 * @cpu_buffer:		currently monitored ring_buffer_per_cpu
 * @base_committing:	committing depth of the outer writer
 * @committing:		committing depth of the current transition
 * @nr_update:		number of live RB_PAGE_UPDATE links
 * @nr_head_update:	number of live RB_PAGE_HEAD_UPDATE links
 */
struct rb_head_cpu {
	struct ring_buffer_per_cpu *cpu_buffer;
	unsigned long base_committing;
	unsigned long committing;
	unsigned int nr_update;
	unsigned int nr_head_update;
};

static DEFINE_PER_CPU(struct rb_head_cpu, rb_head_cpu);

static u64 ha_get_env(struct ha_monitor *ha_mon, enum envs_rb_head env, u64 time_ns)
{
	struct rb_head_cpu *cpu = this_cpu_ptr(&rb_head_cpu);

	switch (env) {
	case committing_rb_head:
		return cpu->committing;
	case nr_head_update_rb_head:
		return cpu->nr_head_update;
	case nr_update_rb_head:
		return cpu->nr_update;
	default:
		return ENV_INVALID_VALUE;
	}
}

static bool ha_verify_constraint(struct ha_monitor *ha_mon,
				 enum states curr_state, enum events event,
				 enum states next_state, u64 time_ns)
{
	struct rb_head_cpu *cpu = this_cpu_ptr(&rb_head_cpu);

	if (event == set_update_rb_head) {
		cpu->base_committing = cpu->committing;
		cpu->nr_update = 1;
		cpu->nr_head_update = 0;
		return true;
	}

	if (cpu->committing < cpu->base_committing)
		return false;

	switch (event) {
	case set_update_nested_rb_head:
		if (cpu->committing <= cpu->base_committing)
			return false;
		if (!cpu->nr_head_update)
			return false;
		cpu->nr_update++;
		cpu->nr_head_update--;
		return true;
	case set_head_update_rb_head:
		cpu->nr_head_update++;
		return true;
	case clear_head_update_rb_head:
		if (cpu->nr_head_update <= 1)
			return false;
		cpu->nr_head_update--;
		return true;
	case clear_update_rb_head:
		if (!cpu->nr_update)
			return false;
		cpu->nr_update--;
		return true;
	case clear_last_update_rb_head:
		if (cpu->nr_update != 1 || cpu->nr_head_update != 1)
			return false;
		cpu->nr_update--;
		return true;
	case set_head_rb_head:
		if (cpu->committing != cpu->base_committing)
			return false;
		if (cpu->nr_update || cpu->nr_head_update != 1)
			return false;
		cpu->nr_head_update--;
		return true;
	default:
		return false;
	}
}

static void handle_rb_head_page_set(void *data,
				    struct ring_buffer_per_cpu *cpu_buffer,
				    int old_flag, int new_flag,
				    unsigned long committing, bool reset)
{
	struct rb_head_cpu *cpu = this_cpu_ptr(&rb_head_cpu);

	if (!da_monitor_enabled())
		return;

	/*
	 * A transition was missed due to an NMI, recursive tracing, or an RCU
	 * extended quiescent state. Reset the monitor to re-sync.
	 */
	if (unlikely(reset)) {
		da_monitor_reset(da_get_monitor());
		return;
	}

	if (cpu->cpu_buffer != cpu_buffer) {
		da_monitor_reset(da_get_monitor());
		cpu->cpu_buffer = cpu_buffer;
	}

	cpu->committing = committing;

	switch (new_flag) {
	case RB_PAGE_UPDATE:
		if (old_flag == RB_PAGE_HEAD)
			da_handle_event(set_update_rb_head);
		else
			da_handle_event(set_update_nested_rb_head);
		break;
	case RB_PAGE_HEAD_UPDATE:
		da_handle_event(set_head_update_rb_head);
		break;
	case RB_PAGE_NORMAL:
		/*
		 * Interrupted writer set a stale HEAD_UPDATE link after nested
		 * writers moved the head further away.
		 */
		if (old_flag == RB_PAGE_HEAD_UPDATE) {
			da_handle_event(clear_head_update_rb_head);
			break;
		}

		/*
		 * Last UPDATE link cleared. Enables the outer writer to release
		 * the readers with HEAD_UPDATE -> HEAD on the next transition.
		 */
		if (cpu->nr_update == 1 && cpu->nr_head_update == 1) {
			da_handle_event(clear_last_update_rb_head);
			break;
		}

		da_handle_event(clear_update_rb_head);
		break;
	case RB_PAGE_HEAD:
		da_handle_start_event(set_head_rb_head);
		break;
	}
}

static int enable_rb_head(void)
{
	int retval;

	retval = ha_monitor_init();
	if (retval)
		return retval;

	rv_attach_trace_probe("rb_head", rb_head_page_set_tp, handle_rb_head_page_set);

	return 0;
}

static void disable_rb_head(void)
{
	rv_this.enabled = 0;

	rv_detach_trace_probe("rb_head", rb_head_page_set_tp, handle_rb_head_page_set);

	ha_monitor_destroy();
}

static struct rv_monitor rv_this = {
	.name = "rb_head",
	.description = "ring-buffer head page update state machine.",
	.enable = enable_rb_head,
	.disable = disable_rb_head,
	.reset = da_monitor_reset_all,
	.enabled = 0,
};

static int __init register_rb_head(void)
{
	return rv_register_monitor(&rv_this, &rv_tracing);
}

static void __exit unregister_rb_head(void)
{
	rv_unregister_monitor(&rv_this);
}

module_init(register_rb_head);
module_exit(unregister_rb_head);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("rb_head: ring-buffer head page update state machine.");
