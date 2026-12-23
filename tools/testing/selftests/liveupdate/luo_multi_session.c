// SPDX-License-Identifier: GPL-2.0-only

/*
 * Copyright (c) 2025, Google LLC.
 * Pasha Tatashin <pasha.tatashin@soleen.com>
 *
 * A selftest to validate the end-to-end lifecycle of multiple LUO sessions
 * across a kexec reboot, including empty sessions and sessions with multiple
 * files.
 */

#include <errno.h>
#include <stdbool.h>
#include <sys/mman.h>
#include <unistd.h>

#include <libliveupdate.h>

#define SESSION_EMPTY_1 "multi-test-empty-1"
#define SESSION_EMPTY_2 "multi-test-empty-2"
#define SESSION_FILES_1 "multi-test-files-1"
#define SESSION_FILES_2 "multi-test-files-2"
#define SESSION_FROZEN_COMMIT "multi-test-frozen-commit"
#define SESSION_CLOSED "multi-test-closed"

#define MFD1_TOKEN 0x1001
#define MFD2_TOKEN 0x2002
#define MFD3_TOKEN 0x3003
#define MFD_CLOSED_TOKEN 0x4004
#define MFD_FROZEN_COMMIT_TOKEN 0x5005
#define MFD_CHECK_TOKEN 0x6006
#define MFD_EXTRA_TOKEN 0x7007

#define MFD_FREEZE_POS 111
#define MFD_COMMIT_POS 222

#define MFD1_DATA "Data for session files 1"
#define MFD2_DATA "First file for session files 2"
#define MFD3_DATA "Second file for session files 2"
#define MFD_CLOSED_DATA "Closed session data"
#define MFD_FROZEN_COMMIT_DATA "Two-step frozen then committed data"

#define STATE_SESSION_NAME "kexec_multi_state"
#define STATE_MEMFD_TOKEN 998

static void expect_error(int ret, int expected, const char *op, const char *name)
{
	if (ret != expected)
		ksft_exit_fail_msg("%s '%s': expected %d, got %d\n",
				   op, name, expected, ret);
}

/* COMMIT retains the session until reboot, so only test it in the VM. */
static void commit_and_check(int luo_fd, int session_fd, const char *name,
			     bool freeze_first)
{
	int mfd, extra_fd, check_fd;

	/* Keep this memfd open to check ownership after closing the session. */
	mfd = memfd_create("commit-check", 0);
	if (mfd < 0 || luo_session_preserve_fd(session_fd, mfd, MFD_CHECK_TOKEN))
		fail_exit("Failed to preserve check memfd for '%s'", name);

	if (freeze_first) {
		if (lseek(mfd, MFD_FREEZE_POS, SEEK_SET) != MFD_FREEZE_POS)
			fail_exit("Set position before freezing '%s'", name);
		if (luo_session_freeze(session_fd, 0))
			fail_exit("Failed to freeze '%s'", name);
		expect_error(luo_session_freeze(session_fd, 0), -EBUSY,
			     "repeat freeze on", name);

		/* COMMIT must not take a second snapshot. */
		if (lseek(mfd, MFD_COMMIT_POS, SEEK_SET) != MFD_COMMIT_POS)
			fail_exit("Change position after freezing '%s'", name);
	}

	if (luo_session_freeze(session_fd, LIVEUPDATE_SESSION_FREEZE_COMMIT))
		fail_exit("Failed to commit '%s'", name);
	expect_error(luo_session_freeze(session_fd, 0), -EBUSY,
		     "freeze committed session", name);
	expect_error(luo_session_freeze(session_fd, LIVEUPDATE_SESSION_FREEZE_COMMIT),
		     -EBUSY, "repeat commit on", name);

	extra_fd = memfd_create("extra", 0);
	if (extra_fd < 0)
		fail_exit("Failed to create extra memfd for '%s'", name);
	expect_error(luo_session_preserve_fd(session_fd, extra_fd, MFD_EXTRA_TOKEN),
		     -EBUSY, "add file to committed session", name);
	close(extra_fd);
	if (close(session_fd))
		fail_exit("Failed to close committed session '%s'", name);

	expect_error(luo_create_session(luo_fd, name), -EEXIST,
		     "reuse session name", name);
	check_fd = luo_create_session(luo_fd, "commit-check");
	if (check_fd < 0)
		fail_exit("Failed to create check session for '%s'", name);
	expect_error(luo_session_preserve_fd(check_fd, mfd, MFD_CHECK_TOKEN),
		     -EBUSY, "reuse memfd from committed session", name);
	close(check_fd);
	close(mfd);
}

/* Stage 1: Executed before the kexec reboot. */
static void run_stage_1(int luo_fd)
{
	int s_empty1_fd, s_empty2_fd, s_files1_fd, s_files2_fd;
	int s_frozen_commit_fd, s_closed_fd;

	ksft_print_msg("[STAGE 1] Starting pre-kexec setup for multi-session test...\n");

	ksft_print_msg("[STAGE 1] Creating state file for next stage (2)...\n");
	create_state_file(luo_fd, STATE_SESSION_NAME, STATE_MEMFD_TOKEN, 2);

	ksft_print_msg("[STAGE 1] Creating empty sessions '%s' and '%s'...\n",
		       SESSION_EMPTY_1, SESSION_EMPTY_2);
	s_empty1_fd = luo_create_session(luo_fd, SESSION_EMPTY_1);
	if (s_empty1_fd < 0)
		fail_exit("luo_create_session for '%s'", SESSION_EMPTY_1);

	s_empty2_fd = luo_create_session(luo_fd, SESSION_EMPTY_2);
	if (s_empty2_fd < 0)
		fail_exit("luo_create_session for '%s'", SESSION_EMPTY_2);

	ksft_print_msg("[STAGE 1] Creating session '%s' with one memfd...\n",
		       SESSION_FILES_1);

	s_files1_fd = luo_create_session(luo_fd, SESSION_FILES_1);
	if (s_files1_fd < 0)
		fail_exit("luo_create_session for '%s'", SESSION_FILES_1);
	if (create_and_preserve_memfd(s_files1_fd, MFD1_TOKEN, MFD1_DATA) < 0) {
		fail_exit("create_and_preserve_memfd for token %#x",
			  MFD1_TOKEN);
	}
	if (luo_session_freeze(s_files1_fd, 0) < 0)
		fail_exit("luo_session_freeze for '%s'", SESSION_FILES_1);

	ksft_print_msg("[STAGE 1] Creating session '%s' for single-step commit...\n",
		       SESSION_FILES_2);

	s_files2_fd = luo_create_session(luo_fd, SESSION_FILES_2);
	if (s_files2_fd < 0)
		fail_exit("luo_create_session for '%s'", SESSION_FILES_2);
	if (create_and_preserve_memfd(s_files2_fd, MFD2_TOKEN, MFD2_DATA) < 0) {
		fail_exit("create_and_preserve_memfd for token %#x",
			  MFD2_TOKEN);
	}
	if (create_and_preserve_memfd(s_files2_fd, MFD3_TOKEN, MFD3_DATA) < 0) {
		fail_exit("create_and_preserve_memfd for token %#x",
			  MFD3_TOKEN);
	}
	commit_and_check(luo_fd, s_files2_fd, SESSION_FILES_2, false);

	ksft_print_msg("[STAGE 1] Creating session '%s' for two-step freeze and commit...\n",
		       SESSION_FROZEN_COMMIT);
	s_frozen_commit_fd = luo_create_session(luo_fd, SESSION_FROZEN_COMMIT);
	if (s_frozen_commit_fd < 0)
		fail_exit("luo_create_session for '%s'", SESSION_FROZEN_COMMIT);
	if (create_and_preserve_memfd(s_frozen_commit_fd,
				      MFD_FROZEN_COMMIT_TOKEN,
				      MFD_FROZEN_COMMIT_DATA) < 0) {
		fail_exit("create_and_preserve_memfd for token %#x",
			  MFD_FROZEN_COMMIT_TOKEN);
	}
	commit_and_check(luo_fd, s_frozen_commit_fd, SESSION_FROZEN_COMMIT, true);

	ksft_print_msg("[STAGE 1] Creating frozen uncommitted session '%s' and closing FD...\n",
		       SESSION_CLOSED);
	s_closed_fd = luo_create_session(luo_fd, SESSION_CLOSED);
	if (s_closed_fd < 0)
		fail_exit("luo_create_session for '%s'", SESSION_CLOSED);
	if (create_and_preserve_memfd(s_closed_fd, MFD_CLOSED_TOKEN,
				      MFD_CLOSED_DATA) < 0) {
		fail_exit("create_and_preserve_memfd for token %#x",
			  MFD_CLOSED_TOKEN);
	}
	if (luo_session_freeze(s_closed_fd, 0) < 0)
		fail_exit("luo_session_freeze for '%s'", SESSION_CLOSED);
	close(s_closed_fd);

	close(luo_fd);
	daemonize_and_wait();
}

/* Stage 2: Executed after the kexec reboot. */
static void run_stage_2(int luo_fd, int state_session_fd)
{
	int s_empty1_fd, s_empty2_fd, s_files1_fd, s_files2_fd;
	int s_frozen_commit_fd;
	int mfd1, mfd2, mfd3, mfd_fc, stage;
	off_t pos;

	ksft_print_msg("[STAGE 2] Starting post-kexec verification...\n");

	restore_and_read_stage(state_session_fd, STATE_MEMFD_TOKEN, &stage);
	if (stage != 2) {
		fail_exit("Expected stage 2, but state file contains %d",
			  stage);
	}

	ksft_print_msg("[STAGE 2] Verifying closed uncommitted session '%s' was not preserved...\n",
		       SESSION_CLOSED);
	expect_error(luo_retrieve_session(luo_fd, SESSION_CLOSED), -ENOENT,
		     "retrieve closed uncommitted session", SESSION_CLOSED);

	ksft_print_msg("[STAGE 2] Retrieving all sessions...\n");
	s_empty1_fd = luo_retrieve_session(luo_fd, SESSION_EMPTY_1);
	if (s_empty1_fd < 0)
		fail_exit("luo_retrieve_session for '%s'", SESSION_EMPTY_1);

	s_empty2_fd = luo_retrieve_session(luo_fd, SESSION_EMPTY_2);
	if (s_empty2_fd < 0)
		fail_exit("luo_retrieve_session for '%s'", SESSION_EMPTY_2);

	s_files1_fd = luo_retrieve_session(luo_fd, SESSION_FILES_1);
	if (s_files1_fd < 0)
		fail_exit("luo_retrieve_session for '%s'", SESSION_FILES_1);

	s_files2_fd = luo_retrieve_session(luo_fd, SESSION_FILES_2);
	if (s_files2_fd < 0)
		fail_exit("luo_retrieve_session for '%s'", SESSION_FILES_2);

	s_frozen_commit_fd = luo_retrieve_session(luo_fd,
						  SESSION_FROZEN_COMMIT);
	if (s_frozen_commit_fd < 0)
		fail_exit("luo_retrieve_session for '%s'",
			  SESSION_FROZEN_COMMIT);

	expect_error(luo_session_freeze(s_files2_fd, 0), -EINVAL,
		     "freeze incoming session", SESSION_FILES_2);

	ksft_print_msg("[STAGE 2] Verifying contents of session '%s'...\n",
		       SESSION_FILES_1);
	mfd1 = restore_and_verify_memfd(s_files1_fd, MFD1_TOKEN, MFD1_DATA);
	if (mfd1 < 0)
		fail_exit("restore_and_verify_memfd for token %#x", MFD1_TOKEN);
	close(mfd1);

	ksft_print_msg("[STAGE 2] Verifying contents of session '%s'...\n",
		       SESSION_FILES_2);

	mfd2 = restore_and_verify_memfd(s_files2_fd, MFD2_TOKEN, MFD2_DATA);
	if (mfd2 < 0)
		fail_exit("restore_and_verify_memfd for token %#x", MFD2_TOKEN);
	close(mfd2);

	mfd3 = restore_and_verify_memfd(s_files2_fd, MFD3_TOKEN, MFD3_DATA);
	if (mfd3 < 0)
		fail_exit("restore_and_verify_memfd for token %#x", MFD3_TOKEN);
	close(mfd3);

	ksft_print_msg("[STAGE 2] Verifying contents of session '%s'...\n",
		       SESSION_FROZEN_COMMIT);
	mfd_fc = restore_and_verify_memfd(s_frozen_commit_fd,
					  MFD_FROZEN_COMMIT_TOKEN,
					  MFD_FROZEN_COMMIT_DATA);
	if (mfd_fc < 0)
		fail_exit("restore_and_verify_memfd for token %#x",
			  MFD_FROZEN_COMMIT_TOKEN);
	close(mfd_fc);

	mfd_fc = luo_session_retrieve_fd(s_frozen_commit_fd, MFD_CHECK_TOKEN);
	if (mfd_fc < 0)
		fail_exit("Retrieve check memfd for '%s'", SESSION_FROZEN_COMMIT);
	pos = lseek(mfd_fc, 0, SEEK_CUR);
	if (pos < 0)
		fail_exit("Read restored position");
	if (pos != MFD_FREEZE_POS)
		ksft_exit_fail_msg("Expected freeze position %d, got %lld\n",
				   MFD_FREEZE_POS, (long long)pos);
	close(mfd_fc);

	ksft_print_msg("[STAGE 2] Test data verified successfully.\n");

	ksft_print_msg("[STAGE 2] Finalizing all test sessions...\n");
	if (luo_session_finish(s_empty1_fd) < 0)
		fail_exit("luo_session_finish for '%s'", SESSION_EMPTY_1);
	close(s_empty1_fd);

	if (luo_session_finish(s_empty2_fd) < 0)
		fail_exit("luo_session_finish for '%s'", SESSION_EMPTY_2);
	close(s_empty2_fd);

	if (luo_session_finish(s_files1_fd) < 0)
		fail_exit("luo_session_finish for '%s'", SESSION_FILES_1);
	close(s_files1_fd);

	if (luo_session_finish(s_files2_fd) < 0)
		fail_exit("luo_session_finish for '%s'", SESSION_FILES_2);
	close(s_files2_fd);

	if (luo_session_finish(s_frozen_commit_fd) < 0)
		fail_exit("luo_session_finish for '%s'", SESSION_FROZEN_COMMIT);
	close(s_frozen_commit_fd);

	ksft_print_msg("[STAGE 2] Finalizing state session...\n");
	if (luo_session_finish(state_session_fd) < 0)
		fail_exit("luo_session_finish for state session");
	close(state_session_fd);

	ksft_print_msg("\n--- MULTI-SESSION KEXEC TEST PASSED ---\n");
}

int main(int argc, char *argv[])
{
	return luo_test(argc, argv, STATE_SESSION_NAME,
			run_stage_1, run_stage_2);
}
