// SPDX-License-Identifier: GPL-2.0
/*
 * An RT task wakes a task with a sync wakeup (a pipe write) and keeps
 * running. The wakee must not be queued behind the RT task on its CPU
 * while other CPUs are idle. Otherwise it waits until the RT task blocks
 * or the ext dl_server runs it.
 *
 * The minimal scheduler has no ops.select_cpu(), so the kernel's default
 * idle selection picks the wakee's CPU.
 *
 * How long the wakee waits depends on the state of the dl_server, so the
 * test checks where the wakee runs, not how long it waits.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <sched.h>
#include <scx/common.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "minimal.bpf.skel.h"
#include "scx_test.h"

#define ROUNDS		10
#define SPIN_MS		300	/* max time the RT waker spins */
#define SLEEP_WAIT_MS	5000	/* max time to wait for the wakee to block */

struct shared {
	int	cpu;		/* CPU the wakee ran on after read() */
	int	ran;
};

static cpu_set_t allowed;
static int waker_cpu;

static u64 now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

static void spin(struct shared *sh, u64 ns)
{
	u64 end = now_ns() + ns;

	while (!(sh && __atomic_load_n(&sh->ran, __ATOMIC_ACQUIRE)) &&
	       now_ns() < end)
		;
}

static int pin(int cpu)
{
	cpu_set_t mask;

	CPU_ZERO(&mask);
	CPU_SET(cpu, &mask);
	return sched_setaffinity(0, sizeof(mask), &mask);
}

/* Wait until @pid is sleeping, i.e. blocked in read() */
static bool wait_sleeping(pid_t pid)
{
	char path[64], buf[256], *p;
	int i, fd;
	ssize_t len;

	snprintf(path, sizeof(path), "/proc/%d/stat", pid);
	for (i = 0; i < SLEEP_WAIT_MS; i++) {
		fd = open(path, O_RDONLY);
		if (fd < 0)
			return false;
		len = read(fd, buf, sizeof(buf) - 1);
		close(fd);
		if (len <= 0)
			return false;
		buf[len] = '\0';
		p = strrchr(buf, ')');
		if (p && p[1] == ' ' && p[2] == 'S')
			return true;
		usleep(1000);
	}
	return false;
}

static bool reap(pid_t pid)
{
	int status;

	return waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
	       !WEXITSTATUS(status);
}

/*
 * One round. The wakee first runs on waker_cpu, so that waker_cpu is its
 * prev_cpu. Then it blocks on a pipe and may run on any allowed CPU. The
 * RT waker, pinned to waker_cpu, writes to the pipe and spins until the
 * wakee has run, for at most SPIN_MS. Returns the CPU the wakee ran on,
 * or -1 on error.
 */
static int one_round(struct shared *sh)
{
	struct sched_param param = { .sched_priority = 1 };
	int ret = -1;
	pid_t wakee, waker;
	int pipefd[2];
	char c = 0;
	bool ok;

	memset(sh, 0, sizeof(*sh));
	if (pipe(pipefd))
		return -1;

	wakee = fork();
	if (wakee < 0)
		goto out_close;
	if (wakee == 0) {
		close(pipefd[1]);
		if (pin(waker_cpu))
			_exit(1);
		spin(NULL, 1000000);
		if (sched_setaffinity(0, sizeof(allowed), &allowed) ||
		    read(pipefd[0], &c, 1) != 1)
			_exit(1);
		sh->cpu = sched_getcpu();
		__atomic_store_n(&sh->ran, 1, __ATOMIC_RELEASE);
		_exit(0);
	}

	if (!wait_sleeping(wakee)) {
		kill(wakee, SIGKILL);
		reap(wakee);
		goto out_close;
	}

	waker = fork();
	if (waker < 0) {
		kill(wakee, SIGKILL);
		reap(wakee);
		goto out_close;
	}
	if (waker == 0) {
		close(pipefd[0]);
		if (pin(waker_cpu) ||
		    sched_setscheduler(0, SCHED_FIFO, &param))
			_exit(1);
		if (write(pipefd[1], &c, 1) != 1)
			_exit(1);
		spin(sh, SPIN_MS * 1000000ULL);
		_exit(0);
	}

	close(pipefd[0]);
	close(pipefd[1]);
	ok = reap(waker);
	ok = reap(wakee) && ok;
	if (ok)
		ret = sh->cpu;
	return ret;

out_close:
	close(pipefd[0]);
	close(pipefd[1]);
	return -1;
}

static enum scx_test_status setup(void **ctx)
{
	struct minimal *skel;

	SCX_FAIL_IF(sched_getaffinity(0, sizeof(allowed), &allowed),
		    "Failed to get CPU affinity");
	if (CPU_COUNT(&allowed) < 2) {
		fprintf(stderr, "Skipping: requires at least 2 usable CPUs\n");
		return SCX_TEST_SKIP;
	}
	for (waker_cpu = 0; !CPU_ISSET(waker_cpu, &allowed); waker_cpu++)
		;

	skel = minimal__open();
	SCX_FAIL_IF(!skel, "Failed to open");
	SCX_ENUM_INIT(skel);
	if (minimal__load(skel)) {
		SCX_ERR("Failed to load skel");
		minimal__destroy(skel);
		return SCX_TEST_FAIL;
	}

	*ctx = skel;
	return SCX_TEST_PASS;
}

static enum scx_test_status run(void *ctx)
{
	enum scx_test_status status = SCX_TEST_PASS;
	struct minimal *skel = ctx;
	struct bpf_link *link;
	struct shared *sh;
	int i, cpu, stacked = 0;

	sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE,
		  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	SCX_FAIL_IF(sh == MAP_FAILED, "Failed to mmap");

	link = bpf_map__attach_struct_ops(skel->maps.minimal_ops);
	if (!link) {
		SCX_ERR("Failed to attach scheduler");
		status = SCX_TEST_FAIL;
		goto out_unmap;
	}

	for (i = 0; i < ROUNDS; i++) {
		cpu = one_round(sh);
		if (cpu < 0) {
			SCX_ERR("Round %d failed", i);
			status = SCX_TEST_FAIL;
			goto out_destroy;
		}
		if (cpu == waker_cpu)
			stacked++;
	}

	/*
	 * Allow a few rounds on waker_cpu: if no CPU is idle, the wakee can
	 * still end up there.
	 */
	if (stacked > ROUNDS / 2) {
		SCX_ERR("Wakee ran on the RT waker's CPU in %d of %d rounds",
			stacked, ROUNDS);
		status = SCX_TEST_FAIL;
	}

out_destroy:
	bpf_link__destroy(link);
out_unmap:
	munmap(sh, sizeof(*sh));
	return status;
}

static void cleanup(void *ctx)
{
	minimal__destroy(ctx);
}

struct scx_test sync_wake_rt = {
	.name = "sync_wake_rt",
	.description = "Verify that a sync wakeup from an RT task doesn't stack the wakee",
	.setup = setup,
	.run = run,
	.cleanup = cleanup,
};
REGISTER_SCX_TEST(&sync_wake_rt)
