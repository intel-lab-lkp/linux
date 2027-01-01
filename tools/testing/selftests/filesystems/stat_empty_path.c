// SPDX-License-Identifier: GPL-2.0
/* Check flag validation on the AT_EMPTY_PATH fd fast paths. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "../kselftest_harness.h"

static void check_flags(struct __test_metadata *_metadata, const char *path)
{
	const int bad_flags = AT_EMPTY_PATH | AT_SYMLINK_FOLLOW;
	struct statx stx;
#ifdef SYS_newfstatat
	const int nr = SYS_newfstatat;
	struct stat st;
#elif defined(SYS_fstatat64)
	const int nr = SYS_fstatat64;
	struct stat64 st;
#endif
	int fd;

	/* AT_FDCWD would take the pathname lookup path. */
	fd = open(".", O_PATH | O_DIRECTORY);
	ASSERT_GE(fd, 0);

	ASSERT_EQ(0, syscall(SYS_statx, fd, path, AT_EMPTY_PATH, STATX_TYPE, &stx));
	EXPECT_EQ(-1, syscall(SYS_statx, fd, path, bad_flags, STATX_TYPE, &stx));
	EXPECT_EQ(EINVAL, errno);

#if defined(SYS_newfstatat) || defined(SYS_fstatat64)
	ASSERT_EQ(0, syscall(nr, fd, path, &st, AT_EMPTY_PATH));
	EXPECT_EQ(-1, syscall(nr, fd, path, &st, bad_flags));
	EXPECT_EQ(EINVAL, errno);
#endif
	close(fd);
}

TEST(empty_string)
{
	check_flags(_metadata, "");
}

TEST(null_path)
{
	check_flags(_metadata, NULL);
}

TEST_HARNESS_MAIN
