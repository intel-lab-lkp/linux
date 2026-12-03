// SPDX-License-Identifier: GPL-2.0
/*
 * Tests for the AF_QIPCRTR socket address family.
 *
 * These exercise the port assignment contract documented above
 * qrtr_port_assign() in net/qrtr/af_qrtr.c, the bind() address rules in
 * qrtr_bind(), and local datagram delivery between two sockets on the local
 * node. No QRTR endpoint and no Qualcomm hardware is required: the local
 * node always exists.
 */

#include <errno.h>
#include <string.h>
#include <unistd.h>

#include <linux/capability.h>
#include <linux/qrtr.h>
#include <sys/socket.h>
#include <sys/syscall.h>

#include "../../kselftest_harness.h"

/* From net/qrtr/af_qrtr.c. Ports below the ephemeral range are privileged. */
#define QRTR_MIN_EPH_SOCKET	0x4000u
#define QRTR_MAX_EPH_SOCKET	0x7fffu

FIXTURE(qrtr)
{
	int fd;
	__u32 node;	/* this socket's own node id */
};

FIXTURE_SETUP(qrtr)
{
	struct sockaddr_qrtr sq = {};
	socklen_t len = sizeof(sq);

	self->fd = socket(AF_QIPCRTR, SOCK_DGRAM, 0);
	if (self->fd < 0 &&
	    (errno == EAFNOSUPPORT || errno == EPROTONOSUPPORT))
		SKIP(return, "AF_QIPCRTR not supported (CONFIG_QRTR=n?)");
	ASSERT_LE(0, self->fd);

	/*
	 * A fresh socket already knows which node it lives on; bind() insists
	 * on being given that same value, so every test needs it.
	 */
	ASSERT_EQ(0, getsockname(self->fd, (struct sockaddr *)&sq, &len));
	self->node = sq.sq_node;
}

FIXTURE_TEARDOWN(qrtr)
{
	if (self->fd >= 0)
		close(self->fd);
}

static int qrtr_bind_port(int fd, __u32 node, __u32 port)
{
	struct sockaddr_qrtr sq = {
		.sq_family = AF_QIPCRTR,
		.sq_node = node,
		.sq_port = port,
	};

	return bind(fd, (struct sockaddr *)&sq, sizeof(sq));
}

/*
 * The port checks below depend on CAP_NET_ADMIN, and selftests usually run as
 * root. Reading and dropping the effective capability lets one run check both
 * sides of the check. The harness forks per test, so a drop stays in that test.
 */
static int net_admin_caps(struct __user_cap_data_struct *data)
{
	struct __user_cap_header_struct hdr = {
		.version = _LINUX_CAPABILITY_VERSION_3,
	};

	return syscall(SYS_capget, &hdr, data);
}

static bool has_net_admin(void)
{
	struct __user_cap_data_struct data[_LINUX_CAPABILITY_U32S_3] = {};

	return !net_admin_caps(data) &&
	       (data[0].effective & (1u << CAP_NET_ADMIN));
}

static int drop_net_admin(void)
{
	struct __user_cap_data_struct data[_LINUX_CAPABILITY_U32S_3] = {};
	struct __user_cap_header_struct hdr = {
		.version = _LINUX_CAPABILITY_VERSION_3,
	};

	if (net_admin_caps(data))
		return -1;
	data[0].effective &= ~(1u << CAP_NET_ADMIN);
	return syscall(SYS_capset, &hdr, data);
}

static __u32 qrtr_port(struct __test_metadata *_metadata, int fd)
{
	struct sockaddr_qrtr sq = {};
	socklen_t len = sizeof(sq);

	ASSERT_EQ(0, getsockname(fd, (struct sockaddr *)&sq, &len));
	return sq.sq_port;
}

/* A socket is unbound until it is bound: getsockname() reports port 0. */
TEST_F(qrtr, getsockname_unbound)
{
	struct sockaddr_qrtr sq = {};
	socklen_t len = sizeof(sq);

	ASSERT_EQ(0, getsockname(self->fd, (struct sockaddr *)&sq, &len));
	EXPECT_EQ(sizeof(sq), (size_t)len);
	EXPECT_EQ(AF_QIPCRTR, sq.sq_family);
	EXPECT_EQ(0u, sq.sq_port);
	/*
	 * A socket is created on the local node, which is never 0. Without
	 * this check a socket left on node 0 would pass every other test,
	 * since they all take the node from getsockname().
	 */
	EXPECT_NE(0u, sq.sq_node);
}

/*
 * bind() requires the address to name the socket's own node. Unlike most
 * families, zero does not mean "any node".
 */
TEST_F(qrtr, bind_foreign_node_rejected)
{
	EXPECT_EQ(-1, qrtr_bind_port(self->fd, self->node + 1, 0));
	EXPECT_EQ(EINVAL, errno);

	if (self->node != 0) {
		EXPECT_EQ(-1, qrtr_bind_port(self->fd, 0, 0));
		EXPECT_EQ(EINVAL, errno);
	}
}

/* A too-short or wrong-family address is rejected. */
TEST_F(qrtr, bind_bad_addr)
{
	struct sockaddr_qrtr sq = {
		.sq_family = AF_QIPCRTR,
		.sq_node = self->node,
		.sq_port = 0,
	};

	EXPECT_EQ(-1, bind(self->fd, (struct sockaddr *)&sq, sizeof(sq) - 1));
	EXPECT_EQ(EINVAL, errno);

	sq.sq_family = AF_INET;
	EXPECT_EQ(-1, bind(self->fd, (struct sockaddr *)&sq, sizeof(sq)));
	EXPECT_EQ(EINVAL, errno);
}

/*
 * Binding port 0 assigns an ephemeral port inside the documented range. Only
 * the lower bound is observable here: the first free port is taken, so the
 * upper bound would need the whole range in use.
 */
TEST_F(qrtr, bind_ephemeral_in_range)
{
	__u32 port;

	ASSERT_EQ(0, qrtr_bind_port(self->fd, self->node, 0));

	port = qrtr_port(_metadata, self->fd);
	EXPECT_LE(QRTR_MIN_EPH_SOCKET, port);
	EXPECT_GE(QRTR_MAX_EPH_SOCKET, port);
}

/*
 * A port at or above the ephemeral range may be claimed by any user, so the
 * bind must succeed even with CAP_NET_ADMIN dropped.
 */
TEST_F(qrtr, bind_unprivileged_port)
{
	const __u32 want = QRTR_MIN_EPH_SOCKET + 0x1000;

	ASSERT_EQ(0, drop_net_admin());
	ASSERT_EQ(0, qrtr_bind_port(self->fd, self->node, want));
	EXPECT_EQ(want, qrtr_port(_metadata, self->fd));
}

/*
 * A port below the ephemeral range requires CAP_NET_ADMIN. With the
 * capability the bind succeeds; after dropping it, a bind just below the
 * range must fail with EACCES. Run as root, both sides are checked.
 */
TEST_F(qrtr, bind_privileged_port)
{
	int other;

	if (has_net_admin()) {
		EXPECT_EQ(0, qrtr_bind_port(self->fd, self->node, 0x100));
		ASSERT_EQ(0, drop_net_admin());
	}

	other = socket(AF_QIPCRTR, SOCK_DGRAM, 0);
	ASSERT_LE(0, other);

	EXPECT_EQ(-1, qrtr_bind_port(other, self->node,
				     QRTR_MIN_EPH_SOCKET - 1));
	EXPECT_EQ(EACCES, errno);

	close(other);
}

/* Two sockets cannot hold the same port. */
TEST_F(qrtr, bind_port_in_use)
{
	const __u32 port = QRTR_MIN_EPH_SOCKET + 0x2000;
	int other;

	ASSERT_EQ(0, qrtr_bind_port(self->fd, self->node, port));

	other = socket(AF_QIPCRTR, SOCK_DGRAM, 0);
	ASSERT_LE(0, other);

	EXPECT_EQ(-1, qrtr_bind_port(other, self->node, port));
	EXPECT_EQ(EADDRINUSE, errno);

	close(other);
}

/*
 * Rebinding is permitted: the socket moves to the new port and releases the
 * old one, which another socket may then take.
 */
TEST_F(qrtr, rebind_moves_port)
{
	const __u32 port_a = QRTR_MIN_EPH_SOCKET + 0x2100;
	const __u32 port_b = QRTR_MIN_EPH_SOCKET + 0x2200;
	int other;

	ASSERT_EQ(0, qrtr_bind_port(self->fd, self->node, port_a));
	ASSERT_EQ(port_a, qrtr_port(_metadata, self->fd));

	ASSERT_EQ(0, qrtr_bind_port(self->fd, self->node, port_b));
	EXPECT_EQ(port_b, qrtr_port(_metadata, self->fd));

	/* The first port must have been released. */
	other = socket(AF_QIPCRTR, SOCK_DGRAM, 0);
	ASSERT_LE(0, other);
	EXPECT_EQ(0, qrtr_bind_port(other, self->node, port_a));
	close(other);
}

/* Binding the port a socket already holds is a no-op, not an error. */
TEST_F(qrtr, rebind_same_port)
{
	const __u32 port = QRTR_MIN_EPH_SOCKET + 0x2300;

	ASSERT_EQ(0, qrtr_bind_port(self->fd, self->node, port));
	EXPECT_EQ(0, qrtr_bind_port(self->fd, self->node, port));
	EXPECT_EQ(port, qrtr_port(_metadata, self->fd));
}

/* A datagram sent to a port on the local node is delivered to that socket. */
TEST_F(qrtr, local_datagram)
{
	struct sockaddr_qrtr peer_addr = {};
	static const char msg[] = "qrtr";
	struct sockaddr_qrtr from = {};
	char buf[sizeof(msg)] = {};
	socklen_t fromlen;
	__u32 self_port;
	int peer;

	peer_addr.sq_family = AF_QIPCRTR;
	peer_addr.sq_node = self->node;
	fromlen = sizeof(from);

	ASSERT_EQ(0, qrtr_bind_port(self->fd, self->node, 0));
	self_port = qrtr_port(_metadata, self->fd);

	peer = socket(AF_QIPCRTR, SOCK_DGRAM, 0);
	ASSERT_LE(0, peer);
	ASSERT_EQ(0, qrtr_bind_port(peer, self->node, 0));
	peer_addr.sq_port = qrtr_port(_metadata, peer);

	ASSERT_EQ((ssize_t)sizeof(msg),
		  sendto(self->fd, msg, sizeof(msg), 0,
			 (struct sockaddr *)&peer_addr, sizeof(peer_addr)));

	ASSERT_EQ((ssize_t)sizeof(msg),
		  recvfrom(peer, buf, sizeof(buf), 0,
			   (struct sockaddr *)&from, &fromlen));

	EXPECT_EQ(0, memcmp(msg, buf, sizeof(msg)));
	EXPECT_EQ(sizeof(from), (size_t)fromlen);
	EXPECT_EQ(AF_QIPCRTR, from.sq_family);
	EXPECT_EQ(self->node, from.sq_node);
	EXPECT_EQ(self_port, from.sq_port);

	close(peer);
}

/* An unbound sender is auto-bound by sendto(), inside the ephemeral range. */
TEST_F(qrtr, autobind_on_send)
{
	struct sockaddr_qrtr peer_addr = {};
	static const char msg[] = "auto";
	__u32 port;
	int peer;

	peer_addr.sq_family = AF_QIPCRTR;
	peer_addr.sq_node = self->node;

	peer = socket(AF_QIPCRTR, SOCK_DGRAM, 0);
	ASSERT_LE(0, peer);
	ASSERT_EQ(0, qrtr_bind_port(peer, self->node, 0));
	peer_addr.sq_port = qrtr_port(_metadata, peer);

	/* self->fd was never bound. */
	ASSERT_EQ(0u, qrtr_port(_metadata, self->fd));

	ASSERT_EQ((ssize_t)sizeof(msg),
		  sendto(self->fd, msg, sizeof(msg), 0,
			 (struct sockaddr *)&peer_addr, sizeof(peer_addr)));

	port = qrtr_port(_metadata, self->fd);
	EXPECT_LE(QRTR_MIN_EPH_SOCKET, port);
	EXPECT_GE(QRTR_MAX_EPH_SOCKET, port);

	close(peer);
}

/* sendto() with a wrong-size or wrong-family address is rejected. */
TEST_F(qrtr, sendto_bad_addr)
{
	static const char msg[] = "x";
	struct sockaddr_qrtr sq = {
		.sq_family = AF_QIPCRTR,
		.sq_node = self->node,
		.sq_port = QRTR_MIN_EPH_SOCKET,
	};

	EXPECT_EQ(-1, sendto(self->fd, msg, sizeof(msg), 0,
			     (struct sockaddr *)&sq, sizeof(sq) - 1));
	EXPECT_EQ(EINVAL, errno);

	sq.sq_family = AF_INET;
	EXPECT_EQ(-1, sendto(self->fd, msg, sizeof(msg), 0,
			     (struct sockaddr *)&sq, sizeof(sq)));
	EXPECT_EQ(EINVAL, errno);
}

TEST_HARNESS_MAIN
