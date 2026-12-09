// SPDX-License-Identifier: GPL-2.0
/*
 * Verify that core scheduling does not count voluntary idle picks as forced
 * idle (preventing core_forceidle_count > 0 with core_forceidle_occupation == 0
 * and spurious forced-idle accounting), while still counting genuine
 * cookie-mismatch forced idle.
 *
 * Copyright (c) 2026 Google LLC.
 */
#define _GNU_SOURCE
#include <bpf/bpf.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <scx/common.h>

#include "core_forceidle.bpf.skel.h"
#include "scx_test.h"

#ifndef PR_SCHED_CORE
#define PR_SCHED_CORE		62
#define PR_SCHED_CORE_CREATE	1
#endif

#define SCHEDSTATS_PATH		"/proc/sys/kernel/sched_schedstats"
#define WAIT_TIMEOUT_MS		1000

enum {
	PHASE_IDLE = 0,
	PHASE_1_VOLUNTARY_IDLE = 1,
	PHASE_2_WAIT_BUSY = 2,
	PHASE_2_VOLUNTARY_BUSY = 3,
	PHASE_3_REAL_FORCEIDLE = 4,
};

struct core_forceidle_ctx {
	struct core_forceidle *skel;
	cpu_set_t orig_mask;
	int sib0;
	int sib1;
	int ctrl_cpu;
	int orig_schedstats;
};

struct worker_state {
	pthread_t thread;
	bool started;
	int init_err;
	int wake_pipe[2];
	int ready_pipe[2];
	pid_t tid;
	int stop;
	int pause_flag;
	int cpu;
	int create_cookie;
};

static pid_t gettid_sys(void)
{
	return syscall(SYS_gettid);
}

static u64 now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (u64)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

static int pin_current(int cpu)
{
	cpu_set_t mask;

	CPU_ZERO(&mask);
	CPU_SET(cpu, &mask);
	return sched_setaffinity(0, sizeof(mask), &mask);
}

static int read_schedstats(void)
{
	char buf[16];
	int fd, n;

	fd = open(SCHEDSTATS_PATH, O_RDONLY);
	if (fd < 0)
		return -1;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return -1;
	buf[n] = '\0';
	return atoi(buf);
}

static void write_schedstats(int val)
{
	char buf[16];
	int fd, len;

	if (val < 0)
		return;
	fd = open(SCHEDSTATS_PATH, O_WRONLY);
	if (fd < 0)
		return;
	len = snprintf(buf, sizeof(buf), "%d\n", val);
	if (write(fd, buf, len) < 0)
		;
	close(fd);
}

static int find_smt_pair(const cpu_set_t *allowed, int *sib0, int *sib1,
			 int *ctrl_cpu)
{
	int cpu;

	*sib0 = -1;
	*sib1 = -1;
	*ctrl_cpu = -1;

	for (cpu = 0; cpu < CPU_SETSIZE; cpu++) {
		char path[128], buf[256];
		FILE *f;
		char *tok, *saveptr = NULL;
		int pair[2] = { -1, -1 };
		int found = 0;

		if (!CPU_ISSET(cpu, allowed))
			continue;

		snprintf(path, sizeof(path),
			 "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list",
			 cpu);
		f = fopen(path, "r");
		if (!f)
			continue;
		if (!fgets(buf, sizeof(buf), f)) {
			fclose(f);
			continue;
		}
		fclose(f);

		for (tok = strtok_r(buf, ",\n", &saveptr); tok && found < 2;
		     tok = strtok_r(NULL, ",\n", &saveptr)) {
			int a, b, c;

			if (sscanf(tok, "%d-%d", &a, &b) == 2) {
				for (c = a; c <= b && found < 2; c++) {
					if (CPU_ISSET(c, allowed))
						pair[found++] = c;
				}
			} else if (sscanf(tok, "%d", &a) == 1) {
				if (CPU_ISSET(a, allowed))
					pair[found++] = a;
			}
		}

		if (found == 2) {
			int c;

			*sib0 = pair[0];
			*sib1 = pair[1];
			for (c = 0; c < CPU_SETSIZE; c++) {
				if (CPU_ISSET(c, allowed) &&
				    c != pair[0] && c != pair[1]) {
					*ctrl_cpu = c;
					return 0;
				}
			}
			*ctrl_cpu = pair[0];
			return 0;
		}
	}

	return -ENOENT;
}

static void *worker_fn(void *arg)
{
	struct worker_state *st = arg;
	char c = 1;

	if (pin_current(st->cpu)) {
		st->init_err = errno ?: EIO;
		if (write(st->ready_pipe[1], &c, 1) < 0)
			;
		return NULL;
	}

	if (st->create_cookie && prctl(PR_SCHED_CORE, PR_SCHED_CORE_CREATE, 0, 0, 0)) {
		st->init_err = errno ?: EIO;
		if (write(st->ready_pipe[1], &c, 1) < 0)
			;
		return NULL;
	}

	st->tid = gettid_sys();
	if (write(st->ready_pipe[1], &c, 1) != 1)
		return NULL;

	while (!__atomic_load_n(&st->stop, __ATOMIC_ACQUIRE)) {
		if (__atomic_load_n(&st->pause_flag, __ATOMIC_ACQUIRE)) {
			if (read(st->wake_pipe[0], &c, 1) != 1)
				break;
			continue;
		}
		__asm__ volatile("" ::: "memory");
	}

	return NULL;
}

static void stop_worker(struct worker_state *st)
{
	char c = 0;

	if (st->started) {
		__atomic_store_n(&st->stop, 1, __ATOMIC_RELEASE);
		__atomic_store_n(&st->pause_flag, 0, __ATOMIC_RELEASE);
		if (st->wake_pipe[1] >= 0 && write(st->wake_pipe[1], &c, 1) < 0)
			;
		pthread_join(st->thread, NULL);
		st->started = false;
	}
	if (st->wake_pipe[0] >= 0) {
		close(st->wake_pipe[0]);
		st->wake_pipe[0] = -1;
	}
	if (st->wake_pipe[1] >= 0) {
		close(st->wake_pipe[1]);
		st->wake_pipe[1] = -1;
	}
	if (st->ready_pipe[0] >= 0) {
		close(st->ready_pipe[0]);
		st->ready_pipe[0] = -1;
	}
	if (st->ready_pipe[1] >= 0) {
		close(st->ready_pipe[1]);
		st->ready_pipe[1] = -1;
	}
}

static int start_worker(struct worker_state *st, int cpu, bool create_cookie,
			bool start_paused)
{
	char c;
	int err;

	memset(st, 0, sizeof(*st));
	st->wake_pipe[0] = -1;
	st->wake_pipe[1] = -1;
	st->ready_pipe[0] = -1;
	st->ready_pipe[1] = -1;
	st->cpu = cpu;
	st->create_cookie = create_cookie;
	st->pause_flag = start_paused ? 1 : 0;

	if (pipe(st->wake_pipe)) {
		err = errno ?: EIO;
		goto err_out;
	}
	if (pipe(st->ready_pipe)) {
		err = errno ?: EIO;
		goto err_out;
	}
	err = pthread_create(&st->thread, NULL, worker_fn, st);
	if (err)
		goto err_out;
	st->started = true;
	if (read(st->ready_pipe[0], &c, 1) != 1) {
		err = errno ?: EIO;
		goto err_out;
	}
	if (st->init_err) {
		err = st->init_err;
		goto err_out;
	}
	return 0;

err_out:
	stop_worker(st);
	return -err;
}

static bool wait_u32_nonzero(u32 *ptr, u64 timeout_ms)
{
	u64 deadline = now_ns() + timeout_ms * 1000000ULL;

	while (now_ns() < deadline) {
		if (__atomic_load_n(ptr, __ATOMIC_ACQUIRE))
			return true;
		usleep(500);
	}
	return __atomic_load_n(ptr, __ATOMIC_ACQUIRE) != 0;
}

static enum scx_test_status setup(void **ctx_ptr)
{
	struct core_forceidle_ctx *ctx;

	ctx = calloc(1, sizeof(*ctx));
	SCX_FAIL_IF(!ctx, "Failed to allocate context");
	ctx->orig_schedstats = -1;

	if (sched_getaffinity(0, sizeof(ctx->orig_mask), &ctx->orig_mask)) {
		free(ctx);
		SCX_FAIL("Failed to get affinity (%d)", errno);
	}

	if (find_smt_pair(&ctx->orig_mask, &ctx->sib0, &ctx->sib1, &ctx->ctrl_cpu)) {
		printf("SKIP: SMT sibling pair required\n");
		free(ctx);
		return SCX_TEST_SKIP;
	}

	if (ctx->ctrl_cpu == ctx->sib0 || ctx->ctrl_cpu == ctx->sib1) {
		printf("SKIP: a third CPU outside the SMT pair is required\n");
		free(ctx);
		return SCX_TEST_SKIP;
	}

	/* Probe CONFIG_SCHED_CORE support without modifying our own cookie. */
	if (prctl(PR_SCHED_CORE, 0 /* PR_SCHED_CORE_GET */, 0, 0, (unsigned long)&(u64){0})) {
		printf("SKIP: core scheduling not supported (%d)\n", errno);
		free(ctx);
		return SCX_TEST_SKIP;
	}

	if (pin_current(ctx->ctrl_cpu)) {
		int ctrl_cpu = ctx->ctrl_cpu;

		free(ctx);
		SCX_FAIL("Failed to pin controller to CPU %d (%d)", ctrl_cpu, errno);
	}

	ctx->orig_schedstats = read_schedstats();
	if (ctx->orig_schedstats == 0)
		write_schedstats(1);

	ctx->skel = SCX_OPS_OPEN(core_forceidle_ops, core_forceidle);
	if (!ctx->skel) {
		write_schedstats(ctx->orig_schedstats);
		sched_setaffinity(0, sizeof(ctx->orig_mask), &ctx->orig_mask);
		free(ctx);
		SCX_FAIL("Failed to open core_forceidle skel");
	}

	SCX_OPS_LOAD(ctx->skel, core_forceidle_ops, core_forceidle, uei);

	ctx->skel->bss->sib0 = ctx->sib0;
	ctx->skel->bss->sib1 = ctx->sib1;

	*ctx_ptr = ctx;
	return SCX_TEST_PASS;
}

static enum scx_test_status run(void *ctx_ptr)
{
	struct core_forceidle_ctx *ctx = ctx_ptr;
	struct core_forceidle *skel = ctx->skel;
	struct worker_state parked_st = { .wake_pipe = { -1, -1 }, .ready_pipe = { -1, -1 } };
	struct worker_state busy_st = { .wake_pipe = { -1, -1 }, .ready_pipe = { -1, -1 } };
	struct bpf_link *link = NULL;
	enum scx_test_status status = SCX_TEST_FAIL;
	char c = 1;

	if (start_worker(&parked_st, ctx->sib0, true, false)) {
		SCX_ERR("Failed to start parked worker");
		goto out;
	}
	/*
	 * Leave busy_st untagged (cookie 0) so unrelated untagged kernel
	 * threads on sib0 match it in Phase 2 instead of causing genuine
	 * forced idle, while Phase 3 still sees a cookie mismatch against
	 * parked_st.
	 */
	if (start_worker(&busy_st, ctx->sib1, false, true)) {
		SCX_ERR("Failed to start busy worker");
		goto out;
	}

	skel->bss->parked_pid = parked_st.tid;
	skel->bss->busy_pid = busy_st.tid;
	skel->bss->phase = PHASE_IDLE;
	skel->bss->parked_in_dsq = 0;
	skel->bss->busy_started = 0;
	skel->bss->phase2_armed = 0;
	skel->bss->phase2_parked = 0;
	skel->bss->phase1_obs = 0;
	skel->bss->phase1_spurious_fi = 0;
	skel->bss->phase1_zero_occ = 0;
	skel->bss->phase2_obs = 0;
	skel->bss->phase2_spurious_fi = 0;
	skel->bss->phase3_real_fi = 0;
	memset(&skel->data->uei, 0, sizeof(skel->data->uei));

	link = bpf_map__attach_struct_ops(skel->maps.core_forceidle_ops);
	if (!link) {
		SCX_ERR("Failed to attach core_forceidle_ops");
		goto out;
	}

	/*
	 * Phase 1: sib0's cookied task is parked in PARK_DSQ on SCX_ENQ_LAST
	 * while sib1 is idle (occ == 0). Neither sibling is forced idle.
	 */
	__atomic_store_n(&skel->bss->phase, PHASE_1_VOLUNTARY_IDLE, __ATOMIC_RELEASE);
	if (!wait_u32_nonzero(&skel->bss->phase1_obs, WAIT_TIMEOUT_MS)) {
		SCX_ERR("Phase 1: sib0 never entered voluntary idle");
		goto out;
	}
	/* Let ticks fire so __sched_core_account_forceidle() runs if buggy. */
	usleep(50000);

	/*
	 * Phase 2: wake untagged busy_pid on sib1 first, then unpark
	 * parked_pid once so rq->core->core_cookie becomes non-zero before
	 * parked_pid expires and re-parks on SCX_ENQ_LAST. That forces
	 * pick_next_task() into the core-wide selection loop with need_sync
	 * set while busy_pid runs on sib1 (occ == 1) and sib0 voluntarily
	 * picks idle.
	 */
	__atomic_store_n(&skel->bss->phase, PHASE_2_WAIT_BUSY, __ATOMIC_RELEASE);
	__atomic_store_n(&busy_st.pause_flag, 0, __ATOMIC_RELEASE);
	if (write(busy_st.wake_pipe[1], &c, 1) != 1) {
		SCX_ERR("Phase 2: failed to wake busy worker");
		goto out;
	}
	if (!wait_u32_nonzero(&skel->bss->busy_started, WAIT_TIMEOUT_MS)) {
		SCX_ERR("Phase 2: busy worker never started on sib1");
		goto out;
	}
	__atomic_store_n(&skel->bss->phase, PHASE_2_VOLUNTARY_BUSY, __ATOMIC_RELEASE);
	if (!wait_u32_nonzero(&skel->bss->phase2_parked, WAIT_TIMEOUT_MS)) {
		SCX_ERR("Phase 2: parked worker never re-parked with busy sibling");
		goto out;
	}
	if (!wait_u32_nonzero(&skel->bss->phase2_obs, WAIT_TIMEOUT_MS)) {
		SCX_ERR("Phase 2: never observed voluntary idle with busy sibling");
		goto out;
	}
	usleep(50000);

	/*
	 * Phase 3: unpark parked_pid so two conflicting cookies compete on
	 * (sib0, sib1) and confirm genuine forced idle is still counted.
	 */
	__atomic_store_n(&skel->bss->phase, PHASE_3_REAL_FORCEIDLE, __ATOMIC_RELEASE);
	if (!wait_u32_nonzero(&skel->bss->phase3_real_fi, WAIT_TIMEOUT_MS)) {
		SCX_ERR("Phase 3: genuine cookie-mismatch forced idle was not counted");
		goto out;
	}

	if (UEI_EXITED(skel, uei)) {
		SCX_ERR("Scheduler exited unexpectedly (kind=%llu code=%lld msg='%s')",
			(unsigned long long)skel->data->uei.kind,
			(long long)skel->data->uei.exit_code,
			skel->data->uei.msg);
		goto out;
	}

	if (skel->bss->phase1_spurious_fi) {
		SCX_ERR("Phase 1: voluntary idle counted as forced idle (obs=%u fi=%u zero_occ=%u)",
			skel->bss->phase1_obs, skel->bss->phase1_spurious_fi,
			skel->bss->phase1_zero_occ);
		goto out;
	}

	if (skel->bss->phase2_spurious_fi) {
		SCX_ERR("Phase 2: voluntary idle counted as forced idle (obs=%u fi=%u)",
			skel->bss->phase2_obs, skel->bss->phase2_spurious_fi);
		goto out;
	}

	status = SCX_TEST_PASS;
out:
	__atomic_store_n(&skel->bss->phase, PHASE_IDLE, __ATOMIC_RELEASE);
	if (link)
		bpf_link__destroy(link);
	stop_worker(&busy_st);
	stop_worker(&parked_st);
	return status;
}

static void cleanup(void *ctx_ptr)
{
	struct core_forceidle_ctx *ctx = ctx_ptr;

	if (ctx->skel)
		core_forceidle__destroy(ctx->skel);
	write_schedstats(ctx->orig_schedstats);
	sched_setaffinity(0, sizeof(ctx->orig_mask), &ctx->orig_mask);
	free(ctx);
}

static struct scx_test core_forceidle = {
	.name = "core_forceidle",
	.description = "Verify voluntary idle picks are not counted as core-sched forced idle",
	.setup = setup,
	.run = run,
	.cleanup = cleanup,
};

REGISTER_SCX_TEST(&core_forceidle)
