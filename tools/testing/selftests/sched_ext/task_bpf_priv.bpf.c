// SPDX-License-Identifier: GPL-2.0
/*
 * A BPF program for testing p->scx.bpf_priv.
 *
 * Copyright (c) 2026 Meta Platforms, Inc. and affiliates.
 * Author: Changwoo Min <changwoo@igalia.com>
 */
#include <scx/common.bpf.h>

char _license[] SEC("license") = "GPL";

UEI_DEFINE(uei); /* Error handling */

/*
 * The value every op stores. It doesn't carry the task's pid, which user space
 * sees in its own PID namespace while p->pid is in the initial one.
 */
#define PRIV_MAGIC	0x5c7da7a05c7da7a0ULL
/* The value ops.init_task() stages */
#define INIT_MAGIC	0x5c7d1a175c7d1a17ULL

/*
 * Results of ops.init_task(): calls, those that found a value, those that
 * failed to stage one
 */
u64 nr_init, nr_init_nonzero, nr_init_set_fail;

/*
 * Results of ops.enable(): calls, those that found no value, those that found
 * the value ops.init_task() staged, those that failed to set one
 */
u64 nr_enable, nr_enable_zero, nr_enable_init, nr_enable_set_fail;

/* The test task's tgid, set by set_target() */
s32 target_tgid;

/* The test task's child's tgid, set on its fork and cleared once it exits */
s32 child_tgid;

/*
 * Whether @p is the test task or its child. p->real_parent may be freed by the
 * time ops.exit_task() runs for a reaped task.
 */
static bool is_target(struct task_struct *p)
{
	return p->tgid == target_tgid || (child_tgid && p->tgid == child_tgid);
}

/* Results of ops.disable() and ops.exit_task() */
u64 nr_disable, nr_disable_set_fail, nr_exit, nr_exit_zero, nr_exit_set_fail;

/* The value probe() stores, set by user space */
u64 probe_val;

/* Results of the last probe() run, overwritten by every run */
u64 probe_priv;
bool probe_set_ret;

/*
 * @p isn't on this scheduler yet, and the value set here is staged until it
 * switches over: when the scheduler loads for the test task, and on its fork
 * for the child.
 */
s32 BPF_STRUCT_OPS(task_bpf_priv_init_task, struct task_struct *p,
		   struct scx_init_task_args *args)
{
	struct task_struct *cur = bpf_get_current_task_btf();

	/* The target's fork, with @p the child */
	if (cur != p && cur->tgid == target_tgid)
		child_tgid = p->tgid;

	if (!is_target(p))
		return 0;

	__sync_fetch_and_add(&nr_init, 1);
	if (p->scx.bpf_priv)
		__sync_fetch_and_add(&nr_init_nonzero, 1);
	if (!scx_bpf_task_set_priv(p, INIT_MAGIC))
		__sync_fetch_and_add(&nr_init_set_fail, 1);
	return 0;
}

void BPF_STRUCT_OPS(task_bpf_priv_enable, struct task_struct *p)
{
	if (!is_target(p))
		return;

	__sync_fetch_and_add(&nr_enable, 1);
	if (!p->scx.bpf_priv)
		__sync_fetch_and_add(&nr_enable_zero, 1);
	if (p->scx.bpf_priv == INIT_MAGIC)
		__sync_fetch_and_add(&nr_enable_init, 1);
	if (!scx_bpf_task_set_priv(p, PRIV_MAGIC))
		__sync_fetch_and_add(&nr_enable_set_fail, 1);
}

void BPF_STRUCT_OPS(task_bpf_priv_disable, struct task_struct *p)
{
	if (!is_target(p))
		return;

	__sync_fetch_and_add(&nr_disable, 1);
	if (!scx_bpf_task_set_priv(p, PRIV_MAGIC))
		__sync_fetch_and_add(&nr_disable_set_fail, 1);
}

void BPF_STRUCT_OPS(task_bpf_priv_exit_task, struct task_struct *p,
		    struct scx_exit_task_args *args)
{
	if (!is_target(p))
		return;

	/* @p is still on this scheduler, so the value is still there */
	__sync_fetch_and_add(&nr_exit, 1);
	if (!p->scx.bpf_priv)
		__sync_fetch_and_add(&nr_exit_zero, 1);
	if (!scx_bpf_task_set_priv(p, PRIV_MAGIC))
		__sync_fetch_and_add(&nr_exit_set_fail, 1);

	/* The child is gone, and its PID may be reused */
	if (p->tgid == child_tgid)
		child_tgid = 0;
}

void BPF_STRUCT_OPS(task_bpf_priv_exit, struct scx_exit_info *ei)
{
	UEI_RECORD(uei, ei);
}

/* Record the calling task, the test task, as the target */
SEC("syscall")
int set_target(void *ctx)
{
	target_tgid = bpf_get_current_task_btf()->tgid;
	return 0;
}

/*
 * Read the calling task's value, then set it to probe_val with no lock held.
 * Only BPF_PROG_TEST_RUN from the test runs this program, synchronously in the
 * test task, so the current task is the task under test.
 */
SEC("syscall")
int probe(void *ctx)
{
	struct task_struct *p = bpf_get_current_task_btf();

	probe_priv = p->scx.bpf_priv;
	probe_set_ret = scx_bpf_task_set_priv(p, probe_val);
	return 0;
}

SEC(".struct_ops.link")
struct sched_ext_ops task_bpf_priv_ops = {
	.init_task		= (void *)task_bpf_priv_init_task,
	.enable			= (void *)task_bpf_priv_enable,
	.disable		= (void *)task_bpf_priv_disable,
	.exit_task		= (void *)task_bpf_priv_exit_task,
	.exit			= (void *)task_bpf_priv_exit,
	.flags			= SCX_OPS_SWITCH_PARTIAL,
	.name			= "task_bpf_priv",
};
