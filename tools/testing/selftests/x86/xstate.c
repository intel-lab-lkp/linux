// SPDX-License-Identifier: GPL-2.0

#define _GNU_SOURCE

#include <elf.h>
#include <pthread.h>
#include <stdbool.h>

#include <asm/prctl.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>

#include "helpers.h"
#include "xstate.h"
#include "coredump.h"

/*
 * The userspace xstate test suite is designed to be generic and operates
 * with randomized xstate data. However, some states require special handling:
 *
 * - PKRU and XTILECFG need specific adjustments, such as modifying
 *   randomization behavior or using fixed values.
 * - But, PKRU already has a dedicated test suite in /tools/selftests/mm.
 * - Legacy states (FP and SSE) are excluded, as they are not considered
 *   part of extended states (xstates) and their usage is already deeply
 *   integrated into user-space libraries.
 */
#define XFEATURE_MASK_TEST_SUPPORTED	\
	((1 << XFEATURE_YMM) |		\
	 (1 << XFEATURE_OPMASK)	|	\
	 (1 << XFEATURE_ZMM_Hi256) |	\
	 (1 << XFEATURE_Hi16_ZMM) |	\
	 (1 << XFEATURE_XTILEDATA) |	\
	 (1 << XFEATURE_APX))


static struct xstate_info xstate;

struct futex_info {
	unsigned int iterations;
	struct futex_info *next;
	pthread_mutex_t mutex;
	pthread_t thread;
	bool valid;
	int nr;
};

static inline void load_rand_xstate(struct xstate_info *xstate, struct xsave_buffer *xbuf)
{
	clear_xstate_header(xbuf);
	set_xstatebv(xbuf, xstate->mask);
	set_rand_data(xstate, xbuf);
	xrstor(xbuf, xstate->mask);
}

static inline void load_init_xstate(struct xstate_info *xstate, struct xsave_buffer *xbuf)
{
	clear_xstate_header(xbuf);
	xrstor(xbuf, xstate->mask);
}

static inline void copy_xstate(struct xsave_buffer *xbuf_dst, struct xsave_buffer *xbuf_src)
{
	memcpy(xbuf_dst->header, xbuf_src->header, XSAVE_HDR_SIZE);
	memcpy(&xbuf_dst->bytes[xstate.xbuf_offset],
	       &xbuf_src->bytes[xstate.xbuf_offset],
	       xstate.size);
}

static inline bool validate_xstate_same(struct xsave_buffer *xbuf1, struct xsave_buffer *xbuf2)
{
	int ret;

	ret = memcmp(&xbuf1->bytes[xstate.xbuf_offset],
		     &xbuf2->bytes[xstate.xbuf_offset],
		     xstate.size);
	return ret == 0;
}

static inline bool validate_xregs_same(struct xsave_buffer *xbuf1)
{
	struct xsave_buffer *xbuf2;
	bool ret;

	xbuf2 = alloc_xbuf();
	if (!xbuf2)
		ksft_exit_fail_msg("failed to allocate XSAVE buffer\n");

	xsave(xbuf2, xstate.mask);
	ret = validate_xstate_same(xbuf1, xbuf2);

	free(xbuf2);
	return ret;
}

/* Context switching test */

static void *check_xstate(void *info)
{
	struct futex_info *finfo = (struct futex_info *)info;
	struct xsave_buffer *xbuf;
	int i;

	xbuf = alloc_xbuf();
	if (!xbuf)
		ksft_exit_fail_msg("unable to allocate XSAVE buffer\n");

	/*
	 * Load random data into 'xbuf' and then restore it to the xstate
	 * registers.
	 */
	load_rand_xstate(&xstate, xbuf);
	finfo->valid = true;

	for (i = 0; i < finfo->iterations; i++) {
		pthread_mutex_lock(&finfo->mutex);

		/*
		 * Ensure the register values have not diverged from the
		 * record. Then reload a new random value.  If it failed
		 * ever before, skip it.
		 */
		if (finfo->valid) {
			finfo->valid = validate_xregs_same(xbuf);
			load_rand_xstate(&xstate, xbuf);
		}

		/*
		 * The last thread's last unlock will be for thread 0's
		 * mutex. However, thread 0 will have already exited the
		 * loop and the mutex will already be unlocked.
		 *
		 * Because this is not an ERRORCHECK mutex, that
		 * inconsistency will be silently ignored.
		 */
		pthread_mutex_unlock(&finfo->next->mutex);
	}

	free(xbuf);
	return finfo;
}

static void create_threads(uint32_t num_threads, uint32_t iterations, struct futex_info *finfo)
{
	int i;

	for (i = 0; i < num_threads; i++) {
		int next_nr;

		finfo[i].nr = i;
		finfo[i].iterations = iterations;

		/*
		 * Thread 'i' will wait on this mutex to be unlocked.
		 * Lock it immediately after initialization:
		 */
		pthread_mutex_init(&finfo[i].mutex, NULL);
		pthread_mutex_lock(&finfo[i].mutex);

		next_nr = (i + 1) % num_threads;
		finfo[i].next = &finfo[next_nr];

		if (pthread_create(&finfo[i].thread, NULL, check_xstate, &finfo[i]))
			ksft_exit_fail_msg("pthread_create() failed\n");
	}
}

static bool checkout_threads(uint32_t num_threads, struct futex_info *finfo)
{
	void *thread_retval;
	bool valid = true;
	int err, i;

	for (i = 0; i < num_threads; i++) {
		err = pthread_join(finfo[i].thread, &thread_retval);
		if (err)
			ksft_exit_fail_msg("pthread_join() failed for thread %d err: %d\n", i, err);

		if (thread_retval != &finfo[i]) {
			ksft_exit_fail_msg("unexpected thread retval for thread %d: %p\n",
					   i, thread_retval);
		}

		valid &= finfo[i].valid;
	}

	return valid;
}

static void affinitize_cpu0(void)
{
	cpu_set_t cpuset;

	CPU_ZERO(&cpuset);
	CPU_SET(0, &cpuset);

	if (sched_setaffinity(0, sizeof(cpuset), &cpuset) != 0)
		ksft_exit_fail_msg("sched_setaffinity to CPU 0 failed\n");
}

static void test_context_switch(void)
{
	const unsigned int num_threads = 5, iterations = 10;
	struct futex_info *finfo;

	/* Affinitize to one CPU to force context switches */
	affinitize_cpu0();

	ksft_print_msg("[RUN]\t%s: check context switches, %d iterations, %d threads.\n",
		       xstate.name, iterations, num_threads);

	finfo = malloc(sizeof(*finfo) * num_threads);
	if (!finfo)
		ksft_exit_fail_msg("unable allocate memory\n");

	create_threads(num_threads, iterations, finfo);

	/*
	 * This thread wakes up thread 0
	 * Thread 0 will wake up 1
	 * Thread 1 will wake up 2
	 * ...
	 * The last thread will wake up 0
	 *
	 * This will repeat for the configured
	 * number of iterations.
	 */
	pthread_mutex_unlock(&finfo[0].mutex);

	/* Wait for all the threads to finish: */
	if (checkout_threads(num_threads, finfo))
		ksft_test_result_pass("%s for %s\n", __func__, xstate.name);
	else
		ksft_test_result_fail("%s for %s\n", __func__, xstate.name);

	free(finfo);
}

static struct xsave_buffer *stashed_xbuf;

/*
 * Ptrace test for the ABI format as described in arch/x86/include/asm/user.h
 */

static bool validate_abi_xstate(struct xsave_buffer *xbuf,
				struct xsave_buffer *expected)
{
	unsigned int failed = 0;

	/*
	 * Use plain printf() following so that only the overall result counts
	 * towards the test plan.
	 */

	if (*(uint64_t *)get_fpx_sw_bytes(xbuf) == xgetbv(0)) {
		printf("#\tok\tSW reserved area\n");
	} else {
		printf("#\tnot ok\tSW reserved area\n");
		failed++;
	}

	/*
	 * Depending on the CPU init-state tracking, XSTATE_BV may remain set
	 * even when a component is in init state. So, only check the bit is set
	 * when the expected state is non-init.
	 */
	if (!(xstate.mask & get_xstatebv(xbuf)) && (xstate.mask & get_xstatebv(expected))) {
		printf("#\tnot ok\tXSTATE_BV\n");
		failed++;
	} else {
		printf("#\tok\tXSTATE_BV\n");
	}

	if (validate_xstate_same(xbuf, expected)) {
		printf("#\tok\txstate area\n");
	} else {
		printf("#\tnot ok\txstate area\n");
		failed++;
	}

	return failed == 0;
}

/*
 * Make sure the ptracee has the expanded kernel buffer on the first use.
 * Then, initialize the state before performing the state injection from
 * the ptracer. For non-dynamic states, this is benign.
 */
static inline void ptracee_touch_xstate(void)
{
	load_rand_xstate(&xstate, stashed_xbuf);
	load_init_xstate(&xstate, stashed_xbuf);
}

static bool validate_ptracer_xstate(pid_t target, struct iovec iov,
				    struct xsave_buffer *xbuf,
				    struct xsave_buffer *expected)
{
	if (ptrace(PTRACE_SETREGSET, target, (uint32_t)NT_X86_XSTATE, &iov))
		ksft_exit_fail_msg("PTRACE_SETREGSET failed\n");

	if (ptrace(PTRACE_GETREGSET, target, (uint32_t)NT_X86_XSTATE, &iov))
		ksft_exit_fail_msg("PTRACE_GETREGSET failed\n");

	return validate_abi_xstate(xbuf, expected);
}

/*
 * Ptracer injects the randomized xstate data. It also reads before and
 * after that, which will execute the kernel's state copy functions.
 */
static void ptracer_inject_xstate(pid_t target)
{
	uint32_t xbuf_size = get_xbuf_size();
	struct xsave_buffer *xbuf1, *xbuf2;
	struct iovec iov;

	/*
	 * Allocate buffers to keep data while ptracer can write the
	 * other buffer
	 */
	xbuf1 = alloc_xbuf();
	xbuf2 = alloc_xbuf();
	if (!xbuf1 || !xbuf2)
		ksft_exit_fail_msg("unable to allocate XSAVE buffer\n");

	iov.iov_base = xbuf1;
	iov.iov_len  = xbuf_size;

	if (ptrace(PTRACE_GETREGSET, target, (uint32_t)NT_X86_XSTATE, &iov))
		ksft_exit_fail_msg("PTRACE_GETREGSET failed\n");

	ksft_print_msg("[RUN]\t%s: inject xstate via ptrace().\n", xstate.name);

	load_rand_xstate(&xstate, xbuf1);
	copy_xstate(xbuf2, xbuf1);

	if (validate_ptracer_xstate(target, iov, xbuf1, xbuf2))
		ksft_test_result_pass("%s for %s\n", __func__, xstate.name);
	else
		ksft_test_result_fail("%s for %s\n", __func__, xstate.name);

	ksft_print_msg("[RUN]\t%s: reset xstate via ptrace().\n", xstate.name);

	/* Reset the feature bit in XSTATE_BV only, expecting init-state back */
	set_xstatebv(xbuf1, get_xstatebv(xbuf1) & ~xstate.mask);

	/* Prepare reference data */
	load_init_xstate(&xstate, xbuf2);
	xsave(xbuf2, xstate.mask);
	/* Not every XSAVE implementation resets XSTATE_BV when in init-state */
	set_xstatebv(xbuf2, get_xstatebv(xbuf2) & ~xstate.mask);

	if (validate_ptracer_xstate(target, iov, xbuf1, xbuf2))
		ksft_test_result_pass("%s (reset) for %s\n", __func__, xstate.name);
	else
		ksft_test_result_fail("%s (reset) for %s\n", __func__, xstate.name);

	free(xbuf1);
	free(xbuf2);
}

static void test_ptrace(void)
{
	pid_t child;
	int status;

	stashed_xbuf = alloc_xbuf();
	if (!stashed_xbuf)
		ksft_exit_fail_msg("unable to allocate XSAVE buffer\n");

	child = fork();
	if (child < 0) {
		ksft_exit_fail_msg("fork() failed\n");
	} else if (!child) {
		if (ptrace(PTRACE_TRACEME, 0, NULL, NULL))
			ksft_exit_fail_msg("PTRACE_TRACEME failed\n");

		ptracee_touch_xstate();

		raise(SIGTRAP);
		_exit(0);
	}

	do {
		wait(&status);
	} while (WSTOPSIG(status) != SIGTRAP);

	ptracer_inject_xstate(child);

	ptrace(PTRACE_DETACH, child, NULL, NULL);
	wait(&status);
	if (!WIFEXITED(status) || WEXITSTATUS(status))
		ksft_exit_fail_msg("ptracee exit error\n");

	free(stashed_xbuf);
}

static void test_coredump(void)
{
	struct xsave_buffer *xbuf, *corefile_xbuf;
	pid_t child;
	int status;

	if (!coredump_prepare())
		return;

	ksft_print_msg("[RUN]\t%s: validate coredump.\n", xstate.name);

	/*
	 * Use a shared buffer to retain the expected XSTATE across fork() and
	 * compare it against the XSTATE saved in the core dump.
	 */
	xbuf = mmap(NULL, get_xbuf_size(),
		    PROT_READ | PROT_WRITE,
		    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (xbuf == MAP_FAILED)
		coredump_exit_fail_msg("mmap() for the shared xsave buffer failed.");

	child = fork();
	if (child < 0)
		coredump_exit_fail_msg("fork() failed.");

	if (!child) {
		if (chdir(core_dir)) {
			printf("\tchdir() failed.\n");
			_exit(1);
		}
		load_rand_xstate(&xstate, xbuf);
		coredump_trigger();
		_exit(1);
	}

	if (waitpid(child, &status, 0) != child ||
	    !WIFSIGNALED(status) || WTERMSIG(status) != SIGSEGV)
		coredump_exit_fail_msg("Child didn't SIGSEGV successfully.");

	corefile_map(child);
	corefile_xbuf = (struct xsave_buffer *)retrieve_corefile_xbuf();

	if (validate_abi_xstate(corefile_xbuf, xbuf))
		ksft_test_result_pass("%s for %s\n", __func__, xstate.name);
	else
		ksft_test_result_fail("%s for %s\n", __func__, xstate.name);

	munmap(xbuf, get_xbuf_size());
	coredump_cleanup();
}

/*
 * Test signal delivery for the ABI compatibility.
 * See the ABI format: arch/x86/include/uapi/asm/sigcontext.h
 */

/*
 * Avoid using printf() in signal handlers as it is not
 * async-signal-safe.
 */
#define SIGNAL_BUF_LEN 1000
static char signal_message_buffer[SIGNAL_BUF_LEN];
static void sig_print(char *msg)
{
	int left = SIGNAL_BUF_LEN - strlen(signal_message_buffer) - 1;

	strncat(signal_message_buffer, msg, left);
}

static unsigned int sig_failed;

static inline void sig_print_pass(char *msg)
{
	sig_print(msg);
}

static inline void sig_print_fail(char *msg)
{
	sig_failed++;
	sig_print(msg);
}

static void validate_sigfpstate(int sig, siginfo_t *si, void *ctx_void)
{
	ucontext_t *ctx = (ucontext_t *)ctx_void;
	void *xbuf = ctx->uc_mcontext.fpregs;
	struct _fpx_sw_bytes *sw_bytes;
	uint32_t magic2;

	/* Reset the signal message buffer: */
	signal_message_buffer[0] = '\0';

	sw_bytes = get_fpx_sw_bytes(xbuf);
	if (sw_bytes->magic1 == FP_XSTATE_MAGIC1)
		sig_print_pass("#\tok\tmagic1\n");
	else
		sig_print_fail("#\tnot ok\tmagic1\n");

	if (get_fpx_sw_bytes_features(xbuf) & xstate.mask)
		sig_print_pass("#\tok\tSW reserved area\n");
	else
		sig_print_fail("#\tnot ok\tSW reserved area\n");

	if (get_xstatebv(xbuf) & xstate.mask)
		sig_print_pass("#\tok\tXSTATE_BV\n");
	else
		sig_print_fail("#\tnot ok\tXSTATE_BV\n");

	if (validate_xstate_same(stashed_xbuf, xbuf))
		sig_print_pass("#\tok\txstate area\n");
	else
		sig_print_fail("#\tnot ok\txstate area\n");

	magic2 = *(uint32_t *)(xbuf + sw_bytes->xstate_size);
	if (magic2 == FP_XSTATE_MAGIC2)
		sig_print_pass("#\tok\tmagic2\n");
	else
		sig_print_fail("#\tnot ok\tmagic2\n");

	set_rand_data(&xstate, xbuf);
	copy_xstate(stashed_xbuf, xbuf);
}

static void test_signal(void)
{
	bool sigreturn_failed;

	/*
	 * The signal handler will access this to verify xstate context
	 * preservation.
	 */
	stashed_xbuf = alloc_xbuf();
	if (!stashed_xbuf)
		ksft_exit_fail_msg("unable to allocate XSAVE buffer\n");

	ksft_print_msg("[RUN]\t%s: validate signal delivery\n", xstate.name);

	sethandler(SIGUSR1, validate_sigfpstate, 0);

	load_rand_xstate(&xstate, stashed_xbuf);

	sig_failed = 0;
	raise(SIGUSR1);

	/*
	 * Immediately record the test result, deferring printf() to
	 * prevent unintended state contamination by that.
	 */
	sigreturn_failed = !validate_xregs_same(stashed_xbuf);
	printf("%s", signal_message_buffer);
	if (!sig_failed)
		ksft_test_result_pass("%s (delivery) for %s\n", __func__, xstate.name);
	else
		ksft_test_result_fail("%s (delivery) for %s\n", __func__, xstate.name);

	ksft_print_msg("[RUN]\t%s: update xstate on sigframe, then validate xstate on sigreturn\n",
		       xstate.name);

	if (!sigreturn_failed)
		ksft_test_result_pass("%s (return) for %s\n", __func__, xstate.name);
	else
		ksft_test_result_fail("%s (return) for %s\n", __func__, xstate.name);

	clearhandler(SIGUSR1);
	free(stashed_xbuf);
}

static struct test_info {
	void (*fn)(void);
	unsigned int nr;
} tests[] = {
	{ .nr = 1, .fn = test_context_switch, },
	{ .nr = 2, .fn = test_ptrace, },
	{ .nr = 2, .fn = test_signal, },
	{ .nr = 1, .fn = test_coredump, },
};

static unsigned int count_tests(uint32_t feature_num)
{
	unsigned long features;
	int i, nr = 0;
	long rc;

	if (!(XFEATURE_MASK_TEST_SUPPORTED & (1 << feature_num))) {
		ksft_print_msg("The xstate test does not fully support the component %u, yet.\n",
			       feature_num);
		return 0;
	}

	rc = syscall(SYS_arch_prctl, ARCH_GET_XCOMP_SUPP, &features);
	if (rc || !(features & (1 << feature_num))) {
		ksft_print_msg("The kernel does not support feature number: %u\n", feature_num);
		return 0;
	}

	for (i = 0; i < ARRAY_SIZE(tests); i++)
		nr += tests[i].nr;

	return nr;
}

static void run_tests(uint32_t feature_num)
{
	int i;

	xstate = get_xstate_info(feature_num);
	if (!xstate.size || !xstate.xbuf_offset) {
		ksft_exit_fail_msg("invalid state size/offset (%d/%d)\n",
				   xstate.size, xstate.xbuf_offset);
	}

	for (i = 0; i < ARRAY_SIZE(tests); i++)
		tests[i].fn();
}

int test_xstates(uint32_t *features, int length)
{
	uint32_t i, test_cnt = 0, *test_cnts;

	ksft_print_header();

	test_cnts = malloc(sizeof(uint32_t) * length);
	if (!test_cnts)
		ksft_exit_fail_msg("unable to allocate test counters\n");

	for (i = 0; i < length; i++) {
		test_cnts[i] = count_tests(features[i]);
		test_cnt += test_cnts[i];
	}

	if (!test_cnt) {
		free(test_cnts);
		ksft_exit_skip("No test runnable\n");
	}

	ksft_set_plan(test_cnt);

	for (i = 0; i < length; i++) {
		if (!test_cnts[i])
			continue;
		run_tests(features[i]);
	}

	free(test_cnts);

	ksft_finished();
	return 0;
}
