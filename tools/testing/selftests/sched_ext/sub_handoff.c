// SPDX-License-Identifier: GPL-2.0
/*
 * Verify that a task handed between a root scheduler and a sub-scheduler
 * arrives without the p->scx.bpf_priv and dsq_vtime of the scheduler it left,
 * even when that scheduler writes them from ops.exit_task().
 *
 * Copyright (c) 2026 Meta Platforms, Inc. and affiliates.
 * Author: Changwoo Min <changwoo@igalia.com>
 */
#define _GNU_SOURCE
#include <bpf/bpf.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <scx/common.h>

#include "cgroup_util.h"
#include "scx_test.h"
#include "sub_handoff.bpf.skel.h"

#ifndef SCHED_EXT
#define SCHED_EXT	7
#endif

#define WAIT_TIMEOUT_MS	1000

struct sub_handoff_ctx {
	struct sub_handoff *root_skel;
	struct sub_handoff *sub_skel;
	char sub_cg[PATH_MAX];
	u64 sub_cgid;
	bool cg_created;
};

static u64 get_cgroup_id(const char *path)
{
	union {
		u64 id;
		unsigned char bytes[8];
	} id = {};
	struct file_handle *handle;
	int mount_id, ret;

	handle = calloc(1, sizeof(*handle) + sizeof(id));
	if (!handle)
		return 0;
	handle->handle_bytes = sizeof(id);
	ret = name_to_handle_at(AT_FDCWD, path, handle, &mount_id, 0);
	if (!ret && handle->handle_bytes == sizeof(id))
		memcpy(id.bytes, handle->f_handle, sizeof(id));
	free(handle);

	return ret ? 0 : id.id;
}

static u64 now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (u64)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

/* Wait until *@ptr reaches @val, return its last value */
static u64 wait_u64(u64 *ptr, u64 val)
{
	u64 deadline = now_ns() + WAIT_TIMEOUT_MS * 1000000ULL;
	u64 v;

	while ((v = __atomic_load_n(ptr, __ATOMIC_ACQUIRE)) < val &&
	       now_ns() < deadline)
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

static struct sub_handoff *open_and_load(u64 sub_cgid)
{
	struct sub_handoff *skel;

	skel = sub_handoff__open();
	if (!skel)
		return NULL;
	SCX_ENUM_INIT(skel);
	skel->struct_ops.sub_handoff_ops->sub_cgroup_id = sub_cgid;
	if (sub_handoff__load(skel)) {
		sub_handoff__destroy(skel);
		return NULL;
	}
	return skel;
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

	if (snprintf(ctx->sub_cg, sizeof(ctx->sub_cg), "%s/scx_sub_handoff_%d",
		     root, getpid()) >= (int)sizeof(ctx->sub_cg)) {
		cleanup(ctx);
		SCX_FAIL("Sub cgroup path too long");
	}
	if (cg_create(ctx->sub_cg)) {
		cleanup(ctx);
		SCX_FAIL("Failed to create sub cgroup (%d)", errno);
	}
	ctx->cg_created = true;

	ctx->sub_cgid = get_cgroup_id(ctx->sub_cg);
	if (!ctx->sub_cgid) {
		cleanup(ctx);
		SCX_FAIL("Failed to read sub cgroup ID");
	}

	ctx->root_skel = open_and_load(0);
	if (!ctx->root_skel) {
		cleanup(ctx);
		SCX_FAIL("Failed to load root skel");
	}

	ctx->sub_skel = open_and_load(ctx->sub_cgid);
	if (!ctx->sub_skel) {
		cleanup(ctx);
		SCX_FAIL("Failed to load sub skel");
	}

	*ctx_ptr = ctx;
	return SCX_TEST_PASS;
}

static enum scx_test_status handoffs(struct sub_handoff_ctx *ctx, pid_t pid,
				     struct bpf_link **root_link,
				     struct bpf_link **sub_link)
{
	struct sub_handoff__bss *root = ctx->root_skel->bss;
	struct sub_handoff__bss *sub = ctx->sub_skel->bss;
	struct sched_param param = {};

	root->target_pid = pid;
	sub->target_pid = pid;

	*root_link = bpf_map__attach_struct_ops(ctx->root_skel->maps.sub_handoff_ops);
	SCX_FAIL_IF(!*root_link, "Failed to attach root scheduler");

	/* Step 1: Move the target to the sub-cgroup */
	SCX_FAIL_IF(cg_enter(ctx->sub_cg, pid), "Failed to move target into sub cgroup");

	/*
	 * %SCX_OPS_SWITCH_PARTIAL takes only SCHED_EXT tasks. Switching the
	 * target makes the root, the only scheduler yet, enable it and set its
	 * bpf_priv.
	 */
	SCX_EQ(sched_setscheduler(pid, SCHED_EXT, &param), 0);
	SCX_EQ(wait_u64(&root->nr_enable, 1), 1);

	/* Step 2: Attaching the sub-scheduler hands the target over */
	*sub_link = bpf_map__attach_struct_ops(ctx->sub_skel->maps.sub_handoff_ops);
	if (!*sub_link && errno == EOPNOTSUPP) {
		printf("SKIP: CONFIG_EXT_SUB_SCHED not enabled\n");
		return SCX_TEST_SKIP;
	}
	SCX_FAIL_IF(!*sub_link, "Failed to attach sub scheduler (%d)", errno);

	/*
	 * The root exits the target before the sub-scheduler enables it. The
	 * root's ops.exit_task() tries to set bpf_priv, which must fail because
	 * the target is no longer enabled. It also sets dsq_vtime, which the
	 * kernel must clear afterwards. Both fields start at 0 on a clean
	 * handoff, so the sub-scheduler's ops.enable() must see neither.
	 */
	SCX_EQ(wait_u64(&sub->nr_enable, 1), 1);
	SCX_EQ(root->nr_exit_set, 0);
	SCX_EQ(sub->nr_stale_priv, 0);
	SCX_EQ(sub->nr_stale_vtime, 0);

	/* Step 3: Detaching the sub-scheduler hands the target back */
	bpf_link__destroy(*sub_link);
	*sub_link = NULL;

	/*
	 * The same checks in the other direction, from the sub-scheduler's
	 * ops.exit_task() to the root's second ops.enable(). The root's stale
	 * counters also cover its first ops.enable() in step 1.
	 */
	SCX_EQ(wait_u64(&root->nr_enable, 2), 2);
	SCX_EQ(sub->nr_exit_set, 0);
	SCX_EQ(root->nr_stale_priv, 0);
	SCX_EQ(root->nr_stale_vtime, 0);

	/* Neither handoff may have made the root exit with an error */
	SCX_ASSERT_ALIVE(ctx->root_skel, uei);
	return SCX_TEST_PASS;
}

static enum scx_test_status run(void *ctx_ptr)
{
	struct sub_handoff_ctx *ctx = ctx_ptr;
	struct bpf_link *root_link = NULL, *sub_link = NULL;
	enum scx_test_status status;
	int pfd[2];
	pid_t pid;
	char c;

	SCX_FAIL_IF(pipe(pfd), "Failed to create pipe (%d)", errno);

	/* The target sleeps through the handoffs and exits when the pipe closes */
	pid = fork();
	if (pid < 0) {
		close(pfd[0]);
		close(pfd[1]);
		SCX_FAIL("Failed to fork target (%d)", errno);
	}
	if (pid == 0) {
		close(pfd[1]);
		_exit(read(pfd[0], &c, 1) == 0 ? 0 : 1);
	}
	close(pfd[0]);

	status = handoffs(ctx, pid, &root_link, &sub_link);

	bpf_link__destroy(sub_link);
	bpf_link__destroy(root_link);
	close(pfd[1]);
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
