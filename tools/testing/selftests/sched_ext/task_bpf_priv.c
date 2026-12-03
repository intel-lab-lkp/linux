// SPDX-License-Identifier: GPL-2.0
/*
 * Test for p->scx.bpf_priv across class changes, fork and unload.
 *
 * Copyright (c) 2026 Meta Platforms, Inc. and affiliates.
 * Author: Changwoo Min <changwoo@igalia.com>
 */
#include <bpf/bpf.h>
#include <sched.h>
#include <scx/common.h>
#include <sys/wait.h>
#include <unistd.h>
#include "task_bpf_priv.bpf.skel.h"
#include "scx_test.h"

#define SCHED_EXT	7
/* Must match task_bpf_priv.bpf.c */
#define PRIV_MAGIC	0x5c7da7a000000000ULL

static int set_policy(int policy, int prio)
{
	struct sched_param param = { .sched_priority = prio };

	return sched_setscheduler(0, policy, &param);
}

/* Run probe() on this task and return its result */
static int probe(struct task_bpf_priv *skel)
{
	LIBBPF_OPTS(bpf_test_run_opts, topts);

	return bpf_prog_test_run_opts(bpf_program__fd(skel->progs.probe),
				      &topts) ?: topts.retval;
}

static enum scx_test_status steps(struct task_bpf_priv *skel,
				  struct bpf_link **link)
{
	u64 priv = PRIV_MAGIC | (u32)getpid();
	int status;
	pid_t pid;

	skel->bss->target_pid = getpid();

	/* Step 1: Switch this task to SCHED_EXT */
	SCX_EQ(set_policy(SCHED_EXT, 0), 0);

	/*
	 * %SCX_OPS_SWITCH_PARTIAL takes only SCHED_EXT tasks. Switching makes
	 * ops.enable() set the value. probe() must read it back, and its own
	 * set must succeed because the task is enabled.
	 */
	SCX_EQ(probe(skel), 0);
	SCX_EQ(skel->bss->probe_priv, priv);
	SCX_EQ(skel->bss->probe_set_ret, true);

	/* Step 2: Fork a child on SCHED_EXT */
	pid = fork();
	SCX_FAIL_IF(pid < 0, "Failed to fork");
	if (pid == 0)
		_exit(0);
	SCX_EQ(waitpid(pid, &status, 0), pid);

	/*
	 * The child must not inherit the value, which ops.enable() checks for
	 * every task it enables. The fork must leave this task's value intact.
	 */
	SCX_EQ(probe(skel), 0);
	SCX_EQ(skel->bss->probe_priv, priv);
	SCX_EQ(skel->bss->probe_set_ret, true);

	/* Step 3: Switch this task to SCHED_FIFO */
	SCX_EQ(set_policy(SCHED_FIFO, 1), 0);

	/*
	 * Leaving the ext class disables the task, and the kernel clears the
	 * value. probe() must read 0, and its set must fail because the task
	 * is no longer enabled.
	 */
	SCX_EQ(probe(skel), 0);
	SCX_EQ(skel->bss->probe_priv, 0);
	SCX_EQ(skel->bss->probe_set_ret, false);

	/* Step 4: Switch this task back to SCHED_EXT */
	SCX_EQ(set_policy(SCHED_EXT, 0), 0);

	/* ops.enable() runs again and sets the value, as in step 1 */
	SCX_EQ(probe(skel), 0);
	SCX_EQ(skel->bss->probe_priv, priv);
	SCX_EQ(skel->bss->probe_set_ret, true);

	/* Step 5: Unload the scheduler */
	SCX_ASSERT_ALIVE(skel, uei);
	bpf_link__destroy(*link);
	*link = NULL;

	/*
	 * The scheduler must exit by unregistration, not by an error. The task
	 * leaves the ext class, so probe() must read 0 and its set must fail,
	 * as in step 3.
	 */
	SCX_EQ(skel->data->uei.kind, EXIT_KIND(SCX_EXIT_UNREG));
	SCX_EQ(probe(skel), 0);
	SCX_EQ(skel->bss->probe_priv, 0);
	SCX_EQ(skel->bss->probe_set_ret, false);

	/*
	 * ops.enable() ran twice for this task and once for the child. Each
	 * run must have found the value cleared and set it successfully.
	 */
	SCX_EQ(skel->bss->nr_enable, 3);
	SCX_EQ(skel->bss->nr_enable_nonzero, 0);
	SCX_EQ(skel->bss->nr_enable_set_fail, 0);

	return SCX_TEST_PASS;
}

static enum scx_test_status run(void *ctx)
{
	enum scx_test_status status;
	struct task_bpf_priv *skel;
	struct bpf_link *link;

	skel = task_bpf_priv__open();
	SCX_FAIL_IF(!skel, "Failed to open skel");
	SCX_ENUM_INIT(skel);
	SCX_FAIL_IF(task_bpf_priv__load(skel), "Failed to load skel");

	link = bpf_map__attach_struct_ops(skel->maps.task_bpf_priv_ops);
	SCX_FAIL_IF(!link, "Failed to attach struct_ops");

	status = steps(skel, &link);

	/* Restore the policy even if a step failed */
	set_policy(SCHED_OTHER, 0);
	bpf_link__destroy(link);
	task_bpf_priv__destroy(skel);

	return status;
}

struct scx_test task_bpf_priv = {
	.name = "task_bpf_priv",
	.description = "Verify p->scx.bpf_priv across class changes",
	.run = run,
};
REGISTER_SCX_TEST(&task_bpf_priv)
