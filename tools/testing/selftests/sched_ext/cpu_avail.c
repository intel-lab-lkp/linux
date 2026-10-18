// SPDX-License-Identifier: GPL-2.0
/*
 * Verify that ops.cpu_acquire/release() are invoked on every change of a
 * CPU's availability to the BPF scheduler, and only then.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include "cpu_avail.h"

#define NR_RELOADS	5

struct cpu_avail_ctx {
	struct cpu_avail *skel;
	struct bpf_link *link;
	cpu_set_t orig_mask;
	int nr_cpus;
	int ctl_cpu;		/* where the test itself runs */
	int tgt_cpu;		/* the CPU being tested */
};

/* poll @cond for up to @ms milliseconds */
#define WAIT_FOR(cond, ms)						\
({									\
	u64 __end = now_ns() + (ms) * 1000000ULL;			\
	bool __ok;							\
									\
	while (!(__ok = (cond)) && now_ns() < __end)			\
		sleep_ms(1);						\
	__ok;								\
})

/*
 * An RT task waking up on an idle CPU must release it and the CPU must be
 * acquired again when the RT task goes back to sleep. This never goes
 * through the SCX class.
 */
static enum scx_test_status test_idle_to_rt(struct cpu_avail_ctx *ctx)
{
	struct cpu_avail__bss *bss = ctx->skel->bss;
	struct task_spec spec = {
		.cpu = ctx->tgt_cpu, .policy = SCHED_FIFO, .prio = 10,
		.period_us = 5000, .run_us = 500, .duration_ms = 500,
	};
	int cpu = ctx->tgt_cpu;
	u64 rt = bss->nr_reasons[cpu][REASON(RT)];
	u64 idle = bss->nr_idle_releases[cpu];
	u64 acq = bss->nr_acquires[cpu];
	pid_t pid;

	pid = spawn_task(&spec);
	SCX_FAIL_IF(pid < 0, "Failed to fork (%d)", errno);
	SCX_FAIL_IF(!wait_task(pid), "RT task failed");

	SCX_GT(bss->nr_reasons[cpu][REASON(RT)], rt);
	SCX_GT(bss->nr_idle_releases[cpu], idle);
	SCX_GT(bss->nr_acquires[cpu], acq);
	SCX_ASSERT(WAIT_FOR(bss->acquired[cpu], 100));

	return SCX_TEST_PASS;
}

/* @policy is the hog's SCX policy, SCHED_OTHER or SCHED_EXT */
static pid_t spawn_hog(struct cpu_avail_ctx *ctx, int policy)
{
	struct task_spec spec = { .cpu = ctx->tgt_cpu, .policy = policy };
	int go_fd;
	pid_t pid;

	pid = fork_task(&spec, &go_fd);
	if (pid < 0)
		return pid;

	/* infinite slice so that it stays current until it changes class */
	ctx->skel->bss->hog_tgid = pid;
	start_task(go_fd);
	return pid;
}

static void stop_hog(struct cpu_avail_ctx *ctx, pid_t pid)
{
	kill_task(pid);
	ctx->skel->bss->hog_tgid = 0;
}

/*
 * Switch @hog, which runs on the target CPU, from @scx_policy to @policy from
 * the control CPU and wait for the resulting remote CLASS_CHANGE release. The
 * hog is normally current but something else, e.g. the stopper, may have
 * preempted it at that moment, making the release local. If so, switch it
 * back and retry once.
 */
static bool hog_leave_scx(struct cpu_avail_ctx *ctx, pid_t hog, int scx_policy,
			  int policy, int prio)
{
	struct cpu_avail__bss *bss = ctx->skel->bss;
	int cpu = ctx->tgt_cpu, i;
	u64 cc, remote;

	for (i = 0; i < 2; i++) {
		if (!WAIT_FOR(bss->acquired[cpu], 500)) {
			SCX_ERR("CPU %d not acquired", cpu);
			return false;
		}
		sleep_ms(50);

		cc = bss->nr_reasons[cpu][REASON(CLASS_CHANGE)];
		remote = bss->nr_remote_releases[cpu];
		if (set_policy(hog, policy, prio)) {
			SCX_ERR("Failed to set policy %d (%d)", policy, errno);
			return false;
		}
		if (WAIT_FOR(bss->nr_reasons[cpu][REASON(CLASS_CHANGE)] > cc, 100) &&
		    bss->nr_remote_releases[cpu] > remote)
			return true;

		fprintf(stderr, "No remote CLASS_CHANGE release (%lu -> %lu, %lu -> %lu)%s\n",
			cc, bss->nr_reasons[cpu][REASON(CLASS_CHANGE)],
			remote, bss->nr_remote_releases[cpu],
			i ? "" : ", retrying");
		if (set_policy(hog, scx_policy, 0)) {
			SCX_ERR("Failed to set policy %d (%d)", scx_policy, errno);
			return false;
		}
	}

	return false;
}

/*
 * The running SCX task (policy @scx_policy) switching to @policy through
 * sched_setscheduler() from another CPU must release the CPU without a
 * context switch, and the switch back must acquire it.
 */
static enum scx_test_status class_change(struct cpu_avail_ctx *ctx,
					 int scx_policy, int policy, int prio)
{
	struct cpu_avail__bss *bss = ctx->skel->bss;
	int cpu = ctx->tgt_cpu;
	enum scx_test_status ret = SCX_TEST_FAIL;
	u64 acq;
	pid_t hog;

	hog = spawn_hog(ctx, scx_policy);
	SCX_FAIL_IF(hog < 0, "Failed to fork (%d)", errno);

	if (!hog_leave_scx(ctx, hog, scx_policy, policy, prio))
		goto out;
	sleep_ms(20);

	acq = bss->nr_acquires[cpu];
	if (set_policy(hog, scx_policy, 0)) {
		SCX_ERR("Failed to set policy %d (%d)", scx_policy, errno);
		goto out;
	}
	if (!WAIT_FOR(bss->nr_acquires[cpu] > acq && bss->acquired[cpu], 100)) {
		SCX_ERR("CPU %d not acquired after switching back", cpu);
		goto out;
	}

	ret = SCX_TEST_PASS;
out:
	stop_hog(ctx, hog);
	return ret;
}

static enum scx_test_status test_class_change(struct cpu_avail_ctx *ctx)
{
	return class_change(ctx, SCHED_OTHER, SCHED_FIFO, 1);
}

/*
 * Same as test_class_change() but with tasks queued on the target CPU's local
 * DSQ and ops.cpu_release() calling the legacy scx_bpf_reenqueue_local().
 * The tasks must be re-enqueued from the target CPU's local DSQ even though
 * ops.cpu_release() runs on another CPU.
 */
static enum scx_test_status test_remote_reenq(struct cpu_avail_ctx *ctx)
{
	struct cpu_avail__bss *bss = ctx->skel->bss;
	struct task_spec spec = { .cpu = ctx->tgt_cpu, .policy = SCHED_OTHER };
	enum scx_test_status ret = SCX_TEST_FAIL;
	pid_t hog, waiters[2] = { -1, -1 };
	u64 remote, tasks, enqs;
	int i;

	hog = spawn_hog(ctx, SCHED_OTHER);
	SCX_FAIL_IF(hog < 0, "Failed to fork (%d)", errno);

	if (!WAIT_FOR(bss->acquired[ctx->tgt_cpu], 500)) {
		SCX_ERR("CPU %d not acquired", ctx->tgt_cpu);
		goto out;
	}
	sleep_ms(50);

	/* these queue up behind the hog on the target CPU's local DSQ */
	for (i = 0; i < 2; i++) {
		waiters[i] = spawn_task(&spec);
		if (waiters[i] < 0) {
			SCX_ERR("Failed to fork (%d)", errno);
			goto out;
		}
	}
	sleep_ms(100);

	/* a first attempt may release and re-enqueue locally, count remote only */
	remote = bss->nr_reenq_remote;
	tasks = bss->nr_reenq_remote_tasks;
	enqs = bss->nr_reenq_enqueues;

	bss->reenq_cpu = ctx->tgt_cpu;
	bss->reenq_enabled = true;
	if (!hog_leave_scx(ctx, hog, SCHED_OTHER, SCHED_FIFO, 1))
		goto out;
	bss->reenq_enabled = false;

	if (bss->nr_reenq_remote <= remote ||
	    bss->nr_reenq_remote_tasks <= tasks ||
	    bss->nr_reenq_enqueues <= enqs) {
		SCX_ERR("Bad reenq: remote %lu->%lu tasks %lu->%lu enqs %lu->%lu",
			remote, bss->nr_reenq_remote, tasks,
			bss->nr_reenq_remote_tasks, enqs, bss->nr_reenq_enqueues);
		goto out;
	}

	ret = SCX_TEST_PASS;
out:
	bss->reenq_enabled = false;
	for (i = 0; i < 2; i++)
		kill_task(waiters[i]);
	stop_hog(ctx, hog);
	return ret;
}

struct pi_ctx {
	pthread_mutex_t mutex;
	atomic_bool pinned;
	atomic_bool held;
	int owner_cpu;
	int waiter_cpu;
	bool failed;
};

static void *pi_owner_fn(void *arg)
{
	struct pi_ctx *pi = arg;

	if (pin_to_cpu(0, pi->owner_cpu)) {
		pi->failed = true;
		atomic_store(&pi->pinned, true);
		atomic_store(&pi->held, true);
		return NULL;
	}
	atomic_store(&pi->pinned, true);

	pthread_mutex_lock(&pi->mutex);
	atomic_store(&pi->held, true);
	spin_us(300 * 1000);
	pthread_mutex_unlock(&pi->mutex);
	return NULL;
}

static void *pi_waiter_fn(void *arg)
{
	struct pi_ctx *pi = arg;
	struct sched_param param = { .sched_priority = 10 };

	if (pin_to_cpu(0, pi->waiter_cpu) ||
	    pthread_setschedparam(pthread_self(), SCHED_FIFO, &param)) {
		pi->failed = true;
		return NULL;
	}

	while (!atomic_load(&pi->held))
		;
	/* boosts the owner, which runs on another CPU */
	pthread_mutex_lock(&pi->mutex);
	pthread_mutex_unlock(&pi->mutex);
	return NULL;
}

static int run_pi(int owner_cpu, int waiter_cpu)
{
	struct pi_ctx pi = { .owner_cpu = owner_cpu, .waiter_cpu = waiter_cpu };
	pthread_mutexattr_t attr;
	pthread_t owner, waiter;

	pthread_mutexattr_init(&attr);
	if (pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT) ||
	    pthread_mutex_init(&pi.mutex, &attr))
		return EXIT_FAILURE;

	if (pthread_create(&owner, NULL, pi_owner_fn, &pi))
		return EXIT_FAILURE;

	/*
	 * The threads start on the waiter's CPU. Don't let the busy-waiting RT
	 * waiter starve the owner before it has moved to its own CPU.
	 */
	while (!atomic_load(&pi.pinned))
		usleep(1000);

	if (pthread_create(&waiter, NULL, pi_waiter_fn, &pi)) {
		pthread_join(owner, NULL);
		return EXIT_FAILURE;
	}
	pthread_join(waiter, NULL);
	pthread_join(owner, NULL);

	return pi.failed ? EXIT_FAILURE : EXIT_SUCCESS;
}

/*
 * An SCX task holding a PI mutex is boosted to RT by an RT waiter on another
 * CPU. Its CPU must be released while it's boosted and acquired again once
 * it's deboosted.
 */
static enum scx_test_status test_pi_boost(struct cpu_avail_ctx *ctx)
{
	struct cpu_avail__bss *bss = ctx->skel->bss;
	int cpu = ctx->tgt_cpu;
	u64 cc = bss->nr_reasons[cpu][REASON(CLASS_CHANGE)];
	u64 rt = bss->nr_reasons[cpu][REASON(RT)];
	u64 acq = bss->nr_acquires[cpu];
	pid_t pid;

	pid = fork();
	SCX_FAIL_IF(pid < 0, "Failed to fork (%d)", errno);
	if (!pid)
		exit(run_pi(ctx->tgt_cpu, ctx->ctl_cpu));

	SCX_FAIL_IF(!wait_task(pid), "PI test failed");

	/* boosting a running owner releases with CLASS_CHANGE, a queued one RT */
	SCX_GT(bss->nr_reasons[cpu][REASON(CLASS_CHANGE)] - cc +
	       bss->nr_reasons[cpu][REASON(RT)] - rt, 0);
	SCX_GT(bss->nr_acquires[cpu], acq);
	SCX_ASSERT(WAIT_FOR(bss->acquired[cpu], 100));

	return SCX_TEST_PASS;
}

/*
 * Run RT tasks, SCX tasks and sched_setscheduler() class changes on all CPUs
 * at once. The sched_switch checker must not find any inconsistencies.
 */
static enum scx_test_status test_churn(struct cpu_avail_ctx *ctx)
{
	struct cpu_avail__bss *bss = ctx->skel->bss;
	struct task_spec spinner = { .cpu = -1, .policy = SCHED_OTHER };
	struct task_spec rt = {
		.policy = SCHED_FIFO, .prio = 20,
		.period_us = 1000, .run_us = 200, .duration_ms = 1500,
	};
	enum scx_test_status ret = SCX_TEST_FAIL;
	int nr_spinners = 0, nr_rts = 0, cpu, i;
	pid_t *spinners, *rts;
	u64 checks = bss->nr_checks;
	u64 end;

	spinners = calloc(ctx->nr_cpus, sizeof(pid_t));
	rts = calloc(ctx->nr_cpus, sizeof(pid_t));
	if (!spinners || !rts) {
		SCX_ERR("Failed to allocate");
		goto out;
	}

	for (cpu = 0; cpu < ctx->nr_cpus; cpu++) {
		if (!cpu_is_online(cpu))
			continue;

		spinners[nr_spinners] = spawn_task(&spinner);
		if (spinners[nr_spinners] < 0) {
			SCX_ERR("Failed to fork (%d)", errno);
			goto out;
		}
		nr_spinners++;

		rt.cpu = cpu;
		rts[nr_rts] = spawn_task(&rt);
		if (rts[nr_rts] < 0) {
			SCX_ERR("Failed to fork (%d)", errno);
			goto out;
		}
		nr_rts++;
	}

	/* flip a spinner between SCX and RT while the RT tasks run */
	end = now_ns() + 1500 * 1000000ULL;
	for (i = 0; now_ns() < end; i++) {
		if (set_policy(spinners[0], i % 2 ? SCHED_OTHER : SCHED_FIFO,
			       i % 2 ? 0 : 1)) {
			SCX_ERR("Failed to set policy (%d)", errno);
			goto out;
		}
		sleep_ms(2);
	}

	for (i = 0; i < nr_rts; i++) {
		if (!wait_task(rts[i])) {
			SCX_ERR("RT task failed");
			rts[i] = -1;
			goto out;
		}
		rts[i] = -1;
	}

	if (bss->nr_checks <= checks || bss->nr_violations) {
		SCX_ERR("checks %lu -> %lu, violations %lu", checks,
			bss->nr_checks, bss->nr_violations);
		goto out;
	}

	ret = SCX_TEST_PASS;
out:
	for (i = 0; i < nr_rts; i++)
		kill_task(rts[i]);
	for (i = 0; i < nr_spinners; i++)
		kill_task(spinners[i]);
	free(spinners);
	free(rts);
	return ret;
}

/*
 * Neither callback may be invoked between ops.cpu_offline() and
 * ops.cpu_online(), and the CPU must be acquired after ops.cpu_online().
 */
static enum scx_test_status test_hotplug(struct cpu_avail_ctx *ctx)
{
	struct cpu_avail__bss *bss = ctx->skel->bss;
	enum scx_test_status ret = SCX_TEST_FAIL;
	int cpu = ctx->tgt_cpu;
	char path[64];
	u64 acq;

	snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/online", cpu);
	if (access(path, W_OK)) {
		fprintf(stderr, "CPU %d can't be offlined, skipping hotplug\n", cpu);
		return SCX_TEST_PASS;
	}

	/*
	 * The kernel releases the CPU right before ops.cpu_offline(), which
	 * updates the BPF side without holding the rq lock. Don't check the
	 * CPU while it's being hotplugged.
	 */
	bss->hp_cpu = cpu;
	bss->hp_busy = true;

	acq = bss->nr_acquires[cpu];
	if (file_write_long(path, 0)) {
		SCX_ERR("Failed to offline CPU %d", cpu);
		goto out;
	}
	if (!bss->offline[cpu]) {
		SCX_ERR("ops.cpu_offline() not called for CPU %d", cpu);
		goto out;
	}
	sleep_ms(100);

	if (file_write_long(path, 1)) {
		SCX_ERR("Failed to online CPU %d", cpu);
		goto out;
	}
	if (bss->offline[cpu] ||
	    !WAIT_FOR(bss->nr_acquires[cpu] > acq && bss->acquired[cpu], 500)) {
		SCX_ERR("CPU %d not acquired after onlining", cpu);
		goto out;
	}
	ret = SCX_TEST_PASS;
out:
	bss->hp_busy = false;
	if (ret != SCX_TEST_PASS)
		return ret;
	SCX_EQ(bss->nr_offline_cbs, 0);
	return SCX_TEST_PASS;
}

/*
 * In partial mode, only SCHED_EXT tasks are SCX tasks and fair tasks
 * take the CPU away from the BPF scheduler: idle -> fair, SCX -> fair
 * preemption and an SCX task switching to SCHED_OTHER must release the CPU
 * with SCX_CPU_PREEMPT_FAIR or SCX_CPU_PREEMPT_CLASS_CHANGE.
 */
static enum scx_test_status partial_scenarios(struct cpu_avail_ctx *ctx)
{
	struct cpu_avail__bss *bss = ctx->skel->bss;
	struct task_spec fair = {
		.cpu = ctx->tgt_cpu, .policy = SCHED_OTHER,
		.period_us = 5000, .run_us = 500, .duration_ms = 300,
	};
	int cpu = ctx->tgt_cpu;
	enum scx_test_status ret;
	u64 rels, idle, acq;
	pid_t pid, hog;

	/* idle -> fair -> idle */
	fprintf(stderr, "cpu_avail: partial idle_to_fair on CPU %d\n", cpu);
	rels = bss->nr_reasons[cpu][REASON(FAIR)];
	idle = bss->nr_idle_releases[cpu];
	acq = bss->nr_acquires[cpu];
	pid = spawn_task(&fair);
	SCX_FAIL_IF(pid < 0, "Failed to fork (%d)", errno);
	SCX_FAIL_IF(!wait_task(pid), "fair task failed");
	SCX_GT(bss->nr_reasons[cpu][REASON(FAIR)], rels);
	SCX_GT(bss->nr_idle_releases[cpu], idle);
	SCX_GT(bss->nr_acquires[cpu], acq);
	SCX_ASSERT(WAIT_FOR(bss->acquired[cpu], 100));

	/* a fair task preempting an SCX task */
	fprintf(stderr, "cpu_avail: partial scx_to_fair on CPU %d\n", cpu);
	hog = spawn_hog(ctx, SCHED_EXT);
	SCX_FAIL_IF(hog < 0, "Failed to fork (%d)", errno);
	if (!WAIT_FOR(bss->acquired[cpu], 500)) {
		stop_hog(ctx, hog);
		SCX_FAIL("CPU %d not acquired", cpu);
	}
	/* only count releases from put_prev_task_scx() of the hog */
	rels = bss->nr_hog_fair_releases[cpu];
	acq = bss->nr_acquires[cpu];
	pid = spawn_task(&fair);
	if (pid < 0 || !wait_task(pid)) {
		stop_hog(ctx, hog);
		SCX_FAIL("fair task failed");
	}
	stop_hog(ctx, hog);
	SCX_GT(bss->nr_hog_fair_releases[cpu], rels);
	SCX_GT(bss->nr_acquires[cpu], acq);

	/* SCHED_EXT -> SCHED_OTHER on a running task */
	fprintf(stderr, "cpu_avail: partial class_change on CPU %d\n", cpu);
	ret = class_change(ctx, SCHED_EXT, SCHED_OTHER, 0);
	if (ret != SCX_TEST_PASS)
		return ret;

	return check_consistency(ctx->skel);
}

static enum scx_test_status test_partial(struct cpu_avail_ctx *ctx)
{
	struct cpu_avail *main_skel = ctx->skel;
	enum scx_test_status ret;
	struct bpf_link *link;

	ctx->skel = cpu_avail_open_load();
	if (!ctx->skel) {
		ctx->skel = main_skel;
		SCX_FAIL("Failed to open and load skel");
	}

	ctx->skel->bss->partial = true;
	link = bpf_map__attach_struct_ops(ctx->skel->maps.cpu_avail_partial_ops);
	if (!link) {
		ret = SCX_TEST_FAIL;
		SCX_ERR("Failed to attach scheduler");
	} else {
		ctx->skel->bss->check_enabled = true;
		ret = partial_scenarios(ctx);
		bpf_link__destroy(link);
	}

	cpu_avail__destroy(ctx->skel);
	ctx->skel = main_skel;
	return ret;
}

/*
 * Every scheduler instance starts with all CPUs released and must see an
 * initial ops.cpu_acquire() for every online CPU, regardless of what the
 * previous instance left behind.
 */
static enum scx_test_status test_reload(struct cpu_avail_ctx *ctx)
{
	enum scx_test_status ret;
	int i, cpu;

	for (i = 0; i < NR_RELOADS; i++) {
		struct cpu_avail *skel;
		struct bpf_link *link;

		skel = cpu_avail_open_load();
		SCX_FAIL_IF(!skel, "Failed to open and load skel");

		link = bpf_map__attach_struct_ops(skel->maps.cpu_avail_ops);
		if (!link) {
			cpu_avail__destroy(skel);
			SCX_FAIL("Failed to attach scheduler");
		}
		skel->bss->check_enabled = true;
		sleep_ms(100);

		ret = SCX_TEST_PASS;
		for (cpu = 0; cpu < ctx->nr_cpus; cpu++) {
			if (cpu_is_online(cpu) && !skel->bss->nr_acquires[cpu]) {
				SCX_ERR("reload %d: CPU %d not acquired", i, cpu);
				ret = SCX_TEST_FAIL;
			}
		}
		if (ret == SCX_TEST_PASS)
			ret = check_consistency(skel);

		bpf_link__destroy(link);
		cpu_avail__destroy(skel);
		if (ret != SCX_TEST_PASS)
			return ret;
	}

	return SCX_TEST_PASS;
}

static enum scx_test_status setup(void **ctxp)
{
	struct cpu_avail_ctx *ctx;
	int cpu;

	ctx = calloc(1, sizeof(*ctx));
	SCX_FAIL_IF(!ctx, "Failed to allocate");

	ctx->nr_cpus = libbpf_num_possible_cpus();
	ctx->ctl_cpu = -1;
	ctx->tgt_cpu = -1;
	for (cpu = 0; cpu < ctx->nr_cpus; cpu++) {
		if (!cpu_is_online(cpu))
			continue;
		if (ctx->ctl_cpu < 0)
			ctx->ctl_cpu = cpu;
		else
			ctx->tgt_cpu = cpu;
	}
	if (ctx->tgt_cpu < 0) {
		fprintf(stderr, "Needs at least 2 online CPUs\n");
		free(ctx);
		return SCX_TEST_SKIP;
	}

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
	struct cpu_avail_ctx *ctx = arg;
	static const struct {
		const char *name;
		enum scx_test_status (*fn)(struct cpu_avail_ctx *ctx);
	} tests[] = {
		{ "idle_to_rt", test_idle_to_rt },
		{ "class_change", test_class_change },
		{ "remote_reenq", test_remote_reenq },
		{ "pi_boost", test_pi_boost },
		{ "churn", test_churn },
		{ "hotplug", test_hotplug },
	};
	enum scx_test_status ret;
	int i;

	ctx->link = bpf_map__attach_struct_ops(ctx->skel->maps.cpu_avail_ops);
	SCX_FAIL_IF(!ctx->link, "Failed to attach scheduler");
	ctx->skel->bss->check_enabled = true;

	for (i = 0; i < ARRAY_SIZE(tests); i++) {
		fprintf(stderr, "cpu_avail: %s on CPU %d\n", tests[i].name,
			ctx->tgt_cpu);
		ret = tests[i].fn(ctx);
		if (ret != SCX_TEST_PASS)
			return ret;
	}

	ret = check_consistency(ctx->skel);
	if (ret != SCX_TEST_PASS)
		return ret;

	bpf_link__destroy(ctx->link);
	ctx->link = NULL;
	ctx->skel->bss->check_enabled = false;

	ret = test_partial(ctx);
	if (ret != SCX_TEST_PASS)
		return ret;

	fprintf(stderr, "cpu_avail: reload\n");
	return test_reload(ctx);
}

static void cleanup(void *arg)
{
	struct cpu_avail_ctx *ctx = arg;

	bpf_link__destroy(ctx->link);
	cpu_avail__destroy(ctx->skel);
	sched_setaffinity(0, sizeof(ctx->orig_mask), &ctx->orig_mask);
	free(ctx);
}

struct scx_test cpu_avail = {
	.name = "cpu_avail",
	.description = "Verify that ops.cpu_acquire/release() track CPU availability",
	.setup = setup,
	.run = run,
	.cleanup = cleanup,
};
REGISTER_SCX_TEST(&cpu_avail)
