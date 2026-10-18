/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Helpers shared by the cpu_avail and cpu_avail_core tests.
 */
#ifndef __CPU_AVAIL_H__
#define __CPU_AVAIL_H__

#include <bpf/bpf.h>
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <scx/common.h>
#include "cpu_avail.bpf.skel.h"
#include "scx_test.h"
#include "util.h"

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(x)	(sizeof(x) / sizeof((x)[0]))
#endif

#ifndef SCHED_EXT
#define SCHED_EXT	7
#endif

#define REASON(__name)							\
	__COMPAT_ENUM_OR_ZERO("scx_cpu_preempt_reason", "SCX_CPU_PREEMPT_" #__name)

static inline u64 now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

static inline void spin_us(u64 us)
{
	u64 end = now_ns() + us * 1000;

	while (now_ns() < end)
		;
}

static inline void sleep_ms(u64 ms)
{
	usleep(ms * 1000);
}

static inline int pin_to_cpu(pid_t pid, int cpu)
{
	cpu_set_t mask;

	CPU_ZERO(&mask);
	CPU_SET(cpu, &mask);
	return sched_setaffinity(pid, sizeof(mask), &mask);
}

static inline int set_policy(pid_t pid, int policy, int prio)
{
	struct sched_param param = { .sched_priority = prio };

	return sched_setscheduler(pid, policy, &param);
}

static inline bool cpu_is_online(int cpu)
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

/*
 * What a forked task does once it's been released. @period_us == 0 means spin
 * forever. Otherwise, sleep for @period_us - @run_us and then spin for @run_us
 * in a loop for @duration_ms.
 */
struct task_spec {
	int cpu;		/* -1 for no affinity */
	int policy;
	int prio;
	u64 period_us;
	u64 run_us;
	u64 duration_ms;
};

static inline void task_body(const struct task_spec *spec)
{
	u64 end;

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
 * Fork a task according to @spec. The child blocks until start_task() is
 * called on the returned pid so that the caller can set things up for it
 * first. Returns the child's pid, or -1 on failure. @go_fd receives the write
 * end of the pipe that releases the child.
 */
static inline pid_t fork_task(const struct task_spec *spec, int *go_fd)
{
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
		if (spec->cpu >= 0 && pin_to_cpu(0, spec->cpu))
			exit(EXIT_FAILURE);
		if (spec->policy != SCHED_OTHER &&
		    set_policy(0, spec->policy, spec->prio))
			exit(EXIT_FAILURE);
		task_body(spec);
		exit(EXIT_SUCCESS);
	}

	close(fds[0]);
	*go_fd = fds[1];
	return pid;
}

static inline void start_task(int go_fd)
{
	char c = 1;

	if (write(go_fd, &c, 1) != 1)
		perror("write");
	close(go_fd);
}

static inline pid_t spawn_task(const struct task_spec *spec)
{
	int go_fd;
	pid_t pid;

	pid = fork_task(spec, &go_fd);
	if (pid > 0)
		start_task(go_fd);
	return pid;
}

static inline bool wait_task(pid_t pid)
{
	int status;

	if (waitpid(pid, &status, 0) != pid)
		return false;
	return WIFEXITED(status) && WEXITSTATUS(status) == EXIT_SUCCESS;
}

static inline void kill_task(pid_t pid)
{
	if (pid <= 0)
		return;
	kill(pid, SIGKILL);
	waitpid(pid, NULL, 0);
}

static inline struct cpu_avail *cpu_avail_open_load(void)
{
	struct cpu_avail *skel;

	skel = cpu_avail__open();
	if (!skel)
		return NULL;
	SCX_ENUM_INIT(skel);
	skel->rodata->nr_cpus = libbpf_num_possible_cpus();
	if (cpu_avail__load(skel))
		goto err;

	/* attach the sched_switch checker, a struct_ops is attached later */
	bpf_map__set_autoattach(skel->maps.cpu_avail_ops, false);
	bpf_map__set_autoattach(skel->maps.cpu_avail_partial_ops, false);
	if (cpu_avail__attach(skel))
		goto err;

	return skel;
err:
	cpu_avail__destroy(skel);
	return NULL;
}

/* common checks on the state accumulated by the BPF side */
static inline enum scx_test_status check_consistency(struct cpu_avail *skel)
{
	struct cpu_avail__bss *bss = skel->bss;

	if (bss->nr_violations)
		SCX_ERR("first violation: cpu=%d pid=%d prio=%d acquired=%d",
			bss->violation_cpu, bss->violation_pid,
			bss->violation_prio, bss->violation_acquired);
	SCX_EQ(bss->nr_violations, 0);
	SCX_GT(bss->nr_checks, 0);
	SCX_EQ(bss->nr_dbl_acquires, 0);
	SCX_EQ(bss->nr_dbl_releases, 0);
	SCX_EQ(bss->nr_offline_cbs, 0);
	return SCX_TEST_PASS;
}

#endif /* __CPU_AVAIL_H__ */
