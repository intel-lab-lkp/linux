// SPDX-License-Identifier: GPL-2.0
/*
 * Linux Security Module infrastructure tests
 * Tests for the lockdown securityfs interface
 */

#define _GNU_SOURCE
#include <linux/capability.h>
#include <linux/lsm.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include "kselftest_harness.h"
#include "common.h"

#define LOCKDOWN_PATH "/sys/kernel/security/lockdown"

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

static int has_cap_dac_override(void)
{
	struct __user_cap_header_struct hdr = {
		.version = _LINUX_CAPABILITY_VERSION_3,
	};
	struct __user_cap_data_struct data[2];

	if (syscall(SYS_capget, &hdr, data))
		return -1;

	return !!(data[0].effective & (1U << CAP_DAC_OVERRIDE));
}

static int get_active_level(const char *buf, char *level, size_t size)
{
	const char *start, *end;
	size_t len;

	start = strchr(buf, '[');
	if (!start)
		return -1;
	end = strchr(start, ']');
	if (!end)
		return -1;

	len = end - start - 1;
	if (len == 0 || len >= size)
		return -1;

	memcpy(level, start + 1, len);
	level[len] = '\0';
	return 0;
}

static int read_lockdown_status(char *buf, size_t size)
{
	if (!read_file(LOCKDOWN_PATH, buf, size))
		return 0;

	return errno == ENOENT ? 1 : -1;
}

FIXTURE(lockdown)
{
	char status[128];
	char level[32];
};

FIXTURE_SETUP(lockdown)
{
	int ret;

	ret = read_lockdown_status(self->status, sizeof(self->status));
	if (ret) {
		if (ret > 0)
			SKIP(return, "%s is not present", LOCKDOWN_PATH);
		TH_LOG("cannot read %s: %s", LOCKDOWN_PATH, strerror(errno));
		ASSERT_EQ(0, ret);
	}

	ASSERT_EQ(0, get_active_level(self->status, self->level,
				      sizeof(self->level)));
}

FIXTURE_TEARDOWN(lockdown)
{
}

/*
 * The format is documented in Documentation/ABI/testing/securityfs-lockdown:
 * every level in ascending order, the active one bracketed, separated by
 * single spaces, terminated by a newline.
 */
TEST_F(lockdown, read_format)
{
	const char *expected = NULL;

	if (!strcmp(self->level, "none")) {
		expected = "[none] integrity confidentiality\n";
	} else if (!strcmp(self->level, "integrity")) {
		expected = "none [integrity] confidentiality\n";
	} else if (!strcmp(self->level, "confidentiality")) {
		expected = "none integrity [confidentiality]\n";
	} else {
		TH_LOG("unknown active lockdown level: %s", self->level);
		ASSERT_TRUE(false);
	}

	ASSERT_STREQ(expected, self->status);
}

/*
 * The status file is created with mode 0644: anyone may read it, but
 * an unprivileged writer fails at open() time with EACCES.  A task
 * holding CAP_DAC_OVERRIDE can open it regardless of the mode, so the
 * capability, not the uid, decides what counts as unprivileged here.
 */
TEST_F(lockdown, unprivileged_open_eacces)
{
	int fd;

	if (geteuid() == 0)
		SKIP(return, "requires a non-root user");

	fd = open(LOCKDOWN_PATH, O_WRONLY);
	if (fd >= 0) {
		int cap;

		close(fd);
		cap = has_cap_dac_override();
		if (cap < 0)
			SKIP(return, "cannot determine capabilities: %s",
			     strerror(errno));
		if (cap)
			SKIP(return, "task holds CAP_DAC_OVERRIDE");
		TH_LOG("unprivileged open of %s unexpectedly succeeded",
		       LOCKDOWN_PATH);
		ASSERT_TRUE(false);
	}
	ASSERT_LT(fd, 0);
	if (errno == EROFS)
		SKIP(return, "%s is on a read-only filesystem", LOCKDOWN_PATH);

	ASSERT_EQ(EACCES, errno);
}

TEST_F(lockdown, invalid_write)
{
	char after[128];

	if (geteuid() != 0)
		SKIP(return, "requires root");
	if (status_writable())
		SKIP(return, "cannot open %s for writing: %s",
		     LOCKDOWN_PATH, strerror(errno));

	errno = 0;
	ASSERT_EQ(-1, write_status("invalid-level"));
	ASSERT_EQ(EINVAL, errno);

	ASSERT_EQ(0, read_file(LOCKDOWN_PATH, after, sizeof(after)));
	ASSERT_STREQ(self->status, after);
}

/*
 * This test raises the lockdown level and cannot undo it, so it runs
 * before the tests that expect an already locked down kernel.
 */
TEST_F(lockdown, upgrade)
{
	const char *next;
	char after[128], level[32];

	if (geteuid() != 0)
		SKIP(return, "requires root");
	if (status_writable())
		SKIP(return, "cannot open %s for writing: %s",
		     LOCKDOWN_PATH, strerror(errno));

	if (!strcmp(self->level, "none"))
		next = "integrity";
	else if (!strcmp(self->level, "integrity"))
		next = "confidentiality";
	else
		SKIP(return, "kernel is already at the highest level");

	errno = 0;
	ASSERT_EQ(0, write_status(next));

	ASSERT_EQ(0, read_file(LOCKDOWN_PATH, after, sizeof(after)));
	ASSERT_EQ(0, get_active_level(after, level, sizeof(level)));
	ASSERT_STREQ(next, level);
}

TEST_F(lockdown, same_level_rejected)
{
	char after[128];

	if (geteuid() != 0)
		SKIP(return, "requires root");
	if (status_writable())
		SKIP(return, "cannot open %s for writing: %s",
		     LOCKDOWN_PATH, strerror(errno));

	errno = 0;
	ASSERT_EQ(-1, write_status(self->level));
	ASSERT_EQ(EPERM, errno);

	ASSERT_EQ(0, read_file(LOCKDOWN_PATH, after, sizeof(after)));
	ASSERT_STREQ(self->status, after);
}

TEST_F(lockdown, no_downgrade)
{
	const char *lower;
	char after[128];

	if (geteuid() != 0)
		SKIP(return, "requires root");
	if (status_writable())
		SKIP(return, "cannot open %s for writing: %s",
		     LOCKDOWN_PATH, strerror(errno));

	if (!strcmp(self->level, "confidentiality"))
		lower = "integrity";
	else if (!strcmp(self->level, "integrity"))
		lower = "none";
	else
		SKIP(return, "kernel is not locked down, nothing to downgrade");

	errno = 0;
	ASSERT_EQ(-1, write_status(lower));
	ASSERT_EQ(EPERM, errno);

	ASSERT_EQ(0, read_file(LOCKDOWN_PATH, after, sizeof(after)));
	ASSERT_STREQ(self->status, after);
}

TEST_HARNESS_MAIN
