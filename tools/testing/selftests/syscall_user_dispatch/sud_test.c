// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020 Collabora Ltd.
 *
 * Test code for syscall user dispatch
 */

#define _GNU_SOURCE
#include <linux/types.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/sysinfo.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>

#include <asm/unistd.h>
#include "kselftest_harness.h"

#ifndef PR_SET_SYSCALL_USER_DISPATCH
# define PR_SET_SYSCALL_USER_DISPATCH	59
# define PR_SYS_DISPATCH_OFF	0
# define SYSCALL_DISPATCH_FILTER_ALLOW	0
# define SYSCALL_DISPATCH_FILTER_BLOCK	1
#endif

#ifndef PR_SYS_DISPATCH_EXCLUSIVE_ON
# define PR_SYS_DISPATCH_EXCLUSIVE_ON	1
# define PR_SYS_DISPATCH_INCLUSIVE_ON	2
#endif

#ifndef PR_SYS_DISPATCH_TRAMPOLINE_ON
# define PR_SYS_DISPATCH_TRAMPOLINE_ON	3

struct syscall_user_dispatch_trampoline {
	__u64 flags;
	__u64 selector_ptr;
	__u64 saved_rip;
	__u64 saved_rflags;
	__u64 trampoline_rip;
	__u64 reserved;
};
#endif

#ifndef PTRACE_SET_SYSCALL_USER_DISPATCH_CONFIG
# define PTRACE_SET_SYSCALL_USER_DISPATCH_CONFIG	0x4210
# define PTRACE_GET_SYSCALL_USER_DISPATCH_CONFIG	0x4211
#endif

struct sud_ptrace_config {
	__u64 mode;
	__u64 selector;
	__u64 offset;
	__u64 len;
};

struct sud_ptrace_config_v2 {
	__u64 mode;
	__u64 selector;
	__u64 offset;
	__u64 len;
	__u64 trampoline_tls;
	__u64 trampoline_rip;
};

#ifndef SYS_USER_DISPATCH
# define SYS_USER_DISPATCH	2
#endif

#ifdef __NR_syscalls
# define MAGIC_SYSCALL_1 (__NR_syscalls + 1) /* Bad Linux syscall number */
#else
# define MAGIC_SYSCALL_1 (0xff00)  /* Bad Linux syscall number */
#endif

#define SYSCALL_DISPATCH_ON(x) ((x) = SYSCALL_DISPATCH_FILTER_BLOCK)
#define SYSCALL_DISPATCH_OFF(x) ((x) = SYSCALL_DISPATCH_FILTER_ALLOW)

/* Test Summary:
 *
 * - dispatch_trigger_sigsys: Verify if PR_SET_SYSCALL_USER_DISPATCH is
 *   able to trigger SIGSYS on a syscall.
 *
 * - bad_selector: Test that a bad selector value triggers SIGSYS with
 *   si_errno EINVAL.
 *
 * - bad_prctl_param: Test that the API correctly rejects invalid
 *   parameters on prctl
 *
 * - dispatch_and_return: Test that a syscall is selectively dispatched
 *   to userspace depending on the value of selector.
 *
 * - disable_dispatch: Test that the PR_SYS_DISPATCH_OFF correctly
 *   disables the dispatcher
 *
 * - direct_dispatch_range: Test that a syscall within the allowed range
 *   can bypass the dispatcher.
 */

TEST_SIGNAL(dispatch_trigger_sigsys, SIGSYS)
{
	char sel = SYSCALL_DISPATCH_FILTER_ALLOW;
	struct sysinfo info;
	int ret;

	ret = sysinfo(&info);
	ASSERT_EQ(0, ret);

	ret = prctl(PR_SET_SYSCALL_USER_DISPATCH, PR_SYS_DISPATCH_EXCLUSIVE_ON, 0, 0, &sel);
	ASSERT_EQ(0, ret) {
		TH_LOG("Kernel does not support CONFIG_SYSCALL_USER_DISPATCH");
	}

	SYSCALL_DISPATCH_ON(sel);

	sysinfo(&info);

	EXPECT_FALSE(true) {
		TH_LOG("Unreachable!");
	}
}

static void prctl_valid(struct __test_metadata *_metadata,
			unsigned long op, unsigned long off,
			unsigned long size, void *sel)
{
	EXPECT_EQ(0, prctl(PR_SET_SYSCALL_USER_DISPATCH, op, off, size, sel));
}

static void prctl_invalid(struct __test_metadata *_metadata,
			  unsigned long op, unsigned long off,
			  unsigned long size, void *sel, int err)
{
	EXPECT_EQ(-1, prctl(PR_SET_SYSCALL_USER_DISPATCH, op, off, size, sel));
	EXPECT_EQ(err, errno);
}

TEST(bad_prctl_param)
{
	char sel = SYSCALL_DISPATCH_FILTER_ALLOW;
	int op;

	/* Invalid op */
	op = -1;
	prctl_invalid(_metadata, op, 0, 0, &sel, EINVAL);

	/* PR_SYS_DISPATCH_OFF */
	op = PR_SYS_DISPATCH_OFF;

	/* offset != 0 */
	prctl_invalid(_metadata, op, 0x1, 0x0, 0, EINVAL);

	/* len != 0 */
	prctl_invalid(_metadata, op, 0x0, 0xff, 0, EINVAL);

	/* sel != NULL */
	prctl_invalid(_metadata, op, 0x0, 0x0, &sel, EINVAL);

	/* Valid parameter */
	prctl_valid(_metadata, op, 0x0, 0x0, 0x0);

	/* PR_SYS_DISPATCH_EXCLUSIVE_ON */
	op = PR_SYS_DISPATCH_EXCLUSIVE_ON;

	/* Dispatcher region is bad (offset > 0 && len == 0) */
	prctl_invalid(_metadata, op, 0x1, 0x0, &sel, EINVAL);
	prctl_invalid(_metadata, op, -1L, 0x0, &sel, EINVAL);

	/* Invalid selector */
	prctl_invalid(_metadata, op, 0x0, 0x1, (void *) -1, EFAULT);

	/*
	 * Dispatcher range overflows unsigned long
	 */
	prctl_invalid(_metadata, PR_SYS_DISPATCH_EXCLUSIVE_ON, 1, -1L, &sel, EINVAL);

	/*
	 * Allowed range overflows usigned long
	 */
	prctl_invalid(_metadata, PR_SYS_DISPATCH_EXCLUSIVE_ON, -1L, 0x1, &sel, EINVAL);

	/* 0 len should fail for PR_SYS_DISPATCH_INCLUSIVE_ON */
	prctl_invalid(_metadata, PR_SYS_DISPATCH_INCLUSIVE_ON, 1, 0, 0, EINVAL);

	/* Range wrap-around should fail */
	prctl_invalid(_metadata, PR_SYS_DISPATCH_INCLUSIVE_ON, -1L, 2, 0, EINVAL);

	/* Normal range shouldn't fail */
	prctl_valid(_metadata, PR_SYS_DISPATCH_INCLUSIVE_ON, 2, 3, 0);

	/* Invalid selector */
	prctl_invalid(_metadata, PR_SYS_DISPATCH_INCLUSIVE_ON, 2, 3, (void *) -1, EFAULT);
}

/*
 * Use global selector for handle_sigsys tests, to avoid passing
 * selector to signal handler
 */
char glob_sel;
int nr_syscalls_emulated;
int si_code;
int si_errno;
unsigned long syscall_addr;

static void handle_sigsys(int sig, siginfo_t *info, void *ucontext)
{
	si_code = info->si_code;
	si_errno = info->si_errno;
	syscall_addr = (unsigned long)info->si_call_addr;

	if (info->si_syscall == MAGIC_SYSCALL_1)
		nr_syscalls_emulated++;

	/* In preparation for sigreturn. */
	SYSCALL_DISPATCH_OFF(glob_sel);

	/*
	 * The tests for argument handling assume that `syscall(x) == x`. This
	 * is a NOP on x86 because the syscall number is passed in %rax, which
	 * happens to also be the function ABI return register.  Other
	 * architectures may need to swizzle the arguments around.
	 */
#if defined(__riscv)
/* REG_A7 is not defined in libc headers */
# define REG_A7 (REG_A0 + 7)

	((ucontext_t *)ucontext)->uc_mcontext.__gregs[REG_A0] =
			((ucontext_t *)ucontext)->uc_mcontext.__gregs[REG_A7];
#endif
}

int setup_sigsys_handler(void)
{
	struct sigaction act;
	sigset_t mask;

	memset(&act, 0, sizeof(act));
	sigemptyset(&mask);
	act.sa_sigaction = handle_sigsys;
	act.sa_flags = SA_SIGINFO;
	act.sa_mask = mask;
	return sigaction(SIGSYS, &act, NULL);
}

TEST(dispatch_and_return)
{
	long ret;

	glob_sel = 0;
	nr_syscalls_emulated = 0;
	si_code = 0;
	si_errno = 0;

	ASSERT_EQ(0, setup_sigsys_handler());

	/* Make sure selector is good prior to prctl. */
	SYSCALL_DISPATCH_OFF(glob_sel);

	ret = prctl(PR_SET_SYSCALL_USER_DISPATCH, PR_SYS_DISPATCH_EXCLUSIVE_ON, 0, 0, &glob_sel);
	ASSERT_EQ(0, ret) {
		TH_LOG("Kernel does not support CONFIG_SYSCALL_USER_DISPATCH");
	}

	/* MAGIC_SYSCALL_1 doesn't exist. */
	SYSCALL_DISPATCH_OFF(glob_sel);
	ret = syscall(MAGIC_SYSCALL_1);
	EXPECT_EQ(-1, ret) {
		TH_LOG("Dispatch triggered unexpectedly");
	}

	/* MAGIC_SYSCALL_1 should be emulated. */
	nr_syscalls_emulated = 0;
	SYSCALL_DISPATCH_ON(glob_sel);

	ret = syscall(MAGIC_SYSCALL_1);
	EXPECT_EQ(MAGIC_SYSCALL_1, ret) {
		TH_LOG("Failed to intercept syscall");
	}
	EXPECT_EQ(1, nr_syscalls_emulated) {
		TH_LOG("Failed to emulate syscall");
	}
	ASSERT_EQ(SYS_USER_DISPATCH, si_code) {
		TH_LOG("Bad si_code in SIGSYS");
	}
	ASSERT_EQ(0, si_errno) {
		TH_LOG("Bad si_errno in SIGSYS");
	}
}

TEST_SIGNAL(bad_selector, SIGSYS)
{
	long ret;
	struct sigaction act;
	sigset_t mask;
	struct sysinfo info;

	glob_sel = SYSCALL_DISPATCH_FILTER_ALLOW;
	nr_syscalls_emulated = 0;
	si_code = 0;
	si_errno = 0;

	memset(&act, 0, sizeof(act));
	sigemptyset(&mask);

	act.sa_sigaction = handle_sigsys;
	act.sa_flags = SA_SIGINFO;
	act.sa_mask = mask;

	ret = sigaction(SIGSYS, &act, NULL);
	ASSERT_EQ(0, ret);

	/* Make sure selector is good prior to prctl. */
	SYSCALL_DISPATCH_OFF(glob_sel);

	ret = prctl(PR_SET_SYSCALL_USER_DISPATCH, PR_SYS_DISPATCH_EXCLUSIVE_ON, 0, 0, &glob_sel);
	ASSERT_EQ(0, ret) {
		TH_LOG("Kernel does not support CONFIG_SYSCALL_USER_DISPATCH");
	}

	glob_sel = -1;

	sysinfo(&info);

	/* Even though it is ready to catch SIGSYS, the signal is
	 * supposed to be uncatchable.
	 */

	EXPECT_FALSE(true) {
		TH_LOG("Unreachable!");
	}
}

TEST(disable_dispatch)
{
	int ret;
	struct sysinfo info;
	char sel = 0;

	ret = prctl(PR_SET_SYSCALL_USER_DISPATCH, PR_SYS_DISPATCH_EXCLUSIVE_ON, 0, 0, &sel);
	ASSERT_EQ(0, ret) {
		TH_LOG("Kernel does not support CONFIG_SYSCALL_USER_DISPATCH");
	}

	/* MAGIC_SYSCALL_1 doesn't exist. */
	SYSCALL_DISPATCH_OFF(glob_sel);

	ret = prctl(PR_SET_SYSCALL_USER_DISPATCH, PR_SYS_DISPATCH_OFF, 0, 0, 0);
	EXPECT_EQ(0, ret) {
		TH_LOG("Failed to unset syscall user dispatch");
	}

	/* Shouldn't have any effect... */
	SYSCALL_DISPATCH_ON(glob_sel);

	ret = syscall(__NR_sysinfo, &info);
	EXPECT_EQ(0, ret) {
		TH_LOG("Dispatch triggered unexpectedly");
	}
}

TEST(direct_dispatch_range)
{
	int ret = 0;
	struct sysinfo info;
	char sel = SYSCALL_DISPATCH_FILTER_ALLOW;

	/*
	 * Instead of calculating libc addresses; allow the entire
	 * memory map and lock the selector.
	 */
	ret = prctl(PR_SET_SYSCALL_USER_DISPATCH, PR_SYS_DISPATCH_EXCLUSIVE_ON, 0, -1L, &sel);
	ASSERT_EQ(0, ret) {
		TH_LOG("Kernel does not support CONFIG_SYSCALL_USER_DISPATCH");
	}

	SYSCALL_DISPATCH_ON(sel);

	ret = sysinfo(&info);
	ASSERT_EQ(0, ret) {
		TH_LOG("Dispatch triggered unexpectedly");
	}
}

static void test_range(struct __test_metadata *_metadata,
		       unsigned long op, unsigned long off,
		       unsigned long size, bool dispatch)
{
	nr_syscalls_emulated = 0;
	SYSCALL_DISPATCH_OFF(glob_sel);
	EXPECT_EQ(0, prctl(PR_SET_SYSCALL_USER_DISPATCH, op, off, size, &glob_sel));
	SYSCALL_DISPATCH_ON(glob_sel);
	if (dispatch) {
		EXPECT_EQ(syscall(MAGIC_SYSCALL_1), MAGIC_SYSCALL_1);
		EXPECT_EQ(nr_syscalls_emulated, 1);
	} else {
		EXPECT_EQ(syscall(MAGIC_SYSCALL_1), -1);
		EXPECT_EQ(nr_syscalls_emulated, 0);
	}
}

TEST(dispatch_range)
{
	ASSERT_EQ(0, setup_sigsys_handler());
	test_range(_metadata, PR_SYS_DISPATCH_EXCLUSIVE_ON, 0, 0, true);
	test_range(_metadata, PR_SYS_DISPATCH_EXCLUSIVE_ON, syscall_addr, 1, false);
	test_range(_metadata, PR_SYS_DISPATCH_EXCLUSIVE_ON, syscall_addr-100, 200, false);
	test_range(_metadata, PR_SYS_DISPATCH_EXCLUSIVE_ON, syscall_addr+1, 100, true);
	test_range(_metadata, PR_SYS_DISPATCH_EXCLUSIVE_ON, syscall_addr-100, 100, true);
	test_range(_metadata, PR_SYS_DISPATCH_INCLUSIVE_ON, syscall_addr, 1, true);
	test_range(_metadata, PR_SYS_DISPATCH_INCLUSIVE_ON, syscall_addr-1, 1, false);
	test_range(_metadata, PR_SYS_DISPATCH_INCLUSIVE_ON, syscall_addr+1, 1, false);
	SYSCALL_DISPATCH_OFF(glob_sel);
}

static bool probe_trampoline_support(struct __test_metadata *_metadata,
				     unsigned long tramp_rip)
{
	struct syscall_user_dispatch_trampoline cfg = {
		.flags = PR_SYS_DISPATCH_EXCLUSIVE_ON,
		.selector_ptr = (uintptr_t)&glob_sel,
		.trampoline_rip = tramp_rip,
	};
	int ret;

	SYSCALL_DISPATCH_OFF(glob_sel);
	ret = prctl(PR_SET_SYSCALL_USER_DISPATCH,
		    PR_SYS_DISPATCH_TRAMPOLINE_ON, 0, 0, &cfg);
	if (ret != 0) {
		if (errno == EINVAL || errno == EOPNOTSUPP) {
			SKIP(return false,
			     "Kernel or CPU mode does not support PR_SYS_DISPATCH_TRAMPOLINE_ON (errno=%d)",
			     errno);
		}
		ASSERT_EQ(0, ret);
	}

	EXPECT_EQ(0, prctl(PR_SET_SYSCALL_USER_DISPATCH,
			   PR_SYS_DISPATCH_OFF, 0, 0, 0));
	return true;
}

TEST(trampoline_bad_param)
{
	struct syscall_user_dispatch_trampoline cfg;
	unsigned long valid_rip = (uintptr_t)&setup_sigsys_handler;
	char sel = SYSCALL_DISPATCH_FILTER_ALLOW;

	if (!probe_trampoline_support(_metadata, valid_rip))
		return;

	/* NULL or unmapped control block */
	prctl_invalid(_metadata, PR_SYS_DISPATCH_TRAMPOLINE_ON, 0, 0, NULL, EFAULT);
	prctl_invalid(_metadata, PR_SYS_DISPATCH_TRAMPOLINE_ON, 0, 0, (void *)-1, EFAULT);

	/* Non-zero reserved field */
	memset(&cfg, 0, sizeof(cfg));
	cfg.flags = PR_SYS_DISPATCH_EXCLUSIVE_ON;
	cfg.selector_ptr = (uintptr_t)&sel;
	cfg.trampoline_rip = valid_rip;
	cfg.reserved = 1;
	prctl_invalid(_metadata, PR_SYS_DISPATCH_TRAMPOLINE_ON, 0, 0, &cfg, EINVAL);

	/* Invalid flags */
	cfg.reserved = 0;
	cfg.flags = PR_SYS_DISPATCH_OFF;
	prctl_invalid(_metadata, PR_SYS_DISPATCH_TRAMPOLINE_ON, 0, 0, &cfg, EINVAL);
	cfg.flags = PR_SYS_DISPATCH_TRAMPOLINE_ON;
	prctl_invalid(_metadata, PR_SYS_DISPATCH_TRAMPOLINE_ON, 0, 0, &cfg, EINVAL);

	/* Missing selector_ptr or trampoline_rip */
	cfg.flags = PR_SYS_DISPATCH_EXCLUSIVE_ON;
	cfg.selector_ptr = 0;
	prctl_invalid(_metadata, PR_SYS_DISPATCH_TRAMPOLINE_ON, 0, 0, &cfg, EINVAL);
	cfg.selector_ptr = (uintptr_t)&sel;
	cfg.trampoline_rip = 0;
	prctl_invalid(_metadata, PR_SYS_DISPATCH_TRAMPOLINE_ON, 0, 0, &cfg, EINVAL);

	/* NULL-page and non-canonical / kernel trampoline_rip */
	cfg.trampoline_rip = 0x100;
	prctl_invalid(_metadata, PR_SYS_DISPATCH_TRAMPOLINE_ON, 0, 0, &cfg, EFAULT);
	cfg.trampoline_rip = ~0ULL;
	prctl_invalid(_metadata, PR_SYS_DISPATCH_TRAMPOLINE_ON, 0, 0, &cfg, EFAULT);

	/* Invalid selector_ptr address */
	cfg.trampoline_rip = valid_rip;
	cfg.selector_ptr = ~0ULL;
	prctl_invalid(_metadata, PR_SYS_DISPATCH_TRAMPOLINE_ON, 0, 0, &cfg, EFAULT);

	/* Bad range bounds under EXCLUSIVE and INCLUSIVE modes */
	cfg.selector_ptr = (uintptr_t)&sel;
	prctl_invalid(_metadata, PR_SYS_DISPATCH_TRAMPOLINE_ON, 1, -1L, &cfg, EINVAL);
	cfg.flags = PR_SYS_DISPATCH_INCLUSIVE_ON;
	prctl_invalid(_metadata, PR_SYS_DISPATCH_TRAMPOLINE_ON, 1, 0, &cfg, EINVAL);

	/* Valid registration followed by clean disarm */
	cfg.flags = PR_SYS_DISPATCH_EXCLUSIVE_ON;
	prctl_valid(_metadata, PR_SYS_DISPATCH_TRAMPOLINE_ON, 0, 0, &cfg);
	prctl_valid(_metadata, PR_SYS_DISPATCH_OFF, 0, 0, NULL);
}

#ifdef __x86_64__
struct syscall_user_dispatch_trampoline tramp_cb;
unsigned long tramp_hits;
unsigned long tramp_seen_rax;
unsigned long tramp_seen_rcx;
unsigned char tramp_seen_sel;
static sig_atomic_t tramp_sigalrm_hits;

static void handle_tramp_sigalrm(int sig)
{
	(void)sig;
	SYSCALL_DISPATCH_OFF(glob_sel);
	tramp_sigalrm_hits++;
}

static __attribute__((naked)) void sud_test_trampoline(void)
{
	__asm__ volatile("incq tramp_hits(%rip)\n\t"
			 "movq %rax, tramp_seen_rax(%rip)\n\t"
			 "movq %rcx, tramp_seen_rcx(%rip)\n\t"
			 "movq tramp_cb+8(%rip), %rcx\n\t"
			 "movzbl (%rcx), %eax\n\t"
			 "movb %al, tramp_seen_sel(%rip)\n\t"
			 "movb $1, (%rcx)\n\t"
			 "movq tramp_cb+16(%rip), %rcx\n\t"
			 "movq tramp_cb+24(%rip), %r11\n\t"
			 "movl $0x1337c0de, %eax\n\t"
			 "jmp *%rcx\n\t");
}
#endif

TEST(trampoline_ptrace_config)
{
#ifdef __x86_64__
	unsigned long valid_rip = (uintptr_t)&sud_test_trampoline;
#else
	unsigned long valid_rip = (uintptr_t)&setup_sigsys_handler;
#endif
	struct sud_ptrace_config pcfg;
	struct sud_ptrace_config_v2 pcfg2, saved2;
	pid_t pid;
	int status;
	long ret;

	if (!probe_trampoline_support(_metadata, valid_rip))
		return;

	pid = fork();
	ASSERT_GE(pid, 0);

	if (pid == 0) {
#ifdef __x86_64__
		struct syscall_user_dispatch_trampoline *cb = &tramp_cb;
		unsigned long sret;
#else
		struct syscall_user_dispatch_trampoline local_cb;
		struct syscall_user_dispatch_trampoline *cb = &local_cb;
#endif

		memset(cb, 0, sizeof(*cb));
		cb->flags = PR_SYS_DISPATCH_EXCLUSIVE_ON;
		cb->selector_ptr = (uintptr_t)&glob_sel;
		cb->trampoline_rip = valid_rip;

		SYSCALL_DISPATCH_OFF(glob_sel);
		if (ptrace(PTRACE_TRACEME, 0, NULL, NULL) != 0)
			_exit(2);
		if (prctl(PR_SET_SYSCALL_USER_DISPATCH,
			  PR_SYS_DISPATCH_TRAMPOLINE_ON, 0, 0, cb) != 0)
			_exit(3);
		raise(SIGSTOP);

#ifdef __x86_64__
		/* Verify CRIU-restored trampoline actually dispatches */
		tramp_hits = 0;
		SYSCALL_DISPATCH_ON(glob_sel);
		__asm__ volatile("syscall\n\t"
				 : "=a"(sret)
				 : "a"((unsigned long)MAGIC_SYSCALL_1)
				 : "rcx", "r11", "memory");
		SYSCALL_DISPATCH_OFF(glob_sel);
		if (sret != 0x1337c0deUL || tramp_hits != 1)
			_exit(4);
#endif
		_exit(0);
	}

	ASSERT_EQ(pid, waitpid(pid, &status, 0));
	ASSERT_TRUE(WIFSTOPPED(status));

	/* Legacy 32-byte GET_CONFIG must fail with -EOPNOTSUPP */
	memset(&pcfg, 0, sizeof(pcfg));
	errno = 0;
	ret = ptrace(PTRACE_GET_SYSCALL_USER_DISPATCH_CONFIG, pid,
		     (void *)sizeof(pcfg), &pcfg);
	EXPECT_EQ(-1, ret);
	EXPECT_EQ(EOPNOTSUPP, errno);

	/* Legacy 32-byte SET_CONFIG must reject TRAMPOLINE_ON with -EINVAL */
	memset(&pcfg, 0, sizeof(pcfg));
	pcfg.mode = PR_SYS_DISPATCH_TRAMPOLINE_ON;
	errno = 0;
	ret = ptrace(PTRACE_SET_SYSCALL_USER_DISPATCH_CONFIG, pid,
		     (void *)sizeof(pcfg), &pcfg);
	EXPECT_EQ(-1, ret);
	EXPECT_EQ(EINVAL, errno);

	/* Extended 48-byte GET_CONFIG returns full trampoline metadata */
	memset(&saved2, 0, sizeof(saved2));
	ret = ptrace(PTRACE_GET_SYSCALL_USER_DISPATCH_CONFIG, pid,
		     (void *)sizeof(saved2), &saved2);
	ASSERT_EQ(0, ret);
	EXPECT_EQ((__u64)PR_SYS_DISPATCH_TRAMPOLINE_ON, saved2.mode);
	EXPECT_EQ((uintptr_t)&glob_sel, saved2.selector);
	EXPECT_EQ(valid_rip, saved2.trampoline_rip);
	EXPECT_NE(0ULL, saved2.trampoline_tls);

	/* Disarm via v2 SET_CONFIG, verify OFF, then restore via v2 SET_CONFIG */
	memset(&pcfg2, 0, sizeof(pcfg2));
	pcfg2.mode = PR_SYS_DISPATCH_OFF;
	ASSERT_EQ(0, ptrace(PTRACE_SET_SYSCALL_USER_DISPATCH_CONFIG, pid,
			    (void *)sizeof(pcfg2), &pcfg2));

	memset(&pcfg2, 0, sizeof(pcfg2));
	ASSERT_EQ(0, ptrace(PTRACE_GET_SYSCALL_USER_DISPATCH_CONFIG, pid,
			    (void *)sizeof(pcfg2), &pcfg2));
	EXPECT_EQ((__u64)PR_SYS_DISPATCH_OFF, pcfg2.mode);
	EXPECT_EQ(0ULL, pcfg2.trampoline_tls);
	EXPECT_EQ(0ULL, pcfg2.trampoline_rip);

	/* Restore saved trampoline state (CRIU restore flow) */
	ASSERT_EQ(0, ptrace(PTRACE_SET_SYSCALL_USER_DISPATCH_CONFIG, pid,
			    (void *)sizeof(saved2), &saved2));

	ptrace(PTRACE_CONT, pid, NULL, NULL);
	ASSERT_EQ(pid, waitpid(pid, &status, 0));
	EXPECT_TRUE(WIFEXITED(status));
	EXPECT_EQ(0, WEXITSTATUS(status));
}

TEST(trampoline_fork_reset)
{
	unsigned long valid_rip = (uintptr_t)&setup_sigsys_handler;
	struct syscall_user_dispatch_trampoline cfg = {
		.flags = PR_SYS_DISPATCH_EXCLUSIVE_ON,
		.selector_ptr = (uintptr_t)&glob_sel,
		.trampoline_rip = valid_rip,
	};
	pid_t pid;
	int status;

	if (!probe_trampoline_support(_metadata, valid_rip))
		return;

	SYSCALL_DISPATCH_OFF(glob_sel);
	ASSERT_EQ(0, prctl(PR_SET_SYSCALL_USER_DISPATCH,
			   PR_SYS_DISPATCH_TRAMPOLINE_ON, 0, 0, &cfg));

	pid = fork();
	ASSERT_GE(pid, 0);

	if (pid == 0) {
		struct sysinfo info;

		/* Child must not inherit trampoline SUD after fork() */
		SYSCALL_DISPATCH_ON(glob_sel);
		if (syscall(__NR_sysinfo, &info) != 0)
			_exit(1);
		_exit(0);
	}

	ASSERT_EQ(0, prctl(PR_SET_SYSCALL_USER_DISPATCH,
			   PR_SYS_DISPATCH_OFF, 0, 0, 0));
	ASSERT_EQ(pid, waitpid(pid, &status, 0));
	EXPECT_TRUE(WIFEXITED(status));
	EXPECT_EQ(0, WEXITSTATUS(status));
}

#ifdef __x86_64__
TEST(trampoline_dispatch_and_return)
{
	uint64_t xmm_in[2] = { 0x1122334455667788ULL, 0x99aabbccddeeff00ULL };
	uint64_t xmm_out[2] = { 0, 0 };
	unsigned long ret;

	if (!probe_trampoline_support(_metadata, (uintptr_t)&sud_test_trampoline))
		return;

	memset(&tramp_cb, 0, sizeof(tramp_cb));
	tramp_cb.flags = PR_SYS_DISPATCH_EXCLUSIVE_ON;
	tramp_cb.selector_ptr = (uintptr_t)&glob_sel;
	tramp_cb.trampoline_rip = (uintptr_t)&sud_test_trampoline;
	tramp_hits = 0;
	tramp_seen_rax = 0;
	tramp_seen_rcx = 0;
	tramp_seen_sel = 0xff;

	SYSCALL_DISPATCH_OFF(glob_sel);
	ASSERT_EQ(0, prctl(PR_SET_SYSCALL_USER_DISPATCH,
			   PR_SYS_DISPATCH_TRAMPOLINE_ON, 0, 0, &tramp_cb));

	/* Allowed syscall bypasses trampoline */
	EXPECT_EQ(-1, syscall(MAGIC_SYSCALL_1));
	EXPECT_EQ(0UL, tramp_hits);

	/* Blocked syscall lands at trampoline with live XMM0 preserved */
	SYSCALL_DISPATCH_ON(glob_sel);
	__asm__ volatile("movdqu (%[in]), %%xmm0\n\t"
			 "syscall\n\t"
			 "movdqu %%xmm0, (%[out])\n\t"
			 : "=a"(ret)
			 : "a"((unsigned long)MAGIC_SYSCALL_1),
			   [in] "r"(xmm_in),
			   [out] "r"(xmm_out)
			 : "rcx", "r11", "xmm0", "memory");
	SYSCALL_DISPATCH_OFF(glob_sel);

	EXPECT_EQ(0x1337c0deUL, ret);
	EXPECT_EQ(1UL, tramp_hits);
	EXPECT_EQ((unsigned long)MAGIC_SYSCALL_1, tramp_seen_rax);
	EXPECT_EQ((unsigned long)&sud_test_trampoline, tramp_seen_rcx);
	EXPECT_EQ(SYSCALL_DISPATCH_FILTER_ALLOW, tramp_seen_sel);
	EXPECT_EQ(xmm_in[0], xmm_out[0]);
	EXPECT_EQ(xmm_in[1], xmm_out[1]);

	ASSERT_EQ(0, prctl(PR_SET_SYSCALL_USER_DISPATCH,
			   PR_SYS_DISPATCH_OFF, 0, 0, 0));
}

TEST(trampoline_async_signal_no_restart)
{
	struct sigaction sa;
	struct itimerval it;
	unsigned long erestartsys_nr = (unsigned long)-512L;
	unsigned long i;

	if (!probe_trampoline_support(_metadata, (uintptr_t)&sud_test_trampoline))
		return;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = handle_tramp_sigalrm;
	sa.sa_flags = SA_RESTART;
	ASSERT_EQ(0, sigaction(SIGALRM, &sa, NULL));

	memset(&tramp_cb, 0, sizeof(tramp_cb));
	tramp_cb.flags = PR_SYS_DISPATCH_EXCLUSIVE_ON;
	tramp_cb.selector_ptr = (uintptr_t)&glob_sel;
	tramp_cb.trampoline_rip = (uintptr_t)&sud_test_trampoline;
	tramp_hits = 0;
	tramp_seen_rax = 0;
	tramp_sigalrm_hits = 0;

	SYSCALL_DISPATCH_OFF(glob_sel);
	ASSERT_EQ(0, prctl(PR_SET_SYSCALL_USER_DISPATCH,
			   PR_SYS_DISPATCH_TRAMPOLINE_ON, 0, 0, &tramp_cb));

	/*
	 * Arm a periodic SA_RESTART SIGALRM while trapping RAX == -512
	 * (-ERESTARTSYS). Because the kernel clears orig_ax = -1 after
	 * syscall_rollback(), pending async signals must not rewind
	 * trampoline_rip by 2 bytes.
	 */
	memset(&it, 0, sizeof(it));
	it.it_interval.tv_usec = 200;
	it.it_value.tv_usec = 200;
	ASSERT_EQ(0, setitimer(ITIMER_REAL, &it, NULL));

	for (i = 0; i < 200000; i++) {
		unsigned long ret;

		SYSCALL_DISPATCH_ON(glob_sel);
		__asm__ volatile("syscall\n\t"
				 : "=a"(ret)
				 : "a"(erestartsys_nr)
				 : "rcx", "r11", "memory");
		EXPECT_TRUE(ret == 0x1337c0deUL ||
			    ret == (unsigned long)-ENOSYS);
		if (i >= 4000 && tramp_sigalrm_hits >= 5)
			break;
	}
	SYSCALL_DISPATCH_OFF(glob_sel);

	memset(&it, 0, sizeof(it));
	ASSERT_EQ(0, setitimer(ITIMER_REAL, &it, NULL));
	ASSERT_EQ(0, prctl(PR_SET_SYSCALL_USER_DISPATCH,
			   PR_SYS_DISPATCH_OFF, 0, 0, 0));

	EXPECT_GT(tramp_hits, 2000UL);
	EXPECT_EQ(erestartsys_nr, tramp_seen_rax);
	EXPECT_GT(tramp_sigalrm_hits, 0);
}

TEST(trampoline_ptrace_syscall_no_spurious_exit)
{
	int sys_stops = 0;
	int spurious_stops = 0;
	pid_t pid;
	int status;

	if (!probe_trampoline_support(_metadata, (uintptr_t)&sud_test_trampoline))
		return;

	pid = fork();
	ASSERT_GE(pid, 0);

	if (pid == 0) {
		unsigned long ret;

		memset(&tramp_cb, 0, sizeof(tramp_cb));
		tramp_cb.flags = PR_SYS_DISPATCH_EXCLUSIVE_ON;
		tramp_cb.selector_ptr = (uintptr_t)&glob_sel;
		tramp_cb.trampoline_rip = (uintptr_t)&sud_test_trampoline;
		tramp_hits = 0;

		SYSCALL_DISPATCH_OFF(glob_sel);
		if (ptrace(PTRACE_TRACEME, 0, NULL, NULL) != 0)
			_exit(2);
		raise(SIGSTOP);

		if (prctl(PR_SET_SYSCALL_USER_DISPATCH,
			  PR_SYS_DISPATCH_TRAMPOLINE_ON, 0, 0, &tramp_cb) != 0)
			_exit(3);

		SYSCALL_DISPATCH_ON(glob_sel);
		__asm__ volatile("syscall\n\t"
				 : "=a"(ret)
				 : "a"((unsigned long)MAGIC_SYSCALL_1)
				 : "rcx", "r11", "memory");
		SYSCALL_DISPATCH_OFF(glob_sel);

		if (prctl(PR_SET_SYSCALL_USER_DISPATCH,
			  PR_SYS_DISPATCH_OFF, 0, 0, 0) != 0)
			_exit(4);
		if (ret != 0x1337c0deUL || tramp_hits != 1)
			_exit(5);
		raise(SIGSTOP);
		_exit(0);
	}

	ASSERT_EQ(pid, waitpid(pid, &status, 0));
	ASSERT_TRUE(WIFSTOPPED(status));
	ASSERT_EQ(0, ptrace(PTRACE_SETOPTIONS, pid, NULL,
			    (void *)PTRACE_O_TRACESYSGOOD));
	ASSERT_EQ(0, ptrace(PTRACE_SYSCALL, pid, NULL, NULL));

	while (waitpid(pid, &status, 0) == pid) {
		if (WIFEXITED(status) || WIFSIGNALED(status))
			break;
		if (WIFSTOPPED(status)) {
			int sig = WSTOPSIG(status);

			if (sig == (SIGTRAP | 0x80)) {
				struct user_regs_struct regs;

				if (ptrace(PTRACE_GETREGS, pid, NULL, &regs) == 0 &&
				    (regs.rip == (unsigned long)&sud_test_trampoline ||
				     (long)regs.orig_rax == -1L ||
				     regs.rax == (unsigned long)MAGIC_SYSCALL_1))
					spurious_stops++;
				sys_stops++;
				ptrace(PTRACE_SYSCALL, pid, NULL, NULL);
			} else if (sig == SIGSTOP) {
				ptrace(PTRACE_CONT, pid, NULL, NULL);
			} else {
				ptrace(PTRACE_SYSCALL, pid, NULL, (void *)(long)sig);
			}
		}
	}

	EXPECT_TRUE(WIFEXITED(status));
	EXPECT_EQ(0, WEXITSTATUS(status));
	EXPECT_EQ(0, spurious_stops);
	EXPECT_EQ(0, sys_stops & 1);
}
#endif

TEST_HARNESS_MAIN
