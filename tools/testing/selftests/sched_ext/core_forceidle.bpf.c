// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2026 Google LLC.
 */
#include <scx/common.bpf.h>

char _license[] SEC("license") = "GPL";

enum {
	PARK_DSQ = 0,
};

enum {
	PHASE_IDLE = 0,
	PHASE_1_VOLUNTARY_IDLE = 1,
	PHASE_2_WAIT_BUSY = 2,
	PHASE_2_VOLUNTARY_BUSY = 3,
	PHASE_3_REAL_FORCEIDLE = 4,
};

struct rq___core {
	struct rq___core *core;
	unsigned int core_forceidle_count;
	unsigned int core_forceidle_occupation;
} __attribute__((preserve_access_index));

s32 sib0;
s32 sib1;

s32 parked_pid;
s32 busy_pid;

u32 phase;
u32 parked_in_dsq;
u32 busy_started;
u32 phase2_armed;
u32 phase2_parked;

u32 phase1_obs;
u32 phase1_spurious_fi;
u32 phase1_zero_occ;

u32 phase2_obs;
u32 phase2_spurious_fi;

u32 phase3_real_fi;

UEI_DEFINE(uei);

static void sample_core_fi(s32 cpu, u32 *fi_cnt, u32 *fi_occ)
{
	struct rq___core *rq = NULL;

	*fi_cnt = 0;
	*fi_occ = 0;

	if (!bpf_core_field_exists(rq->core))
		return;

	rq = (struct rq___core *)bpf_per_cpu_ptr(&runqueues, cpu);
	if (!rq)
		return;

	*fi_cnt = BPF_CORE_READ(rq, core, core_forceidle_count);
	*fi_occ = BPF_CORE_READ(rq, core, core_forceidle_occupation);
}

s32 BPF_STRUCT_OPS(core_forceidle_select_cpu, struct task_struct *p,
		   s32 prev_cpu, u64 wake_flags)
{
	if (p->pid == parked_pid)
		return sib0;
	if (p->pid == busy_pid)
		return sib1;

	return prev_cpu;
}

void BPF_STRUCT_OPS(core_forceidle_enqueue, struct task_struct *p, u64 enq_flags)
{
	u32 ph = phase;

	if (p->pid == parked_pid) {
		if ((ph == PHASE_1_VOLUNTARY_IDLE ||
		     (ph == PHASE_2_VOLUNTARY_BUSY && phase2_armed)) &&
		    (enq_flags & SCX_ENQ_LAST)) {
			scx_bpf_dsq_insert(p, PARK_DSQ, 1000000ULL, enq_flags);
			parked_in_dsq = 1;
			if (ph == PHASE_2_VOLUNTARY_BUSY)
				phase2_parked = 1;
			return;
		}
		scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, 1000000ULL, enq_flags);
		return;
	}

	if (p->pid == busy_pid) {
		scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, SCX_SLICE_DFL, enq_flags);
		return;
	}

	scx_bpf_dsq_insert(p, SCX_DSQ_GLOBAL, SCX_SLICE_DFL, enq_flags);
}

void BPF_STRUCT_OPS(core_forceidle_dispatch, s32 cpu, struct task_struct *prev)
{
	u32 ph = phase;

	if (cpu != sib0)
		return;
	if (ph == PHASE_1_VOLUNTARY_IDLE || ph == PHASE_2_WAIT_BUSY ||
	    (ph == PHASE_2_VOLUNTARY_BUSY && phase2_parked))
		return;
	scx_bpf_dsq_move_to_local(PARK_DSQ, 0);
}

void BPF_STRUCT_OPS(core_forceidle_running, struct task_struct *p)
{
	if (p->pid == parked_pid) {
		parked_in_dsq = 0;
		if (phase == PHASE_2_VOLUNTARY_BUSY)
			phase2_armed = 1;
	} else if (p->pid == busy_pid) {
		busy_started = 1;
	}
}

void BPF_STRUCT_OPS(core_forceidle_update_idle, s32 cpu, bool idle)
{
	u32 fi_cnt, fi_occ;
	u32 ph = phase;

	if (!idle)
		return;

	if (cpu == sib0 && ph == PHASE_1_VOLUNTARY_IDLE && parked_in_dsq) {
		sample_core_fi(cpu, &fi_cnt, &fi_occ);
		__sync_fetch_and_add(&phase1_obs, 1);
		if (fi_cnt) {
			__sync_fetch_and_add(&phase1_spurious_fi, 1);
			if (!fi_occ)
				__sync_fetch_and_add(&phase1_zero_occ, 1);
		}
	} else if (cpu == sib0 && ph == PHASE_2_VOLUNTARY_BUSY &&
		   phase2_parked && parked_in_dsq) {
		sample_core_fi(cpu, &fi_cnt, &fi_occ);
		__sync_fetch_and_add(&phase2_obs, 1);
		if (fi_cnt)
			__sync_fetch_and_add(&phase2_spurious_fi, 1);
	} else if ((cpu == sib0 || cpu == sib1) &&
		   ph == PHASE_3_REAL_FORCEIDLE) {
		sample_core_fi(cpu, &fi_cnt, &fi_occ);
		if (fi_cnt)
			__sync_fetch_and_add(&phase3_real_fi, 1);
	}
}

void BPF_STRUCT_OPS(core_forceidle_tick, struct task_struct *p)
{
	u32 fi_cnt, fi_occ;
	u32 ph = phase;

	if (ph == PHASE_2_VOLUNTARY_BUSY && p->pid == busy_pid) {
		if (parked_in_dsq && !phase2_parked) {
			scx_bpf_kick_cpu(sib0, 0);
		} else if (phase2_parked && parked_in_dsq) {
			sample_core_fi(sib1, &fi_cnt, &fi_occ);
			__sync_fetch_and_add(&phase2_obs, 1);
			if (fi_cnt)
				__sync_fetch_and_add(&phase2_spurious_fi, 1);
		}
	} else if (ph == PHASE_3_REAL_FORCEIDLE &&
		   (p->pid == parked_pid || p->pid == busy_pid)) {
		if (parked_in_dsq)
			scx_bpf_kick_cpu(sib0, 0);
		sample_core_fi(sib0, &fi_cnt, &fi_occ);
		if (fi_cnt)
			__sync_fetch_and_add(&phase3_real_fi, 1);
	}
}

s32 BPF_STRUCT_OPS_SLEEPABLE(core_forceidle_init)
{
	return scx_bpf_create_dsq(PARK_DSQ, -1);
}

void BPF_STRUCT_OPS(core_forceidle_exit, struct scx_exit_info *ei)
{
	UEI_RECORD(uei, ei);
}

SEC(".struct_ops.link")
struct sched_ext_ops core_forceidle_ops = {
	.select_cpu		= (void *)core_forceidle_select_cpu,
	.enqueue		= (void *)core_forceidle_enqueue,
	.dispatch		= (void *)core_forceidle_dispatch,
	.running		= (void *)core_forceidle_running,
	.update_idle		= (void *)core_forceidle_update_idle,
	.tick			= (void *)core_forceidle_tick,
	.init			= (void *)core_forceidle_init,
	.exit			= (void *)core_forceidle_exit,
	.flags			= SCX_OPS_ENQ_LAST | SCX_OPS_KEEP_BUILTIN_IDLE,
	.name			= "core_forceidle",
};
