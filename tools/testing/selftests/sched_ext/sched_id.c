// SPDX-License-Identifier: GPL-2.0
/*
 * Test for scx_bpf_sched_id() and scx_bpf_task_sched_id().
 *
 * Copyright (c) 2026 Meta Platforms, Inc. and affiliates.
 * Author: Changwoo Min <changwoo@igalia.com>
 */
#include <bpf/bpf.h>
#include <sched.h>
#include <scx/common.h>
#include <unistd.h>
#include "sched_id.bpf.skel.h"
#include "scx_test.h"

#define SCHED_EXT	7

static int set_policy(int policy)
{
	struct sched_param param = {};

	return sched_setscheduler(0, policy, &param);
}

/* Run probe() on this task and return its result */
static int probe(struct sched_id *skel)
{
	LIBBPF_OPTS(bpf_test_run_opts, topts);

	return bpf_prog_test_run_opts(bpf_program__fd(skel->progs.probe),
				      &topts) ?: topts.retval;
}

/*
 * Load a scheduler, move this task onto it and return the scheduler's id, after
 * checking that the task reports the same owner and that both read 0 once the
 * scheduler is unloaded.
 */
static enum scx_test_status load_and_check(u64 *id)
{
	enum scx_test_status status = SCX_TEST_FAIL;
	struct sched_id *skel;
	struct bpf_link *link;

	skel = sched_id__open();
	SCX_FAIL_IF(!skel, "Failed to open skel");
	SCX_ENUM_INIT(skel);
	SCX_FAIL_IF(sched_id__load(skel), "Failed to load skel");
	skel->bss->target_pid = getpid();

	link = bpf_map__attach_struct_ops(skel->maps.sched_id_ops);
	SCX_FAIL_IF(!link, "Failed to attach struct_ops");

	/* Step 1: The task on SCHED_EXT reports the scheduler as its owner */
	if (set_policy(SCHED_EXT) || probe(skel)) {
		SCX_ERR("Failed to switch to SCHED_EXT and probe");
		goto out;
	}
	*id = skel->bss->probe_sched_id;
	if (!*id || skel->bss->probe_task_sched_id != *id) {
		SCX_ERR("sched_id=%llu task_sched_id=%llu",
			(unsigned long long)*id,
			(unsigned long long)skel->bss->probe_task_sched_id);
		goto out;
	}

	/* Step 2: Both read 0 after the scheduler is unloaded */
	bpf_link__destroy(link);
	link = NULL;
	if (probe(skel) || skel->bss->probe_sched_id ||
	    skel->bss->probe_task_sched_id) {
		SCX_ERR("After unload: sched_id=%llu task_sched_id=%llu",
			(unsigned long long)skel->bss->probe_sched_id,
			(unsigned long long)skel->bss->probe_task_sched_id);
		goto out;
	}

	status = SCX_TEST_PASS;
out:
	set_policy(SCHED_OTHER);
	bpf_link__destroy(link);
	sched_id__destroy(skel);
	return status;
}

static enum scx_test_status run(void *ctx)
{
	u64 id1 = 0, id2 = 0;

	SCX_EQ(load_and_check(&id1), SCX_TEST_PASS);

	/* Step 3: A new instance gets a larger id */
	SCX_EQ(load_and_check(&id2), SCX_TEST_PASS);
	SCX_GT(id2, id1);

	return SCX_TEST_PASS;
}

struct scx_test sched_id = {
	.name = "sched_id",
	.description = "Verify scx_bpf_sched_id() and scx_bpf_task_sched_id()",
	.run = run,
};
REGISTER_SCX_TEST(&sched_id)
