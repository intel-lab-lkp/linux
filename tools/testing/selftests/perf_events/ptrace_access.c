// SPDX-License-Identifier: GPL-2.0
/*
 * Test that perf_event_open() enforces PTRACE_MODE_ATTACH for sample types
 * that expose user stack memory or registers (PERF_SAMPLE_STACK_USER,
 * PERF_SAMPLE_REGS_USER, PERF_SAMPLE_REGS_INTR), while preserving
 * PTRACE_MODE_READ for basic profiling / frame-pointer callchains and
 * preserving CAP_PERFMON access.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/capability.h>
#include <linux/perf_event.h>
#include <linux/prctl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include "kselftest_harness.h"

#define YAMA_SCOPE_PATH		"/proc/sys/kernel/yama/ptrace_scope"
#define PERF_PARANOID_PATH	"/proc/sys/kernel/perf_event_paranoid"
#define UNPRIV_UID		65534

enum {
	FAIL_STACK_USER		= 1 << 0,
	FAIL_REGS_USER		= 1 << 1,
	FAIL_REGS_INTR		= 1 << 2,
	FAIL_IP_TID_CTRL	= 1 << 3,
	FAIL_CALLCHAIN_CTRL	= 1 << 4,
	FAIL_SELF_SAMPLE	= 1 << 5,
	FAIL_PTRACE_SANITY	= 1 << 6,
};

struct sample_caps {
	bool stack_user;
	bool regs_user;
	bool regs_intr;
};

static int sys_perf_event_open(struct perf_event_attr *attr, pid_t pid,
			       int cpu, int group_fd, unsigned long flags)
{
	return syscall(__NR_perf_event_open, attr, pid, cpu, group_fd, flags);
}

static int read_sysctl_int(const char *path, int *val)
{
	char buf[32];
	ssize_t n;
	int fd;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -errno;

	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return -EIO;

	buf[n] = '\0';
	*val = atoi(buf);
	return 0;
}

static int write_sysctl_int(const char *path, int val)
{
	char buf[32];
	ssize_t n;
	int fd, len;

	fd = open(path, O_WRONLY);
	if (fd < 0)
		return -errno;

	len = snprintf(buf, sizeof(buf), "%d\n", val);
	n = write(fd, buf, len);
	close(fd);
	return n == len ? 0 : -EIO;
}

static bool current_has_cap(int cap)
{
	struct __user_cap_header_struct hdr = {
		.version = _LINUX_CAPABILITY_VERSION_3,
		.pid = 0,
	};
	struct __user_cap_data_struct data[2] = {};

	if (syscall(__NR_capget, &hdr, data) < 0)
		return false;

	return (data[CAP_TO_INDEX(cap)].permitted & CAP_TO_MASK(cap)) != 0;
}

static int open_sample_event(pid_t pid, __u64 sample_type)
{
	struct perf_event_attr attr = {
		.type			= PERF_TYPE_SOFTWARE,
		.size			= sizeof(attr),
		.config			= PERF_COUNT_SW_TASK_CLOCK,
		.sample_period		= 100000,
		.sample_type		= sample_type,
		.exclude_kernel		= 1,
		.exclude_hv		= 1,
		.exclude_callchain_kernel = 1,
		.disabled		= 1,
	};

	if (sample_type & PERF_SAMPLE_STACK_USER)
		attr.sample_stack_user = 64;
	if (sample_type & PERF_SAMPLE_REGS_USER)
		attr.sample_regs_user = 1ULL;
	if (sample_type & PERF_SAMPLE_REGS_INTR)
		attr.sample_regs_intr = 1ULL;

	return sys_perf_event_open(&attr, pid, -1, -1, 0);
}

static bool probe_self_sample(__u64 sample_type)
{
	int fd = open_sample_event(0, sample_type);

	if (fd >= 0) {
		close(fd);
		return true;
	}
	return false;
}

static int drop_privileges(bool keep_perfmon)
{
	if (keep_perfmon && prctl(PR_SET_KEEPCAPS, 1, 0, 0, 0) < 0)
		return -1;

	if (setgroups(0, NULL) < 0)
		return -1;
	if (setresgid(UNPRIV_UID, UNPRIV_UID, UNPRIV_UID) < 0)
		return -1;
	if (setresuid(UNPRIV_UID, UNPRIV_UID, UNPRIV_UID) < 0)
		return -1;

	if (keep_perfmon) {
		struct __user_cap_header_struct hdr = {
			.version = _LINUX_CAPABILITY_VERSION_3,
			.pid = 0,
		};
		struct __user_cap_data_struct data[2] = {};

		data[CAP_TO_INDEX(CAP_PERFMON)].effective =
			CAP_TO_MASK(CAP_PERFMON);
		data[CAP_TO_INDEX(CAP_PERFMON)].permitted =
			CAP_TO_MASK(CAP_PERFMON);
		if (syscall(__NR_capset, &hdr, data) < 0)
			return -1;
	}

	if (prctl(PR_SET_DUMPABLE, 1, 0, 0, 0) < 0)
		return -1;

	return 0;
}

static bool check_event(pid_t target, __u64 sample_type, bool expect_ok,
			const char *label)
{
	int fd;

	errno = 0;
	fd = open_sample_event(target, sample_type);
	if (expect_ok) {
		if (fd < 0) {
			fprintf(stderr, "# %s: expected success, got errno=%d\n",
				label, errno);
			return false;
		}
		close(fd);
		return true;
	}

	if (fd >= 0) {
		close(fd);
		fprintf(stderr, "# %s: expected -EACCES, got fd=%d\n",
			label, fd);
		return false;
	}
	if (errno != EACCES) {
		fprintf(stderr, "# %s: expected EACCES, got errno=%d\n",
			label, errno);
		return false;
	}
	return true;
}

static int check_target_events(pid_t target, const struct sample_caps *caps,
			       bool expect_sensitive_ok)
{
	int failures = 0;

	if (caps->stack_user &&
	    !check_event(target, PERF_SAMPLE_STACK_USER, expect_sensitive_ok,
			 "PERF_SAMPLE_STACK_USER"))
		failures |= FAIL_STACK_USER;

	if (caps->regs_user &&
	    !check_event(target, PERF_SAMPLE_REGS_USER, expect_sensitive_ok,
			 "PERF_SAMPLE_REGS_USER"))
		failures |= FAIL_REGS_USER;

	if (caps->regs_intr &&
	    !check_event(target, PERF_SAMPLE_REGS_INTR, expect_sensitive_ok,
			 "PERF_SAMPLE_REGS_INTR"))
		failures |= FAIL_REGS_INTR;

	/* Basic profiling and frame-pointer callchains remain allowed. */
	if (!check_event(target, PERF_SAMPLE_IP | PERF_SAMPLE_TID, true,
			 "PERF_SAMPLE_IP|TID"))
		failures |= FAIL_IP_TID_CTRL;

	if (!check_event(target, PERF_SAMPLE_CALLCHAIN, true,
			 "PERF_SAMPLE_CALLCHAIN"))
		failures |= FAIL_CALLCHAIN_CTRL;

	return failures;
}

FIXTURE(perf_yama) {
	int orig_scope;
	bool scope_saved;
	bool has_cap_perfmon;
	struct sample_caps caps;
};

FIXTURE_SETUP(perf_yama)
{
	int paranoid = 0;

	self->scope_saved = false;
	signal(SIGPIPE, SIG_IGN);

	if (read_sysctl_int(YAMA_SCOPE_PATH, &self->orig_scope) < 0)
		SKIP(return, "Yama LSM not enabled");

	if (self->orig_scope >= 3)
		SKIP(return, "yama.ptrace_scope is locked at %d",
		     self->orig_scope);

	if (read_sysctl_int(PERF_PARANOID_PATH, &paranoid) == 0 && paranoid > 2)
		SKIP(return, "perf_event_paranoid=%d disallows unprivileged perf",
		     paranoid);

	if (geteuid() != 0)
		SKIP(return, "requires root to configure yama.ptrace_scope");

	self->scope_saved = true;
	self->has_cap_perfmon = current_has_cap(CAP_PERFMON);
	self->caps.stack_user = probe_self_sample(PERF_SAMPLE_STACK_USER);
	self->caps.regs_user = probe_self_sample(PERF_SAMPLE_REGS_USER);
	self->caps.regs_intr = probe_self_sample(PERF_SAMPLE_REGS_INTR);

	if (!self->caps.stack_user && !self->caps.regs_user &&
	    !self->caps.regs_intr)
		SKIP(return, "no stack/register perf sampling supported");
}

FIXTURE_TEARDOWN(perf_yama)
{
	if (self->scope_saved)
		write_sysctl_int(YAMA_SCOPE_PATH, self->orig_scope);
}

static int run_sibling_test(const struct sample_caps *caps,
			    bool set_ptracer, bool keep_perfmon,
			    bool expect_sensitive_ok)
{
	int v2p[2] = { -1, -1 }, p2v[2] = { -1, -1 };
	int status = 0, ret = 0;
	pid_t victim = -1, reader = -1;
	char c = 'R';

	if (pipe(v2p) < 0)
		return 100;
	if (pipe(p2v) < 0) {
		ret = 101;
		goto out_pipes;
	}

	victim = fork();
	if (victim < 0) {
		ret = 102;
		goto out_pipes;
	}

	if (victim == 0) {
		pid_t allowed_pid = 0;

		close(v2p[0]);
		close(p2v[1]);
		if (drop_privileges(false) < 0)
			_exit(110);
		if (set_ptracer) {
			if (read(p2v[0], &allowed_pid, sizeof(allowed_pid)) !=
			    sizeof(allowed_pid))
				_exit(111);
			if (prctl(PR_SET_PTRACER, allowed_pid, 0, 0, 0) < 0)
				_exit(112);
		}
		if (write(v2p[1], &c, 1) != 1)
			_exit(113);
		pause();
		_exit(0);
	}

	close(v2p[1]);
	v2p[1] = -1;
	close(p2v[0]);
	p2v[0] = -1;

	if (!set_ptracer) {
		if (read(v2p[0], &c, 1) != 1) {
			ret = 103;
			goto out_kill_victim;
		}
	}

	reader = fork();
	if (reader < 0) {
		ret = 104;
		goto out_kill_victim;
	}

	if (reader == 0) {
		int failures = 0;

		close(p2v[1]);
		if (set_ptracer) {
			if (read(v2p[0], &c, 1) != 1)
				_exit(120);
		}
		close(v2p[0]);

		if (drop_privileges(keep_perfmon) < 0)
			_exit(121);

		/* Verify CAP_PERFMON-only reader genuinely lacks ptrace. */
		if (keep_perfmon) {
			errno = 0;
			if (ptrace(PTRACE_ATTACH, victim, NULL, NULL) == 0) {
				waitpid(victim, NULL, 0);
				ptrace(PTRACE_DETACH, victim, NULL, NULL);
				failures |= FAIL_PTRACE_SANITY;
			} else if (errno != EPERM) {
				fprintf(stderr,
					"# ptrace sanity: expected EPERM, got errno=%d\n",
					errno);
				failures |= FAIL_PTRACE_SANITY;
			}
		}

		failures |= check_target_events(victim, caps,
						expect_sensitive_ok);
		_exit(failures);
	}

	if (set_ptracer) {
		if (write(p2v[1], &reader, sizeof(reader)) != sizeof(reader)) {
			kill(reader, SIGKILL);
			waitpid(reader, NULL, 0);
			ret = 105;
			goto out_kill_victim;
		}
	}

	close(p2v[1]);
	p2v[1] = -1;
	close(v2p[0]);
	v2p[0] = -1;

	waitpid(reader, &status, 0);
	ret = WIFEXITED(status) ? WEXITSTATUS(status) : 106;

out_kill_victim:
	kill(victim, SIGKILL);
	waitpid(victim, NULL, 0);
out_pipes:
	if (v2p[0] >= 0)
		close(v2p[0]);
	if (v2p[1] >= 0)
		close(v2p[1]);
	if (p2v[0] >= 0)
		close(p2v[0]);
	if (p2v[1] >= 0)
		close(p2v[1]);
	return ret;
}

TEST_F(perf_yama, sibling_scope_1_denied)
{
	ASSERT_EQ(0, write_sysctl_int(YAMA_SCOPE_PATH, 1));
	EXPECT_EQ(0, run_sibling_test(&self->caps, false, false, false));
}

TEST_F(perf_yama, sibling_scope_1_pr_set_ptracer)
{
	ASSERT_EQ(0, write_sysctl_int(YAMA_SCOPE_PATH, 1));
	EXPECT_EQ(0, run_sibling_test(&self->caps, true, false, true));
}

TEST_F(perf_yama, sibling_scope_0_allowed)
{
	ASSERT_EQ(0, write_sysctl_int(YAMA_SCOPE_PATH, 0));
	EXPECT_EQ(0, run_sibling_test(&self->caps, false, false, true));
}

TEST_F(perf_yama, cap_perfmon_scope_2_allowed)
{
	if (!self->has_cap_perfmon)
		SKIP(return, "CAP_PERFMON not available in permitted set");

	ASSERT_EQ(0, write_sysctl_int(YAMA_SCOPE_PATH, 2));
	EXPECT_EQ(0, run_sibling_test(&self->caps, false, true, true));
}

static int run_descendant_test(const struct sample_caps *caps,
			       bool expect_child_ok)
{
	int status = 0;
	pid_t parent;

	parent = fork();
	if (parent < 0)
		return 100;

	if (parent == 0) {
		int pfd[2], failures = 0;
		pid_t child;
		char c = 'R';

		if (drop_privileges(false) < 0)
			_exit(110);

		if (pipe(pfd) < 0)
			_exit(111);

		child = fork();
		if (child < 0) {
			close(pfd[0]);
			close(pfd[1]);
			_exit(112);
		}

		if (child == 0) {
			close(pfd[0]);
			if (write(pfd[1], &c, 1) != 1)
				_exit(113);
			pause();
			_exit(0);
		}

		close(pfd[1]);
		if (read(pfd[0], &c, 1) != 1) {
			close(pfd[0]);
			kill(child, SIGKILL);
			waitpid(child, NULL, 0);
			_exit(114);
		}
		close(pfd[0]);

		/* Self-profiling must always be allowed. */
		if (check_target_events(0, caps, true) != 0)
			failures |= FAIL_SELF_SAMPLE;

		/* Descendant checks. */
		failures |= check_target_events(child, caps, expect_child_ok);

		kill(child, SIGKILL);
		waitpid(child, NULL, 0);
		_exit(failures);
	}

	waitpid(parent, &status, 0);
	return WIFEXITED(status) ? WEXITSTATUS(status) : 106;
}

TEST_F(perf_yama, descendant_scope_1_allowed)
{
	ASSERT_EQ(0, write_sysctl_int(YAMA_SCOPE_PATH, 1));
	EXPECT_EQ(0, run_descendant_test(&self->caps, true));
}

TEST_F(perf_yama, scope_2_self_allowed_descendant_denied)
{
	ASSERT_EQ(0, write_sysctl_int(YAMA_SCOPE_PATH, 2));
	EXPECT_EQ(0, run_descendant_test(&self->caps, false));
}

TEST_HARNESS_MAIN
