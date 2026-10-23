// SPDX-License-Identifier: GPL-2.0
/*
 * Verify that SCX_ENQ_CPU_SELECTED reliably tells ops.enqueue() whether
 * ops.select_cpu() was called, including for queued (wakelist) wakeups.
 */
#include <bpf/bpf.h>
#include <scx/common.h>
#include <signal.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>
#include "enq_cpu_selected.bpf.skel.h"
#include "scx_test.h"

#define NR_PAIRS	4
#define WARMUP_MS	200
#define RUN_MS		2000

static enum scx_test_status setup(void **ctx)
{
	struct enq_cpu_selected *skel;

	skel = enq_cpu_selected__open();
	SCX_FAIL_IF(!skel, "Failed to open");
	SCX_ENUM_INIT(skel);
	SCX_FAIL_IF(enq_cpu_selected__load(skel), "Failed to load skel");

	*ctx = skel;

	return SCX_TEST_PASS;
}

/* Bounce a byte back and forth between two tasks to generate wakeups. */
static void pingpong(int rfd, int wfd, bool initiator)
{
	char c = 0;

	if (initiator && write(wfd, &c, 1) != 1)
		exit(1);

	while (true) {
		if (read(rfd, &c, 1) != 1)
			exit(1);
		if (write(wfd, &c, 1) != 1)
			exit(1);
	}
}

static int spawn_pair(pid_t *pids)
{
	int a2b[2], b2a[2];

	if (pipe(a2b) || pipe(b2a))
		return -errno;

	pids[0] = fork();
	if (pids[0] < 0)
		return -errno;
	if (!pids[0])
		pingpong(b2a[0], a2b[1], true);

	pids[1] = fork();
	if (pids[1] < 0)
		return -errno;
	if (!pids[1])
		pingpong(a2b[0], b2a[1], false);

	close(a2b[0]);
	close(a2b[1]);
	close(b2a[0]);
	close(b2a[1]);

	return 0;
}

static enum scx_test_status run(void *ctx)
{
	struct enq_cpu_selected *skel = ctx;
	pid_t pids[NR_PAIRS * 2] = {};
	enum scx_test_status ret = SCX_TEST_PASS;
	struct bpf_link *link;
	int i;

	link = bpf_map__attach_struct_ops(skel->maps.enq_cpu_selected_ops);
	SCX_FAIL_IF(!link, "Failed to attach scheduler");

	for (i = 0; i < NR_PAIRS; i++) {
		if (spawn_pair(&pids[i * 2])) {
			SCX_ERR("Failed to spawn workers");
			ret = SCX_TEST_FAIL;
			goto out;
		}
	}

	/* skip the wakeups racing the scheduler enable */
	usleep(WARMUP_MS * 1000);
	skel->bss->nr_selected = 0;
	skel->bss->nr_queued = 0;
	skel->bss->nr_missing = 0;
	skel->bss->nr_spurious = 0;

	usleep(RUN_MS * 1000);

	fprintf(stderr, "selected=%llu queued=%llu missing=%llu spurious=%llu\n",
		(unsigned long long)skel->bss->nr_selected,
		(unsigned long long)skel->bss->nr_queued,
		(unsigned long long)skel->bss->nr_missing,
		(unsigned long long)skel->bss->nr_spurious);

	if (skel->bss->nr_missing || skel->bss->nr_spurious) {
		SCX_ERR("SCX_ENQ_CPU_SELECTED doesn't match ops.select_cpu() calls");
		ret = SCX_TEST_FAIL;
	} else if (!skel->bss->nr_queued) {
		fprintf(stderr, "No queued wakeups observed, skipping\n");
		ret = SCX_TEST_SKIP;
	}

	if (skel->data->uei.kind != EXIT_KIND(SCX_EXIT_NONE)) {
		SCX_ERR("Scheduler exited unexpectedly (kind=%llu)",
			(unsigned long long)skel->data->uei.kind);
		ret = SCX_TEST_FAIL;
	}
out:
	for (i = 0; i < NR_PAIRS * 2; i++) {
		if (pids[i] > 0) {
			kill(pids[i], SIGKILL);
			waitpid(pids[i], NULL, 0);
		}
	}
	bpf_link__destroy(link);

	return ret;
}

static void cleanup(void *ctx)
{
	struct enq_cpu_selected *skel = ctx;

	enq_cpu_selected__destroy(skel);
}

struct scx_test enq_cpu_selected = {
	.name = "enq_cpu_selected",
	.description = "Verify SCX_ENQ_CPU_SELECTED on queued wakeups",
	.setup = setup,
	.run = run,
	.cleanup = cleanup,
};
REGISTER_SCX_TEST(&enq_cpu_selected)
