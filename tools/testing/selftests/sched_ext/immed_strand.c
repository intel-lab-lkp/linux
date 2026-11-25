// SPDX-License-Identifier: GPL-2.0
/*
 * Verify that %SCX_ENQ_IMMED tasks don't get stranded on a local DSQ when a
 * higher class task takes the CPU without going through wakeup_preempt_scx().
 *
 * Under core scheduling, an IMMED task gets forced idle by an RT task with a
 * different cookie running on the SMT sibling. The forced idle pick resets
 * rq->next_class to idle with the IMMED task still on the local DSQ. An RT task
 * sharing the sibling's cookie then wakes up on the forced idle CPU, goes
 * through wakeup_preempt_idle() and wins the pick. The IMMED task must get
 * reenqueued instead of waiting for the RT task.
 *
 * Copyright (c) 2026 Google LLC.
 */
#define _GNU_SOURCE
#include <bpf/bpf.h>
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <scx/common.h>
#include "immed_strand.bpf.skel.h"
#include "scx_test.h"
#include "util.h"

#ifndef SCHED_EXT
#define SCHED_EXT			7
#endif
#ifndef PR_SCHED_CORE
#define PR_SCHED_CORE			62
#endif
#ifndef PR_SCHED_CORE_CREATE
#define PR_SCHED_CORE_CREATE		1
#endif
#ifndef PR_SCHED_CORE_SHARE_FROM
#define PR_SCHED_CORE_SHARE_FROM	3
#endif
#ifndef PR_SCHED_CORE_SCOPE_THREAD
#define PR_SCHED_CORE_SCOPE_THREAD	0
#endif

#define NR_TASKS	3

struct strand_ctx {
	struct immed_strand *skel;
	struct bpf_link *link;
	cpu_set_t orig_mask;
	int test_cpu;
	int sib_cpu;		/* test_cpu's SMT sibling */
	pid_t pids[NR_TASKS];
};

/*
 * What a forked task does once released. It shares @cookie_from's core cookie
 * if set, switches to @policy and moves to @cpu in that order so that it
 * doesn't get forced idle on @cpu before it's done setting up. @period_us == 0
 * means spin until killed. Otherwise, sleep for @period_us - @run_us and spin
 * for @run_us in a loop for @duration_ms.
 */
struct task_spec {
	int cpu;
	int policy;
	int prio;
	pid_t cookie_from;
	__u64 period_us;
	__u64 run_us;
	__u64 duration_ms;
};

static __u64 now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

static void spin_us(__u64 us)
{
	__u64 end = now_ns() + us * 1000;

	while (now_ns() < end)
		;
}

static int pin_to_cpu(pid_t pid, int cpu)
{
	cpu_set_t mask;

	CPU_ZERO(&mask);
	CPU_SET(cpu, &mask);
	return sched_setaffinity(pid, sizeof(mask), &mask);
}

static bool cpu_is_online(int cpu)
{
	char path[64];

	snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d", cpu);
	if (access(path, F_OK))
		return false;

	/* CPUs which can't be offlined don't have the file */
	snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/online", cpu);
	if (access(path, F_OK))
		return true;

	return file_read_long(path) > 0;
}

static bool find_siblings(int cpu, int sib[2])
{
	char path[128], buf[64];
	FILE *f;
	bool ret;

	snprintf(path, sizeof(path),
		 "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", cpu);
	f = fopen(path, "r");
	if (!f)
		return false;
	ret = fgets(buf, sizeof(buf), f) &&
	      sscanf(buf, "%d%*[,-]%d", &sib[0], &sib[1]) == 2 &&
	      sib[0] != sib[1];
	fclose(f);
	return ret;
}

static int core_cookie_create(pid_t pid)
{
	return prctl(PR_SCHED_CORE, PR_SCHED_CORE_CREATE, pid,
		     PR_SCHED_CORE_SCOPE_THREAD, 0);
}

static void task_body(const struct task_spec *spec)
{
	__u64 end;

	if (!spec->period_us) {
		while (true)
			spin_us(1000);
	}

	end = now_ns() + spec->duration_ms * 1000000ULL;
	while (now_ns() < end) {
		usleep(spec->period_us - spec->run_us);
		spin_us(spec->run_us);
	}
}

/*
 * Fork a task according to @spec. The child blocks until start_task() so that
 * the caller can set things up for it first. Returns the child's pid or -1.
 */
static pid_t fork_task(const struct task_spec *spec, int *go_fd)
{
	struct sched_param param = { .sched_priority = spec->prio };
	int fds[2];
	pid_t pid;
	char c;

	if (pipe(fds))
		return -1;

	pid = fork();
	if (pid < 0) {
		close(fds[0]);
		close(fds[1]);
		return -1;
	}

	if (!pid) {
		close(fds[1]);
		if (read(fds[0], &c, 1) != 1)
			exit(EXIT_FAILURE);
		close(fds[0]);
		if (spec->cookie_from &&
		    prctl(PR_SCHED_CORE, PR_SCHED_CORE_SHARE_FROM,
			  spec->cookie_from, PR_SCHED_CORE_SCOPE_THREAD, 0))
			exit(EXIT_FAILURE);
		if (spec->policy != SCHED_OTHER &&
		    sched_setscheduler(0, spec->policy, &param))
			exit(EXIT_FAILURE);
		if (pin_to_cpu(0, spec->cpu))
			exit(EXIT_FAILURE);
		task_body(spec);
		exit(EXIT_SUCCESS);
	}

	close(fds[0]);
	*go_fd = fds[1];
	return pid;
}

static void start_task(int go_fd)
{
	char c = 1;

	if (write(go_fd, &c, 1) != 1)
		perror("write");
	close(go_fd);
}

static bool wait_task(pid_t pid)
{
	int status;

	if (waitpid(pid, &status, 0) != pid)
		return false;
	return WIFEXITED(status) && WEXITSTATUS(status) == EXIT_SUCCESS;
}

static void kill_task(pid_t *pid)
{
	if (*pid <= 0)
		return;
	kill(*pid, SIGKILL);
	waitpid(*pid, NULL, 0);
	*pid = -1;
}

static void cleanup(void *arg)
{
	struct strand_ctx *ctx = arg;
	int i;

	for (i = 0; i < NR_TASKS; i++)
		kill_task(&ctx->pids[i]);
	bpf_link__destroy(ctx->link);
	immed_strand__destroy(ctx->skel);
	sched_setaffinity(0, sizeof(ctx->orig_mask), &ctx->orig_mask);
	free(ctx);
}

static enum scx_test_status setup(void **ctxp)
{
	int nr_cpus = libbpf_num_possible_cpus(), cpu, sib[2], i;
	struct strand_ctx *ctx;

	/* prefer the highest pair of siblings, away from CPU 0 */
	for (cpu = nr_cpus - 1; cpu >= 0; cpu--) {
		if (cpu_is_online(cpu) && find_siblings(cpu, sib) &&
		    cpu_is_online(sib[0]) && cpu_is_online(sib[1]))
			break;
	}
	if (cpu < 0) {
		fprintf(stderr, "No online SMT siblings\n");
		return SCX_TEST_SKIP;
	}

	/* the test itself runs outside of the core */
	for (cpu = 0; cpu < nr_cpus; cpu++) {
		if (cpu != sib[0] && cpu != sib[1] && cpu_is_online(cpu))
			break;
	}
	if (cpu == nr_cpus) {
		fprintf(stderr, "No online CPU outside of the SMT siblings\n");
		return SCX_TEST_SKIP;
	}

	ctx = calloc(1, sizeof(*ctx));
	SCX_FAIL_IF(!ctx, "Failed to allocate");
	ctx->sib_cpu = sib[0];
	ctx->test_cpu = sib[1];
	for (i = 0; i < NR_TASKS; i++)
		ctx->pids[i] = -1;

	if (sched_getaffinity(0, sizeof(ctx->orig_mask), &ctx->orig_mask) ||
	    pin_to_cpu(0, cpu)) {
		free(ctx);
		SCX_FAIL("Failed to pin to CPU %d", cpu);
	}

	ctx->skel = SCX_OPS_OPEN(immed_strand_ops, immed_strand);
	ctx->skel->rodata->test_cpu = ctx->test_cpu;
	SCX_OPS_LOAD(ctx->skel, immed_strand_ops, immed_strand, uei);

	*ctxp = ctx;
	return SCX_TEST_PASS;
}

static enum scx_test_status run(void *arg)
{
	struct strand_ctx *ctx = arg;
	struct immed_strand__bss *bss = ctx->skel->bss;
	struct task_spec rt_hog_spec = {
		.cpu = ctx->sib_cpu, .policy = SCHED_FIFO, .prio = 10,
	};
	struct task_spec immed_spec = {
		.cpu = ctx->test_cpu, .policy = SCHED_EXT,
		.period_us = 10000, .run_us = 1000, .duration_ms = 10000,
	};
	struct task_spec rt_spec = {
		.cpu = ctx->test_cpu, .policy = SCHED_FIFO, .prio = 10,
		.period_us = 100000, .run_us = 100000, .duration_ms = 200,
	};
	__u64 deadline, since, hazards;
	int go_fd;

	bpf_map__set_autoattach(ctx->skel->maps.immed_strand_ops, false);
	SCX_FAIL_IF(immed_strand__attach(ctx->skel), "Failed to attach tracepoint");
	ctx->link = bpf_map__attach_struct_ops(ctx->skel->maps.immed_strand_ops);
	SCX_FAIL_IF(!ctx->link, "Failed to attach scheduler");

	fprintf(stderr, "immed_strand: siblings %d,%d\n", ctx->sib_cpu, ctx->test_cpu);

	/* an RT hog with cookie A on the sibling */
	ctx->pids[0] = fork_task(&rt_hog_spec, &go_fd);
	SCX_FAIL_IF(ctx->pids[0] < 0, "Failed to fork");
	if (core_cookie_create(ctx->pids[0])) {
		int err = errno;

		close(go_fd);
		if (err == EINVAL || err == ENODEV) {
			fprintf(stderr, "Core scheduling not supported (%d)\n", err);
			return SCX_TEST_SKIP;
		}
		SCX_FAIL("Failed to create core cookie (%d)", err);
	}
	start_task(go_fd);

	/* an IMMED task with cookie B, forced idle on test_cpu */
	ctx->pids[1] = fork_task(&immed_spec, &go_fd);
	SCX_FAIL_IF(ctx->pids[1] < 0, "Failed to fork");
	if (core_cookie_create(ctx->pids[1])) {
		close(go_fd);
		SCX_FAIL("Failed to create core cookie (%d)", errno);
	}
	bss->immed_pid = ctx->pids[1];
	start_task(go_fd);

	/* wait for the IMMED task to sit on test_cpu's local DSQ */
	deadline = now_ns() + 2000000000ULL;
	while (true) {
		since = bss->immed_since;
		if (since && now_ns() - since > 100000000ULL)
			break;
		SCX_FAIL_IF(now_ns() > deadline,
			    "IMMED task didn't get forced idle on CPU %d",
			    ctx->test_cpu);
		usleep(10000);
	}

	/* an RT task with cookie A waking up on test_cpu */
	hazards = bss->nr_hazards;
	rt_spec.cookie_from = ctx->pids[0];
	ctx->pids[2] = fork_task(&rt_spec, &go_fd);
	SCX_FAIL_IF(ctx->pids[2] < 0, "Failed to fork");
	start_task(go_fd);
	SCX_FAIL_IF(!wait_task(ctx->pids[2]), "RT task failed");
	ctx->pids[2] = -1;

	fprintf(stderr,
		"immed_strand: CPU %d: inserts=%llu reenqs=%llu hazards=%llu strands=%llu max=%lluus\n",
		ctx->test_cpu,
		(unsigned long long)bss->nr_immed_inserts,
		(unsigned long long)bss->nr_immed_reenqs,
		(unsigned long long)bss->nr_hazards,
		(unsigned long long)bss->nr_strands,
		(unsigned long long)bss->max_strand_ns / 1000);

	/* the RT task must have been picked with the IMMED task queued */
	SCX_GT(bss->nr_hazards, hazards);
	SCX_EQ(bss->nr_strands, 0);
	/* e.g. not ejected for reenqueueing the IMMED task too many times */
	SCX_EQ(ctx->skel->data->uei.kind, EXIT_KIND(SCX_EXIT_NONE));
	return SCX_TEST_PASS;
}

struct scx_test immed_strand = {
	.name = "immed_strand",
	.description = "Verify that IMMED tasks aren't stranded on core-sched forced idle CPUs",
	.setup = setup,
	.run = run,
	.cleanup = cleanup,
};
REGISTER_SCX_TEST(&immed_strand)
