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
#define INIT_MAGIC	0x5c7d1a1700000000ULL
#define VTIME_MAGIC	0x5c7d7173e0000000ULL

struct {
	__uint(type, BPF_MAP_TYPE_ARENA);
	__uint(map_flags, BPF_F_MMAPABLE);
	__uint(max_entries, 1 << 4);
} arena SEC(".maps");

u64 __arena_global arena_touch;

/* The task handed between the schedulers, set by set_target() */
s32 target_pid;

/* The same task's pid in user space's PID namespace, set by user space */
s32 target_vpid;

/*
 * ops.enable() calls on the target, those that didn't find the bpf_priv this
 * scheduler's ops.init_task() staged, and those that saw a dsq_vtime left
 * behind
 */
u64 nr_enable, nr_enable_unstaged, nr_stale_vtime;

/* Failed writes that the checks above depend on */
u64 nr_enable_set_fail, nr_exit_vtime_fail;

/* ops.exit_task() calls on the target, and those that failed to set bpf_priv */
u64 nr_exit, nr_exit_set_fail;

/*
 * ops.init_task() calls on the target, those that saw a bpf_priv, those that
 * found the target on this scheduler, and those that set bpf_priv
 */
u64 nr_init, nr_init_priv, nr_init_own, nr_init_set;

/* This scheduler's id, and the target's owner id at ops.init_task() */
u64 sched_id, init_owner_id;

/* ops.enable() calls that didn't find the target on this scheduler */
u64 nr_enable_not_own;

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

	if (scx_task_sched_id(p) != scx_bpf_sched_id())
		__sync_fetch_and_add(&nr_enable_not_own, 1);
	if (p->scx.bpf_priv != (INIT_MAGIC | sched_id))
		__sync_fetch_and_add(&nr_enable_unstaged, 1);
	if (p->scx.dsq_vtime)
		__sync_fetch_and_add(&nr_stale_vtime, 1);

	if (!scx_bpf_task_set_priv(p, PRIV_MAGIC | (u32)p->pid))
		__sync_fetch_and_add(&nr_enable_set_fail, 1);
	__sync_fetch_and_add(&nr_enable, 1);
}

/*
 * @p is not on this scheduler yet. On a handoff, it is still on the other
 * scheduler, whose bpf_priv this sees. The value set here is staged and must
 * reach this scheduler's ops.enable().
 */
s32 BPF_STRUCT_OPS(sub_handoff_init_task, struct task_struct *p,
		   struct scx_init_task_args *args)
{
	u64 owner;

	if (p->pid != target_pid)
		return 0;

	__sync_fetch_and_add(&nr_init, 1);
	if (p->scx.bpf_priv)
		__sync_fetch_and_add(&nr_init_priv, 1);
	owner = scx_task_sched_id(p);
	init_owner_id = owner;
	if (owner == scx_bpf_sched_id())
		__sync_fetch_and_add(&nr_init_own, 1);
	if (scx_bpf_task_set_priv(p, INIT_MAGIC | sched_id))
		__sync_fetch_and_add(&nr_init_set, 1);
	return 0;
}

/*
 * @p is still on this scheduler, so both writes succeed. Neither may reach the
 * scheduler @p moves to.
 */
void BPF_STRUCT_OPS(sub_handoff_exit_task, struct task_struct *p,
		    struct scx_exit_task_args *args)
{
	if (p->pid != target_pid)
		return;

	__sync_fetch_and_add(&nr_exit, 1);
	if (!scx_bpf_task_set_priv(p, PRIV_MAGIC | (u32)p->pid))
		__sync_fetch_and_add(&nr_exit_set_fail, 1);
	if (!scx_bpf_task_set_dsq_vtime(p, VTIME_MAGIC))
		__sync_fetch_and_add(&nr_exit_vtime_fail, 1);
}

s32 BPF_STRUCT_OPS_SLEEPABLE(sub_handoff_sub_attach,
			     struct scx_sub_attach_args *args)
{
	return 0;
}

s32 BPF_STRUCT_OPS_SLEEPABLE(sub_handoff_init)
{
	arena_touch++;
	sched_id = scx_bpf_sched_id();
	return 0;
}

void BPF_STRUCT_OPS(sub_handoff_exit, struct scx_exit_info *ei)
{
	UEI_RECORD(uei, ei);
}

struct task_struct *bpf_task_from_vpid(s32 vpid) __ksym;

/* p->pid is in the initial PID namespace, which user space may not be in */
SEC("syscall")
int set_target(void *ctx)
{
	struct task_struct *p = bpf_task_from_vpid(target_vpid);

	if (!p)
		return -ESRCH;
	target_pid = p->pid;
	bpf_task_release(p);
	return 0;
}

SCX_OPS_CID_DEFINE(sub_handoff_ops,
		   .select_cid		= (void *)sub_handoff_select_cid,
		   .enqueue		= (void *)sub_handoff_enqueue,
		   .init_task		= (void *)sub_handoff_init_task,
		   .enable		= (void *)sub_handoff_enable,
		   .exit_task		= (void *)sub_handoff_exit_task,
		   .sub_attach		= (void *)sub_handoff_sub_attach,
		   .init		= (void *)sub_handoff_init,
		   .exit		= (void *)sub_handoff_exit,
		   .flags		= SCX_OPS_SWITCH_PARTIAL,
		   .name		= "sub_handoff");
