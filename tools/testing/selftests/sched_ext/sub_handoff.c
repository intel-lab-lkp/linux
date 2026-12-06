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

/* As long as the longest sched_ext watchdog timeout */
#define WAIT_TIMEOUT_MS	30000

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

/*
 * Wait until @pid sleeps. /proc/PID/stat starts with "PID (COMM) STATE", and
 * COMM may contain spaces and ')', so STATE follows the last ')'. 'S' means
 * interruptible sleep.
 */
static bool wait_pid_sleeping(pid_t pid, u64 timeout_ms)
{
	char path[64], buf[256];
	u64 deadline = now_ns() + timeout_ms * 1000000ULL;

	snprintf(path, sizeof(path), "/proc/%d/stat", pid);
	while (now_ns() < deadline) {
		int fd = open(path, O_RDONLY);
		ssize_t n = -1;
		char *state;

		if (fd >= 0) {
			n = read(fd, buf, sizeof(buf) - 1);
			close(fd);
		}
		if (n > 0) {
			buf[n] = '\0';
			state = strrchr(buf, ')');
			if (state && !strncmp(state, ") S", 3))
				return true;
		}
		usleep(500);
	}
	return false;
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

static int set_target(struct sub_handoff *skel, pid_t pid)
{
	LIBBPF_OPTS(bpf_test_run_opts, topts);

	skel->bss->target_vpid = pid;
	return bpf_prog_test_run_opts(bpf_program__fd(skel->progs.set_target),
				      &topts) ?: topts.retval;
}

static enum scx_test_status handoffs(struct sub_handoff_ctx *ctx, pid_t pid,
				     struct bpf_link **root_link,
				     struct bpf_link **sub_link)
{
	struct sub_handoff__bss *root = ctx->root_skel->bss;
	struct sub_handoff__bss *sub = ctx->sub_skel->bss;
	struct sched_param param = {};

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
	SCX_EQ(sched_setscheduler(pid, SCHED_EXT, &param), 0);
	SCX_EQ(wait_u64(&root->nr_enable, 1), 1);

	/* Step 2: Attaching the sub-scheduler hands the target over */
	*sub_link = bpf_map__attach_struct_ops(ctx->sub_skel->maps.sub_handoff_ops);
	if (!*sub_link && errno == EOPNOTSUPP) {
		printf("SKIP: sub-schedulers not supported\n");
		return SCX_TEST_SKIP;
	}
	SCX_FAIL_IF(!*sub_link, "Failed to attach sub scheduler (%d)", errno);

	/*
	 * The sub-scheduler's ops.init_task() runs while the target is still on
	 * the root. It sees the root's bpf_priv but must not be able to set it.
	 * The root then exits the target, and its ops.exit_task() sets bpf_priv
	 * and dsq_vtime, which the kernel must clear afterwards. Both fields
	 * start at 0 on a clean handoff, so the sub-scheduler's ops.enable()
	 * must see neither.
	 */
	SCX_EQ(wait_u64(&sub->nr_enable, 1), 1);
	/* The sub-scheduler's ops.init_task() found the target on the root */
	SCX_GT(root->sched_id, 0);
	SCX_GT(sub->sched_id, root->sched_id);
	SCX_EQ(sub->init_owner_id, root->sched_id);
	SCX_EQ(sub->nr_init, 1);
	SCX_EQ(sub->nr_init_priv, 1);
	SCX_EQ(sub->nr_init_own, 0);
	SCX_EQ(sub->nr_init_set, 0);
	SCX_EQ(root->nr_exit, 1);
	SCX_EQ(root->nr_exit_vtime_fail, 0);
	SCX_EQ(root->nr_exit_set_fail, 0);
	SCX_EQ(sub->nr_stale_priv, 0);
	SCX_EQ(sub->nr_stale_vtime, 0);

	/* Step 3: Detaching the sub-scheduler hands the target back */
	SCX_ASSERT_ALIVE(ctx->sub_skel, uei);
	bpf_link__destroy(*sub_link);
	*sub_link = NULL;

	/*
	 * The same checks in the other direction, from the sub-scheduler's
	 * ops.exit_task() to the root's second ops.enable(). The root's counters
	 * also cover its first ops.init_task() and ops.enable(), when it loaded
	 * and in step 1, where the target had no bpf_priv yet.
	 */
	SCX_EQ(wait_u64(&root->nr_enable, 2), 2);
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
	SCX_EQ(root->nr_init_set, 0);
	SCX_EQ(sub->nr_exit, 1);
	SCX_EQ(sub->nr_exit_vtime_fail, 0);
	SCX_EQ(sub->nr_exit_set_fail, 0);
	SCX_EQ(root->nr_stale_priv, 0);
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

	if (wait_pid_sleeping(pid, WAIT_TIMEOUT_MS)) {
		status = handoffs(ctx, pid, &root_link, &sub_link);
	} else {
		SCX_ERR("Target didn't go to sleep");
		status = SCX_TEST_FAIL;
	}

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
