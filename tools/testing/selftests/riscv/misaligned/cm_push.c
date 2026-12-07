// SPDX-License-Identifier: GPL-2.0-only
/*
 * Zcmp reuses the c.fsdsp encoding of Zcd. Run cm.push with a misaligned
 * sp: whether the hart or the kernel handles the misaligned store, the push
 * must either complete or raise SIGBUS. It must not run as c.fsdsp.
 */

#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <asm/hwprobe.h>

#include "kselftest.h"

#define RA_VALUE	0x5a5a5a5aUL

static uint64_t stack[16];

/*
 * Run cm.push {ra}, -16 with the given sp and ra: it stores ra at
 * sp - sizeof(long) and subtracts 16 from sp. Return the new sp.
 */
static unsigned long cm_push(unsigned long sp, unsigned long ra)
{
	unsigned long new_sp;

	asm volatile("mv	t0, sp\n\t"
		     "mv	t1, ra\n\t"
		     "mv	sp, %[sp]\n\t"
		     "mv	ra, %[ra]\n\t"
		     ".2byte	0xb842\n\t"	/* cm.push {ra}, -16 */
		     ".2byte	0x0001\n\t"	/* c.nop, keeps 4-byte alignment */
		     "mv	%[new_sp], sp\n\t"
		     "mv	sp, t0\n\t"
		     "mv	ra, t1\n\t"
		     : [new_sp] "=&r" (new_sp)
		     : [sp] "r" (sp), [ra] "r" (ra)
		     : "t0", "t1", "ra", "memory");
	return new_sp;
}

/*
 * Run cm.push in a child, which exits with 0 if ra was pushed and sp
 * adjusted. Return the wait status of the child.
 */
static int run_cm_push(unsigned long sp)
{
	unsigned long new_sp, val;
	int status;
	pid_t pid;

	fflush(stdout);
	pid = fork();
	if (pid < 0)
		ksft_exit_fail_perror("fork");
	if (!pid) {
		new_sp = cm_push(sp, RA_VALUE);
		memcpy(&val, (void *)(sp - sizeof(long)), sizeof(long));
		if (new_sp == sp - 16 && val == RA_VALUE)
			_exit(0);
		ksft_print_msg("sp %#lx -> %#lx, %#lx at sp - %zu\n",
			       sp, new_sp, val, sizeof(long));
		fflush(stdout);
		_exit(1);
	}
	if (waitpid(pid, &status, 0) != pid)
		ksft_exit_fail_perror("waitpid");
	return status;
}

int main(void)
{
	struct riscv_hwprobe pair = { .key = RISCV_HWPROBE_KEY_IMA_EXT_0 };
	int status;

	ksft_print_header();

	if (syscall(__NR_riscv_hwprobe, &pair, 1, 0, NULL, 0) || pair.key < 0)
		ksft_exit_skip("hwprobe failed\n");
	if (pair.value & RISCV_HWPROBE_EXT_ZCD)
		ksft_exit_skip("Zcd present, 0xb842 is c.fsdsp\n");

	/* With an aligned sp, check that 0xb842 runs as cm.push */
	status = run_cm_push((unsigned long)&stack[4]);
	if (WIFSIGNALED(status) && WTERMSIG(status) == SIGILL)
		ksft_exit_skip("cm.push not supported\n");
	if (!WIFEXITED(status) || WEXITSTATUS(status))
		ksft_exit_skip("0xb842 does not run as cm.push\n");

	ksft_set_plan(1);

	status = run_cm_push((unsigned long)&stack[4] + sizeof(long) / 2);
	if (WIFSIGNALED(status) && WTERMSIG(status) == SIGBUS)
		ksft_test_result_pass("misaligned cm.push: SIGBUS\n");
	else if (WIFEXITED(status) && !WEXITSTATUS(status))
		ksft_test_result_pass("misaligned cm.push: ra pushed\n");
	else
		ksft_test_result_fail("misaligned cm.push: wait status %#x\n",
				      status);

	ksft_finished();
}
