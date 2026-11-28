// SPDX-License-Identifier: GPL-2.0-only

/*
 * Copyright (c) 2026, Huawei.
 * Long Wei <longwei27@huawei.com>
 *
 * A selftest to validate that a seal added to a memfd with F_ADD_SEALS
 * after the memfd is preserved is transferred across a kexec reboot.
 *
 * Note: the create_and_preserve_memfd() helper cannot be used here because
 * it creates the memfd without MFD_ALLOW_SEALING, which makes the memfd
 * unsealable forever.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <libliveupdate.h>

#ifndef F_ADD_SEALS
#define F_ADD_SEALS 1033
#endif
#ifndef F_GET_SEALS
#define F_GET_SEALS 1034
#endif
#ifndef F_SEAL_GROW
#define F_SEAL_GROW 0x0004
#endif
#ifndef MFD_ALLOW_SEALING
#define MFD_ALLOW_SEALING 0x0002U
#endif

/*
 * Prefer SYS_fcntl when the libc defines it (glibc, musl); fall back to
 * __NR_fcntl which is the only name nolibc provides.
 */
#ifdef SYS_fcntl
#define LUO_FCNTL_NR SYS_fcntl
#else
#define LUO_FCNTL_NR __NR_fcntl
#endif

#define STATE_SESSION_NAME "seal_after_preserve_state"
#define STATE_MEMFD_TOKEN  0x1000

#define TEST_SESSION_NAME  "seal_after_preserve_session"
#define TEST_MEMFD_DATA    "seal-after-preserve"
#define TEST_MEMFD_TOKEN   0x1001

/* Unsealed, non-empty memfd open for sealing. */
static int create_sealable_memfd(void)
{
	long page_size = getpagesize();
	void *map = MAP_FAILED;
	int mfd = -1, ret = -1;

	mfd = memfd_create("seal_test", MFD_ALLOW_SEALING);
	if (mfd < 0)
		return -errno;

	if (ftruncate(mfd, page_size)) {
		ret = -errno;
		close(mfd);
		return ret;
	}

	map = mmap(NULL, page_size, PROT_WRITE, MAP_SHARED, mfd, 0);
	if (map == MAP_FAILED) {
		ret = -errno;
		close(mfd);
		return ret;
	}
	snprintf(map, page_size, "%s", TEST_MEMFD_DATA);
	munmap(map, page_size);

	return mfd;
}

/* Stage 1: Executed before the kexec reboot. */
static void run_stage_1(int luo_fd)
{
	int session_fd, mfd, seals;

	ksft_print_msg("[STAGE 1] Creating state file for next stage (2)...\n");
	create_state_file(luo_fd, STATE_SESSION_NAME, STATE_MEMFD_TOKEN, 2);

	ksft_print_msg("[STAGE 1] Creating test session '%s'...\n",
		       TEST_SESSION_NAME);
	session_fd = luo_create_session(luo_fd, TEST_SESSION_NAME);
	if (session_fd < 0)
		fail_exit("luo_create_session");

	ksft_print_msg("[STAGE 1] Preserving unsealed test memfd...\n");
	mfd = create_sealable_memfd();
	if (mfd < 0)
		fail_exit("create unsealed sealable memfd");

	if (luo_session_preserve_fd(session_fd, mfd, TEST_MEMFD_TOKEN))
		fail_exit("preserve unsealed memfd");

	if (syscall(LUO_FCNTL_NR, mfd, F_ADD_SEALS, F_SEAL_GROW) < 0)
		fail_exit("F_ADD_SEALS(F_SEAL_GROW) after preserve");

	seals = syscall(LUO_FCNTL_NR, mfd, F_GET_SEALS, 0);
	if (seals < 0)
		fail_exit("F_GET_SEALS");
	if (!(seals & F_SEAL_GROW))
		fail_exit("F_SEAL_GROW missing (F_GET_SEALS=0x%x)", seals);

	ksft_print_msg("[STAGE 1] F_SEAL_GROW added after preserve (seals=0x%x).\n", seals);

	close(luo_fd);
	daemonize_and_wait();
}

/* Stage 2: Executed after the kexec reboot. */
static void run_stage_2(int luo_fd, int state_session_fd)
{
	int session_fd, mfd, seals, stage;

	ksft_print_msg("[STAGE 2] Starting post-kexec verification...\n");

	restore_and_read_stage(state_session_fd, STATE_MEMFD_TOKEN, &stage);
	if (stage != 2)
		fail_exit("Expected stage 2, but state file contains %d", stage);

	session_fd = luo_retrieve_session(luo_fd, TEST_SESSION_NAME);
	if (session_fd < 0)
		fail_exit("luo_retrieve_session");

	ksft_print_msg("[STAGE 2] Restoring and verifying test memfd (token=%d)...\n",
		       TEST_MEMFD_TOKEN);
	mfd = restore_and_verify_memfd(session_fd, TEST_MEMFD_TOKEN,
				       TEST_MEMFD_DATA);
	if (mfd < 0)
		fail_exit("restore_and_verify_memfd for test memfd");

	seals = syscall(LUO_FCNTL_NR, mfd, F_GET_SEALS, 0);
	if (seals < 0)
		fail_exit("F_GET_SEALS");
	if (!(seals & F_SEAL_GROW))
		fail_exit("F_SEAL_GROW silently lost across kexec (seals=0x%x, expected 0x%x)",
			  seals, F_SEAL_GROW);

	ksft_print_msg("[STAGE 2] F_SEAL_GROW survived the kexec (seals=0x%x).\n", seals);

	close(mfd);

	if (luo_session_finish(session_fd) < 0)
		fail_exit("luo_session_finish for test session");
	close(session_fd);

	ksft_print_msg("[STAGE 2] Finalizing state session...\n");
	if (luo_session_finish(state_session_fd) < 0)
		fail_exit("luo_session_finish for state session");
	close(state_session_fd);

	ksft_print_msg("\n--- SEAL-AFTER-PRESERVE KEXEC TEST PASSED ---\n");
}

int main(int argc, char *argv[])
{
	return luo_test(argc, argv, STATE_SESSION_NAME,
			run_stage_1, run_stage_2);
}
