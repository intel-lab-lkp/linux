// SPDX-License-Identifier: GPL-2.0
/* Tests for fuse-over-io-uring fixes, with a raw server in the test process */

#include "fuse_uring_common.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <unistd.h>

#include "kselftest_harness.h"

FIXTURE(fuse_uring) {};

FIXTURE_SETUP(fuse_uring)
{
	char enabled = 'N';
	FILE *file;

	file = fopen("/sys/module/fuse/parameters/enable_uring", "r");
	if (file) {
		enabled = fgetc(file);
		fclose(file);
	}
	if (enabled != 'Y')
		SKIP(return, "fuse module parameter enable_uring is not Y");
	if (access("/sys/fs/fuse/connections", F_OK))
		SKIP(return, "fuse control filesystem not mounted");

	/* a failed test leaves no mount behind */
	ASSERT_EQ(0, unshare(CLONE_NEWNS));
	ASSERT_EQ(0, mount("", "/", NULL, MS_REC | MS_PRIVATE, NULL));
}

FIXTURE_TEARDOWN(fuse_uring)
{
}

/*
 * A fuse server with a DEFER_TASKRUN ring gets a request only when it enters
 * the ring. Until then the request waits in io_uring task work.
 *
 * The test application calls read(). The server does not enter its ring, so
 * the READ waits in task work. The test then aborts the connection and checks
 * that read() fails with ECONNABORTED.
 */
TEST_F(fuse_uring, abort_pending_send)
{
	struct fuse_uring_server srv;
	struct fuse_uring_ent *ent;
	struct pollfd pfd;
	pid_t app;

	ASSERT_EQ(0, fuse_uring_server_start(&srv));
	app = fuse_uring_start_reader(srv.mnt);
	ASSERT_LT(0, app);

	ent = fuse_uring_serve_until(&srv, FUSE_OPEN);
	ASSERT_NE(NULL, ent);
	ASSERT_EQ(0, fuse_uring_commit(&srv, &srv.ring, ent));

	/* the ring fd polls readable once the send task work is queued */
	pfd.fd = srv.ring.ring_fd;
	pfd.events = POLLIN;
	ASSERT_EQ(1, poll(&pfd, 1, -1));
	ASSERT_EQ(0, io_uring_cq_ready(&srv.ring));

	ASSERT_EQ(0, fuse_uring_abort(&srv));
	EXPECT_EQ(ECONNABORTED, fuse_uring_join_reader(app));

	fuse_uring_server_stop(&srv);
}

TEST_HARNESS_MAIN
