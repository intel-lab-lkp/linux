// SPDX-License-Identifier: GPL-2.0
/*
 * Landlock tests - io_uring
 *
 * Copyright © 2026 Christopher Lusk <clusk@northecho.dev>
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/landlock.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/stat.h>

#include "../../../include/io_uring/mini_liburing.h"

#include "common.h"

static const char dir_allowed[] = TMP_DIR "/allowed";
static const char file_allowed[] = TMP_DIR "/allowed/f";
static const char dir_denied[] = TMP_DIR "/denied";
static const char file_denied[] = TMP_DIR "/denied/f";

static void create_file(struct __test_metadata *const _metadata,
			const char *const path)
{
	const int fd = open(path, O_CREAT | O_WRONLY | O_CLOEXEC, 0600);

	ASSERT_LE(0, fd);
	ASSERT_EQ(0, close(fd));
}

/* Allows LANDLOCK_ACCESS_FS_READ_FILE beneath dir_allowed only. */
static void restrict_reads(struct __test_metadata *const _metadata)
{
	const struct landlock_ruleset_attr ruleset_attr = {
		.handled_access_fs = LANDLOCK_ACCESS_FS_READ_FILE,
	};
	struct landlock_path_beneath_attr path_beneath = {
		.allowed_access = LANDLOCK_ACCESS_FS_READ_FILE,
	};
	int ruleset_fd;

	ruleset_fd =
		landlock_create_ruleset(&ruleset_attr, sizeof(ruleset_attr), 0);
	ASSERT_LE(0, ruleset_fd);
	path_beneath.parent_fd = open(dir_allowed, O_PATH | O_CLOEXEC);
	ASSERT_LE(0, path_beneath.parent_fd);
	ASSERT_EQ(0, landlock_add_rule(ruleset_fd, LANDLOCK_RULE_PATH_BENEATH,
				       &path_beneath, 0));
	ASSERT_EQ(0, close(path_beneath.parent_fd));
	ASSERT_EQ(0, prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0));
	ASSERT_EQ(0, landlock_restrict_self(ruleset_fd, 0));
	ASSERT_EQ(0, close(ruleset_fd));
}

/* Submits an IORING_OP_OPENAT for @path and returns its CQE result in @res. */
static void ring_openat(struct __test_metadata *const _metadata,
			struct io_uring *const ring, const __u8 sqe_flags,
			const char *const path, int *const res)
{
	struct io_uring_sqe *sqe;
	struct io_uring_cqe *cqe;

	sqe = io_uring_get_sqe(ring);
	ASSERT_NE(NULL, sqe);
	memset(sqe, 0, sizeof(*sqe));
	sqe->opcode = IORING_OP_OPENAT;
	sqe->flags = sqe_flags;
	sqe->fd = AT_FDCWD;
	sqe->addr = (unsigned long)path;
	sqe->open_flags = O_RDONLY | O_CLOEXEC;
	ASSERT_EQ(1, io_uring_submit(ring));
	/* mini_liburing does not wake an idle SQ thread. */
	if ((ring->flags & IORING_SETUP_SQPOLL) &&
	    (*ring->sq.kflags & IORING_SQ_NEED_WAKEUP))
		ASSERT_LE(0, io_uring_enter(ring->ring_fd, 0, 0,
					    IORING_ENTER_SQ_WAKEUP, NULL));
	ASSERT_EQ(0, io_uring_wait_cqe(ring, &cqe));
	*res = cqe->res;
	io_uring_cqe_seen(ring);
	if (*res >= 0)
		EXPECT_EQ(0, close(*res));
}

/* clang-format off */
FIXTURE(uring) {};
/* clang-format on */

FIXTURE_VARIANT(uring)
{
	const unsigned int setup_flags;
	const __u8 sqe_flags;
};

/* clang-format off */
FIXTURE_VARIANT_ADD(uring, inline) {
	/* clang-format on */
	.setup_flags = 0,
	.sqe_flags = 0,
};

/* Runs the request on an io-wq worker. */
/* clang-format off */
FIXTURE_VARIANT_ADD(uring, async) {
	/* clang-format on */
	.setup_flags = 0,
	.sqe_flags = IOSQE_ASYNC,
};

/* Runs the request on the ring's SQ thread. */
/* clang-format off */
FIXTURE_VARIANT_ADD(uring, sqpoll) {
	/* clang-format on */
	.setup_flags = IORING_SETUP_SQPOLL,
	.sqe_flags = 0,
};

FIXTURE_SETUP(uring)
{
	umask(0077);
	ASSERT_EQ(0, mkdir(TMP_DIR, 0700));
	ASSERT_EQ(0, mkdir(dir_allowed, 0700));
	ASSERT_EQ(0, mkdir(dir_denied, 0700));
	create_file(_metadata, file_allowed);
	create_file(_metadata, file_denied);
}

FIXTURE_TEARDOWN(uring)
{
	EXPECT_EQ(0, unlink(file_allowed));
	EXPECT_EQ(0, unlink(file_denied));
	EXPECT_EQ(0, rmdir(dir_allowed));
	EXPECT_EQ(0, rmdir(dir_denied));
	EXPECT_EQ(0, rmdir(TMP_DIR));
}

/*
 * A request on a ring that a sandboxed task sets up runs with that task's
 * credentials, so the task's Landlock domain applies to it, wherever the
 * request runs.
 */
TEST_F(uring, openat_after_restriction)
{
	struct io_uring_params params = {
		.flags = variant->setup_flags,
		.sq_thread_idle = 1000,
	};
	struct io_uring ring;
	int ret, res;

	restrict_reads(_metadata);
	ASSERT_EQ(-1, open(file_denied, O_RDONLY | O_CLOEXEC));
	ASSERT_EQ(EACCES, errno);

	ret = io_uring_queue_init_params(8, &ring, &params);
	if (ret == -1 && (errno == ENOSYS || errno == EPERM))
		SKIP(return, "io_uring is not available");
	ASSERT_EQ(0, ret);

	ring_openat(_metadata, &ring, variant->sqe_flags, file_allowed, &res);
	EXPECT_LE(0, res);
	ring_openat(_metadata, &ring, variant->sqe_flags, file_denied, &res);
	EXPECT_EQ(-EACCES, res);
	io_uring_queue_exit(&ring);
}

TEST_HARNESS_MAIN
