// SPDX-License-Identifier: GPL-2.0
/*
 * Detect %SCX_ENQ_IMMED tasks left behind on a local DSQ while a higher class
 * task runs on the CPU.
 *
 * The scheduler runs in partial mode so that only the test's SCHED_EXT tasks
 * are affected. The task identified by immed_pid is always inserted into its
 * local DSQ with %SCX_ENQ_IMMED. When it gets reenqueued, it's parked on
 * PARK_DSQ and moved back with %SCX_ENQ_IMMED the next time test_cpu
 * dispatches.
 *
 * The sched_switch tracepoint records when test_cpu starts running a higher
 * class task and counts a hazard when rt_pid starts with the IMMED task on the
 * local DSQ. If the IMMED task stays there for more than strand_thresh_ns while
 * a higher class task runs, it got stranded. This is accounted when either the
 * IMMED task leaves the local DSQ or the higher class task is switched out,
 * whichever comes first.
 *
 * Copyright (c) 2026 Google LLC.
 */

#include <scx/common.bpf.h>

char _license[] SEC("license") = "GPL";

#define SCHED_EXT	7
#define MAX_RT_PRIO	100
#define PARK_DSQ	0

/* set by userspace */
const volatile s32 test_cpu = -1;
const volatile u64 strand_thresh_ns = 5 * 1000 * 1000;
s32 immed_pid;		/* inserted into the local DSQ with IMMED */
s32 rt_pid;		/* RT task taking over the forced idle test_cpu */

/* immed_pid has been on test_cpu's local DSQ with IMMED since */
u64 immed_since;
/* test_cpu has been running a higher class task since */
u64 higher_since;
/* rt_pid has exited and was switched out, its run has been accounted */
u32 rt_exited;

u64 nr_immed_inserts;
u64 nr_immed_reenqs;
u64 nr_hazards;
u64 nr_strands;
u64 max_strand_ns;

UEI_DEFINE(uei);

static bool is_higher(struct task_struct *p)
{
	return p->pid && (p->policy != SCHED_EXT || p->prio < MAX_RT_PRIO);
}

/*
 * Account how long the IMMED task sat on the local DSQ while a higher class
 * task ran. Called when either ends. Everything runs under test_cpu's rq lock.
 */
static void account_strand(u64 now)
{
	u64 since = immed_since, dur;

	if (!since || !higher_since)
		return;
	if (since < higher_since)
		since = higher_since;
	if (now <= since)
		return;

	dur = now - since;
	if (dur > strand_thresh_ns)
		__sync_fetch_and_add(&nr_strands, 1);
	if (dur > max_strand_ns)
		max_strand_ns = dur;
}

s32 BPF_STRUCT_OPS(immed_strand_select_cpu, struct task_struct *p,
		   s32 prev_cpu, u64 wake_flags)
{
	/* no direct dispatch, every enqueue goes through ops.enqueue() */
	return prev_cpu;
}

void BPF_STRUCT_OPS(immed_strand_enqueue, struct task_struct *p, u64 enq_flags)
{
	if (p->pid != immed_pid || scx_bpf_task_cpu(p) != test_cpu) {
		scx_bpf_dsq_insert(p, SCX_DSQ_GLOBAL, SCX_SLICE_DFL, enq_flags);
		return;
	}

	if (enq_flags & SCX_ENQ_REENQ) {
		account_strand(bpf_ktime_get_ns());
		immed_since = 0;
		__sync_fetch_and_add(&nr_immed_reenqs, 1);
		scx_bpf_dsq_insert(p, PARK_DSQ, SCX_SLICE_DFL, enq_flags);
		return;
	}

	/* cleared by ops.running() or by the reenqueue */
	immed_since = bpf_ktime_get_ns();
	__sync_fetch_and_add(&nr_immed_inserts, 1);
	scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, SCX_SLICE_DFL,
			   enq_flags | SCX_ENQ_IMMED);
}

void BPF_STRUCT_OPS(immed_strand_dispatch, s32 cpu, struct task_struct *prev)
{
	if (cpu != test_cpu)
		return;

	/*
	 * Only immed_pid is ever parked. If the IMMED insertion gets rejected,
	 * the reenqueue is deferred and clears immed_since afterwards.
	 */
	if (scx_bpf_dsq_move_to_local(PARK_DSQ, SCX_ENQ_IMMED)) {
		immed_since = bpf_ktime_get_ns();
		__sync_fetch_and_add(&nr_immed_inserts, 1);
	}
}

void BPF_STRUCT_OPS(immed_strand_running, struct task_struct *p)
{
	/*
	 * This runs from the pick, before the sched_switch tracepoint for the
	 * outgoing higher class task.
	 */
	if (p->pid == immed_pid && scx_bpf_task_cpu(p) == test_cpu) {
		account_strand(bpf_ktime_get_ns());
		immed_since = 0;
	}
}

s32 BPF_STRUCT_OPS_SLEEPABLE(immed_strand_init)
{
	return scx_bpf_create_dsq(PARK_DSQ, -1);
}

void BPF_STRUCT_OPS(immed_strand_exit, struct scx_exit_info *ei)
{
	UEI_RECORD(uei, ei);
}

SEC("tp_btf/sched_switch")
int BPF_PROG(immed_strand_sched_switch, bool preempt, struct task_struct *prev,
	     struct task_struct *next, unsigned int prev_state)
{
	u64 now;

	if (bpf_get_smp_processor_id() != test_cpu)
		return 0;

	now = bpf_ktime_get_ns();

	if (higher_since) {
		account_strand(now);
		higher_since = 0;
	}

	/*
	 * waitpid() can return before the exiting rt_pid gets switched out.
	 * Let userspace wait for the accounting above. The cmpxchg is fully
	 * ordered, so the counters are visible once rt_exited is.
	 */
	if (prev->pid == rt_pid && prev->exit_state)
		__sync_val_compare_and_swap(&rt_exited, 0, 1);

	if (is_higher(next)) {
		higher_since = now;
		if (immed_since && next->pid == rt_pid)
			__sync_fetch_and_add(&nr_hazards, 1);
	}

	return 0;
}

SEC(".struct_ops.link")
struct sched_ext_ops immed_strand_ops = {
	.select_cpu		= (void *)immed_strand_select_cpu,
	.enqueue		= (void *)immed_strand_enqueue,
	.dispatch		= (void *)immed_strand_dispatch,
	.running		= (void *)immed_strand_running,
	.init			= (void *)immed_strand_init,
	.exit			= (void *)immed_strand_exit,
	.flags			= SCX_OPS_SWITCH_PARTIAL,
	.name			= "immed_strand",
	.timeout_ms		= 10000,
};
