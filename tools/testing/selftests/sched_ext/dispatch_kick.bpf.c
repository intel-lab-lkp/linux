// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2026 Google LLC.
 */
#include <scx/common.bpf.h>

char _license[] SEC("license") = "GPL";

enum {
	DSQ_PULL	= 0,
	DSQ_VICTIM	= 1,
	DSQ_SPINNER	= 2,
};

enum {
	MODE_IDLE		= 0,
	MODE_PREEMPT_KEEP_LAST	= 1,
	MODE_PREEMPT_REFILL	= 2,
	MODE_WAIT		= 3,
};

s32 target_cpu;
s32 pull_cpu;
s32 kick_cpu;

s32 pull_pid;
s32 victim_pid;
s32 spinner_pid;
u32 mode;

u32 trial_seq;
u32 arm_victim;
u32 pull_enqueued;
u32 deq_holding_rq;
u32 deq_released_by_ctrl;
u32 target_in_pull;
u32 victim_enqueued;
u32 wait_kicking;
u32 release_deq;
u32 spinner_running;
u32 victim_sleeping;
u32 pull_sleeping;
u32 victim_ran;
u32 spinner_refilled_ticks;
u32 wait_extra_dispatch;

UEI_DEFINE(uei);

s32 BPF_STRUCT_OPS(dispatch_kick_select_cpu, struct task_struct *p,
		   s32 prev_cpu, u64 wake_flags)
{
	if (p->pid == pull_pid)
		return pull_cpu;

	/*
	 * Wake unrelated tasks on kick_cpu instead of pull_cpu or target_cpu.
	 * A wakeup on pull_cpu takes pull_cpu's rq lock, which ops.dequeue()
	 * holds during a trial. Work on target_cpu can re-run ops.dispatch()
	 * there and hide a lost kick.
	 */
	if ((prev_cpu == pull_cpu || prev_cpu == target_cpu) &&
	    bpf_cpumask_test_cpu(kick_cpu, p->cpus_ptr))
		return kick_cpu;

	return prev_cpu;
}

void BPF_STRUCT_OPS(dispatch_kick_enqueue, struct task_struct *p, u64 enq_flags)
{
	u32 cur_mode = READ_ONCE(mode);
	u32 seq = READ_ONCE(trial_seq);

	if (p->pid == pull_pid) {
		WRITE_ONCE(pull_sleeping, 0);
		if (seq && READ_ONCE(pull_enqueued) != seq) {
			scx_bpf_dsq_insert(p, DSQ_PULL, SCX_SLICE_DFL, enq_flags);
			WRITE_ONCE(pull_enqueued, seq);
			return;
		}
		scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, SCX_SLICE_DFL, enq_flags);
		return;
	}

	if (p->pid == victim_pid) {
		WRITE_ONCE(victim_sleeping, 0);
		if (seq && READ_ONCE(arm_victim) == seq &&
		    READ_ONCE(victim_enqueued) != seq) {
			if (cur_mode == MODE_WAIT) {
				struct task_struct *curr =
					bpf_get_current_task_btf();

				/*
				 * Run under kick_cpu's rq lock (IRQs disabled)
				 * so kick_cpu cannot be preempted between
				 * arming wait_kicking and queueing the
				 * SCX_KICK_WAIT kick. Zeroing curr's slice
				 * ensures the reschedule forced by
				 * kick_cpus_irq_workfn() switches to
				 * victim_pid and releases pull_cpu via
				 * ops.stopping() right before
				 * kick_sync_wait_bal_cb() starts waiting.
				 */
				scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL,
						   SCX_SLICE_DFL, enq_flags);
				WRITE_ONCE(victim_enqueued, seq);
				scx_bpf_task_set_slice(curr, 0);
				WRITE_ONCE(wait_kicking, seq);
				scx_bpf_kick_cpu(target_cpu, SCX_KICK_WAIT);
				return;
			}

			scx_bpf_dsq_insert(p, DSQ_VICTIM, SCX_SLICE_DFL,
					   enq_flags);
			WRITE_ONCE(victim_enqueued, seq);
			scx_bpf_kick_cpu(target_cpu,
					 cur_mode == MODE_IDLE ?
					 SCX_KICK_IDLE : SCX_KICK_PREEMPT);
			return;
		}
		scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, SCX_SLICE_DFL, enq_flags);
		return;
	}

	if (p->pid == spinner_pid) {
		scx_bpf_dsq_insert(p, DSQ_SPINNER, SCX_SLICE_DFL, enq_flags);
		return;
	}

	/* Keep unrelated tasks on their own CPU's local DSQ. */
	scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, SCX_SLICE_DFL, enq_flags);
}

void BPF_STRUCT_OPS(dispatch_kick_dequeue, struct task_struct *p, u64 deq_flags)
{
	u32 seq = READ_ONCE(trial_seq);
	u64 start;
	int i;

	if (p->pid != pull_pid || !seq ||
	    READ_ONCE(pull_enqueued) != seq ||
	    READ_ONCE(deq_holding_rq) == seq)
		return;

	WRITE_ONCE(deq_holding_rq, seq);
	start = bpf_ktime_get_ns();

	/*
	 * Hold pull_cpu's rq lock so target_cpu drops its rq lock inside
	 * scx_bpf_dsq_move_to_local(DSQ_PULL, 0) and blocks here. This gives
	 * the controller a deterministic window to kick target_cpu while
	 * SCX_RQ_IN_DISPATCH is set.
	 */
	bpf_for(i, 0, 8000000) {
		if (READ_ONCE(release_deq) >= seq) {
			WRITE_ONCE(deq_released_by_ctrl, seq);
			break;
		}
		if (bpf_ktime_get_ns() - start > 200000000ULL)
			break;
	}
}

void BPF_STRUCT_OPS(dispatch_kick_quiescent, struct task_struct *p, u64 deq_flags)
{
	if (p->pid == victim_pid)
		WRITE_ONCE(victim_sleeping, 1);
	else if (p->pid == pull_pid)
		WRITE_ONCE(pull_sleeping, 1);
}

void BPF_STRUCT_OPS(dispatch_kick_dispatch, s32 cpu, struct task_struct *prev)
{
	u32 cur_mode = READ_ONCE(mode);
	u32 seq = READ_ONCE(trial_seq);

	if (cpu != target_cpu)
		return;

	if (scx_bpf_dsq_move_to_local(DSQ_VICTIM, 0))
		return;

	if (seq && READ_ONCE(deq_holding_rq) == seq &&
	    READ_ONCE(target_in_pull) != seq) {
		WRITE_ONCE(target_in_pull, seq);
		if (scx_bpf_dsq_move_to_local(DSQ_PULL, 0))
			return;

		if (prev && prev->pid == spinner_pid) {
			if (cur_mode == MODE_PREEMPT_REFILL) {
				scx_bpf_task_set_slice(prev, 200000000ULL);
				return;
			}
			if (cur_mode == MODE_WAIT) {
				scx_bpf_task_set_slice(prev, 500000000ULL);
				return;
			}
		}
	} else if (cur_mode == MODE_WAIT && seq &&
		   prev && prev->pid == spinner_pid &&
		   READ_ONCE(target_in_pull) == seq &&
		   READ_ONCE(release_deq) == seq) {
		/*
		 * SCX_KICK_WAIT must leave @prev's 500 ms slice intact across
		 * the SCX_DSP_RETRY pick, so ops.dispatch() should not re-run
		 * with @prev == spinner.
		 */
		WRITE_ONCE(wait_extra_dispatch, seq);
	}

	if (!seq || READ_ONCE(victim_enqueued) != seq ||
	    READ_ONCE(victim_ran) == seq)
		scx_bpf_dsq_move_to_local(DSQ_SPINNER, 0);
}

void BPF_STRUCT_OPS(dispatch_kick_running, struct task_struct *p)
{
	u32 seq = READ_ONCE(trial_seq);

	if (p->pid == victim_pid && seq &&
	    READ_ONCE(victim_enqueued) == seq)
		WRITE_ONCE(victim_ran, seq);
	else if (p->pid == spinner_pid)
		WRITE_ONCE(spinner_running, 1);
}

void BPF_STRUCT_OPS(dispatch_kick_stopping, struct task_struct *p, bool runnable)
{
	u32 seq = READ_ONCE(trial_seq);

	if (p->pid == spinner_pid)
		WRITE_ONCE(spinner_running, 0);
	else if (READ_ONCE(mode) == MODE_WAIT && seq &&
		 READ_ONCE(wait_kicking) == seq &&
		 scx_bpf_task_cpu(p) == kick_cpu)
		WRITE_ONCE(release_deq, seq);
}

void BPF_STRUCT_OPS(dispatch_kick_tick, struct task_struct *p)
{
	u32 cur_mode = READ_ONCE(mode);
	u32 seq = READ_ONCE(trial_seq);

	if ((cur_mode == MODE_PREEMPT_KEEP_LAST ||
	     cur_mode == MODE_PREEMPT_REFILL) &&
	    p->pid == spinner_pid && seq &&
	    READ_ONCE(victim_enqueued) == seq &&
	    READ_ONCE(release_deq) == seq &&
	    READ_ONCE(victim_ran) != seq &&
	    p->scx.slice > 0)
		__sync_fetch_and_add(&spinner_refilled_ticks, 1);
}

SEC("syscall")
int kick_target(void *ctx)
{
	u64 flags = READ_ONCE(mode) == MODE_IDLE ? 0 : SCX_KICK_PREEMPT;

	scx_bpf_kick_cpu(target_cpu, flags);
	return 0;
}

s32 BPF_STRUCT_OPS_SLEEPABLE(dispatch_kick_init)
{
	s32 ret;

	ret = scx_bpf_create_dsq(DSQ_PULL, -1);
	if (ret)
		return ret;

	ret = scx_bpf_create_dsq(DSQ_VICTIM, -1);
	if (ret)
		return ret;

	return scx_bpf_create_dsq(DSQ_SPINNER, -1);
}

void BPF_STRUCT_OPS(dispatch_kick_exit, struct scx_exit_info *ei)
{
	UEI_RECORD(uei, ei);
}

SEC(".struct_ops.link")
struct sched_ext_ops dispatch_kick_ops = {
	.select_cpu		= (void *)dispatch_kick_select_cpu,
	.enqueue		= (void *)dispatch_kick_enqueue,
	.dequeue		= (void *)dispatch_kick_dequeue,
	.quiescent		= (void *)dispatch_kick_quiescent,
	.dispatch		= (void *)dispatch_kick_dispatch,
	.running		= (void *)dispatch_kick_running,
	.stopping		= (void *)dispatch_kick_stopping,
	.tick			= (void *)dispatch_kick_tick,
	.init			= (void *)dispatch_kick_init,
	.exit			= (void *)dispatch_kick_exit,
	.name			= "dispatch_kick",
};
