// SPDX-License-Identifier: GPL-2.0
/*
 * Verify ops.cpu_acquire/release() under core scheduling. A CPU which is
 * forced idle stays available to the BPF scheduler, while an RT task with a
 * matching cookie running on it releases it.
 */
#define _GNU_SOURCE
#include <sys/prctl.h>
#include "cpu_avail.h"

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

struct core_ctx {
	struct cpu_avail *skel;
	struct bpf_link *link;
	cpu_set_t orig_mask;
	int sib[2];		/* SMT siblings under test */
	int ctl_cpu;		/* where the test itself runs, not a sibling */
};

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

/* fork a spinner pinned to @cpu with a cookie of its own */
static pid_t spawn_cookie_spinner(int cpu)
{
	struct task_spec spec = { .cpu = cpu, .policy = SCHED_OTHER };
	int go_fd;
	pid_t pid;

	pid = fork_task(&spec, &go_fd);
	if (pid < 0)
		return pid;

	if (core_cookie_create(pid)) {
		int err = errno;

		close(go_fd);
		kill_task(pid);
		errno = err;
		return -1;
	}

	start_task(go_fd);
	return pid;
}

/* fork a periodic RT task pinned to @cpu sharing @cookie_pid's cookie */
static pid_t spawn_cookie_rt(int cpu, pid_t cookie_pid)
{
	struct task_spec spec = {
		.cpu = cpu, .policy = SCHED_FIFO, .prio = 10,
		.period_us = 5000, .run_us = 1000, .duration_ms = 1000,
	};
	pid_t pid;

	pid = fork();
	if (pid)
		return pid;

	if (prctl(PR_SCHED_CORE, PR_SCHED_CORE_SHARE_FROM, cookie_pid,
		  PR_SCHED_CORE_SCOPE_THREAD, 0))
		exit(EXIT_FAILURE);
	if (pin_to_cpu(0, spec.cpu) || set_policy(0, spec.policy, spec.prio))
		exit(EXIT_FAILURE);
	task_body(&spec);
	exit(EXIT_SUCCESS);
}

static enum scx_test_status setup(void **ctxp)
{
	struct core_ctx *ctx;
	int nr_cpus = libbpf_num_possible_cpus();
	int cpu;

	ctx = calloc(1, sizeof(*ctx));
	SCX_FAIL_IF(!ctx, "Failed to allocate");

	ctx->ctl_cpu = -1;
	for (cpu = 0; cpu < nr_cpus; cpu++) {
		if (cpu_is_online(cpu) && find_siblings(cpu, ctx->sib))
			break;
	}
	if (cpu == nr_cpus || !cpu_is_online(ctx->sib[0]) ||
	    !cpu_is_online(ctx->sib[1])) {
		fprintf(stderr, "No online SMT siblings\n");
		free(ctx);
		return SCX_TEST_SKIP;
	}

	for (cpu = 0; cpu < nr_cpus; cpu++) {
		if (cpu_is_online(cpu) && cpu != ctx->sib[0] && cpu != ctx->sib[1]) {
			ctx->ctl_cpu = cpu;
			break;
		}
	}
	if (ctx->ctl_cpu < 0) {
		fprintf(stderr, "No online CPU outside of the SMT siblings\n");
		free(ctx);
		return SCX_TEST_SKIP;
	}

	/* the test itself shouldn't share the core */
	if (sched_getaffinity(0, sizeof(ctx->orig_mask), &ctx->orig_mask) ||
	    pin_to_cpu(0, ctx->ctl_cpu)) {
		SCX_ERR("Failed to pin to CPU %d", ctx->ctl_cpu);
		free(ctx);
		return SCX_TEST_FAIL;
	}

	ctx->skel = cpu_avail_open_load();
	if (!ctx->skel) {
		sched_setaffinity(0, sizeof(ctx->orig_mask), &ctx->orig_mask);
		free(ctx);
		SCX_FAIL("Failed to open and load skel");
	}

	*ctxp = ctx;
	return SCX_TEST_PASS;
}

static enum scx_test_status run(void *arg)
{
	struct core_ctx *ctx = arg;
	struct cpu_avail__bss *bss = ctx->skel->bss;
	enum scx_test_status ret = SCX_TEST_FAIL;
	pid_t spinners[2] = { -1, -1 }, rt = -1;
	u64 unknown[2], idle[2], rels[2], rt_rels, acqs;
	int *sib = ctx->sib, i;

	ctx->link = bpf_map__attach_struct_ops(ctx->skel->maps.cpu_avail_ops);
	SCX_FAIL_IF(!ctx->link, "Failed to attach scheduler");
	bss->check_enabled = true;

	fprintf(stderr, "cpu_avail_core: siblings %d,%d\n", sib[0], sib[1]);

	/* SCX tasks with different cookies on the siblings force idle */
	for (i = 0; i < 2; i++) {
		spinners[i] = spawn_cookie_spinner(sib[i]);
		if (spinners[i] < 0) {
			if (errno == EINVAL || errno == ENODEV) {
				fprintf(stderr, "Core scheduling not supported (%d)\n",
					errno);
				ret = SCX_TEST_SKIP;
			} else {
				SCX_ERR("Failed to fork (%d)", errno);
			}
			goto out;
		}
	}
	sleep_ms(100);

	for (i = 0; i < 2; i++) {
		unknown[i] = bss->nr_reasons[sib[i]][REASON(UNKNOWN)];
		idle[i] = bss->nr_idle_switches[sib[i]];
		rels[i] = bss->nr_releases[sib[i]];
	}
	sleep_ms(1000);

	for (i = 0; i < 2; i++) {
		fprintf(stderr, "cpu_avail_core: CPU %d: %lu idle switches, %lu releases\n",
			sib[i], bss->nr_idle_switches[sib[i]] - idle[i],
			bss->nr_releases[sib[i]] - rels[i]);
		if (bss->nr_reasons[sib[i]][REASON(UNKNOWN)] != unknown[i]) {
			SCX_ERR("CPU %d released while forced idle", sib[i]);
			goto out;
		}
	}
	if (bss->nr_idle_switches[sib[0]] == idle[0] &&
	    bss->nr_idle_switches[sib[1]] == idle[1]) {
		SCX_ERR("No forced idle observed");
		goto out;
	}

	/* an RT task matching sib[0]'s cookie runs on sib[1] */
	rt_rels = bss->nr_reasons[sib[1]][REASON(RT)];
	acqs = bss->nr_acquires[sib[1]];
	rt = spawn_cookie_rt(sib[1], spinners[0]);
	if (rt < 0) {
		SCX_ERR("Failed to fork (%d)", errno);
		goto out;
	}
	if (!wait_task(rt)) {
		rt = -1;
		SCX_ERR("RT task failed");
		goto out;
	}
	rt = -1;

	fprintf(stderr, "cpu_avail_core: CPU %d: %lu RT releases, %lu acquires\n",
		sib[1], bss->nr_reasons[sib[1]][REASON(RT)] - rt_rels,
		bss->nr_acquires[sib[1]] - acqs);
	if (bss->nr_reasons[sib[1]][REASON(RT)] == rt_rels ||
	    bss->nr_acquires[sib[1]] == acqs) {
		SCX_ERR("CPU %d not released and acquired around the RT task", sib[1]);
		goto out;
	}

	ret = check_consistency(ctx->skel);
out:
	kill_task(rt);
	for (i = 0; i < 2; i++)
		kill_task(spinners[i]);
	return ret;
}

static void cleanup(void *arg)
{
	struct core_ctx *ctx = arg;

	bpf_link__destroy(ctx->link);
	cpu_avail__destroy(ctx->skel);
	sched_setaffinity(0, sizeof(ctx->orig_mask), &ctx->orig_mask);
	free(ctx);
}

struct scx_test cpu_avail_core = {
	.name = "cpu_avail_core",
	.description = "Verify ops.cpu_acquire/release() under core scheduling",
	.setup = setup,
	.run = run,
	.cleanup = cleanup,
};
REGISTER_SCX_TEST(&cpu_avail_core)
