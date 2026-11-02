// SPDX-License-Identifier: GPL-2.0
/* Landlock tests - POSIX message queue filesystem access */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/landlock.h>
#include <mqueue.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

#include "common.h"

static void set_mq_name(char *const name, const size_t size)
{
	snprintf(name, size, "/selftests-landlock-mq-tid%d", sys_gettid());
}

/* Denied creation must not leave a queue behind. */
TEST(posix_mqueue_make_reg)
{
	const struct landlock_ruleset_attr ruleset_attr = {
		.handled_access_fs = LANDLOCK_ACCESS_FS_MAKE_REG,
	};
	char name[64];
	int fd;

	drop_caps(_metadata);
	ASSERT_LT(0, snprintf(name, sizeof(name), "landlock-%d", getpid()));

	/* Check that POSIX message queues are supported by the running kernel. */
	fd = syscall(__NR_mq_open, name, O_CREAT | O_EXCL | O_RDONLY, 0600,
		     NULL);
	if (fd < 0 && errno == ENOSYS)
		SKIP(return, "POSIX message queues are not supported");
	ASSERT_LE(0, fd);
	ASSERT_EQ(0, close(fd));
	ASSERT_EQ(0, syscall(__NR_mq_unlink, name));

	drop_access_rights(_metadata, &ruleset_attr);

	EXPECT_EQ(-1, syscall(__NR_mq_open, name, O_CREAT | O_EXCL | O_RDONLY,
			      0600, NULL));
	EXPECT_EQ(EACCES, errno);

	/* A denied mq_open() must not leave the message queue behind. */
	EXPECT_EQ(-1, syscall(__NR_mq_unlink, name));
	EXPECT_EQ(ENOENT, errno);
}

/*
 * A process restricted by LANDLOCK_ACCESS_FS_MAKE_REG must still be able to
 * create a POSIX message queue when this access right is explicitly allowed
 * on the mqueue filesystem mounted at /dev/mqueue.
 */
TEST(posix_mqueue_make_reg_allowed)
{
	const struct landlock_ruleset_attr ruleset_attr = {
		.handled_access_fs = LANDLOCK_ACCESS_FS_MAKE_REG,
	};
	struct landlock_path_beneath_attr path_beneath = {
		.allowed_access = LANDLOCK_ACCESS_FS_MAKE_REG,
	};
	char mq_name[NAME_MAX], mq_path[PATH_MAX];
	int ruleset_fd;
	int check_fd;
	mqd_t mq;

	drop_caps(_metadata);
	set_mq_name(mq_name, sizeof(mq_name));
	ASSERT_LT(0,
		  snprintf(mq_path, sizeof(mq_path), "/dev/mqueue%s", mq_name));
	mq_unlink(mq_name);

	/* Makes sure the current IPC namespace is visible through this path. */
	mq = mq_open(mq_name, O_CREAT | O_EXCL | O_RDONLY, 0600, NULL);
	if (mq < 0 && errno == ENOSYS)
		SKIP(return, "POSIX message queues are not supported");
	ASSERT_LE(0, mq);
	check_fd = open(mq_path, O_PATH | O_CLOEXEC);
	if (check_fd < 0) {
		EXPECT_EQ(0, mq_close(mq));
		EXPECT_EQ(0, mq_unlink(mq_name));
		SKIP(return,
			   "/dev/mqueue is not mounted for this IPC namespace");
	}
	EXPECT_EQ(0, close(check_fd));
	EXPECT_EQ(0, mq_close(mq));
	EXPECT_EQ(0, mq_unlink(mq_name));

	ruleset_fd =
		landlock_create_ruleset(&ruleset_attr, sizeof(ruleset_attr), 0);
	ASSERT_LE(0, ruleset_fd);
	path_beneath.parent_fd = open("/dev/mqueue", O_PATH | O_CLOEXEC);
	ASSERT_LE(0, path_beneath.parent_fd);
	ASSERT_EQ(0, landlock_add_rule(ruleset_fd, LANDLOCK_RULE_PATH_BENEATH,
				       &path_beneath, 0));
	EXPECT_EQ(0, close(path_beneath.parent_fd));
	enforce_ruleset(_metadata, ruleset_fd);
	EXPECT_EQ(0, close(ruleset_fd));

	mq = mq_open(mq_name, O_CREAT | O_EXCL | O_RDONLY, 0600, NULL);
	ASSERT_LE(0, mq);
	EXPECT_EQ(0, mq_close(mq));
	EXPECT_EQ(0, mq_unlink(mq_name));
}

/*
 * LANDLOCK_ACCESS_FS_MAKE_REG controls the creation of POSIX message queues,
 * but must not prevent opening a queue that already exists.
 */
TEST(posix_mqueue_make_reg_existing)
{
	const struct landlock_ruleset_attr ruleset_attr = {
		.handled_access_fs = LANDLOCK_ACCESS_FS_MAKE_REG,
	};
	char existing_name[NAME_MAX], new_name[NAME_MAX];
	mqd_t existing_mq, reopened_mq;

	drop_caps(_metadata);
	ASSERT_LT(0, snprintf(existing_name, sizeof(existing_name),
			      "/selftests-landlock-mq-existing-tid%d",
			      sys_gettid()));
	ASSERT_LT(0,
		  snprintf(new_name, sizeof(new_name),
			   "/selftests-landlock-mq-new-tid%d", sys_gettid()));
	mq_unlink(existing_name);
	mq_unlink(new_name);

	existing_mq =
		mq_open(existing_name, O_CREAT | O_EXCL | O_RDWR, 0600, NULL);
	if (existing_mq < 0 && errno == ENOSYS)
		SKIP(return, "POSIX message queues are not supported");
	ASSERT_LE(0, existing_mq);

	drop_access_rights(_metadata, &ruleset_attr);

	reopened_mq = mq_open(existing_name, O_RDWR);
	ASSERT_LE(0, reopened_mq);
	EXPECT_EQ(0, mq_close(reopened_mq));

	EXPECT_EQ(-1, mq_open(new_name, O_CREAT | O_EXCL | O_RDWR, 0600, NULL));
	EXPECT_EQ(EACCES, errno);

	EXPECT_EQ(0, mq_close(existing_mq));
	EXPECT_EQ(0, mq_unlink(existing_name));
	EXPECT_EQ(-1, mq_unlink(new_name));
	EXPECT_EQ(ENOENT, errno);
}

/* Filesystem rules must continue to restrict queue opens. */
TEST(posix_mqueue_path_access)
{
	const struct landlock_ruleset_attr ruleset_attr = {
		.handled_access_fs = LANDLOCK_ACCESS_FS_READ_FILE |
				     LANDLOCK_ACCESS_FS_WRITE_FILE,
	};
	struct landlock_path_beneath_attr path_beneath = {
		.allowed_access = LANDLOCK_ACCESS_FS_READ_FILE,
	};
	const int modes[] = { O_RDONLY, O_WRONLY, O_RDWR };
	char name[NAME_MAX], path[PATH_MAX];
	struct stat queue_stat, path_stat;
	int ruleset_fd, fd;
	mqd_t mq;

	drop_caps(_metadata);
	set_mq_name(name, sizeof(name));
	ASSERT_LT(0, snprintf(path, sizeof(path), "/dev/mqueue%s", name));
	mq_unlink(name);
	mq = mq_open(name, O_CREAT | O_EXCL | O_RDWR, 0600, NULL);
	if (mq < 0 && errno == ENOSYS)
		SKIP(return, "POSIX message queues are not supported");
	ASSERT_LE(0, mq);
	ASSERT_EQ(0, fstat(mq, &queue_stat));
	if (stat(path, &path_stat) || queue_stat.st_dev != path_stat.st_dev ||
	    queue_stat.st_ino != path_stat.st_ino) {
		EXPECT_EQ(0, mq_close(mq));
		EXPECT_EQ(0, mq_unlink(name));
		SKIP(return, "/dev/mqueue does not expose this IPC namespace");
	}

	/* Establish that ordinary permissions allow every tested open mode. */
	for (size_t i = 0; i < ARRAY_SIZE(modes); i++) {
		fd = open(path, modes[i] | O_CLOEXEC);
		ASSERT_LE(0, fd);
		EXPECT_EQ(0, close(fd));
		fd = mq_open(name, modes[i]);
		ASSERT_LE(0, fd);
		EXPECT_EQ(0, mq_close(fd));
	}

	ruleset_fd =
		landlock_create_ruleset(&ruleset_attr, sizeof(ruleset_attr), 0);
	ASSERT_LE(0, ruleset_fd);
	path_beneath.parent_fd = open("/dev/mqueue", O_PATH | O_CLOEXEC);
	ASSERT_LE(0, path_beneath.parent_fd);
	ASSERT_EQ(0, landlock_add_rule(ruleset_fd, LANDLOCK_RULE_PATH_BENEATH,
				       &path_beneath, 0));
	EXPECT_EQ(0, close(path_beneath.parent_fd));
	enforce_ruleset(_metadata, ruleset_fd);
	EXPECT_EQ(0, close(ruleset_fd));

	/* Allow reads through /dev/mqueue, but deny writes through both APIs. */
	for (size_t i = 0; i < ARRAY_SIZE(modes); i++) {
		fd = open(path, modes[i] | O_CLOEXEC);
		if (modes[i] == O_RDONLY) {
			EXPECT_LE(0, fd);
		} else {
			EXPECT_EQ(-1, fd);
			EXPECT_EQ(EACCES, errno);
		}
		if (fd >= 0)
			EXPECT_EQ(0, close(fd));

		fd = mq_open(name, modes[i]);
		if (modes[i] == O_RDONLY) {
			EXPECT_LE(0, fd);
		} else {
			EXPECT_EQ(-1, fd);
			EXPECT_EQ(EACCES, errno);
		}
		if (fd >= 0)
			EXPECT_EQ(0, mq_close(fd));
	}

	EXPECT_EQ(0, mq_close(mq));
	EXPECT_EQ(0, mq_unlink(name));
}

TEST_HARNESS_MAIN
