// SPDX-License-Identifier: GPL-2.0

#include <arpa/inet.h>
#include <linux/net_tstamp.h>
#include <linux/errqueue.h>
#include <net/if.h>
#include <netinet/tcp.h>
#include <poll.h>

#include "../../kselftest_harness.h"

#ifndef IPPROTO_MPTCP
#define IPPROTO_MPTCP 262
#endif

struct listener {
	int fd;
	union {
		struct sockaddr sa;
		struct sockaddr_in v4;
		struct sockaddr_in6 v6;
	} addr;
	socklen_t addrlen;
};

FIXTURE(sockopt) {
	struct listener server;
};

FIXTURE_VARIANT(sockopt) {
	int family;
};

FIXTURE_VARIANT_ADD(sockopt, ipv4) {
	.family = AF_INET,
};

FIXTURE_VARIANT_ADD(sockopt, ipv6) {
	.family = AF_INET6,
};

FIXTURE_SETUP(sockopt)
{
	self->server.fd = socket(variant->family, SOCK_STREAM, IPPROTO_MPTCP);
	if (self->server.fd < 0 && (errno == EPROTONOSUPPORT ||
				   errno == ENOPROTOOPT || errno == EAFNOSUPPORT))
		SKIP(return, "MPTCP unavailable for address family %d", variant->family);
	ASSERT_GE(self->server.fd, 0);

	if (variant->family == AF_INET) {
		self->server.addr.v4.sin_family = AF_INET;
		self->server.addr.v4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		self->server.addrlen = sizeof(self->server.addr.v4);
	} else {
		self->server.addr.v6.sin6_family = AF_INET6;
		self->server.addr.v6.sin6_addr = in6addr_loopback;
		self->server.addrlen = sizeof(self->server.addr.v6);
	}
}

FIXTURE_TEARDOWN(sockopt)
{
	if (self->server.fd >= 0)
		close(self->server.fd);
}

static void start_listener(struct __test_metadata *_metadata,
			   struct listener *server)
{
	ASSERT_EQ(bind(server->fd, &server->addr.sa, server->addrlen), 0);
	ASSERT_EQ(listen(server->fd, 1), 0);
	ASSERT_EQ(getsockname(server->fd, &server->addr.sa, &server->addrlen), 0);
}

static void connect_pair(struct __test_metadata *_metadata,
			 struct listener *server, int protocol,
			 int *client, int *child)
{
	int accepted_proto;
	socklen_t len = sizeof(accepted_proto);

	*client = socket(server->addr.sa.sa_family, SOCK_STREAM, protocol);
	ASSERT_GE(*client, 0);
	ASSERT_EQ(connect(*client, &server->addr.sa, server->addrlen), 0);
	*child = accept(server->fd, NULL, NULL);
	ASSERT_GE(*child, 0);
	ASSERT_EQ(getsockopt(*child, SOL_SOCKET, SO_PROTOCOL, &accepted_proto, &len), 0);
	ASSERT_EQ(accepted_proto, protocol);
}

TEST_F(sockopt, linger)
{
	static const struct linger cases[] = {
		{ .l_onoff = 1, .l_linger = 7 },
		{ .l_onoff = 1, .l_linger = 0 },
		{ .l_onoff = 0 },
	};
	int child, client;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		struct linger got;
		socklen_t len = sizeof(got);
		char buf;

		ASSERT_EQ(setsockopt(self->server.fd, SOL_SOCKET, SO_LINGER,
				     &cases[i], sizeof(cases[i])), 0);
		if (!i)
			start_listener(_metadata, &self->server);

		/* A fallback child inherits its options from the TCP listener. */
		connect_pair(_metadata, &self->server, IPPROTO_TCP, &client, &child);
		ASSERT_EQ(getsockopt(child, SOL_SOCKET, SO_LINGER, &got, &len), 0);
		ASSERT_EQ(len, sizeof(got));
		ASSERT_EQ(got.l_onoff, cases[i].l_onoff);
		if (got.l_onoff)
			ASSERT_EQ(got.l_linger, cases[i].l_linger);
		close(child);

		if (cases[i].l_onoff && !cases[i].l_linger) {
			ASSERT_EQ(read(client, &buf, 1), -1);
			ASSERT_EQ(errno, ECONNRESET);
		} else {
			ASSERT_EQ(read(client, &buf, 1), 0);
		}
		close(client);
	}
}

TEST_F(sockopt, congestion)
{
	static const char reno[] = "reno";
	static const char invalid[] = "no-such-tcp-cc";
	int child, client;
	char name[32];
	socklen_t len;

	/* Exercise an existing TCP subflow and verify its fallback child. */
	start_listener(_metadata, &self->server);
	ASSERT_EQ(setsockopt(self->server.fd, IPPROTO_TCP, TCP_CONGESTION,
			     reno, sizeof(reno)), 0);
	ASSERT_EQ(setsockopt(self->server.fd, IPPROTO_TCP, TCP_CONGESTION,
			     invalid, sizeof(invalid)), -1);
	ASSERT_EQ(errno, ENOENT);

	connect_pair(_metadata, &self->server, IPPROTO_TCP, &client, &child);
	len = sizeof(name);
	ASSERT_EQ(getsockopt(child, IPPROTO_TCP, TCP_CONGESTION, name, &len), 0);
	ASSERT_STREQ(name, reno);
	close(child);
	close(client);
}

TEST_F(sockopt, rx_timestamp)
{
	const struct so_timestamping opt = {
		.flags = SOF_TIMESTAMPING_SOFTWARE | SOF_TIMESTAMPING_RX_SOFTWARE,
	};
	int child, client;
	char byte = 't';
	unsigned int i;

	start_listener(_metadata, &self->server);
	for (i = 0; i < 2; i++) {
		union {
			struct cmsghdr align;
			char buf[CMSG_SPACE(sizeof(struct scm_timestamping64))];
		} control;
		struct iovec iov = { .iov_base = &byte, .iov_len = 1 };
		struct msghdr msg = {
			.msg_iov = &iov,
			.msg_iovlen = 1,
			.msg_control = control.buf,
			.msg_controllen = sizeof(control.buf),
		};
		struct scm_timestamping64 ts;
		struct cmsghdr *cmsg;
		socklen_t optlen = i ? sizeof(opt) : sizeof(opt.flags);

		connect_pair(_metadata, &self->server, IPPROTO_MPTCP, &client, &child);
		ASSERT_EQ(setsockopt(child, SOL_SOCKET, SO_TIMESTAMPING_NEW, &opt, optlen), 0);
		ASSERT_EQ(write(client, &byte, 1), 1);
		ASSERT_EQ(recvmsg(child, &msg, 0), 1);
		ASSERT_EQ(msg.msg_flags & MSG_CTRUNC, 0);
		cmsg = CMSG_FIRSTHDR(&msg);
		ASSERT_NE(cmsg, NULL);
		ASSERT_EQ(cmsg->cmsg_level, SOL_SOCKET);
		ASSERT_EQ(cmsg->cmsg_type, SO_TIMESTAMPING_NEW);
		ASSERT_EQ(cmsg->cmsg_len, CMSG_LEN(sizeof(ts)));
		memcpy(&ts, CMSG_DATA(cmsg), sizeof(ts));
		ASSERT_GT(ts.ts[0].tv_sec, 0);
		ASSERT_GE(ts.ts[0].tv_nsec, 0);
		ASSERT_LT(ts.ts[0].tv_nsec, 1000000000);
		close(child);
		close(client);
	}
}

TEST_F(sockopt, defer_accept)
{
	struct pollfd pfd = { .fd = self->server.fd, .events = POLLIN };
	int client, child, timeout = 10;
	char byte = 'x';

	ASSERT_EQ(setsockopt(self->server.fd, IPPROTO_TCP, TCP_DEFER_ACCEPT,
			     &timeout, sizeof(timeout)), 0);
	start_listener(_metadata, &self->server);
	client = socket(variant->family, SOCK_STREAM, IPPROTO_TCP);
	ASSERT_GE(client, 0);
	ASSERT_EQ(connect(client, &self->server.addr.sa, self->server.addrlen), 0);

	/* The TCP handshake alone should not wake the MPTCP listener. */
	ASSERT_EQ(poll(&pfd, 1, 100), 0);
	ASSERT_EQ(write(client, &byte, 1), 1);
	ASSERT_EQ(poll(&pfd, 1, 5000), 1);
	ASSERT_EQ(pfd.revents, POLLIN);
	child = accept(self->server.fd, NULL, NULL);
	ASSERT_GE(child, 0);
	ASSERT_EQ(read(child, &byte, 1), 1);
	ASSERT_EQ(byte, 'x');
	close(child);
	close(client);
}

static int read_int_opt(struct __test_metadata *_metadata, int fd, int level, int opt)
{
	int val;
	socklen_t len = sizeof(val);

	ASSERT_EQ(getsockopt(fd, level, opt, &val, &len), 0);
	ASSERT_EQ(len, sizeof(val));
	return val;
}

TEST_F(sockopt, freebind)
{
	int level = variant->family == AF_INET ? IPPROTO_IP : IPPROTO_IPV6;
	int opt = variant->family == AF_INET ? IP_FREEBIND : IPV6_FREEBIND;
	int child, client, on = 1;

	ASSERT_EQ(setsockopt(self->server.fd, level, opt, &on, sizeof(on)), 0);
	start_listener(_metadata, &self->server);
	connect_pair(_metadata, &self->server, IPPROTO_TCP, &client, &child);
	ASSERT_EQ(read_int_opt(_metadata, child, level, opt), 1);
	close(child);
	close(client);
}

TEST_F(sockopt, v6only)
{
	struct sockaddr_in6 mapped = { .sin6_family = AF_INET6 };
	int on = 1;

	if (variant->family != AF_INET6)
		SKIP(return, "IPv6 only");

	ASSERT_EQ(inet_pton(AF_INET6, "::ffff:127.0.0.1", &mapped.sin6_addr), 1);
	ASSERT_EQ(setsockopt(self->server.fd, IPPROTO_IPV6, IPV6_V6ONLY,
			     &on, sizeof(on)), 0);
	ASSERT_EQ(read_int_opt(_metadata, self->server.fd, IPPROTO_IPV6, IPV6_V6ONLY), 1);
	ASSERT_EQ(bind(self->server.fd, (struct sockaddr *)&mapped, sizeof(mapped)), -1);
	ASSERT_EQ(errno, EINVAL);
}

static void check_bound_device(struct __test_metadata *_metadata,
			       struct listener *server)
{
	int client, child;
	socklen_t len;
	char name[IFNAMSIZ];

	start_listener(_metadata, server);
	connect_pair(_metadata, server, IPPROTO_TCP, &client, &child);
	len = sizeof(name);
	ASSERT_EQ(getsockopt(child, SOL_SOCKET, SO_BINDTODEVICE, name, &len), 0);
	ASSERT_STREQ(name, "lo");
	ASSERT_EQ(read_int_opt(_metadata, child, SOL_SOCKET, SO_BINDTOIFINDEX),
		  if_nametoindex("lo"));
	close(child);
	close(client);
}

TEST_F(sockopt, bind_to_ifindex)
{
	int ifindex = if_nametoindex("lo");

	ASSERT_GT(ifindex, 0);
	ASSERT_EQ(setsockopt(self->server.fd, SOL_SOCKET, SO_BINDTOIFINDEX,
			     &ifindex, sizeof(ifindex)), 0);
	check_bound_device(_metadata, &self->server);
}

TEST_F(sockopt, bind_to_device)
{
	ASSERT_EQ(setsockopt(self->server.fd, SOL_SOCKET, SO_BINDTODEVICE,
			     "lo", sizeof("lo")), 0);
	check_bound_device(_metadata, &self->server);
}

TEST_F(sockopt, debug)
{
	int on = 1, client, child;

	start_listener(_metadata, &self->server);
	if (setsockopt(self->server.fd, SOL_SOCKET, SO_DEBUG, &on, sizeof(on))) {
		ASSERT_EQ(errno, EACCES);
		SKIP(return, "SO_DEBUG needs CAP_NET_ADMIN in the initial user namespace");
	}
	connect_pair(_metadata, &self->server, IPPROTO_TCP, &client, &child);
	ASSERT_EQ(read_int_opt(_metadata, child, SOL_SOCKET, SO_DEBUG), 1);
	close(child);
	close(client);
}

TEST_F(sockopt, priority_and_incoming_cpu)
{
	static const int opts[] = { SO_PRIORITY, SO_INCOMING_CPU };
	unsigned int i;

	start_listener(_metadata, &self->server);
	for (i = 0; i < ARRAY_SIZE(opts); i++) {
		int value = 2;

		ASSERT_EQ(setsockopt(self->server.fd, SOL_SOCKET, opts[i],
				     &value, sizeof(value)), 0);
		ASSERT_EQ(read_int_opt(_metadata, self->server.fd, SOL_SOCKET, opts[i]), value);
	}
}

TEST_F(sockopt, buffer_sizes)
{
	static const int opts[] = { SO_SNDBUF, SO_RCVBUF };
	int child, client, size = 8192;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(opts); i++)
		ASSERT_EQ(setsockopt(self->server.fd, SOL_SOCKET, opts[i],
				     &size, sizeof(size)), 0);
	start_listener(_metadata, &self->server);
	connect_pair(_metadata, &self->server, IPPROTO_TCP, &client, &child);
	for (i = 0; i < ARRAY_SIZE(opts); i++)
		ASSERT_EQ(read_int_opt(_metadata, child, SOL_SOCKET, opts[i]),
			  read_int_opt(_metadata, self->server.fd, SOL_SOCKET, opts[i]));
	close(child);
	close(client);
}

TEST_HARNESS_MAIN
