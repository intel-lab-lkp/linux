// SPDX-License-Identifier: GPL-2.0
/*
 * F_OFD_SEAL_SOCKOPT: a sealed socket is used as it was set up. setsockopt()
 * fails with EPERM, and so does a sendmsg() whose control data sets an option
 * for the one message, for everybody who holds the open file. getsockopt()
 * goes on, except for SCTP, and so does control data that carries something to
 * the peer.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <linux/filter.h>
#include <linux/sctp.h>
#include <netinet/udp.h>
#include "../kselftest_harness.h"
#include "ofd_seals_test.h"
#include "sock_util.h"

#ifndef SO_DEVMEM_DONTNEED
#define SO_DEVMEM_DONTNEED	80
#endif
#ifndef UDP_SEGMENT
#define UDP_SEGMENT		103
#endif

static int try_keepalive(int fd)
{
	int one = 1;

	return setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one)) ?
	       errno : 0;
}

TEST(setsockopt_refused)
{
	struct sock_filter ret0 = { 0x06, 0, 0, 0 };
	struct sock_fprog prog = { .len = 1, .filter = &ret0 };
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	int one = 1, val = 0, big = 1 << 20;
	socklen_t len = sizeof(val);

	ASSERT_LE(0, fd);
	ASSERT_EQ(0, try_keepalive(fd));
	ASSERT_EQ(0, seal(fd, F_OFD_SEAL_SOCKOPT));

	EXPECT_EQ(EPERM, try_keepalive(fd));
	EXPECT_EQ(-1, setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &big, sizeof(big)));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, setsockopt(fd, IPPROTO_IP, IP_TOS, &one, sizeof(one)));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, "lo", 3));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, setsockopt(fd, SOL_SOCKET, SO_ATTACH_FILTER, &prog,
				 sizeof(prog)));
	EXPECT_EQ(EPERM, errno);
	/* Before anything looks at the value, so a bad one is EPERM too. */
	EXPECT_EQ(-1, setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, NULL, 0));
	EXPECT_EQ(EPERM, errno);

	/* Reading goes on, and what was set stays. */
	EXPECT_EQ(0, getsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &val, &len));
	EXPECT_EQ(1, val);
	/* This one only gives back what a receive took. Not ours to refuse. */
	EXPECT_EQ(-1, setsockopt(fd, SOL_SOCKET, SO_DEVMEM_DONTNEED, &one, 1));
	EXPECT_NE(EPERM, errno);
	/* The seal says nothing of where the socket leads. */
	EXPECT_EQ(0, listen(fd, 1));
	close(fd);
}

/* SCTP also connects sockets and splits them off with getsockopt(). */
TEST(sctp)
{
	int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_SCTP);
	int val = 0;
	socklen_t len = sizeof(val);

	if (fd < 0)
		SKIP(return, "no SCTP: %s", strerror(errno));
	ASSERT_EQ(0, getsockopt(fd, IPPROTO_SCTP, SCTP_NODELAY, &val, &len));
	ASSERT_EQ(0, seal(fd, F_OFD_SEAL_SOCKOPT));

	EXPECT_EQ(-1, getsockopt(fd, IPPROTO_SCTP, SCTP_NODELAY, &val, &len));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(0, getsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &val, &len));
	close(fd);
}

/*
 * The owner of a socket steers it as an option does: routing rules for a range
 * of uids and who may share the port go by it. So it stays, also by a way to
 * the socket that was opened before the seal and has no seals of its own.
 */
TEST(owner_stays)
{
	int fd = socket(AF_INET, SOCK_DGRAM, 0), path;
	char link[64], old[64];
	struct stat st;

	ASSERT_LE(0, fd);
	if (fchown(fd, 1, 1))
		SKIP(return, "may not give a socket away: %s", strerror(errno));
	snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
	path = open(link, O_PATH);
	ASSERT_LE(0, path);
	snprintf(old, sizeof(old), "/proc/self/fd/%d", path);
	ASSERT_EQ(0, chown(old, 2, 2));
	ASSERT_EQ(0, seal(fd, F_OFD_SEAL_SOCKOPT));

	EXPECT_EQ(-1, fchown(fd, 3, -1));
	EXPECT_EQ(EPERM, errno);
	/* Naming the owner that it has is naming an owner. */
	EXPECT_EQ(-1, fchown(fd, 2, -1));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, chown(link, 3, -1));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, chown(old, 3, -1));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, fchownat(path, "", 3, -1, AT_EMPTY_PATH));
	EXPECT_EQ(EPERM, errno);
	ASSERT_EQ(0, fstat(fd, &st));
	EXPECT_EQ(2, st.st_uid);

	/* The group steers nothing. That one is F_OFD_SEAL_META's. */
	EXPECT_EQ(0, fchown(fd, -1, 3));
	ASSERT_EQ(0, fstat(fd, &st));
	EXPECT_EQ(2, st.st_uid);
	EXPECT_EQ(3, st.st_gid);
	close(path);
	close(fd);
}

TEST(every_holder)
{
	int fd = socket(AF_INET, SOCK_DGRAM, 0), copy;

	ASSERT_LE(0, fd);
	ASSERT_EQ(0, seal(fd, F_OFD_SEAL_SOCKOPT));
	copy = dup(fd);
	ASSERT_LE(0, copy);
	EXPECT_EQ(EPERM, try_keepalive(copy));
	close(copy);
	copy = pass_fd(fd);
	ASSERT_LE(0, copy);
	EXPECT_EQ(EPERM, try_keepalive(copy));
	close(copy);
	EXPECT_EQ(EPERM, in_child(try_keepalive, fd));
	close(fd);
}

TEST(accepted_connection_is_free)
{
	struct sockaddr_in sin;
	int lfd, cfd, afd;

	lfd = bound_socket(SOCK_STREAM, &sin);
	ASSERT_LE(0, lfd);
	ASSERT_EQ(0, listen(lfd, 1));
	ASSERT_EQ(0, seal(lfd, F_OFD_SEAL_SOCKOPT));
	cfd = socket(AF_INET, SOCK_STREAM, 0);
	ASSERT_LE(0, cfd);
	ASSERT_EQ(0, connect(cfd, (struct sockaddr *)&sin, sizeof(sin)));
	afd = accept(lfd, NULL, NULL);
	ASSERT_LE(0, afd);
	/* Whoever accepts opens the new file and sets it up. */
	EXPECT_EQ(0, seals_of(afd));
	EXPECT_EQ(0, try_keepalive(afd));
	close(afd);
	close(cfd);
	close(lfd);
}

/* Send one byte on @fd with one piece of control data holding an int. */
static int send_with_cmsg(int fd, int level, int type, int value,
			  const struct sockaddr_in *to)
{
	union {
		char buf[CMSG_SPACE(sizeof(int))];
		struct cmsghdr align;
	} u;
	struct iovec iov = { .iov_base = "m", .iov_len = 1 };
	struct msghdr msg = {
		.msg_iov = &iov, .msg_iovlen = 1,
		.msg_control = u.buf, .msg_controllen = sizeof(u.buf),
		.msg_name = (void *)to, .msg_namelen = to ? sizeof(*to) : 0,
	};
	struct cmsghdr *cmsg;

	memset(&u, 0, sizeof(u));
	cmsg = CMSG_FIRSTHDR(&msg);
	cmsg->cmsg_level = level;
	cmsg->cmsg_type = type;
	cmsg->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(cmsg), &value, sizeof(int));
	return sendmsg(fd, &msg, 0) < 0 ? errno : 0;
}

TEST(control_data)
{
	struct sockaddr_in to;
	struct in_pktinfo pi = { .ipi_ifindex = 1 };
	union {
		char buf[CMSG_SPACE(sizeof(pi))];
		struct cmsghdr align;
	} u;
	struct iovec iov = { .iov_base = "m", .iov_len = 1 };
	struct msghdr msg = {
		.msg_iov = &iov, .msg_iovlen = 1,
		.msg_control = u.buf, .msg_controllen = sizeof(u.buf),
	};
	struct cmsghdr *cmsg;
	int rfd, fd;
	char c;

	rfd = bound_socket(SOCK_DGRAM, &to);
	fd = socket(AF_INET, SOCK_DGRAM, 0);
	ASSERT_LE(0, rfd);
	ASSERT_LE(0, fd);
	ASSERT_EQ(0, connect(fd, (struct sockaddr *)&to, sizeof(to)));
	ASSERT_EQ(0, send_with_cmsg(fd, IPPROTO_IP, IP_TOS, 0x10, NULL));
	ASSERT_EQ(1, recv(rfd, &c, 1, 0));
	ASSERT_EQ(0, seal(fd, F_OFD_SEAL_SOCKOPT));

	EXPECT_EQ(EPERM, send_with_cmsg(fd, IPPROTO_IP, IP_TOS, 0x10, NULL));
	EXPECT_EQ(EPERM, send_with_cmsg(fd, IPPROTO_IP, IP_TTL, 1, NULL));
	EXPECT_EQ(EPERM, send_with_cmsg(fd, SOL_SOCKET, SO_MARK, 1, NULL));
	EXPECT_EQ(EPERM, send_with_cmsg(fd, SOL_UDP, UDP_SEGMENT, 1, NULL));
	/* A kind that nothing knows is refused as well: allowed ones are listed. */
	EXPECT_EQ(EPERM, send_with_cmsg(fd, 0x7fff, 1, 1, NULL));
	memset(&u, 0, sizeof(u));
	cmsg = CMSG_FIRSTHDR(&msg);
	cmsg->cmsg_level = IPPROTO_IP;
	cmsg->cmsg_type = IP_PKTINFO;
	cmsg->cmsg_len = CMSG_LEN(sizeof(pi));
	memcpy(CMSG_DATA(cmsg), &pi, sizeof(pi));
	EXPECT_EQ(-1, sendmsg(fd, &msg, 0));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, recv(rfd, &c, 1, MSG_DONTWAIT));

	/* Without control data, and with none of any length, a send goes on. */
	EXPECT_EQ(1, send(fd, "s", 1, 0));
	msg.msg_controllen = 0;
	EXPECT_EQ(1, sendmsg(fd, &msg, 0));
	EXPECT_EQ(1, recv(rfd, &c, 1, 0));
	close(fd);
	close(rfd);
}

TEST(sendmmsg_same_address)
{
	struct sockaddr_in to;
	union {
		char buf[CMSG_SPACE(sizeof(int))];
		struct cmsghdr align;
	} u;
	struct iovec iov = { .iov_base = "m", .iov_len = 1 };
	struct mmsghdr mm[2];
	struct cmsghdr *cmsg;
	int rfd, fd, tos = 0x10;

	/*
	 * sendmmsg() does not ask the security modules again for a message to
	 * the address of the one before. The seal is asked each time.
	 */
	rfd = bound_socket(SOCK_DGRAM, &to);
	fd = socket(AF_INET, SOCK_DGRAM, 0);
	ASSERT_LE(0, rfd);
	ASSERT_LE(0, fd);
	ASSERT_EQ(0, seal(fd, F_OFD_SEAL_SOCKOPT));
	memset(mm, 0, sizeof(mm));
	memset(&u, 0, sizeof(u));
	mm[0].msg_hdr.msg_iov = &iov;
	mm[0].msg_hdr.msg_iovlen = 1;
	mm[0].msg_hdr.msg_name = &to;
	mm[0].msg_hdr.msg_namelen = sizeof(to);
	mm[1] = mm[0];
	mm[1].msg_hdr.msg_control = u.buf;
	mm[1].msg_hdr.msg_controllen = sizeof(u.buf);
	cmsg = CMSG_FIRSTHDR(&mm[1].msg_hdr);
	cmsg->cmsg_level = IPPROTO_IP;
	cmsg->cmsg_type = IP_TOS;
	cmsg->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(cmsg), &tos, sizeof(int));
	/* The first goes out, the second is refused, so one was sent. */
	EXPECT_EQ(1, sendmmsg(fd, mm, 2, 0));
	close(fd);
	close(rfd);
}

TEST(unix_rights_and_credentials)
{
	union {
		char buf[CMSG_SPACE(sizeof(struct ucred))];
		struct cmsghdr align;
	} u;
	struct ucred cred = { .pid = getpid(), .uid = getuid(), .gid = getgid() };
	struct iovec iov = { .iov_base = "c", .iov_len = 1 };
	struct msghdr msg = {
		.msg_iov = &iov, .msg_iovlen = 1,
		.msg_control = u.buf, .msg_controllen = sizeof(u.buf),
	};
	struct cmsghdr *cmsg;
	int sv[2], copy;
	char byte = 0;

	ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_DGRAM, 0, sv));
	ASSERT_EQ(0, seal(sv[0], F_OFD_SEAL_SOCKOPT));
	ASSERT_EQ(0, seal(sv[1], F_OFD_SEAL_SOCKOPT));
	memset(&u, 0, sizeof(u));
	cmsg = CMSG_FIRSTHDR(&msg);
	cmsg->cmsg_level = SOL_SOCKET;
	cmsg->cmsg_type = SCM_CREDENTIALS;
	cmsg->cmsg_len = CMSG_LEN(sizeof(cred));
	memcpy(CMSG_DATA(cmsg), &cred, sizeof(cred));
	EXPECT_EQ(1, sendmsg(sv[0], &msg, 0));
	close(sv[0]);
	close(sv[1]);

	/* pass_fd() sends a descriptor: do that over a sealed pair by hand. */
	ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_DGRAM, 0, sv));
	ASSERT_EQ(0, seal(sv[0], EVERY_SOCK));
	memset(&u, 0, sizeof(u));
	msg.msg_controllen = CMSG_SPACE(sizeof(int));
	cmsg = CMSG_FIRSTHDR(&msg);
	cmsg->cmsg_level = SOL_SOCKET;
	cmsg->cmsg_type = SCM_RIGHTS;
	cmsg->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(cmsg), &sv[1], sizeof(int));
	EXPECT_EQ(1, sendmsg(sv[0], &msg, 0));
	memset(&u, 0, sizeof(u));
	msg.msg_controllen = sizeof(u.buf);
	iov.iov_base = &byte;
	EXPECT_EQ(1, recvmsg(sv[1], &msg, 0));
	EXPECT_EQ('c', byte);
	cmsg = CMSG_FIRSTHDR(&msg);
	ASSERT_NE(NULL, cmsg);
	EXPECT_EQ(SCM_RIGHTS, cmsg->cmsg_type);
	memcpy(&copy, CMSG_DATA(cmsg), sizeof(int));
	close(copy);
	close(sv[0]);
	close(sv[1]);
}

TEST(io_uring)
{
	struct io_uring_sqe sqe;
	struct ring ring;
	int fd, one = 1, res;

	if (ring_init(&ring))
		SKIP(return, "no io_uring: %s", strerror(errno));
	fd = socket(AF_INET, SOCK_STREAM, 0);
	ASSERT_LE(0, fd);
	memset(&sqe, 0, sizeof(sqe));
	sqe.opcode = IORING_OP_URING_CMD;
	sqe.fd = fd;
	sqe.cmd_op = SOCKET_URING_OP_SETSOCKOPT;
	sqe.level = SOL_SOCKET;
	sqe.optname = SO_KEEPALIVE;
	sqe.optval = (unsigned long)&one;
	sqe.optlen = sizeof(one);
	res = ring_run_sqe(&ring, &sqe);
	if (res == -EOPNOTSUPP || res == -EINVAL)
		SKIP(return, "no setsockopt by io_uring: %d", res);
	ASSERT_EQ(0, res);
	ASSERT_EQ(0, seal(fd, F_OFD_SEAL_SOCKOPT));
	EXPECT_EQ(-EPERM, ring_run_sqe(&ring, &sqe));
	close(fd);
	close(ring.fd);
}

/* MSG_DONTROUTE is SO_DONTROUTE for one message. */
TEST(dontroute_on_a_send)
{
	struct sockaddr_in to;
	int rfd, fd;

	rfd = bound_socket(SOCK_DGRAM, &to);
	fd = socket(AF_INET, SOCK_DGRAM, 0);
	ASSERT_LE(0, rfd);
	ASSERT_LE(0, fd);
	ASSERT_EQ(0, connect(fd, (struct sockaddr *)&to, sizeof(to)));
	EXPECT_EQ(1, send(fd, "a", 1, MSG_DONTROUTE));
	ASSERT_EQ(0, seal(fd, F_OFD_SEAL_SOCKOPT));
	EXPECT_EQ(-1, send(fd, "b", 1, MSG_DONTROUTE));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(1, send(fd, "c", 1, 0));
	close(fd);
	close(rfd);
}

#ifdef __x86_64__
struct msghdr32 {
	uint32_t name;
	int32_t namelen;
	uint32_t iov;
	uint32_t iovlen;
	uint32_t control;
	uint32_t controllen;
	uint32_t flags;
};

struct cmsghdr32 {
	uint32_t len;
	int32_t level;
	int32_t type;
	int32_t value;
};

struct iovec32 {
	uint32_t base;
	uint32_t len;
};

TEST(compat_entry)
{
	struct sockaddr_in to;
	struct low {
		struct msghdr32 msg;
		struct cmsghdr32 cmsg;
		struct iovec32 iov;
		int one;
		char byte;
	} *low = low_page();
	int rfd, fd;
	long ret;

	ASSERT_NE(NULL, low);
	rfd = bound_socket(SOCK_DGRAM, &to);
	fd = socket(AF_INET, SOCK_DGRAM, 0);
	ASSERT_LE(0, rfd);
	ASSERT_LE(0, fd);
	ASSERT_EQ(0, connect(fd, (struct sockaddr *)&to, sizeof(to)));
	low->one = 1;
	low->byte = 'b';
	low->iov.base = (unsigned long)&low->byte;
	low->iov.len = 1;
	low->cmsg.len = sizeof(low->cmsg);
	low->cmsg.level = IPPROTO_IP;
	low->cmsg.type = IP_TOS;
	low->cmsg.value = 0x10;
	low->msg.iov = (unsigned long)&low->iov;
	low->msg.iovlen = 1;
	low->msg.control = (unsigned long)&low->cmsg;
	low->msg.controllen = sizeof(low->cmsg);

	if (int80_works() != 1)
		SKIP(return, "no 32-bit system calls on this kernel");
	ret = int80_5(I386_NR_setsockopt, fd, SOL_SOCKET, SO_KEEPALIVE,
		      (long)&low->one, sizeof(low->one));
	ASSERT_EQ(0, ret);
	ASSERT_EQ(1, int80_5(I386_NR_sendmsg, fd, (long)&low->msg, 0, 0, 0));
	ASSERT_EQ(0, seal(fd, F_OFD_SEAL_SOCKOPT));
	ret = int80_5(I386_NR_setsockopt, fd, SOL_SOCKET, SO_KEEPALIVE,
		      (long)&low->one, sizeof(low->one));
	EXPECT_EQ(-EPERM, ret);
	EXPECT_EQ(-EPERM, int80_5(I386_NR_sendmsg, fd, (long)&low->msg, 0, 0, 0));
	low->msg.control = 0;
	low->msg.controllen = 0;
	EXPECT_EQ(1, int80_5(I386_NR_sendmsg, fd, (long)&low->msg, 0, 0, 0));
	close(fd);
	close(rfd);
}
#endif

TEST_HARNESS_MAIN
