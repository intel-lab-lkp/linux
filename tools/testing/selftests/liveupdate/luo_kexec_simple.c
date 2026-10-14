// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE

/*
 * Copyright (c) 2025, Google LLC.
 * Pasha Tatashin <pasha.tatashin@soleen.com>
 *
 * A simple selftest to validate the end-to-end lifecycle of a LUO session
 * across a single kexec reboot.
 */

#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <linux/memfd.h>

#include "luo_test_utils.h"

#ifndef F_SEAL_SHRINK
#define F_SEAL_SHRINK 0x0002
#endif
#ifndef F_SEAL_GROW
#define F_SEAL_GROW 0x0004
#endif
#ifndef F_SEAL_WRITE
#define F_SEAL_WRITE 0x0008
#endif
#ifndef F_SEAL_FUTURE_WRITE
#define F_SEAL_FUTURE_WRITE 0x0010
#endif
#ifndef F_SEAL_EXEC
#define F_SEAL_EXEC 0x0020
#endif
#ifndef MFD_NOEXEC_SEAL
#define MFD_NOEXEC_SEAL 0x0008U
#endif

/*
 * F_SEAL_EXEC implies the write seals when the memfd has execute bits (the
 * W^X rule in memfd_add_seals()), so a memfd that was chmod()ed to 0700
 * before F_SEAL_EXEC was added ends up with exactly this seal set.
 */
#define F_WX_SEALS	(F_SEAL_EXEC | F_SEAL_SHRINK | F_SEAL_GROW | \
			 F_SEAL_WRITE | F_SEAL_FUTURE_WRITE)

#define TEST_SESSION_NAME "test-session"
#define TEST_MEMFD_TOKEN 0x1A
#define TEST_EXEC_MEMFD_TOKEN 0x1B
#define TEST_NX_MEMFD_TOKEN 0x1C
#define TEST_MEMFD_DATA "hello kexec world"

/* Constants for the state-tracking mechanism, specific to this test file. */
#define STATE_SESSION_NAME "kexec_simple_state"
#define STATE_MEMFD_TOKEN 999

static void create_and_preserve_exec_memfd(int session_fd)
{
	struct liveupdate_session_preserve_fd arg = {
		.size = sizeof(arg),
		.token = TEST_EXEC_MEMFD_TOKEN,
	};
	int mfd, seals;

	mfd = memfd_create("exec-mode-test", MFD_ALLOW_SEALING | MFD_EXEC);
	if (mfd < 0) {
		/* vm.memfd_noexec=2 refuses the MFD_EXEC opt-out. */
		if (errno == EACCES)
			ksft_exit_skip("vm.memfd_noexec forbids MFD_EXEC\n");
		fail_exit("memfd_create for execute-mode test");
	}

	if (fchmod(mfd, 0700) < 0)
		fail_exit("fchmod for execute-mode test");
	if (fcntl(mfd, F_ADD_SEALS, F_SEAL_EXEC) < 0)
		fail_exit("F_ADD_SEALS for execute-mode test");

	/* The execute bits pull in the write seals: record the whole set. */
	seals = fcntl(mfd, F_GET_SEALS);
	if (seals < 0)
		fail_exit("F_GET_SEALS for execute-mode test");
	if (seals != F_WX_SEALS)
		ksft_exit_fail_msg("execute-mode seals 0x%x != 0x%x\n", seals,
				   F_WX_SEALS);
	ksft_print_msg("[STAGE 1] exec-mode memfd: execute mask 0100, seals 0x%x\n",
		       seals);

	arg.fd = mfd;
	if (ioctl(session_fd, LIVEUPDATE_SESSION_PRESERVE_FD, &arg) < 0)
		fail_exit("preserve execute-mode memfd");

	close(mfd);
}

static void restore_and_verify_exec_memfd(int session_fd)
{
	struct liveupdate_session_retrieve_fd arg = {
		.size = sizeof(arg),
		.token = TEST_EXEC_MEMFD_TOKEN,
	};
	struct stat st;
	int mfd, seals;

	if (ioctl(session_fd, LIVEUPDATE_SESSION_RETRIEVE_FD, &arg) < 0)
		fail_exit("retrieve execute-mode memfd");
	mfd = arg.fd;

	if (fstat(mfd, &st) < 0)
		fail_exit("fstat execute-mode memfd");
	if ((st.st_mode & 0111) != 0100)
		ksft_exit_fail_msg("execute mask changed across kexec: 0%o != 0100\n",
				   st.st_mode & 0111);

	seals = fcntl(mfd, F_GET_SEALS);
	if (seals < 0)
		fail_exit("F_GET_SEALS for execute-mode test");
	if (seals != F_WX_SEALS)
		ksft_exit_fail_msg("seals changed across kexec: 0x%x != 0x%x\n",
				   seals, F_WX_SEALS);

	ksft_print_msg("[STAGE 2] exec-mode memfd: execute mask 0%o, seals 0x%x\n",
		       st.st_mode & 0111, seals);

	close(mfd);
}

/*
 * The originally reported case: a memfd without execute bits and with
 * F_SEAL_EXEC (what memfd_create(MFD_NOEXEC_SEAL) and vm.memfd_noexec=2
 * produce) has to come back without execute bits, with the same seal set, and
 * still writable by its owner -- F_SEAL_EXEC must not drag in the write seals
 * for a memfd that has no execute bits.
 */
static void create_and_preserve_nx_memfd(int session_fd)
{
	struct liveupdate_session_preserve_fd arg = {
		.size = sizeof(arg),
		.token = TEST_NX_MEMFD_TOKEN,
	};
	struct stat st;
	int mfd, seals;

	mfd = memfd_create("nx-mode-test", MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
	if (mfd < 0)
		fail_exit("memfd_create for NX-mode test");

	if (fstat(mfd, &st) < 0)
		fail_exit("fstat for NX-mode test");
	if (st.st_mode & 0111)
		ksft_exit_fail_msg("NX-mode memfd has execute bits (0%o)\n",
				   st.st_mode);

	seals = fcntl(mfd, F_GET_SEALS);
	if (seals < 0)
		fail_exit("F_GET_SEALS for NX-mode test");
	if (seals != F_SEAL_EXEC)
		ksft_exit_fail_msg("NX-mode seals 0x%x != 0x%x\n", seals,
				   F_SEAL_EXEC);

	if (pwrite(mfd, TEST_MEMFD_DATA, sizeof(TEST_MEMFD_DATA) - 1, 0) !=
	    sizeof(TEST_MEMFD_DATA) - 1)
		fail_exit("NX-mode memfd is not writable");

	ksft_print_msg("[STAGE 1] NX-mode memfd: execute mask 0000, seals 0x%x\n",
		       seals);

	arg.fd = mfd;
	if (ioctl(session_fd, LIVEUPDATE_SESSION_PRESERVE_FD, &arg) < 0)
		fail_exit("preserve NX-mode memfd");

	close(mfd);
}

static void restore_and_verify_nx_memfd(int session_fd)
{
	struct liveupdate_session_retrieve_fd arg = {
		.size = sizeof(arg),
		.token = TEST_NX_MEMFD_TOKEN,
	};
	char buf[sizeof(TEST_MEMFD_DATA)] = {0};
	struct stat st;
	int mfd, seals;

	if (ioctl(session_fd, LIVEUPDATE_SESSION_RETRIEVE_FD, &arg) < 0)
		fail_exit("retrieve NX-mode memfd");
	mfd = arg.fd;

	if (fstat(mfd, &st) < 0)
		fail_exit("fstat NX-mode memfd");
	if (st.st_mode & 0111)
		ksft_exit_fail_msg("NX memfd came back executable: execute mask 0%o\n",
				   st.st_mode & 0111);

	seals = fcntl(mfd, F_GET_SEALS);
	if (seals < 0)
		fail_exit("F_GET_SEALS for NX-mode test");
	if (seals != F_SEAL_EXEC)
		ksft_exit_fail_msg("NX memfd seals 0x%x != 0x%x\n", seals,
				   F_SEAL_EXEC);

	if (pread(mfd, buf, sizeof(buf) - 1, 0) != sizeof(buf) - 1)
		fail_exit("pread NX-mode memfd");
	if (strcmp(buf, TEST_MEMFD_DATA))
		ksft_exit_fail_msg("NX memfd data changed: %s\n", buf);

	if (pwrite(mfd, "x", 1, 0) != 1)
		ksft_exit_fail_msg("NX memfd is not writable by its owner\n");

	ksft_print_msg("[STAGE 2] NX-mode memfd: execute mask 0000, seals 0x%x, writable\n",
		       seals);

	close(mfd);
}

/* Stage 1: Executed before the kexec reboot. */
static void run_stage_1(int luo_fd)
{
	int session_fd;

	ksft_print_msg("[STAGE 1] Starting pre-kexec setup...\n");

	ksft_print_msg("[STAGE 1] Creating state file for next stage (2)...\n");
	create_state_file(luo_fd, STATE_SESSION_NAME, STATE_MEMFD_TOKEN, 2);

	ksft_print_msg("[STAGE 1] Creating session '%s' and preserving memfd...\n",
		       TEST_SESSION_NAME);
	session_fd = luo_create_session(luo_fd, TEST_SESSION_NAME);
	if (session_fd < 0)
		fail_exit("luo_create_session for '%s'", TEST_SESSION_NAME);

	if (create_and_preserve_memfd(session_fd, TEST_MEMFD_TOKEN,
				      TEST_MEMFD_DATA) < 0) {
		fail_exit("create_and_preserve_memfd for token %#x",
			  TEST_MEMFD_TOKEN);
	}

	ksft_print_msg("[STAGE 1] Preserving mode 0700 + F_SEAL_EXEC memfd...\n");
	create_and_preserve_exec_memfd(session_fd);

	ksft_print_msg("[STAGE 1] Preserving NX (no execute bits) + F_SEAL_EXEC memfd...\n");
	create_and_preserve_nx_memfd(session_fd);

	close(luo_fd);
	daemonize_and_wait();
}

/* Stage 2: Executed after the kexec reboot. */
static void run_stage_2(int luo_fd, int state_session_fd)
{
	int session_fd, mfd, stage;

	ksft_print_msg("[STAGE 2] Starting post-kexec verification...\n");

	restore_and_read_stage(state_session_fd, STATE_MEMFD_TOKEN, &stage);
	if (stage != 2)
		fail_exit("Expected stage 2, but state file contains %d", stage);

	ksft_print_msg("[STAGE 2] Retrieving session '%s'...\n", TEST_SESSION_NAME);
	session_fd = luo_retrieve_session(luo_fd, TEST_SESSION_NAME);
	if (session_fd < 0)
		fail_exit("luo_retrieve_session for '%s'", TEST_SESSION_NAME);

	ksft_print_msg("[STAGE 2] Restoring and verifying memfd (token %#x)...\n",
		       TEST_MEMFD_TOKEN);
	mfd = restore_and_verify_memfd(session_fd, TEST_MEMFD_TOKEN,
				       TEST_MEMFD_DATA);
	if (mfd < 0)
		fail_exit("restore_and_verify_memfd for token %#x", TEST_MEMFD_TOKEN);
	close(mfd);

	ksft_print_msg("[STAGE 2] Verifying exact execute-mode round trip...\n");
	restore_and_verify_exec_memfd(session_fd);

	ksft_print_msg("[STAGE 2] Verifying NX round trip...\n");
	restore_and_verify_nx_memfd(session_fd);

	ksft_print_msg("[STAGE 2] Test data verified successfully.\n");
	ksft_print_msg("[STAGE 2] Finalizing test session...\n");
	if (luo_session_finish(session_fd) < 0)
		fail_exit("luo_session_finish for test session");
	close(session_fd);

	ksft_print_msg("[STAGE 2] Finalizing state session...\n");
	if (luo_session_finish(state_session_fd) < 0)
		fail_exit("luo_session_finish for state session");
	close(state_session_fd);

	ksft_print_msg("\n--- SIMPLE KEXEC TEST PASSED ---\n");
}

int main(int argc, char *argv[])
{
	return luo_test(argc, argv, STATE_SESSION_NAME,
			run_stage_1, run_stage_2);
}
