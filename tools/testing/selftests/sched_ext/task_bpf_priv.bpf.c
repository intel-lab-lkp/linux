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

#define PRIV_MAGIC	0x5c7da7a000000000ULL

/* The task to probe, set by user space */
s32 target_pid;

/* Results of ops.enable() */
u64 nr_enable, nr_enable_nonzero, nr_enable_set_fail;

/* Results of the last probe() run, overwritten by every run */
u64 probe_priv;
bool probe_set_ret;

void BPF_STRUCT_OPS(task_bpf_priv_enable, struct task_struct *p)
{
	/* The value must be cleared whenever a task comes in, forked or not */
	__sync_fetch_and_add(&nr_enable, 1);
	if (p->scx.bpf_priv)
		__sync_fetch_and_add(&nr_enable_nonzero, 1);

	if (!scx_bpf_task_set_priv(p, PRIV_MAGIC | (u32)p->pid))
		__sync_fetch_and_add(&nr_enable_set_fail, 1);
}

void BPF_STRUCT_OPS(task_bpf_priv_exit, struct scx_exit_info *ei)
{
	UEI_RECORD(uei, ei);
}

/* Read the value, then set it again without the rq lock */
SEC("syscall")
int probe(void *ctx)
{
	struct task_struct *p;

	p = bpf_task_from_pid(target_pid);
	if (!p)
		return -ESRCH;

	probe_priv = p->scx.bpf_priv;
	probe_set_ret = scx_bpf_task_set_priv(p, PRIV_MAGIC | (u32)p->pid);
	bpf_task_release(p);
	return 0;
}

SEC(".struct_ops.link")
struct sched_ext_ops task_bpf_priv_ops = {
	.enable			= (void *)task_bpf_priv_enable,
	.exit			= (void *)task_bpf_priv_exit,
	.flags			= SCX_OPS_SWITCH_PARTIAL,
	.name			= "task_bpf_priv",
};
