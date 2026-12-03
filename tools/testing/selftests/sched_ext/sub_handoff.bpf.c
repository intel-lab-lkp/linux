// SPDX-License-Identifier: GPL-2.0
/*
 * A cid-form scheduler for the sub_handoff selftest, loaded twice: as the root
 * and as a sub-scheduler on a cgroup.
 *
 * Copyright (c) 2026 Meta Platforms, Inc. and affiliates.
 * Author: Changwoo Min <changwoo@igalia.com>
 */
#include <scx/common.bpf.h>

char _license[] SEC("license") = "GPL";

#define PRIV_MAGIC	0x5c7da7a000000000ULL
#define VTIME_MAGIC	0x5c7d7173e0000000ULL

struct {
	__uint(type, BPF_MAP_TYPE_ARENA);
	__uint(map_flags, BPF_F_MMAPABLE);
	__uint(max_entries, 1 << 4);
} arena SEC(".maps");

u64 __arena_global arena_touch;

/* The task handed between the schedulers, set by user space */
s32 target_pid;

/* ops.enable() calls on the target, and those that saw a value left behind */
u64 nr_enable, nr_stale_priv, nr_stale_vtime;

/* ops.exit_task() calls on the target in which setting bpf_priv succeeded */
u64 nr_exit_set;

UEI_DEFINE(uei);

s32 BPF_STRUCT_OPS(sub_handoff_select_cid, struct task_struct *p, s32 prev_cid,
		   u64 wake_flags)
{
	return prev_cid;
}

void BPF_STRUCT_OPS(sub_handoff_enqueue, struct task_struct *p, u64 enq_flags)
{
	scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, SCX_SLICE_DFL, enq_flags);
}

void BPF_STRUCT_OPS(sub_handoff_enable, struct task_struct *p,
		    struct scx_enable_args *args)
{
	if (p->pid != target_pid)
		return;

	__sync_fetch_and_add(&nr_enable, 1);
	if (p->scx.bpf_priv)
		__sync_fetch_and_add(&nr_stale_priv, 1);
	if (p->scx.dsq_vtime)
		__sync_fetch_and_add(&nr_stale_vtime, 1);

	scx_bpf_task_set_priv(p, PRIV_MAGIC | (u32)p->pid);
}

/*
 * @p is still on this scheduler but no longer enabled. Neither write may reach
 * the scheduler @p moves to.
 */
void BPF_STRUCT_OPS(sub_handoff_exit_task, struct task_struct *p,
		    struct scx_exit_task_args *args)
{
	if (p->pid != target_pid)
		return;

	if (scx_bpf_task_set_priv(p, PRIV_MAGIC | (u32)p->pid))
		__sync_fetch_and_add(&nr_exit_set, 1);
	scx_bpf_task_set_dsq_vtime(p, VTIME_MAGIC);
}

s32 BPF_STRUCT_OPS_SLEEPABLE(sub_handoff_sub_attach,
			     struct scx_sub_attach_args *args)
{
	return 0;
}

s32 BPF_STRUCT_OPS_SLEEPABLE(sub_handoff_init)
{
	arena_touch++;
	return 0;
}

void BPF_STRUCT_OPS(sub_handoff_exit, struct scx_exit_info *ei)
{
	UEI_RECORD(uei, ei);
}

SCX_OPS_CID_DEFINE(sub_handoff_ops,
		   .select_cid		= (void *)sub_handoff_select_cid,
		   .enqueue		= (void *)sub_handoff_enqueue,
		   .enable		= (void *)sub_handoff_enable,
		   .exit_task		= (void *)sub_handoff_exit_task,
		   .sub_attach		= (void *)sub_handoff_sub_attach,
		   .init		= (void *)sub_handoff_init,
		   .exit		= (void *)sub_handoff_exit,
		   .flags		= SCX_OPS_SWITCH_PARTIAL,
		   .name		= "sub_handoff");
