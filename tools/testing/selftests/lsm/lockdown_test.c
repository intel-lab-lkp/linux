// SPDX-License-Identifier: GPL-2.0
/*
 * Linux Security Module infrastructure tests
 * Tests for the lockdown securityfs interface
 */

#define _GNU_SOURCE
#include <linux/lsm.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include "kselftest_harness.h"
#include "common.h"

#define LOCKDOWN_PATH "/sys/kernel/security/lockdown"

enum lockdown_level {
	LOCKDOWN_NONE,
	LOCKDOWN_INTEGRITY,
	LOCKDOWN_CONFIDENTIALITY,
};

/* The level labels, in ascending order, as written to the status file. */
static const char *const lockdown_level_names[] = {
	[LOCKDOWN_NONE] = "none",
	[LOCKDOWN_INTEGRITY] = "integrity",
	[LOCKDOWN_CONFIDENTIALITY] = "confidentiality",
};

/*
 * The exact status string for each active level, as documented in
 * Documentation/ABI/testing/securityfs-lockdown.
 */
static const char *const lockdown_active_states[] = {
	[LOCKDOWN_NONE] = "[none] integrity confidentiality\n",
	[LOCKDOWN_INTEGRITY] = "none [integrity] confidentiality\n",
	[LOCKDOWN_CONFIDENTIALITY] = "none integrity [confidentiality]\n",
};

static int write_status(const char *value)
{
	ssize_t len;
	int fd, err;

	fd = open(LOCKDOWN_PATH, O_WRONLY);
	if (fd < 0)
		return -1;

	len = write(fd, value, strlen(value));
	err = errno;
	close(fd);
	if (len < 0) {
		errno = err;
		return -1;
	}

	return 0;
}

static int status_writable(void)
{
	int fd;

	fd = open(LOCKDOWN_PATH, O_WRONLY);
	if (fd < 0)
		return -1;

	close(fd);
	return 0;
}

static int get_active_level(const char *status)
{
	int level;

	for (level = LOCKDOWN_NONE; level <= LOCKDOWN_CONFIDENTIALITY; level++) {
		if (!strcmp(status, lockdown_active_states[level]))
			return level;
	}

	return -1;
}

static int read_lockdown_status(char *buf, size_t size)
{
	errno = 0;
	if (!read_file(LOCKDOWN_PATH, buf, size))
		return 0;

	return errno == ENOENT ? 1 : -1;
}

FIXTURE(lockdown)
{
	char status[128];
	int level;
};

FIXTURE_SETUP(lockdown)
{
	int ret;

	ret = read_lockdown_status(self->status, sizeof(self->status));
	if (ret) {
		if (ret > 0)
			SKIP(return, "%s is not present", LOCKDOWN_PATH);
		if (errno)
			SKIP(return, "cannot read %s: %s", LOCKDOWN_PATH, strerror(errno));
		SKIP(return, "cannot read %s", LOCKDOWN_PATH);
	}

	/*
	 * This also checks the exact status format: get_active_level()
	 * only recognizes the strings documented in the ABI file.
	 */
	self->level = get_active_level(self->status);
	if (self->level < 0) {
		TH_LOG("unexpected %s content: %s", LOCKDOWN_PATH, self->status);
		ASSERT_GE(self->level, 0);
	}

	if (geteuid() != 0)
		SKIP(return, "requires root");
	if (status_writable())
		SKIP(return, "cannot open %s for writing: %s",
		     LOCKDOWN_PATH, strerror(errno));
}

FIXTURE_TEARDOWN(lockdown)
{
}

TEST_F(lockdown, invalid_write)
{
	char after[128];

	errno = 0;
	ASSERT_EQ(-1, write_status("invalid-level"));
	ASSERT_EQ(EINVAL, errno);

	ASSERT_EQ(0, read_file(LOCKDOWN_PATH, after, sizeof(after)));
	ASSERT_STREQ(self->status, after);
}

/*
 * This test raises the lockdown level and cannot undo it, so it only
 * runs when LOCKDOWN_TEST_UPGRADE=1 is set, and it runs before the
 * tests that expect an already locked down kernel.
 */
TEST_F(lockdown, upgrade)
{
	const char *upgrade;
	int next;
	char after[128];

	upgrade = getenv("LOCKDOWN_TEST_UPGRADE");
	if (!upgrade || strcmp(upgrade, "1"))
		SKIP(return, "set LOCKDOWN_TEST_UPGRADE=1 to run the destructive test");
	if (self->level == LOCKDOWN_CONFIDENTIALITY)
		SKIP(return, "lockdown is already at the highest level");

	next = self->level + 1;
	errno = 0;
	ASSERT_EQ(0, write_status(lockdown_level_names[next]));

	ASSERT_EQ(0, read_file(LOCKDOWN_PATH, after, sizeof(after)));
	ASSERT_EQ(next, get_active_level(after));
}

TEST_F(lockdown, same_level_rejected)
{
	char after[128];

	errno = 0;
	ASSERT_EQ(-1, write_status(lockdown_level_names[self->level]));
	ASSERT_EQ(EPERM, errno);

	ASSERT_EQ(0, read_file(LOCKDOWN_PATH, after, sizeof(after)));
	ASSERT_STREQ(self->status, after);
}

TEST_F(lockdown, no_downgrade)
{
	char after[128];

	if (self->level == LOCKDOWN_NONE)
		SKIP(return, "lockdown is not locked down, nothing to downgrade");

	errno = 0;
	ASSERT_EQ(-1, write_status(lockdown_level_names[self->level - 1]));
	ASSERT_EQ(EPERM, errno);

	ASSERT_EQ(0, read_file(LOCKDOWN_PATH, after, sizeof(after)));
	ASSERT_STREQ(self->status, after);
}

TEST_HARNESS_MAIN
