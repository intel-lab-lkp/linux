// SPDX-License-Identifier: GPL-2.0
/*
 * Verify that a task handed between a root scheduler and a sub-scheduler
 * arrives with the p->scx.bpf_priv its new scheduler's ops.init_task() staged,
 * and without the bpf_priv and dsq_vtime of the scheduler it left, even when
 * that scheduler writes them from ops.exit_task().
 *
 * Copyright (c) 2026 Meta Platforms, Inc. and affiliates.
 * Author: Changwoo Min <changwoo@igalia.com>
 */
#define _GNU_SOURCE
#include <bpf/bpf.h>
#include <errno.h>
#include <limits.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include <scx/common.h>

#include "cgroup_util.h"
#include "scx_test.h"
#include "util.h"
#include "sub_handoff.bpf.skel.h"

#ifndef SCHED_EXT
#define SCHED_EXT	7
#endif

/* As long as the longest sched_ext watchdog timeout */
#define WAIT_TIMEOUT_MS	30000

struct sub_handoff_ctx {
	struct sub_handoff *root_skel;
	struct sub_handoff *sub_skel;
	char sub_cg[PATH_MAX];
	u64 sub_cgid;
	bool cg_created;
};

/* Wait until *@ptr reaches @val, return its last value */
static u64 wait_u64(u64 *ptr, u64 val)
{
	u64 deadline = scx_test_now_ns() + WAIT_TIMEOUT_MS * 1000000ULL;
	u64 v;

	while ((v = __atomic_load_n(ptr, __ATOMIC_ACQUIRE)) < val &&
	       scx_test_now_ns() < deadline)
		usleep(1000);
	return v;
}

static void cleanup(void *ctx_ptr)
{
	struct sub_handoff_ctx *ctx = ctx_ptr;

	sub_handoff__destroy(ctx->sub_skel);
	sub_handoff__destroy(ctx->root_skel);
	if (ctx->cg_created)
		cg_destroy(ctx->sub_cg);
	free(ctx);
}

static enum scx_test_status setup(void **ctx_ptr)
{
	struct sub_handoff_ctx *ctx;
	char root[PATH_MAX];

	if (!__COMPAT_struct_has_field("sched_ext_ops", "sub_cgroup_id")) {
		printf("SKIP: sub-schedulers not supported\n");
		return SCX_TEST_SKIP;
	}

	if (cg_find_unified_root(root, sizeof(root), NULL)) {
		printf("SKIP: cgroup v2 root not found\n");
		return SCX_TEST_SKIP;
	}

	ctx = calloc(1, sizeof(*ctx));
	SCX_FAIL_IF(!ctx, "Failed to allocate context");

	/*
	 * SCX_ENUM_INIT() exits the process if vmlinux BTF can't be loaded, so
	 * run it before creating the cgroup that would then be left behind.
	 */
	ctx->root_skel = sub_handoff__open();
	ctx->sub_skel = sub_handoff__open();
	if (!ctx->root_skel || !ctx->sub_skel) {
		cleanup(ctx);
		SCX_FAIL("Failed to open skels");
	}
	SCX_ENUM_INIT(ctx->root_skel);
	SCX_ENUM_INIT(ctx->sub_skel);

	if (snprintf(ctx->sub_cg, sizeof(ctx->sub_cg), "%s/scx_sub_handoff_%d",
		     root, getpid()) >= (int)sizeof(ctx->sub_cg)) {
		cleanup(ctx);
		SCX_FAIL("Sub cgroup path too long");
	}
	if (cg_create(ctx->sub_cg)) {
		int err = errno;

		cleanup(ctx);
		SCX_FAIL("Failed to create sub cgroup (%d)", err);
	}
	ctx->cg_created = true;

	ctx->sub_cgid = scx_test_cgroup_id(ctx->sub_cg);
	if (!ctx->sub_cgid) {
		cleanup(ctx);
		SCX_FAIL("Failed to read sub cgroup ID");
	}

	if (sub_handoff__load(ctx->root_skel)) {
		cleanup(ctx);
		SCX_FAIL("Failed to load root skel");
	}

	ctx->sub_skel->struct_ops.sub_handoff_ops->sub_cgroup_id = ctx->sub_cgid;
	if (sub_handoff__load(ctx->sub_skel)) {
		cleanup(ctx);
		SCX_FAIL("Failed to load sub skel");
	}

	*ctx_ptr = ctx;
	return SCX_TEST_PASS;
}

static int set_target(struct sub_handoff *skel, pid_t pid)
{
	skel->bss->target_vpid = pid;
	return scx_test_run_prog(skel->progs.set_target);
}

static enum scx_test_status handoffs(struct sub_handoff_ctx *ctx, pid_t pid,
				     struct bpf_link **root_link,
				     struct bpf_link **sub_link)
{
	struct sub_handoff__bss *root = ctx->root_skel->bss;
	struct sub_handoff__bss *sub = ctx->sub_skel->bss;
	struct sched_param param = {};
	u64 nr_enable;

	SCX_FAIL_IF(set_target(ctx->root_skel, pid),
		    "Failed to set the root's target");
	SCX_FAIL_IF(set_target(ctx->sub_skel, pid),
		    "Failed to set the sub-scheduler's target");

	*root_link = bpf_map__attach_struct_ops(ctx->root_skel->maps.sub_handoff_ops);
	SCX_FAIL_IF(!*root_link, "Failed to attach root scheduler");

	/* Step 1: Move the target to the sub-cgroup */
	SCX_FAIL_IF(cg_enter(ctx->sub_cg, pid), "Failed to move target into sub cgroup");

	/*
	 * %SCX_OPS_SWITCH_PARTIAL takes only SCHED_EXT tasks. Switching the
	 * target makes the root, the only scheduler yet, enable it and set its
	 * bpf_priv.
	 */
	SCX_FAIL_IF(sched_setscheduler(pid, SCHED_EXT, &param),
		    "Failed to switch the target to SCHED_EXT (%d)", errno);
	nr_enable = wait_u64(&root->nr_enable, 1);
	SCX_EQ(nr_enable, 1);

	/* Step 2: Attaching the sub-scheduler hands the target over */
	*sub_link = bpf_map__attach_struct_ops(ctx->sub_skel->maps.sub_handoff_ops);
	if (!*sub_link && errno == EOPNOTSUPP) {
		printf("SKIP: sub-schedulers not supported\n");
		return SCX_TEST_SKIP;
	}
	SCX_FAIL_IF(!*sub_link, "Failed to attach sub scheduler (%d)", errno);

	/*
	 * The sub-scheduler's ops.init_task() runs while the target is still on
	 * the root. It sees the root's bpf_priv and stages its own. The root
	 * then exits the target, and its ops.exit_task() sets bpf_priv and
	 * dsq_vtime. The handoff must replace the former with the staged value
	 * and clear the latter, so the sub-scheduler's ops.enable() must see
	 * only its own staged value.
	 */
	nr_enable = wait_u64(&sub->nr_enable, 1);
	SCX_EQ(nr_enable, 1);
	/* The sub-scheduler's ops.init_task() found the target on the root */
	SCX_GT(root->sched_id, 0);
	SCX_GT(sub->sched_id, root->sched_id);
	SCX_EQ(sub->init_owner_id, root->sched_id);
	SCX_EQ(sub->nr_init, 1);
	SCX_EQ(sub->nr_init_priv, 1);
	SCX_EQ(sub->nr_init_own, 0);
	SCX_EQ(sub->nr_init_set, 1);
	SCX_EQ(root->nr_exit, 1);
	SCX_EQ(root->nr_exit_vtime_fail, 0);
	SCX_EQ(root->nr_exit_set_fail, 0);
	SCX_EQ(sub->nr_enable_unstaged, 0);
	SCX_EQ(sub->nr_stale_vtime, 0);

	/* Step 3: Detaching the sub-scheduler hands the target back */
	SCX_ASSERT_ALIVE(ctx->sub_skel, uei);
	bpf_link__destroy(*sub_link);
	*sub_link = NULL;

	/*
	 * The same checks in the other direction, from the sub-scheduler's
	 * ops.exit_task() to the root's second ops.enable(). The root's counters
	 * also cover its first ops.init_task() and ops.enable(), when it loaded
	 * and in step 1, where the target had no bpf_priv yet and the root's
	 * staged value was installed when it loaded.
	 */
	nr_enable = wait_u64(&root->nr_enable, 2);
	SCX_EQ(nr_enable, 2);
	SCX_FAIL_IF(!SCX_TIMED_WAIT_UEI(ctx->sub_skel, uei, WAIT_TIMEOUT_MS),
		    "Sub-scheduler didn't exit");
	SCX_EQ(ctx->sub_skel->data->uei.kind, EXIT_KIND(SCX_EXIT_UNREG));
	SCX_EQ(root->nr_enable_set_fail, 0);
	SCX_EQ(sub->nr_enable_set_fail, 0);
	/* The root's second ops.init_task() found the target on the sub-scheduler */
	SCX_EQ(root->init_owner_id, sub->sched_id);
	SCX_EQ(root->nr_init, 2);
	SCX_EQ(root->nr_init_priv, 1);
	SCX_EQ(root->nr_init_own, 0);
	SCX_EQ(root->nr_init_set, 2);
	SCX_EQ(sub->nr_exit, 1);
	SCX_EQ(sub->nr_exit_vtime_fail, 0);
	SCX_EQ(sub->nr_exit_set_fail, 0);
	SCX_EQ(root->nr_enable_unstaged, 0);
	SCX_EQ(root->nr_stale_vtime, 0);
	SCX_EQ(root->nr_enable_not_own, 0);
	SCX_EQ(sub->nr_enable_not_own, 0);

	/* Neither handoff may have made the root exit with an error */
	SCX_ASSERT_ALIVE(ctx->root_skel, uei);
	return SCX_TEST_PASS;
}

static enum scx_test_status run(void *ctx_ptr)
{
	struct sub_handoff_ctx *ctx = ctx_ptr;
	struct bpf_link *root_link = NULL, *sub_link = NULL;
	enum scx_test_status status;
	int wstatus;
	pid_t pid;

	/*
	 * The target stays stopped, off the runqueue, through the handoffs and
	 * exits when continued. waitpid() works in any PID namespace, unlike
	 * /proc, which may belong to another one.
	 */
	pid = fork();
	SCX_FAIL_IF(pid < 0, "Failed to fork target (%d)", errno);
	if (pid == 0) {
		raise(SIGSTOP);
		_exit(0);
	}

	if (waitpid(pid, &wstatus, WUNTRACED) == pid && WIFSTOPPED(wstatus)) {
		status = handoffs(ctx, pid, &root_link, &sub_link);
	} else {
		SCX_ERR("Target didn't stop");
		status = SCX_TEST_FAIL;
	}
	if (status != SCX_TEST_PASS && UEI_EXITED(ctx->root_skel, uei))
		SCX_ERR("Root scheduler exited (kind=%llu): %s",
			(unsigned long long)ctx->root_skel->data->uei.kind,
			ctx->root_skel->data->uei.msg);
	if (status != SCX_TEST_PASS && UEI_EXITED(ctx->sub_skel, uei))
		SCX_ERR("Sub-scheduler exited (kind=%llu): %s",
			(unsigned long long)ctx->sub_skel->data->uei.kind,
			ctx->sub_skel->data->uei.msg);

	bpf_link__destroy(sub_link);
	bpf_link__destroy(root_link);
	kill(pid, SIGCONT);
	waitpid(pid, NULL, 0);
	return status;
}

struct scx_test sub_handoff = {
	.name = "sub_handoff",
	.description = "Verify that sub-scheduler handoffs reset the task fields",
	.setup = setup,
	.run = run,
	.cleanup = cleanup,
};
REGISTER_SCX_TEST(&sub_handoff)
