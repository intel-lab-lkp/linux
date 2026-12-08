// SPDX-License-Identifier: GPL-2.0
/* Tests for fuse-over-io-uring fixes, with a raw server in the test process */

#include "fuse_uring_common.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/pidfd.h>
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

	ASSERT_EQ(0, fuse_uring_server_start(&srv, false));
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

/* The zero-copy buffer of a request is registered in the ring that fetched it */
TEST_F(fuse_uring, zero_copy_cross_ring)
{
	struct fuse_uring_server srv;
	struct fuse_uring_ent *ent;
	struct io_uring other_ring;
	struct io_uring_cqe *cqe;
	pid_t app;

	ASSERT_EQ(0, fuse_uring_server_start(&srv, true));

	/* other_ring sends the commit of one queue */
	ASSERT_EQ(0, fuse_uring_ring_init(&other_ring, 1, 0));
	app = fuse_uring_start_reader(srv.mnt);
	ASSERT_LT(0, app);

	ent = fuse_uring_serve_until(&srv, FUSE_READ);
	ASSERT_NE(NULL, ent);
	ASSERT_TRUE(ent->header.ring_ent_in_out.flags & FUSE_URING_ENT_ZERO_COPY);

	/* a rejected commit completes at submission, an accepted one stays as fetch */
	ASSERT_EQ(0, fuse_uring_commit(&srv, &other_ring, ent));
	ASSERT_EQ(0, io_uring_peek_cqe(&other_ring, &cqe));
	EXPECT_EQ(-EXDEV, cqe->res);
	io_uring_cqe_seen(&other_ring, cqe);

	ASSERT_EQ(0, fuse_uring_abort(&srv));
	io_uring_queue_exit(&other_ring);
	fuse_uring_server_stop(&srv);
	fuse_uring_join_reader(app);
}

/* The server can write the pages of a zero-copy READ until it releases them */
TEST_F(fuse_uring, zero_copy_release)
{
	struct fuse_uring_server srv;
	struct fuse_uring_ent *ent;
	struct pollfd pfd;
	pid_t app;

	ASSERT_EQ(0, fuse_uring_server_start(&srv, true));
	app = fuse_uring_start_reader(srv.mnt);
	ASSERT_LT(0, app);

	ent = fuse_uring_serve_until(&srv, FUSE_READ);
	ASSERT_NE(NULL, ent);
	ASSERT_TRUE(ent->header.ring_ent_in_out.flags & FUSE_URING_ENT_ZERO_COPY);

	ASSERT_EQ(0, fuse_uring_abort(&srv));

	/* the pidfd polls readable once the app exits after its read() */
	pfd.fd = pidfd_open(app, 0);
	pfd.events = POLLIN;
	ASSERT_LE(0, pfd.fd);
	EXPECT_EQ(0, poll(&pfd, 1, 1000)) {
		TH_LOG("read() returned while the server still had its pages");
	}
	close(pfd.fd);

	ASSERT_EQ(0, io_uring_unregister_buffers(&srv.ring));
	EXPECT_EQ(ECONNABORTED, fuse_uring_join_reader(app));

	fuse_uring_server_stop(&srv);
}

TEST_HARNESS_MAIN
