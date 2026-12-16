// SPDX-License-Identifier: GPL-2.0
/*
 * F_OFD_SEAL_ADDR: a sealed socket stays bound and connected where it is.
 * bind(), connect(), listen() and a send that names an address fail with
 * EPERM, for everybody who holds the open file, and a listener cannot be shut
 * down. Sending, receiving and accepting go on, and what accept() returns is
 * sealed the same way.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include "../kselftest_harness.h"
#include "ofd_seals_test.h"
#include "sock_util.h"

/* A TCP listener, a client connected to it, and the connection it accepted. */
FIXTURE(tcp)
{
	struct sockaddr_in sin;
	int lfd, cfd, afd;
};

FIXTURE_SETUP(tcp)
{
	self->afd = -1;
	self->lfd = bound_socket(SOCK_STREAM, &self->sin);
	ASSERT_LE(0, self->lfd);
	ASSERT_EQ(0, listen(self->lfd, 8));
	self->cfd = socket(AF_INET, SOCK_STREAM, 0);
	ASSERT_LE(0, self->cfd);
	ASSERT_EQ(0, connect(self->cfd, (struct sockaddr *)&self->sin,
			     sizeof(self->sin)));
}

FIXTURE_TEARDOWN(tcp)
{
	if (self->afd >= 0)
		close(self->afd);
	close(self->cfd);
	close(self->lfd);
}

static int try_bind(int fd)
{
	struct sockaddr_in sin;

	loopback(&sin, 0);
	return bind(fd, (struct sockaddr *)&sin, sizeof(sin)) ? errno : 0;
}

static int try_unconnect(int fd)
{
	struct sockaddr sa = { .sa_family = AF_UNSPEC };

	return connect(fd, &sa, sizeof(sa)) ? errno : 0;
}

TEST_F(tcp, listener)
{
	struct sockaddr_in sin;
	socklen_t len = sizeof(sin);
	int seals, one = 1;

	/* Works before: to listen again only sets the backlog. */
	ASSERT_EQ(0, listen(self->lfd, 4));
	ASSERT_EQ(0, seal(self->lfd, F_OFD_SEAL_ADDR));

	EXPECT_EQ(EPERM, try_bind(self->lfd));
	EXPECT_EQ(-1, listen(self->lfd, 4));
	EXPECT_EQ(EPERM, errno);
	loopback(&sin, 9);
	EXPECT_EQ(-1, connect(self->lfd, (struct sockaddr *)&sin, sizeof(sin)));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(EPERM, try_unconnect(self->lfd));
	EXPECT_EQ(-1, shutdown(self->lfd, SHUT_RD));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, shutdown(self->lfd, SHUT_RDWR));
	EXPECT_EQ(EPERM, errno);

	/* Still a listener, and what it is used for goes on. */
	EXPECT_EQ(0, getsockname(self->lfd, (struct sockaddr *)&sin, &len));
	EXPECT_EQ(self->sin.sin_port, sin.sin_port);
	self->afd = accept(self->lfd, NULL, NULL);
	ASSERT_LE(0, self->afd);

	/* The connection got this seal, the one that comes with any, no other. */
	seals = seals_of(self->afd);
	ASSERT_LE(0, seals);
	EXPECT_EQ(F_OFD_SEAL_ADDR | F_OFD_SEAL_REOPEN, seals);
	EXPECT_EQ(EPERM, try_unconnect(self->afd));
	EXPECT_EQ(EPERM, try_bind(self->afd));
	EXPECT_EQ(0, setsockopt(self->afd, IPPROTO_TCP, TCP_NODELAY, &one,
				sizeof(one)));
	EXPECT_EQ(1, send(self->afd, "a", 1, 0));
	EXPECT_EQ(0, shutdown(self->afd, SHUT_WR));
}

TEST_F(tcp, listener_not_sealed)
{
	/* Without the seal none of this is new, and accept() adds nothing. */
	self->afd = accept(self->lfd, NULL, NULL);
	ASSERT_LE(0, self->afd);
	EXPECT_EQ(0, seals_of(self->afd));
	EXPECT_EQ(0, try_unconnect(self->afd));
	EXPECT_EQ(0, shutdown(self->lfd, SHUT_RD));
}

TEST_F(tcp, connection)
{
	struct sockaddr_in sin;
	socklen_t len = sizeof(sin);
	struct iovec iov = { .iov_base = "c", .iov_len = 1 };
	struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1 };
	char c;

	self->afd = accept(self->lfd, NULL, NULL);
	ASSERT_LE(0, self->afd);
	/* TCP ignores the address of a send on a connection. */
	ASSERT_EQ(1, sendto(self->cfd, "a", 1, 0, (struct sockaddr *)&self->sin,
			    sizeof(self->sin)));
	ASSERT_EQ(0, seal(self->cfd, F_OFD_SEAL_ADDR));

	EXPECT_EQ(EPERM, try_unconnect(self->cfd));
	EXPECT_EQ(EPERM, try_bind(self->cfd));
	EXPECT_EQ(-1, sendto(self->cfd, "b", 1, 0, (struct sockaddr *)&self->sin,
			     sizeof(self->sin)));
	EXPECT_EQ(EPERM, errno);
	msg.msg_name = &self->sin;
	msg.msg_namelen = sizeof(self->sin);
	EXPECT_EQ(-1, sendmsg(self->cfd, &msg, 0));
	EXPECT_EQ(EPERM, errno);

	/* An address of no length is no address. */
	EXPECT_EQ(1, sendto(self->cfd, "b", 1, 0, (struct sockaddr *)&self->sin, 0));
	msg.msg_name = NULL;
	msg.msg_namelen = 0;
	EXPECT_EQ(1, sendmsg(self->cfd, &msg, 0));
	EXPECT_EQ(1, write(self->cfd, "d", 1));
	EXPECT_EQ(1, recv(self->afd, &c, 1, 0));
	EXPECT_EQ('a', c);
	EXPECT_EQ(0, getpeername(self->cfd, (struct sockaddr *)&sin, &len));
	EXPECT_EQ(self->sin.sin_port, sin.sin_port);
	/* A connection may be closed by halves. */
	EXPECT_EQ(0, shutdown(self->cfd, SHUT_WR));
}

TEST_F(tcp, every_holder)
{
	int fd = socket(AF_INET, SOCK_STREAM, 0), copy;

	ASSERT_LE(0, fd);
	ASSERT_EQ(0, seal(fd, F_OFD_SEAL_ADDR));
	copy = dup(fd);
	ASSERT_LE(0, copy);
	EXPECT_EQ(EPERM, try_bind(copy));
	close(copy);
	copy = pass_fd(fd);
	ASSERT_LE(0, copy);
	EXPECT_EQ(EPERM, try_bind(copy));
	EXPECT_EQ(F_OFD_SEAL_ADDR | F_OFD_SEAL_REOPEN, seals_of(copy));
	close(copy);
	EXPECT_EQ(EPERM, in_child(try_bind, fd));
	/* Not set up and sealed, the socket is of no use, which is the point. */
	EXPECT_EQ(-1, listen(fd, 1));
	EXPECT_EQ(EPERM, errno);
	close(fd);
}

TEST(udp_connected)
{
	struct sockaddr_in to, other;
	struct mmsghdr mm[2];
	struct iovec iov = { .iov_base = "u", .iov_len = 1 };
	int rfd, ofd, fd;
	char c;

	rfd = bound_socket(SOCK_DGRAM, &to);
	ofd = bound_socket(SOCK_DGRAM, &other);
	fd = socket(AF_INET, SOCK_DGRAM, 0);
	ASSERT_LE(0, rfd);
	ASSERT_LE(0, ofd);
	ASSERT_LE(0, fd);
	ASSERT_EQ(0, connect(fd, (struct sockaddr *)&to, sizeof(to)));
	/* Before: an address on a send goes over the connection. */
	ASSERT_EQ(1, sendto(fd, "o", 1, 0, (struct sockaddr *)&other, sizeof(other)));
	ASSERT_EQ(1, recv(ofd, &c, 1, 0));
	ASSERT_EQ(0, seal(fd, F_OFD_SEAL_ADDR));

	EXPECT_EQ(-1, sendto(fd, "o", 1, 0, (struct sockaddr *)&other, sizeof(other)));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, connect(fd, (struct sockaddr *)&other, sizeof(other)));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(EPERM, try_unconnect(fd));
	memset(mm, 0, sizeof(mm));
	mm[0].msg_hdr.msg_iov = &iov;
	mm[0].msg_hdr.msg_iovlen = 1;
	mm[0].msg_hdr.msg_name = &other;
	mm[0].msg_hdr.msg_namelen = sizeof(other);
	mm[1] = mm[0];
	EXPECT_EQ(-1, sendmmsg(fd, mm, 2, 0));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, recv(ofd, &c, 1, MSG_DONTWAIT));

	EXPECT_EQ(1, send(fd, "t", 1, 0));
	EXPECT_EQ(1, recv(rfd, &c, 1, 0));
	EXPECT_EQ('t', c);
	close(fd);
	close(ofd);
	close(rfd);
}

TEST(udp_server_cannot_answer)
{
	struct sockaddr_in sin, from;
	socklen_t len = sizeof(from);
	int sfd, cfd;
	char c;

	/* The limit that the documentation states: no address, so no reply. */
	sfd = bound_socket(SOCK_DGRAM, &sin);
	cfd = socket(AF_INET, SOCK_DGRAM, 0);
	ASSERT_LE(0, sfd);
	ASSERT_LE(0, cfd);
	ASSERT_EQ(0, seal(sfd, F_OFD_SEAL_ADDR));
	ASSERT_EQ(1, sendto(cfd, "q", 1, 0, (struct sockaddr *)&sin, sizeof(sin)));
	EXPECT_EQ(1, recvfrom(sfd, &c, 1, 0, (struct sockaddr *)&from, &len));
	EXPECT_EQ(-1, sendto(sfd, "r", 1, 0, (struct sockaddr *)&from, len));
	EXPECT_EQ(EPERM, errno);
	close(cfd);
	close(sfd);
}

TEST(unix_datagram)
{
	struct sockaddr_un sun = { .sun_family = AF_UNIX };
	int sv[2], fd;
	char c;

	/* An abstract name, so nothing is left in a directory. */
	snprintf(sun.sun_path + 1, sizeof(sun.sun_path) - 1, "ofd-seals-%d",
		 getpid());
	fd = socket(AF_UNIX, SOCK_DGRAM, 0);
	ASSERT_LE(0, fd);
	ASSERT_EQ(0, bind(fd, (struct sockaddr *)&sun,
			  offsetof(struct sockaddr_un, sun_path) + 1 +
			  strlen(sun.sun_path + 1)));
	ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_DGRAM, 0, sv));
	ASSERT_EQ(0, seal(sv[0], F_OFD_SEAL_ADDR));
	EXPECT_EQ(-1, sendto(sv[0], "n", 1, 0, (struct sockaddr *)&sun,
			     offsetof(struct sockaddr_un, sun_path) + 1 +
			     strlen(sun.sun_path + 1)));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(1, send(sv[0], "p", 1, 0));
	EXPECT_EQ(1, recv(sv[1], &c, 1, 0));
	EXPECT_EQ('p', c);
	close(sv[0]);
	close(sv[1]);
	close(fd);
}

TEST(io_uring)
{
	struct sockaddr_in sin, to;
	struct io_uring_sqe sqe;
	struct ring ring;
	int fd, rfd;

	if (ring_init(&ring))
		SKIP(return, "no io_uring: %s", strerror(errno));
	rfd = bound_socket(SOCK_DGRAM, &to);
	fd = socket(AF_INET, SOCK_DGRAM, 0);
	ASSERT_LE(0, rfd);
	ASSERT_LE(0, fd);
	ASSERT_EQ(0, seal(fd, F_OFD_SEAL_ADDR));

	memset(&sqe, 0, sizeof(sqe));
	sqe.opcode = IORING_OP_CONNECT;
	sqe.fd = fd;
	sqe.addr = (unsigned long)&to;
	sqe.off = sizeof(to);
	EXPECT_EQ(-EPERM, ring_run_sqe(&ring, &sqe));

	loopback(&sin, 0);
	memset(&sqe, 0, sizeof(sqe));
	sqe.opcode = IORING_OP_BIND;
	sqe.fd = fd;
	sqe.addr = (unsigned long)&sin;
	sqe.addr2 = sizeof(sin);
	EXPECT_EQ(-EPERM, ring_run_sqe(&ring, &sqe));

	memset(&sqe, 0, sizeof(sqe));
	sqe.opcode = IORING_OP_LISTEN;
	sqe.fd = fd;
	sqe.len = 1;
	EXPECT_EQ(-EPERM, ring_run_sqe(&ring, &sqe));

	/* A send that names an address: addr2 and addr_len carry it. */
	memset(&sqe, 0, sizeof(sqe));
	sqe.opcode = IORING_OP_SEND;
	sqe.fd = fd;
	sqe.addr = (unsigned long)"s";
	sqe.len = 1;
	sqe.addr2 = (unsigned long)&to;
	sqe.addr_len = sizeof(to);
	EXPECT_EQ(-EPERM, ring_run_sqe(&ring, &sqe));
	close(fd);
	close(rfd);
	close(ring.fd);
}

TEST(io_uring_accept)
{
	struct sockaddr_in sin;
	struct io_uring_sqe sqe;
	struct ring ring;
	int lfd, cfd, afd;

	if (ring_init(&ring))
		SKIP(return, "no io_uring: %s", strerror(errno));
	lfd = bound_socket(SOCK_STREAM, &sin);
	ASSERT_LE(0, lfd);
	ASSERT_EQ(0, listen(lfd, 1));
	ASSERT_EQ(0, seal(lfd, F_OFD_SEAL_ADDR));
	cfd = socket(AF_INET, SOCK_STREAM, 0);
	ASSERT_LE(0, cfd);
	ASSERT_EQ(0, connect(cfd, (struct sockaddr *)&sin, sizeof(sin)));
	memset(&sqe, 0, sizeof(sqe));
	sqe.opcode = IORING_OP_ACCEPT;
	sqe.fd = lfd;
	afd = ring_run_sqe(&ring, &sqe);
	ASSERT_LE(0, afd);
	EXPECT_EQ(F_OFD_SEAL_ADDR | F_OFD_SEAL_REOPEN, seals_of(afd));
	close(afd);
	close(cfd);
	close(lfd);
	close(ring.fd);
}

#ifdef __x86_64__
TEST(compat_entry)
{
	struct sockaddr_in *sin = low_page();
	int fd;
	long ret;

	ASSERT_NE(NULL, sin);
	fd = socket(AF_INET, SOCK_STREAM, 0);
	ASSERT_LE(0, fd);
	loopback(sin, 0);
	if (int80_works() != 1)
		SKIP(return, "no 32-bit system calls on this kernel");
	ret = int80_5(I386_NR_listen, fd, 1, 0, 0, 0);
	ASSERT_EQ(0, ret);
	ASSERT_EQ(0, seal(fd, F_OFD_SEAL_ADDR));
	EXPECT_EQ(-EPERM, int80_5(I386_NR_listen, fd, 1, 0, 0, 0));
	EXPECT_EQ(-EPERM, int80_5(I386_NR_bind, fd, (long)sin, sizeof(*sin), 0, 0));
	EXPECT_EQ(-EPERM, int80_5(I386_NR_connect, fd, (long)sin, sizeof(*sin), 0, 0));
	close(fd);
}
#endif

TEST_HARNESS_MAIN
