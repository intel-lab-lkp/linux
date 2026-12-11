// SPDX-License-Identifier: GPL-2.0
/* waitid_batch() selftest, reap a batch, status and rusage each. */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

/* sys/wait.h first, its P_ALL enum breaks if linux/wait.h comes first. */
#include <linux/wait.h>

#include "../kselftest.h"

#ifndef __NR_waitid_batch
#define __NR_waitid_batch 473
#endif

static long sys_waitid_batch(int which, pid_t upid,
			     struct wait_batch_entry *entries,
			     unsigned int max_entries, int options)
{
	return syscall(__NR_waitid_batch, which, upid, entries,
		       max_entries, options);
}

static int spawn_exiter(int code)
{
	pid_t pid = fork();

	if (pid < 0)
		ksft_exit_fail_perror("fork");
	if (pid == 0)
		_exit(code);
	return pid;
}

static int spawn_sleeper(void)
{
	pid_t pid = fork();

	if (pid < 0)
		ksft_exit_fail_perror("fork");
	if (pid == 0) {
		for (;;)
			sleep(5);
	}
	return pid;
}

static int cmp_pid(const void *a, const void *b)
{
	pid_t x = *(const pid_t *)a, y = *(const pid_t *)b;

	return (x > y) - (x < y);
}

static void test_echild_empty(void)
{
	struct wait_batch_entry entries[4];
	long ret;

	ret = sys_waitid_batch(P_ALL, 0, entries, 4, WEXITED | WNOHANG);
	if (ret == -1 && errno == ENOSYS)
		ksft_exit_skip("waitid_batch() not in this kernel\n");
	if (ret == -1 && errno == ECHILD)
		ksft_test_result_pass("empty parent gets ECHILD\n");
	else
		ksft_test_result_fail("empty parent, ret %ld errno %d\n",
				      ret, errno);
}

static void test_wnohang_not_ready(void)
{
	struct wait_batch_entry entries[4];
	pid_t pid;
	long ret;
	int status;

	pid = fork();
	if (pid < 0)
		ksft_exit_fail_perror("fork");
	if (pid == 0) {
		sleep(5);
		_exit(0);
	}

	ret = sys_waitid_batch(P_ALL, 0, entries, 4, WEXITED | WNOHANG);
	if (ret == 0)
		ksft_test_result_pass("WNOHANG with live child returns 0\n");
	else
		ksft_test_result_fail("WNOHANG with live child, ret %ld errno %d\n",
				      ret, errno);

	if (waitpid(pid, &status, 0) != pid)
		ksft_exit_fail_perror("waitpid cleanup");
}

static void test_batch_reap(void)
{
	struct wait_batch_entry entries[8];
	pid_t want[8], got[8];
	int codes[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
	long ret;
	int i, seen[9] = { 0 };

	for (i = 0; i < 8; i++)
		want[i] = spawn_exiter(codes[i]);
	/* Let them all turn into zombies first. */
	usleep(500000);

	ret = sys_waitid_batch(P_ALL, 0, entries, 8, WEXITED);
	if (ret != 8) {
		ksft_test_result_fail("batch of 8, ret %ld errno %d\n",
				      ret, errno);
		return;
	}
	for (i = 0; i < 8; i++) {
		if (entries[i].cause != CLD_EXITED ||
		    entries[i].status < 1 || entries[i].status > 8 ||
		    seen[entries[i].status]) {
			ksft_test_result_fail("batch entry %d bad, cause %d status %d\n",
					      i, entries[i].cause,
					      entries[i].status);
			return;
		}
		seen[entries[i].status] = 1;
		got[i] = entries[i].pid;
	}
	qsort(want, 8, sizeof(pid_t), cmp_pid);
	qsort(got, 8, sizeof(pid_t), cmp_pid);
	if (memcmp(want, got, sizeof(want))) {
		ksft_test_result_fail("batch pids do not match spawned children\n");
		return;
	}
	ksft_test_result_pass("batch of 8 reaped, status and pid all check out\n");
}

static void test_partial_batch(void)
{
	struct wait_batch_entry entries[4];
	long ret;
	int i;

	for (i = 0; i < 6; i++)
		spawn_exiter(40 + i);
	/* Let them all turn into zombies first. */
	usleep(500000);

	ret = sys_waitid_batch(P_ALL, 0, entries, 4, WEXITED | WNOHANG);
	if (ret != 4) {
		ksft_test_result_fail("partial batch first call, ret %ld errno %d\n",
				      ret, errno);
		return;
	}
	ret = sys_waitid_batch(P_ALL, 0, entries, 4, WEXITED | WNOHANG);
	if (ret != 2) {
		ksft_test_result_fail("partial batch second call, ret %ld errno %d\n",
				      ret, errno);
		return;
	}
	ksft_test_result_pass("partial batch reaps 4 then 2\n");
}

static void test_stopped_continued(void)
{
	struct wait_batch_entry entries[4];
	pid_t pid = spawn_sleeper();
	long ret;
	int status;

	if (kill(pid, SIGSTOP))
		ksft_exit_fail_perror("kill SIGSTOP");
	ret = sys_waitid_batch(P_PID, pid, entries, 4, WSTOPPED);
	if (ret != 1 || entries[0].pid != pid ||
	    entries[0].cause != CLD_STOPPED ||
	    entries[0].status != SIGSTOP) {
		ksft_test_result_fail("stopped, ret %ld cause %d status %d\n",
				      ret, entries[0].cause,
				      entries[0].status);
		goto cleanup;
	}
	if (kill(pid, SIGCONT))
		ksft_exit_fail_perror("kill SIGCONT");
	ret = sys_waitid_batch(P_PID, pid, entries, 4, WCONTINUED);
	if (ret != 1 || entries[0].pid != pid ||
	    entries[0].cause != CLD_CONTINUED ||
	    entries[0].status != SIGCONT) {
		ksft_test_result_fail("continued, ret %ld cause %d status %d\n",
				      ret, entries[0].cause,
				      entries[0].status);
		goto cleanup;
	}
	ksft_test_result_pass("stopped then continued, one entry each\n");
cleanup:
	kill(pid, SIGKILL);
	if (waitpid(pid, &status, 0) != pid)
		ksft_exit_fail_perror("waitpid cleanup");
}

static void test_wnowait(void)
{
	struct wait_batch_entry entries[8];
	pid_t want[4], got[4];
	long ret;
	int i, j, dup = 0;

	for (i = 0; i < 4; i++)
		want[i] = spawn_exiter(50 + i);
	/* Let them all turn into zombies first. */
	usleep(500000);

	for (j = 0; j < 2; j++) {
		ret = sys_waitid_batch(P_ALL, 0, entries, 8,
				       WEXITED | WNOWAIT | WNOHANG);
		if (ret != 4) {
			ksft_test_result_fail("WNOWAIT call %d, ret %ld errno %d\n",
					      j, ret, errno);
			return;
		}
		for (i = 0; i < 4; i++)
			got[i] = entries[i].pid;
		qsort(want, 4, sizeof(pid_t), cmp_pid);
		qsort(got, 4, sizeof(pid_t), cmp_pid);
		if (memcmp(want, got, sizeof(want)))
			dup++;
	}
	if (dup) {
		ksft_test_result_fail("WNOWAIT pids wrong or duplicated\n");
		return;
	}
	/* Still there to reap for real, thats the whole point. */
	ret = sys_waitid_batch(P_ALL, 0, entries, 8, WEXITED | WNOHANG);
	if (ret != 4) {
		ksft_test_result_fail("reap after WNOWAIT, ret %ld errno %d\n",
				      ret, errno);
		return;
	}
	ksft_test_result_pass("WNOWAIT reports each zombie once, twice over\n");
}

static void test_mixed(void)
{
	struct wait_batch_entry entries[8];
	pid_t pid = spawn_sleeper();
	long ret;
	int i, exited = 0, stopped = 0, status;

	spawn_exiter(60);
	spawn_exiter(61);
	if (kill(pid, SIGSTOP))
		ksft_exit_fail_perror("kill SIGSTOP");
	/* Let the exits and the stop all land first. */
	usleep(500000);

	ret = sys_waitid_batch(P_ALL, 0, entries, 8,
			       WEXITED | WSTOPPED | WNOHANG);
	if (ret != 3) {
		ksft_test_result_fail("mixed batch, ret %ld errno %d\n",
				      ret, errno);
		goto cleanup;
	}
	for (i = 0; i < ret; i++) {
		if (entries[i].cause == CLD_EXITED)
			exited++;
		else if (entries[i].cause == CLD_STOPPED &&
			 entries[i].pid == pid)
			stopped++;
	}
	if (exited != 2 || stopped != 1)
		ksft_test_result_fail("mixed batch, exited %d stopped %d\n",
				      exited, stopped);
	else
		ksft_test_result_pass("mixed batch, 2 exited and 1 stopped\n");
cleanup:
	kill(pid, SIGCONT);
	kill(pid, SIGKILL);
	if (waitpid(pid, &status, 0) != pid)
		ksft_exit_fail_perror("waitpid cleanup");
}

static void test_bad_args(void)
{
	struct wait_batch_entry entries[4];
	long ret;
	int bad = 0;

	ret = sys_waitid_batch(P_ALL, 0, entries, 4, WNOHANG);
	if (!(ret == -1 && errno == EINVAL))
		bad++;
	ret = sys_waitid_batch(P_ALL, 0, entries, 4, WEXITED | 0x10000000);
	if (!(ret == -1 && errno == EINVAL))
		bad++;
	ret = sys_waitid_batch(P_ALL, 0, entries, 0, WEXITED);
	if (!(ret == -1 && errno == EINVAL))
		bad++;
	ret = sys_waitid_batch(P_ALL, 0, entries, WAIT_BATCH_MAX + 1, WEXITED);
	if (!(ret == -1 && errno == EINVAL))
		bad++;
	ret = sys_waitid_batch(P_ALL, 0, NULL, 4, WEXITED);
	if (!(ret == -1 && errno == EFAULT))
		bad++;
	if (bad)
		ksft_test_result_fail("%d bad argument cases not rejected\n", bad);
	else
		ksft_test_result_pass("bad arguments all rejected\n");
}

int main(void)
{
	ksft_set_plan(8);

	test_echild_empty();
	test_wnohang_not_ready();
	test_batch_reap();
	test_partial_batch();
	test_stopped_continued();
	test_wnowait();
	test_mixed();
	test_bad_args();

	ksft_finished();
}
