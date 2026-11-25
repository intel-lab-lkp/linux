// SPDX-License-Identifier: GPL-2.0
/*
 * Grant and revoke caps to a sub-scheduler from the parent's rq-locked
 * ops.enqueue() and verify that the child's ops.sub_caps_updated() runs in an
 * unlocked context.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <bpf/bpf.h>
#include <scx/common.h>

/* opaque to userspace, must match the size in sub_caps_ctx.bpf.c */
#define MAX_CIDS	1024
struct sub_caps_ctx_cmask {
	__u64 words[(MAX_CIDS + 63) / 64 + 1 + 2];
};

#include "sub_caps_ctx.bpf.skel.h"
#include "scx_test.h"

#define CGRP_ROOT	"/sys/fs/cgroup"
#define CGRP_PATH	CGRP_ROOT "/sub_caps_ctx"
#define NR_WORKERS	8

struct ctx {
	struct sub_caps_ctx *parent;
	struct sub_caps_ctx *child;
	struct bpf_link *parent_link;
	struct bpf_link *child_link;
};

static struct ctx test_ctx;

static void write_file(const char *path, const char *buf)
{
	FILE *f = fopen(path, "w");

	if (!f)
		return;
	fputs(buf, f);
	fclose(f);
}

static enum scx_test_status setup(void **ctx)
{
	struct sub_caps_ctx *skel;
	struct stat st;

	if (!__COMPAT_struct_has_field("sched_ext_ops_cid", "sub_caps_updated"))
		return SCX_TEST_SKIP;

	/* a single cid is always the parent's rq, which scx_bpf_cidperf_set() accepts */
	if (sysconf(_SC_NPROCESSORS_ONLN) < 2)
		return SCX_TEST_SKIP;

	write_file(CGRP_ROOT "/cgroup.subtree_control", "+cpu");
	if (mkdir(CGRP_PATH, 0755) && errno != EEXIST) {
		fprintf(stderr, "Failed to create %s (%s)\n", CGRP_PATH, strerror(errno));
		return SCX_TEST_SKIP;
	}
	SCX_FAIL_IF(stat(CGRP_PATH, &st), "Failed to stat %s", CGRP_PATH);

	skel = SCX_OPS_CID_OPEN(sub_caps_ctx_ops, sub_caps_ctx);
	SCX_OPS_LOAD(skel, sub_caps_ctx_ops, sub_caps_ctx, uei);
	test_ctx.parent = skel;

	skel = SCX_OPS_CID_OPEN(sub_caps_ctx_ops, sub_caps_ctx);
	skel->struct_ops.sub_caps_ctx_ops->sub_cgroup_id = st.st_ino;
	SCX_OPS_LOAD(skel, sub_caps_ctx_ops, sub_caps_ctx, uei);
	test_ctx.child = skel;

	*ctx = &test_ctx;
	return SCX_TEST_PASS;
}

/* sleep and wake repeatedly to drive the parent's ops.enqueue() */
static void worker(void)
{
	struct timespec ts = { .tv_nsec = 100 * 1000 };
	int i;

	for (i = 0; i < 2000; i++)
		nanosleep(&ts, NULL);
	exit(0);
}

static enum scx_test_status run(void *arg)
{
	struct ctx *ctx = arg;
	pid_t pids[NR_WORKERS];
	int i, status;

	ctx->parent_link = bpf_map__attach_struct_ops(ctx->parent->maps.sub_caps_ctx_ops);
	SCX_FAIL_IF(!ctx->parent_link, "Failed to attach parent");

	ctx->child_link = bpf_map__attach_struct_ops(ctx->child->maps.sub_caps_ctx_ops);
	SCX_FAIL_IF(!ctx->child_link, "Failed to attach child");
	SCX_GT(ctx->parent->bss->child_cgid, 0);

	for (i = 0; i < NR_WORKERS; i++) {
		pids[i] = fork();
		SCX_FAIL_IF(pids[i] < 0, "Failed to fork");
		if (!pids[i])
			worker();
	}
	for (i = 0; i < NR_WORKERS; i++)
		SCX_FAIL_IF(waitpid(pids[i], &status, 0) != pids[i] || status,
			    "Worker %d failed", i);

	/* let deferred notifications drain */
	usleep(100 * 1000);

	printf("enqueued=%lu selected=%lu grants=%lu revokes=%lu caps_updated=%lu perf_set=%lu\n",
	       (unsigned long)ctx->parent->bss->nr_enqueued,
	       (unsigned long)ctx->parent->bss->nr_selected,
	       (unsigned long)ctx->parent->bss->nr_grants,
	       (unsigned long)ctx->parent->bss->nr_revokes,
	       (unsigned long)ctx->child->bss->nr_caps_updated,
	       (unsigned long)ctx->child->bss->nr_perf_set);

	SCX_ASSERT_ALIVE(ctx->child, uei);
	SCX_ASSERT_ALIVE(ctx->parent, uei);
	SCX_GT(ctx->parent->bss->nr_grants, 0);
	SCX_GT(ctx->parent->bss->nr_revokes, 0);
	SCX_GT(ctx->child->bss->nr_caps_updated, 0);

	bpf_link__destroy(ctx->child_link);
	ctx->child_link = NULL;
	bpf_link__destroy(ctx->parent_link);
	ctx->parent_link = NULL;

	SCX_EQ(ctx->child->data->uei.kind, EXIT_KIND(SCX_EXIT_UNREG));
	SCX_EQ(ctx->parent->data->uei.kind, EXIT_KIND(SCX_EXIT_UNREG));

	return SCX_TEST_PASS;
}

static void cleanup(void *arg)
{
	struct ctx *ctx = arg;

	if (ctx->child_link)
		bpf_link__destroy(ctx->child_link);
	if (ctx->parent_link)
		bpf_link__destroy(ctx->parent_link);
	sub_caps_ctx__destroy(ctx->child);
	sub_caps_ctx__destroy(ctx->parent);
	rmdir(CGRP_PATH);
}

struct scx_test sub_caps_ctx = {
	.name = "sub_caps_ctx",
	.description = "Check ops.sub_caps_updated() runs unlocked after a locked grant",
	.setup = setup,
	.run = run,
	.cleanup = cleanup,
};

REGISTER_SCX_TEST(&sub_caps_ctx)
