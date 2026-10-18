// SPDX-License-Identifier: GPL-2.0
/*
 * Track ops.cpu_acquire/release() and verify that they reliably reflect
 * whether each CPU is available to the BPF scheduler.
 *
 * A CPU is available while it runs an SCX task or the idle task. In full
 * switch mode, every task with a normal priority is an SCX task and a CPU must
 * be released iff the task running on it has an RT or deadline priority. This
 * includes the stop task and PI-boosted tasks. In partial mode, only
 * tasks with a normal priority and the SCHED_EXT policy are SCX tasks.
 *
 * The sched_switch tracepoint fires after the pick with the rq locked and
 * checks that the state reported through the callbacks matches the incoming
 * task.
 */

#include <scx/common.bpf.h>

char _license[] SEC("license") = "GPL";

#define MAX_CPUS	1024
#define NR_REASONS	8
#define MAX_RT_PRIO	100
#define SCHED_EXT	7

/* set by userspace */
const volatile u32 nr_cpus;
u32 hog_tgid;			/* tasks of this tgid get an infinite slice */
bool reenq_enabled;		/* cpu_release() of reenq_cpu calls v1 reenqueue */
s32 reenq_cpu;
bool check_enabled;		/* enables the sched_switch invariant checker */
bool partial;			/* cpu_avail_partial_ops is attached */
bool hp_busy;			/* hp_cpu is being hotplugged, don't check it */
s32 hp_cpu;

/* state as reported by the callbacks, every CPU starts released */
bool acquired[MAX_CPUS];
bool offline[MAX_CPUS];
/* don't check the invariant until the first acquire after ops.cpu_online() */
bool online_pending[MAX_CPUS];

u64 nr_acquires[MAX_CPUS];
u64 nr_releases[MAX_CPUS];
u64 nr_reasons[MAX_CPUS][NR_REASONS];
u64 nr_remote_releases[MAX_CPUS];	/* invoked from another CPU */
u64 nr_idle_releases[MAX_CPUS];		/* invoked from the idle task */
u64 nr_idle_switches[MAX_CPUS];		/* context switches to idle */
u64 nr_hog_fair_releases[MAX_CPUS];	/* FAIR releases preempting the hog */

u64 nr_dbl_acquires;
u64 nr_dbl_releases;
u64 nr_offline_cbs;			/* between cpu_offline() and cpu_online() */
u64 nr_checks;
u64 nr_violations;
s32 violation_cpu;
s32 violation_pid;
s32 violation_prio;
bool violation_acquired;

/* legacy v1 scx_bpf_reenqueue_local() results */
u64 nr_reenq_calls;
u64 nr_reenq_remote;			/* invoked from another CPU */
u64 nr_reenq_tasks;
u64 nr_reenq_remote_tasks;		/* tasks re-enqueued by remote calls */
u64 nr_reenq_enqueues;			/* ops.enqueue() with SCX_ENQ_REENQ */

static __always_inline bool cpu_ok(s32 cpu)
{
	return cpu >= 0 && cpu < MAX_CPUS && cpu < nr_cpus;
}

void BPF_STRUCT_OPS(cpu_avail_enqueue, struct task_struct *p, u64 enq_flags)
{
	u64 slice = SCX_SLICE_DFL;

	if (enq_flags & SCX_ENQ_REENQ)
		__sync_fetch_and_add(&nr_reenq_enqueues, 1);

	if (hog_tgid && p->tgid == hog_tgid)
		slice = SCX_SLICE_INF;

	/* queue pinned tasks on the local DSQ of the CPU they're enqueued on */
	if (p->nr_cpus_allowed == 1)
		scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, slice, enq_flags);
	else
		scx_bpf_dsq_insert(p, SCX_DSQ_GLOBAL, slice, enq_flags);
}

void BPF_STRUCT_OPS(cpu_avail_cpu_acquire, s32 cpu,
		    struct scx_cpu_acquire_args *args)
{
	if (!cpu_ok(cpu))
		return;

	if (offline[cpu])
		__sync_fetch_and_add(&nr_offline_cbs, 1);
	if (acquired[cpu])
		__sync_fetch_and_add(&nr_dbl_acquires, 1);

	acquired[cpu] = true;
	online_pending[cpu] = false;
	__sync_fetch_and_add(&nr_acquires[cpu], 1);
}

void BPF_STRUCT_OPS(cpu_avail_cpu_release, s32 cpu,
		    struct scx_cpu_release_args *args)
{
	struct task_struct *cur = bpf_get_current_task_btf();
	bool remote = bpf_get_smp_processor_id() != cpu;
	u32 reason = args->reason;

	if (!cpu_ok(cpu))
		return;

	if (offline[cpu])
		__sync_fetch_and_add(&nr_offline_cbs, 1);
	if (!acquired[cpu])
		__sync_fetch_and_add(&nr_dbl_releases, 1);

	acquired[cpu] = false;
	__sync_fetch_and_add(&nr_releases[cpu], 1);
	if (reason < NR_REASONS)
		__sync_fetch_and_add(&nr_reasons[cpu][reason], 1);

	if (remote)
		__sync_fetch_and_add(&nr_remote_releases[cpu], 1);
	else if (cur->pid == 0)
		__sync_fetch_and_add(&nr_idle_releases[cpu], 1);
	else if (hog_tgid && cur->tgid == hog_tgid &&
		 reason == SCX_CPU_PREEMPT_FAIR)
		__sync_fetch_and_add(&nr_hog_fair_releases[cpu], 1);

	if (reenq_enabled && cpu == reenq_cpu) {
		u32 nr = scx_bpf_reenqueue_local___v1();

		__sync_fetch_and_add(&nr_reenq_calls, 1);
		__sync_fetch_and_add(&nr_reenq_tasks, nr);
		if (remote) {
			__sync_fetch_and_add(&nr_reenq_remote, 1);
			__sync_fetch_and_add(&nr_reenq_remote_tasks, nr);
		}
	}
}

void BPF_STRUCT_OPS(cpu_avail_cpu_online, s32 cpu)
{
	if (!cpu_ok(cpu))
		return;

	offline[cpu] = false;
	online_pending[cpu] = true;
}

void BPF_STRUCT_OPS(cpu_avail_cpu_offline, s32 cpu)
{
	if (!cpu_ok(cpu))
		return;

	/* ops.cpu_offline() implies release */
	acquired[cpu] = false;
	offline[cpu] = true;
}

SEC("tp_btf/sched_switch")
int BPF_PROG(cpu_avail_sched_switch, bool preempt, struct task_struct *prev,
	     struct task_struct *next, unsigned int prev_state)
{
	s32 cpu = bpf_get_smp_processor_id();
	bool avail;

	if (!cpu_ok(cpu))
		return 0;

	if (next->pid == 0)
		__sync_fetch_and_add(&nr_idle_switches[cpu], 1);

	if (!check_enabled || offline[cpu] || online_pending[cpu] ||
	    (hp_busy && cpu == hp_cpu))
		return 0;

	avail = next->pid == 0 ||
		(next->prio >= MAX_RT_PRIO &&
		 (!partial || next->policy == SCHED_EXT));

	__sync_fetch_and_add(&nr_checks, 1);
	if (acquired[cpu] != avail &&
	    __sync_fetch_and_add(&nr_violations, 1) == 0) {
		violation_cpu = cpu;
		violation_pid = next->pid;
		violation_prio = next->prio;
		violation_acquired = acquired[cpu];
	}

	return 0;
}

SEC(".struct_ops.link")
struct sched_ext_ops cpu_avail_ops = {
	.enqueue		= (void *)cpu_avail_enqueue,
	.cpu_acquire		= (void *)cpu_avail_cpu_acquire,
	.cpu_release		= (void *)cpu_avail_cpu_release,
	.cpu_online		= (void *)cpu_avail_cpu_online,
	.cpu_offline		= (void *)cpu_avail_cpu_offline,
	.name			= "cpu_avail",
	.timeout_ms		= 10000,
};

SEC(".struct_ops.link")
struct sched_ext_ops cpu_avail_partial_ops = {
	.enqueue		= (void *)cpu_avail_enqueue,
	.cpu_acquire		= (void *)cpu_avail_cpu_acquire,
	.cpu_release		= (void *)cpu_avail_cpu_release,
	.cpu_online		= (void *)cpu_avail_cpu_online,
	.cpu_offline		= (void *)cpu_avail_cpu_offline,
	.flags			= SCX_OPS_SWITCH_PARTIAL,
	.name			= "cpu_avail_partial",
	.timeout_ms		= 10000,
};
