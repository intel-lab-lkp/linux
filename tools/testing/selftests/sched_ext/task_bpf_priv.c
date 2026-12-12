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
#include "util.h"

#define SCHED_EXT	7
/* Must match task_bpf_priv.bpf.c */
#define PRIV_MAGIC	0x5c7da7a05c7da7a0ULL
#define INIT_MAGIC	0x5c7d1a175c7d1a17ULL
#define PROBE_VAL	0x9a0be9a0be9a0be0ULL

/* Read this task's value, then set it to PROBE_VAL with no lock held */
static int probe(struct task_bpf_priv *skel)
{
	skel->bss->probe_val = PROBE_VAL;
	return scx_test_run_prog(skel->progs.probe);
}

static enum scx_test_status steps(struct task_bpf_priv *skel,
				  struct bpf_link **link)
{
	int status;
	pid_t pid;

	/*
	 * ops.enable(), ops.disable() and ops.exit_task() store PRIV_MAGIC in
	 * this task's value. Each probe() reads the value and then replaces it
	 * with PROBE_VAL. So a read of PRIV_MAGIC shows one of those ops stored
	 * it since the last probe(), and a read of PROBE_VAL shows none did.
	 */

	/*
	 * Step 0: The scheduler owns this task since it loaded, although the
	 * task isn't on SCHED_EXT yet. The value ops.init_task() staged then
	 * must be there, and probe() must be able to replace it.
	 */
	SCX_FAIL_IF(probe(skel), "Failed to run probe()");
	SCX_EQ(skel->bss->probe_priv, INIT_MAGIC);
	SCX_EQ(skel->bss->probe_set_ret, true);

	/* Step 1: Switch this task to SCHED_EXT */
	SCX_FAIL_IF(scx_test_set_policy(SCHED_EXT),
		    "Failed to switch to SCHED_EXT");

	/*
	 * %SCX_OPS_SWITCH_PARTIAL takes only SCHED_EXT tasks. Switching makes
	 * ops.enable() set the value. probe() must read it back and replace it.
	 */
	SCX_FAIL_IF(probe(skel), "Failed to run probe()");
	SCX_EQ(skel->bss->probe_priv, PRIV_MAGIC);
	SCX_EQ(skel->bss->probe_set_ret, true);

	/* Step 2: Fork a child on SCHED_EXT */
	pid = fork();
	SCX_FAIL_IF(pid < 0, "Failed to fork");
	if (pid == 0)
		_exit(0);
	SCX_FAIL_IF(waitpid(pid, &status, 0) != pid,
		    "Failed to wait for the child");
	SCX_FAIL_IF(!WIFEXITED(status) || WEXITSTATUS(status),
		    "The child failed");

	/*
	 * The child must start with the value its own ops.init_task() staged,
	 * not this task's, which ops.enable() checks. This task's value must be
	 * unchanged, so probe() must read its own earlier store.
	 */
	SCX_FAIL_IF(probe(skel), "Failed to run probe()");
	SCX_EQ(skel->bss->probe_priv, PROBE_VAL);
	SCX_EQ(skel->bss->probe_set_ret, true);

	/* Step 3: Switch this task to SCHED_OTHER */
	SCX_FAIL_IF(scx_test_set_policy(SCHED_OTHER),
		    "Failed to switch to SCHED_OTHER");

	/*
	 * %SCX_OPS_SWITCH_PARTIAL leaves SCHED_OTHER tasks on the fair class.
	 * The task stays on the scheduler, so the value ops.disable() set
	 * survives, and probe() can still set it.
	 */
	SCX_FAIL_IF(probe(skel), "Failed to run probe()");
	SCX_EQ(skel->bss->probe_priv, PRIV_MAGIC);
	SCX_EQ(skel->bss->probe_set_ret, true);

	/*
	 * Step 4: Switch this task back to SCHED_EXT. ops.enable() finds the
	 * value probe() set and sets its own.
	 */
	SCX_FAIL_IF(scx_test_set_policy(SCHED_EXT),
		    "Failed to switch to SCHED_EXT");
	SCX_FAIL_IF(probe(skel), "Failed to run probe()");
	SCX_EQ(skel->bss->probe_priv, PRIV_MAGIC);
	SCX_EQ(skel->bss->probe_set_ret, true);

	/* Step 5: Unload the scheduler */
	SCX_ASSERT_ALIVE(skel, uei);
	bpf_link__destroy(*link);
	*link = NULL;

	/*
	 * The scheduler must exit by unregistration, not by an error. The task
	 * left the scheduler, so the kernel cleared the value after
	 * ops.exit_task(), and probe() must read 0 and fail to set it.
	 */
	SCX_EQ(skel->data->uei.kind, EXIT_KIND(SCX_EXIT_UNREG));
	SCX_FAIL_IF(probe(skel), "Failed to run probe()");
	SCX_EQ(skel->bss->probe_priv, 0);
	SCX_EQ(skel->bss->probe_set_ret, false);

	/*
	 * ops.init_task() ran for this task when the scheduler loaded and for
	 * the child on its fork. Neither had a value yet, and both staged one.
	 */
	SCX_EQ(skel->bss->nr_init, 2);
	SCX_EQ(skel->bss->nr_init_nonzero, 0);
	SCX_EQ(skel->bss->nr_init_set_fail, 0);

	/*
	 * ops.enable() ran twice for this task and once for the child. Each
	 * found a value: the child its staged one, this task the ones probe()
	 * left in steps 0 and 3.
	 */
	SCX_EQ(skel->bss->nr_enable, 3);
	SCX_EQ(skel->bss->nr_enable_zero, 0);
	SCX_EQ(skel->bss->nr_enable_init, 1);
	SCX_EQ(skel->bss->nr_enable_set_fail, 0);

	/*
	 * ops.disable() ran for this task in steps 3 and 5 and once for the
	 * child, and ops.exit_task() ran for this task in step 5 and for the
	 * child. The task was on the scheduler in all of them, so each found
	 * the value and could set it.
	 */
	SCX_EQ(skel->bss->nr_disable, 3);
	SCX_EQ(skel->bss->nr_disable_set_fail, 0);
	SCX_EQ(skel->bss->nr_exit, 2);
	SCX_EQ(skel->bss->nr_exit_zero, 0);
	SCX_EQ(skel->bss->nr_exit_set_fail, 0);

	return SCX_TEST_PASS;
}

static enum scx_test_status run(void *ctx)
{
	enum scx_test_status status = SCX_TEST_FAIL;
	struct task_bpf_priv *skel;
	struct bpf_link *link = NULL;

	/* Only 64-bit kernels have it */
	if (!__COMPAT_has_ksym("scx_bpf_task_set_priv")) {
		printf("SKIP: scx_bpf_task_set_priv() not supported\n");
		return SCX_TEST_SKIP;
	}

	skel = task_bpf_priv__open();
	SCX_FAIL_IF(!skel, "Failed to open skel");
	SCX_ENUM_INIT(skel);
	if (task_bpf_priv__load(skel)) {
		SCX_ERR("Failed to load skel");
		goto out;
	}
	if (bpf_program__assoc_struct_ops(skel->progs.probe,
					  skel->maps.task_bpf_priv_ops, NULL)) {
		SCX_ERR("Failed to associate probe with task_bpf_priv_ops");
		goto out;
	}

	/* Before the attach, so that no op sees target_tgid unset */
	if (scx_test_run_prog(skel->progs.set_target)) {
		SCX_ERR("Failed to set the target");
		goto out;
	}

	/*
	 * Step 0 needs this task outside SCHED_EXT when the scheduler loads, or
	 * ops.enable() replaces the staged value before it's read.
	 */
	if (scx_test_set_policy(SCHED_OTHER)) {
		SCX_ERR("Failed to switch to SCHED_OTHER");
		goto out;
	}

	link = bpf_map__attach_struct_ops(skel->maps.task_bpf_priv_ops);
	if (!link) {
		SCX_ERR("Failed to attach struct_ops");
		goto out;
	}

	status = steps(skel, &link);
	if (status != SCX_TEST_PASS && UEI_EXITED(skel, uei))
		SCX_ERR("Scheduler exited (kind=%llu): %s",
			(unsigned long long)skel->data->uei.kind,
			skel->data->uei.msg);

out:
	/* Restore the policy even if a step failed */
	scx_test_set_policy(SCHED_OTHER);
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
