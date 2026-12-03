// SPDX-License-Identifier: GPL-2.0
/*
 * A BPF program for testing scx_bpf_sched_id() and scx_bpf_task_sched_id().
 *
 * Copyright (c) 2026 Meta Platforms, Inc. and affiliates.
 * Author: Changwoo Min <changwoo@igalia.com>
 */
#include <scx/common.bpf.h>

char _license[] SEC("license") = "GPL";

UEI_DEFINE(uei); /* Error handling */

/* The task to probe, set by user space */
s32 target_pid;

/* Results of the last probe() run, overwritten by every run */
u64 probe_sched_id;
u64 probe_task_sched_id;

void BPF_STRUCT_OPS(sched_id_exit, struct scx_exit_info *ei)
{
	UEI_RECORD(uei, ei);
}

/* Read this scheduler's id and the id of the target task's scheduler */
SEC("syscall")
int probe(void *ctx)
{
	struct task_struct *p;

	p = bpf_task_from_pid(target_pid);
	if (!p)
		return -ESRCH;

	probe_sched_id = scx_bpf_sched_id();
	probe_task_sched_id = scx_bpf_task_sched_id(p);
	bpf_task_release(p);
	return 0;
}

SEC(".struct_ops.link")
struct sched_ext_ops sched_id_ops = {
	.exit			= (void *)sched_id_exit,
	.flags			= SCX_OPS_SWITCH_PARTIAL,
	.name			= "sched_id",
};
