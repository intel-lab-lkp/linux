// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2026 Google LLC.
 */
#define _GNU_SOURCE
#include <bpf/bpf.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <scx/common.h>

#include "dispatch_kick.bpf.skel.h"
#include "scx_test.h"
#include "util.h"

#define NR_TRIALS		10
#define WAIT_TIMEOUT_MS		2000
#define WAIT_STALL_THRESH_MS	200

enum scenario_mode {
	MODE_IDLE		= 0,
	MODE_PREEMPT_KEEP_LAST	= 1,
	MODE_PREEMPT_REFILL	= 2,
	MODE_WAIT		= 3,
};

struct dispatch_kick_ctx {
	struct dispatch_kick *skel;
	cpu_set_t orig_mask;
	int kick_cpu;
	int pull_cpu;
	int target_cpu;
};

struct thread_state {
	pthread_t thread;
	int wake_pipe[2];
	int ready_pipe[2];
	int pull_cpu;
	pid_t tid;
	pid_t pull_tid;
	u32 ran;
	bool started;
};

static const char *mode_name(enum scenario_mode mode)
{
	switch (mode) {
	case MODE_IDLE:
		return "SCX_KICK_IDLE";
	case MODE_PREEMPT_KEEP_LAST:
		return "SCX_KICK_PREEMPT (keep-last)";
	case MODE_PREEMPT_REFILL:
		return "SCX_KICK_PREEMPT (refill)";
	case MODE_WAIT:
		return "SCX_KICK_WAIT";
	}
	return "unknown";
}

static u64 now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (u64)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

static void *waiter_fn(void *arg)
{
	struct thread_state *st = arg;
	char c = 1;

	st->tid = syscall(SYS_gettid);
	if (write(st->ready_pipe[1], &c, 1) != 1)
		return NULL;

	while (read(st->wake_pipe[0], &c, 1) == 1)
		__atomic_fetch_add(&st->ran, 1, __ATOMIC_RELEASE);

	return NULL;
}

static void *deq_fn(void *arg)
{
	struct thread_state *st = arg;
	cpu_set_t mask;
	char c = 1;

	if (write(st->ready_pipe[1], &c, 1) != 1)
		return NULL;

	while (read(st->wake_pipe[0], &c, 1) == 1) {
		CPU_ZERO(&mask);
		CPU_SET(st->pull_cpu, &mask);
		sched_setaffinity(st->pull_tid, sizeof(mask), &mask);
		__atomic_fetch_add(&st->ran, 1, __ATOMIC_RELEASE);
	}

	return NULL;
}

static void close_fd(int *fd)
{
	if (*fd >= 0) {
		close(*fd);
		*fd = -1;
	}
}

static void stop_thread(struct thread_state *st)
{
	close_fd(&st->wake_pipe[1]);
	if (st->started) {
		pthread_join(st->thread, NULL);
		st->started = false;
	}
	close_fd(&st->wake_pipe[0]);
	close_fd(&st->ready_pipe[0]);
	close_fd(&st->ready_pipe[1]);
}

static int start_thread(struct thread_state *st, void *(*fn)(void *),
			int cpu_a, int cpu_b)
{
	pthread_attr_t attr;
	cpu_set_t mask;
	char c;
	int err;

	memset(st, 0, sizeof(*st));
	st->wake_pipe[0] = -1;
	st->wake_pipe[1] = -1;
	st->ready_pipe[0] = -1;
	st->ready_pipe[1] = -1;

	if (pipe(st->wake_pipe) || pipe(st->ready_pipe)) {
		err = errno ?: EIO;
		goto err_out;
	}

	CPU_ZERO(&mask);
	CPU_SET(cpu_a, &mask);
	if (cpu_b >= 0)
		CPU_SET(cpu_b, &mask);

	err = pthread_attr_init(&attr);
	if (err)
		goto err_out;
	err = pthread_attr_setaffinity_np(&attr, sizeof(mask), &mask);
	if (!err)
		err = pthread_create(&st->thread, &attr, fn, st);
	pthread_attr_destroy(&attr);
	if (err)
		goto err_out;
	st->started = true;

	if (read(st->ready_pipe[0], &c, 1) != 1) {
		err = errno ?: EIO;
		goto err_out;
	}

	return 0;

err_out:
	stop_thread(st);
	return -err;
}

static bool wait_u32_eq(struct dispatch_kick *skel, const u32 *ptr,
			u32 expected, u64 timeout_ms)
{
	u64 deadline = now_ns() + timeout_ms * 1000000ULL;

	while (now_ns() < deadline) {
		if (__atomic_load_n(ptr, __ATOMIC_ACQUIRE) == expected)
			return true;
		if (UEI_EXITED(skel, uei))
			return false;
		usleep(50);
	}
	return __atomic_load_n(ptr, __ATOMIC_ACQUIRE) == expected;
}

static int run_bpf_prog(struct bpf_program *prog)
{
	LIBBPF_OPTS(bpf_test_run_opts, opts);

	return bpf_prog_test_run_opts(bpf_program__fd(prog), &opts);
}

static enum scx_test_status run_scenario(struct dispatch_kick_ctx *ctx,
					 enum scenario_mode mode)
{
	struct dispatch_kick *skel = ctx->skel;
	struct thread_state pull_st = {
		.wake_pipe = { -1, -1 }, .ready_pipe = { -1, -1 },
	};
	struct thread_state victim_st = {
		.wake_pipe = { -1, -1 }, .ready_pipe = { -1, -1 },
	};
	struct thread_state deq_st = {
		.wake_pipe = { -1, -1 }, .ready_pipe = { -1, -1 },
	};
	struct scx_test_gated_worker spinner = { .pid = -1, .start_fd = -1 };
	struct bpf_link *link = NULL;
	enum scx_test_status status = SCX_TEST_FAIL;
	bool need_spinner = mode != MODE_IDLE;
	int victim_cpu = mode == MODE_WAIT ? ctx->kick_cpu : ctx->target_cpu;
	u32 hits = 0, missed = 0;
	int trial;
	char c = 1;

	if (start_thread(&pull_st, waiter_fn, ctx->target_cpu,
			 ctx->pull_cpu)) {
		SCX_ERR("Failed to start pull worker");
		goto out;
	}
	if (start_thread(&victim_st, waiter_fn, victim_cpu, -1)) {
		SCX_ERR("Failed to start victim worker");
		goto out;
	}
	if (start_thread(&deq_st, deq_fn, ctx->pull_cpu, -1)) {
		SCX_ERR("Failed to start dequeue worker");
		goto out;
	}
	deq_st.pull_cpu = ctx->pull_cpu;
	deq_st.pull_tid = pull_st.tid;
	if (need_spinner) {
		spinner = scx_test_spawn_gated_worker(ctx->target_cpu, false);
		if (spinner.pid < 0) {
			SCX_ERR("Failed to start spinner worker");
			goto out;
		}
	}

	skel->bss->pull_pid = pull_st.tid;
	skel->bss->victim_pid = victim_st.tid;
	skel->bss->spinner_pid = need_spinner ? spinner.pid : 0;
	skel->bss->mode = mode;
	skel->bss->trial_seq = 0;
	skel->bss->arm_victim = 0;
	skel->bss->pull_enqueued = 0;
	skel->bss->deq_holding_rq = 0;
	skel->bss->deq_released_by_ctrl = 0;
	skel->bss->target_in_pull = 0;
	skel->bss->victim_enqueued = 0;
	skel->bss->wait_kicking = 0;
	skel->bss->release_deq = 0;
	skel->bss->spinner_running = 0;
	skel->bss->victim_sleeping = 0;
	skel->bss->pull_sleeping = 0;
	skel->bss->victim_ran = 0;
	skel->bss->spinner_refilled_ticks = 0;
	skel->bss->wait_extra_dispatch = 0;
	memset(&skel->data->uei, 0, sizeof(skel->data->uei));

	link = bpf_map__attach_struct_ops(skel->maps.dispatch_kick_ops);
	if (!link) {
		SCX_ERR("Failed to attach dispatch_kick_ops");
		goto out;
	}

	/*
	 * Do one warm-up wake of each waiter with trial_seq == 0 so
	 * ops.quiescent() confirms they are blocked in read() before trial 0.
	 */
	if (write(pull_st.wake_pipe[1], &c, 1) != 1 ||
	    !wait_u32_eq(skel, &pull_st.ran, 1, WAIT_TIMEOUT_MS) ||
	    !wait_u32_eq(skel, &skel->bss->pull_sleeping, 1, WAIT_TIMEOUT_MS)) {
		SCX_ERR("%s: pull worker warm-up failed", mode_name(mode));
		goto out;
	}
	if (write(victim_st.wake_pipe[1], &c, 1) != 1 ||
	    !wait_u32_eq(skel, &victim_st.ran, 1, WAIT_TIMEOUT_MS) ||
	    !wait_u32_eq(skel, &skel->bss->victim_sleeping, 1,
			 WAIT_TIMEOUT_MS)) {
		SCX_ERR("%s: victim worker warm-up failed", mode_name(mode));
		goto out;
	}

	if (need_spinner) {
		if (!scx_test_start_gated_worker(&spinner)) {
			SCX_ERR("Failed to start spinner loop");
			goto out;
		}
		if (!wait_u32_eq(skel, &skel->bss->spinner_running, 1,
				 WAIT_TIMEOUT_MS)) {
			SCX_ERR("Spinner did not start on CPU %d",
				ctx->target_cpu);
			goto out;
		}
	}

	for (trial = 0; trial < NR_TRIALS; trial++) {
		cpu_set_t both_mask;
		u32 prev_pull_ran = __atomic_load_n(&pull_st.ran,
						    __ATOMIC_ACQUIRE);
		u32 prev_deq_ran = __atomic_load_n(&deq_st.ran,
						   __ATOMIC_ACQUIRE);
		u32 prev_victim_ran = __atomic_load_n(&victim_st.ran,
						      __ATOMIC_ACQUIRE);
		u32 seq = trial + 1;
		u32 prev_refilled;
		u64 t0 = 0, elapsed_ms = 0;
		bool victim_ran = false;

		if (!wait_u32_eq(skel, &skel->bss->pull_sleeping, 1,
				 WAIT_TIMEOUT_MS) ||
		    !wait_u32_eq(skel, &skel->bss->victim_sleeping, 1,
				 WAIT_TIMEOUT_MS)) {
			SCX_ERR("%s trial %d: workers did not sleep before trial",
				mode_name(mode), trial);
			goto out;
		}
		if (need_spinner &&
		    !wait_u32_eq(skel, &skel->bss->spinner_running, 1,
				 WAIT_TIMEOUT_MS)) {
			SCX_ERR("%s trial %d: spinner not running on CPU %d",
				mode_name(mode), trial, ctx->target_cpu);
			goto out;
		}

		/* Restore pull_task's affinity to both CPUs for the next trial. */
		CPU_ZERO(&both_mask);
		CPU_SET(ctx->target_cpu, &both_mask);
		CPU_SET(ctx->pull_cpu, &both_mask);
		if (sched_setaffinity(pull_st.tid, sizeof(both_mask),
				      &both_mask)) {
			SCX_ERR("Failed to reset pull worker affinity (%d)",
				errno);
			goto out;
		}

		prev_refilled = __atomic_load_n(&skel->bss->spinner_refilled_ticks,
						__ATOMIC_ACQUIRE);
		__atomic_store_n(&skel->bss->trial_seq, seq, __ATOMIC_RELEASE);

		/* Step 1: Queue pull_task in DSQ_PULL on pull_cpu. */
		if (write(pull_st.wake_pipe[1], &c, 1) != 1) {
			SCX_ERR("Failed to wake pull worker");
			goto out;
		}
		if (!wait_u32_eq(skel, &skel->bss->pull_enqueued, seq,
				 WAIT_TIMEOUT_MS)) {
			SCX_ERR("%s trial %d: pull worker did not enqueue",
				mode_name(mode), trial);
			goto out;
		}

		/*
		 * Step 2: Have the dequeue worker enter ops.dequeue(pull_task)
		 * and hold pull_cpu's rq lock.
		 */
		if (write(deq_st.wake_pipe[1], &c, 1) != 1) {
			SCX_ERR("Failed to wake dequeue worker");
			goto out;
		}
		if (!wait_u32_eq(skel, &skel->bss->deq_holding_rq, seq,
				 WAIT_TIMEOUT_MS)) {
			SCX_ERR("%s trial %d: dequeue worker did not enter ops.dequeue",
				mode_name(mode), trial);
			goto out;
		}

		/* Step 3: Kick target_cpu into ops.dispatch() to pull DSQ_PULL. */
		if (run_bpf_prog(skel->progs.kick_target)) {
			SCX_ERR("%s trial %d: kick_target failed (%d)",
				mode_name(mode), trial, errno);
			goto out;
		}
		if (!wait_u32_eq(skel, &skel->bss->target_in_pull, seq,
				 WAIT_TIMEOUT_MS)) {
			__atomic_store_n(&skel->bss->release_deq, seq,
					 __ATOMIC_RELEASE);
			if (!wait_u32_eq(skel, &deq_st.ran, prev_deq_ran + 1,
					 WAIT_TIMEOUT_MS) ||
			    !wait_u32_eq(skel, &pull_st.ran, prev_pull_ran + 1,
					 WAIT_TIMEOUT_MS)) {
				SCX_ERR("%s trial %d: workers did not finish after pull timeout",
					mode_name(mode), trial);
				goto out;
			}
			missed++;
			continue;
		}

		/*
		 * Step 4 & 5: Wake victim_st so ops.enqueue() delivers the kick
		 * while target_cpu has dropped its rq lock inside
		 * consume_remote_task(), then release pull_cpu. In MODE_WAIT,
		 * ops.enqueue() runs under kick_cpu's rq lock to queue
		 * SCX_KICK_WAIT and arm wait_kicking atomically, and
		 * ops.stopping() releases pull_cpu right before
		 * kick_sync_wait_bal_cb() starts waiting.
		 */
		t0 = now_ns();
		__atomic_store_n(&skel->bss->arm_victim, seq, __ATOMIC_RELEASE);
		if (write(victim_st.wake_pipe[1], &c, 1) != 1) {
			__atomic_store_n(&skel->bss->release_deq, seq,
					 __ATOMIC_RELEASE);
			SCX_ERR("Failed to wake victim worker");
			goto out;
		}
		if (mode == MODE_WAIT) {
			/*
			 * If kick_one_cpu() did not queue a wait, nothing
			 * forced a reschedule. Yield so the zeroed slice
			 * switches kick_cpu to victim_pid and ops.stopping()
			 * releases pull_cpu.
			 */
			sched_yield();
			elapsed_ms = (now_ns() - t0) / 1000000ULL;
		} else {
			__atomic_store_n(&skel->bss->release_deq, seq,
					 __ATOMIC_RELEASE);
		}

		if (mode != MODE_WAIT)
			victim_ran = wait_u32_eq(skel, &skel->bss->victim_ran,
						 seq, WAIT_TIMEOUT_MS);

		if (UEI_EXITED(skel, uei)) {
			SCX_ERR("Scheduler exited (kind=%llu code=%lld msg='%s')",
				(unsigned long long)skel->data->uei.kind,
				(long long)skel->data->uei.exit_code,
				skel->data->uei.msg);
			goto out;
		}

		if (mode != MODE_WAIT) {
			u32 refilled_ticks =
				__atomic_load_n(&skel->bss->spinner_refilled_ticks,
						__ATOMIC_ACQUIRE) -
				prev_refilled;

			if (!victim_ran) {
				SCX_ERR("%s trial %d: victim stranded (enq=%u)",
					mode_name(mode), trial,
					__atomic_load_n(&skel->bss->victim_enqueued,
							__ATOMIC_ACQUIRE) == seq);
				goto out;
			}

			if (need_spinner && refilled_ticks) {
				SCX_ERR("%s trial %d: spinner ticked %u time(s) after kick",
					mode_name(mode), trial, refilled_ticks);
				goto out;
			}
		}

		if (!wait_u32_eq(skel, &deq_st.ran, prev_deq_ran + 1,
				 WAIT_TIMEOUT_MS) ||
		    !wait_u32_eq(skel, &pull_st.ran, prev_pull_ran + 1,
				 WAIT_TIMEOUT_MS) ||
		    !wait_u32_eq(skel, &victim_st.ran, prev_victim_ran + 1,
				 WAIT_TIMEOUT_MS)) {
			SCX_ERR("%s trial %d: workers did not finish trial",
				mode_name(mode), trial);
			goto out;
		}

		if (__atomic_load_n(&skel->bss->deq_released_by_ctrl,
				    __ATOMIC_ACQUIRE) != seq) {
			missed++;
			continue;
		}

		hits++;

		if (mode == MODE_WAIT) {
			if (elapsed_ms >= WAIT_STALL_THRESH_MS) {
				SCX_ERR("SCX_KICK_WAIT trial %d: waiter stalled %llu ms",
					trial, (unsigned long long)elapsed_ms);
				goto out;
			}
			if (__atomic_load_n(&skel->bss->wait_extra_dispatch,
					    __ATOMIC_ACQUIRE) == seq) {
				SCX_ERR("SCX_KICK_WAIT trial %d: spinner slice cleared",
					trial);
				goto out;
			}
		}
	}

	if (hits < NR_TRIALS / 2) {
		SCX_ERR("%s: too few race-window hits (%u/%d, missed=%u)",
			mode_name(mode), hits, NR_TRIALS, missed);
		goto out;
	}

	status = SCX_TEST_PASS;
out:
	__atomic_store_n(&skel->bss->release_deq, ~0U, __ATOMIC_RELEASE);
	if (link)
		bpf_link__destroy(link);
	scx_test_stop_gated_worker(&spinner);
	stop_thread(&deq_st);
	stop_thread(&victim_st);
	stop_thread(&pull_st);
	return status;
}

static enum scx_test_status setup(void **ctx_ptr)
{
	struct dispatch_kick_ctx *ctx;
	cpu_set_t mask;
	int cpus[3];
	int nr_cpus = 0, cpu;

	ctx = calloc(1, sizeof(*ctx));
	SCX_FAIL_IF(!ctx, "Failed to allocate context");

	if (sched_getaffinity(0, sizeof(ctx->orig_mask), &ctx->orig_mask)) {
		free(ctx);
		SCX_FAIL("Failed to get affinity (%d)", errno);
	}

	for (cpu = 0; cpu < CPU_SETSIZE && nr_cpus < 3; cpu++) {
		if (CPU_ISSET(cpu, &ctx->orig_mask))
			cpus[nr_cpus++] = cpu;
	}

	if (nr_cpus < 3) {
		printf("SKIP: three allowed CPUs are required\n");
		free(ctx);
		return SCX_TEST_SKIP;
	}

	ctx->kick_cpu = cpus[0];
	ctx->pull_cpu = cpus[1];
	ctx->target_cpu = cpus[2];

	CPU_ZERO(&mask);
	CPU_SET(ctx->kick_cpu, &mask);
	if (sched_setaffinity(0, sizeof(mask), &mask)) {
		int kick_cpu = ctx->kick_cpu;

		free(ctx);
		SCX_FAIL("Failed to pin controller to CPU %d (%d)",
			 kick_cpu, errno);
	}

	ctx->skel = SCX_OPS_OPEN(dispatch_kick_ops, dispatch_kick);
	if (!ctx->skel) {
		sched_setaffinity(0, sizeof(ctx->orig_mask), &ctx->orig_mask);
		free(ctx);
		SCX_FAIL("Failed to open dispatch_kick skel");
	}

	SCX_OPS_LOAD(ctx->skel, dispatch_kick_ops, dispatch_kick, uei);

	ctx->skel->bss->target_cpu = ctx->target_cpu;
	ctx->skel->bss->pull_cpu = ctx->pull_cpu;
	ctx->skel->bss->kick_cpu = ctx->kick_cpu;

	*ctx_ptr = ctx;
	return SCX_TEST_PASS;
}

static enum scx_test_status run(void *ctx_ptr)
{
	struct dispatch_kick_ctx *ctx = ctx_ptr;
	enum scenario_mode mode;
	enum scx_test_status status;

	for (mode = MODE_IDLE; mode <= MODE_WAIT; mode++) {
		status = run_scenario(ctx, mode);
		if (status != SCX_TEST_PASS)
			return status;
	}

	return SCX_TEST_PASS;
}

static void cleanup(void *ctx_ptr)
{
	struct dispatch_kick_ctx *ctx = ctx_ptr;

	if (ctx->skel)
		dispatch_kick__destroy(ctx->skel);
	sched_setaffinity(0, sizeof(ctx->orig_mask), &ctx->orig_mask);
	free(ctx);
}

static struct scx_test dispatch_kick = {
	.name = "dispatch_kick",
	.description = "Verify kicks arriving during dispatch_one() are not lost",
	.setup = setup,
	.run = run,
	.cleanup = cleanup,
};

REGISTER_SCX_TEST(&dispatch_kick)
