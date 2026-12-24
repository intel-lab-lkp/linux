// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <sched.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include "kselftest_harness.h"

TEST(overlay_noappend)
{
	struct iovec iov = { .iov_base = "abc", .iov_len = 3 };
	char buf[5] = {};
	int fd, ret;

	ret = unshare(CLONE_NEWNS);
	if (ret && (errno == EPERM || errno == EINVAL))
		SKIP(return, "Cannot create a mount namespace");
	ASSERT_EQ(0, ret);
	ASSERT_EQ(0, mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL));
	ret = mount("tmpfs", "/tmp", "tmpfs", 0, NULL);
	if (ret && errno == ENODEV)
		SKIP(return, "tmpfs is not available");
	ASSERT_EQ(0, ret);
	ASSERT_EQ(0, chdir("/tmp"));
	ASSERT_EQ(0, mkdir("lower", 0755));
	ASSERT_EQ(0, mkdir("upper", 0755));
	ASSERT_EQ(0, mkdir("work", 0755));
	ASSERT_EQ(0, mkdir("merged", 0755));

	/* Probe flag support on tmpfs, not on the overlay under test. */
	fd = open("upper/file", O_CREAT | O_WRONLY, 0600);
	ASSERT_GE(fd, 0);
	ret = pwritev2(fd, &iov, 1, 0, RWF_NOAPPEND);
	if (ret < 0 && (errno == EOPNOTSUPP || errno == ENOSYS))
		SKIP(return, "RWF_NOAPPEND is not supported");
	ASSERT_EQ(3, ret);
	ASSERT_EQ(0, close(fd));

	ret = mount("overlay", "merged", "overlay", 0,
		    "lowerdir=lower,upperdir=upper,workdir=work");
	if (ret && errno == ENODEV)
		SKIP(return, "overlayfs is not available");
	ASSERT_EQ(0, ret);

	fd = open("merged/file", O_RDWR | O_APPEND);
	ASSERT_GE(fd, 0);

	/* Only the first positional write should override O_APPEND. */
	iov.iov_base = "X";
	iov.iov_len = 1;
	ASSERT_EQ(1, pwritev2(fd, &iov, 1, 1, RWF_NOAPPEND));
	ASSERT_EQ(3, pread(fd, buf, sizeof(buf), 0));
	ASSERT_STREQ("aXc", buf);

	iov.iov_base = "Y";
	ASSERT_EQ(1, pwritev2(fd, &iov, 1, 0, 0));
	ASSERT_EQ(4, pread(fd, buf, sizeof(buf), 0));
	EXPECT_STREQ("aXcY", buf);
	close(fd);
}

TEST_HARNESS_MAIN
