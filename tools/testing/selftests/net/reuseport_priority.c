// SPDX-License-Identifier: GPL-2.0
/* Copyright 2026 Google LLC */

#define _GNU_SOURCE
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sched.h>
#include <sys/socket.h>

#include "../kselftest_harness.h"

static const __u32 in4addr_any = INADDR_ANY;
static const __u32 in4addr_loopback = INADDR_LOOPBACK;
static const __u32 in4addr_vrf = (192U << 24) | (0U << 16) | (2U << 8) | 1U;
static const struct in6_addr in6addr_v4mapped_any = {
	.s6_addr = {
		0, 0, 0, 0,
		0, 0, 0, 0,
		0, 0, 255, 255,
		0, 0, 0, 0
	}
};
static const struct in6_addr in6addr_v4mapped_loopback = {
	.s6_addr = {
		0, 0, 0, 0,
		0, 0, 0, 0,
		0, 0, 255, 255,
		127, 0, 0, 1
	}
};
static const struct in6_addr in6addr_v4mapped_vrf = {
	.s6_addr = {
		0, 0, 0, 0,
		0, 0, 0, 0,
		0, 0, 255, 255,
		192, 0, 2, 1
	}
};
static const struct in6_addr in6addr_vrf = {
	.s6_addr = {
		0x20, 0x01, 0x0d, 0xb8,
		0, 0, 0, 0,
		0, 0, 0, 0,
		0, 0, 0, 1
	}
};

#define MAX_SERVERS 8
#define NR_CLIENTS 100

struct bind_addr {
	socklen_t addrlen;
	union {
		struct sockaddr addr;
		struct sockaddr_in addr4;
		struct sockaddr_in6 addr6;
	};
};

struct bind_attr {
	sa_family_t family;
	const void *addr;
	const char *dev;
};

FIXTURE(reuseport_priority)
{
	int fd[MAX_SERVERS];
	struct bind_addr src[MAX_SERVERS];
	struct bind_addr dst;
	unsigned short port;
	int client_ifindex;
};

FIXTURE_VARIANT(reuseport_priority)
{
	int nr_servers;
	struct bind_attr src[MAX_SERVERS]; /* highest to lowest priority */
	struct bind_attr dst;
	bool vrf;
};

FIXTURE_VARIANT_ADD(reuseport_priority, v4)
{
	.nr_servers = 8,
	.src = {
		{ .family = AF_INET,  .addr = &in4addr_loopback,          .dev = "lo", },
		{ .family = AF_INET6, .addr = &in6addr_v4mapped_loopback, .dev = "lo", },
		{ .family = AF_INET,  .addr = &in4addr_loopback,          .dev = NULL, },
		{ .family = AF_INET6, .addr = &in6addr_v4mapped_loopback, .dev = NULL, },
		{ .family = AF_INET,  .addr = &in4addr_any,               .dev = "lo", },
		{ .family = AF_INET6, .addr = &in6addr_any,               .dev = "lo", },
		{ .family = AF_INET,  .addr = &in4addr_any,               .dev = NULL, },
		{ .family = AF_INET6, .addr = &in6addr_any,               .dev = NULL, },
	},
	.dst = { .family = AF_INET, .addr = &in4addr_loopback, }
};

FIXTURE_VARIANT_ADD(reuseport_priority, v4_mapped_any)
{
	.nr_servers = 4,
	.src = {
		{ .family = AF_INET,  .addr = &in4addr_any,          .dev = "lo", },
		{ .family = AF_INET6, .addr = &in6addr_v4mapped_any, .dev = "lo", },
		{ .family = AF_INET,  .addr = &in4addr_any,          .dev = NULL, },
		{ .family = AF_INET6, .addr = &in6addr_v4mapped_any, .dev = NULL, },
	},
	.dst = { .family = AF_INET, .addr = &in4addr_loopback, }
};

FIXTURE_VARIANT_ADD(reuseport_priority, v6)
{
	.nr_servers = 4,
	.src = {
		{ .family = AF_INET6, .addr = &in6addr_loopback, .dev = "lo", },
		{ .family = AF_INET6, .addr = &in6addr_loopback, .dev = NULL, },
		{ .family = AF_INET6, .addr = &in6addr_any,      .dev = "lo", },
		{ .family = AF_INET6, .addr = &in6addr_any,      .dev = NULL, },
	},
	.dst = { .family = AF_INET6, .addr = &in6addr_loopback, }
};

FIXTURE_VARIANT_ADD(reuseport_priority, vrf_v4)
{
	.nr_servers = 8,
	.src = {
		{ .family = AF_INET,  .addr = &in4addr_vrf,          .dev = "vrf1", },
		{ .family = AF_INET6, .addr = &in6addr_v4mapped_vrf, .dev = "vrf1", },
		{ .family = AF_INET,  .addr = &in4addr_vrf,          .dev = NULL,   },
		{ .family = AF_INET6, .addr = &in6addr_v4mapped_vrf, .dev = NULL,   },
		{ .family = AF_INET,  .addr = &in4addr_any,          .dev = "vrf1", },
		{ .family = AF_INET6, .addr = &in6addr_any,          .dev = "vrf1", },
		{ .family = AF_INET,  .addr = &in4addr_any,          .dev = NULL,   },
		{ .family = AF_INET6, .addr = &in6addr_any,          .dev = NULL,   },
	},
	.dst = { .family = AF_INET, .addr = &in4addr_vrf, .dev = "vrf1", },
	.vrf = true,
};

FIXTURE_VARIANT_ADD(reuseport_priority, vrf_v4_mapped_any)
{
	.nr_servers = 4,
	.src = {
		{ .family = AF_INET,  .addr = &in4addr_any,          .dev = "vrf1", },
		{ .family = AF_INET6, .addr = &in6addr_v4mapped_any, .dev = "vrf1", },
		{ .family = AF_INET,  .addr = &in4addr_any,          .dev = NULL,   },
		{ .family = AF_INET6, .addr = &in6addr_v4mapped_any, .dev = NULL,   },
	},
	.dst = { .family = AF_INET, .addr = &in4addr_vrf, .dev = "vrf1", },
	.vrf = true,
};

FIXTURE_VARIANT_ADD(reuseport_priority, vrf_v6)
{
	.nr_servers = 4,
	.src = {
		{ .family = AF_INET6, .addr = &in6addr_vrf, .dev = "vrf1", },
		{ .family = AF_INET6, .addr = &in6addr_vrf, .dev = NULL,   },
		{ .family = AF_INET6, .addr = &in6addr_any, .dev = "vrf1", },
		{ .family = AF_INET6, .addr = &in6addr_any, .dev = NULL,   },
	},
	.dst = { .family = AF_INET6, .addr = &in6addr_vrf, .dev = "vrf1", },
	.vrf = true,
};

static void write_sysctl(struct __test_metadata *_metadata,
			 const char *filename, const char *val)
{
	int fd, len, ret;

	fd = open(filename, O_WRONLY);
	ASSERT_NE(-1, fd);

	len = strlen(val);
	ret = write(fd, val, len);
	ASSERT_EQ(len, ret);

	close(fd);
}

static void setup_vrf(struct __test_metadata *_metadata)
{
	ASSERT_EQ(0, system("ip link add vrf1 type vrf table 10"));
	ASSERT_EQ(0, system("ip link set vrf1 up"));
	ASSERT_EQ(0, system("ip addr add 192.0.2.1/24 dev vrf1"));
	ASSERT_EQ(0, system("ip addr add 2001:db8::1/64 dev vrf1 nodad"));

	write_sysctl(_metadata, "/proc/sys/net/ipv4/tcp_l3mdev_accept", "1");
	write_sysctl(_metadata, "/proc/sys/net/ipv4/ip_nonlocal_bind", "1");
	write_sysctl(_metadata, "/proc/sys/net/ipv6/ip_nonlocal_bind", "1");
}

static void setup_addr(struct bind_addr *addr,
		       const void *addr_const, int family)
{
	if (family == AF_INET) {
		struct sockaddr_in *addr4 = &addr->addr4;
		const __u32 *addr4_const = addr_const;

		addr4->sin_family = AF_INET;
		addr4->sin_port = htons(0);
		addr4->sin_addr.s_addr = htonl(*addr4_const);

		addr->addrlen = sizeof(struct sockaddr_in);
	} else {
		struct sockaddr_in6 *addr6 = &addr->addr6;
		const struct in6_addr *addr6_const = addr_const;

		addr6->sin6_family = AF_INET6;
		addr6->sin6_port = htons(0);
		addr6->sin6_addr = *addr6_const;

		addr->addrlen = sizeof(struct sockaddr_in6);
	}
}

FIXTURE_SETUP(reuseport_priority)
{
	int i;

	for (i = 0; i < MAX_SERVERS; i++)
		self->fd[i] = -1;

	ASSERT_EQ(0, unshare(CLONE_NEWNET));
	ASSERT_EQ(0, system("ip link set lo up"));

	if (variant->vrf)
		setup_vrf(_metadata);

	self->port = 0;

	if (variant->dst.dev) {
		self->client_ifindex = if_nametoindex(variant->dst.dev);
		ASSERT_NE(0, self->client_ifindex);
	} else {
		self->client_ifindex = 0;
	}

	for (i = 0; i < variant->nr_servers; i++)
		setup_addr(&self->src[i], variant->src[i].addr,
			   variant->src[i].family);

	setup_addr(&self->dst, variant->dst.addr, variant->dst.family);
}

FIXTURE_TEARDOWN(reuseport_priority)
{
	int i;

	for (i = 0; i < variant->nr_servers; i++) {
		if (self->fd[i] >= 0)
			close(self->fd[i]);
	}
}

static void create_listener(struct __test_metadata *_metadata,
			    FIXTURE_DATA(reuseport_priority) *self,
			    const FIXTURE_VARIANT(reuseport_priority) *variant,
			    int idx)
{
	const struct bind_attr *attr = &variant->src[idx];
	struct bind_addr *addr = &self->src[idx];
	int fd, err;

	fd = socket(addr->addr.sa_family, SOCK_STREAM | SOCK_NONBLOCK, 0);
	ASSERT_LE(0, fd);

	if (attr->dev) {
		int ifindex = if_nametoindex(attr->dev);

		ASSERT_NE(0, ifindex);

		err = setsockopt(fd, SOL_SOCKET, SO_BINDTOIFINDEX,
				 &ifindex, sizeof(ifindex));
		ASSERT_EQ(0, err);
	}

	err = setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &(int){1}, sizeof(int));
	ASSERT_EQ(0, err);

	addr->addr4.sin_port = self->port;

	err = bind(fd, &addr->addr, addr->addrlen);
	ASSERT_EQ(0, err);

	err = listen(fd, -1);
	ASSERT_EQ(0, err);

	if (!self->port) {
		err = getsockname(fd, &addr->addr, &addr->addrlen);
		ASSERT_EQ(0, err);

		self->port = addr->addr4.sin_port;
		ASSERT_NE(0, self->port);
	}

	self->fd[idx] = fd;
}

static void create_clients(struct __test_metadata *_metadata,
			   FIXTURE_DATA(reuseport_priority) *self)
{
	int i;

	self->dst.addr4.sin_port = self->port;

	for (i = 0; i < NR_CLIENTS; i++) {
		int fd, err;

		fd = socket(self->dst.addr.sa_family, SOCK_STREAM, 0);
		ASSERT_LE(0, fd);

		if (self->client_ifindex) {
			err = setsockopt(fd, SOL_SOCKET, SO_BINDTOIFINDEX,
					 &self->client_ifindex,
					 sizeof(self->client_ifindex));
			ASSERT_EQ(0, err);
		}

		err = connect(fd, &self->dst.addr, self->dst.addrlen);
		ASSERT_EQ(0, err);

		close(fd);
	}
}

static void accept_connections(struct __test_metadata *_metadata,
			       FIXTURE_DATA(reuseport_priority) *self,
			       int active, int nr_servers)
{
	struct pollfd pfd = {
		.fd = self->fd[active],
		.events = POLLIN,
	};
	int i, fd, err;

	for (i = 0; i < NR_CLIENTS; i++) {
		err = poll(&pfd, 1, 1000);
		ASSERT_EQ(1, err);

		fd = accept(self->fd[active], NULL, NULL);
		ASSERT_LE(0, fd);

		close(fd);
	}

	for (i = active + 1; i < nr_servers; i++) {
		fd = accept(self->fd[i], NULL, NULL);
		ASSERT_EQ(-1, fd);
		ASSERT_EQ(EAGAIN, errno);
	}
}

static void verify_priority(struct __test_metadata *_metadata,
			    FIXTURE_DATA(reuseport_priority) *self,
			    const FIXTURE_VARIANT(reuseport_priority) *variant)
{
	int i;

	for (i = 0; i < variant->nr_servers; i++) {
		create_clients(_metadata, self);
		accept_connections(_metadata, self, i, variant->nr_servers);

		close(self->fd[i]);
		self->fd[i] = -1;
	}
}

TEST_F(reuseport_priority, ascending_order)
{
	int i;

	for (i = 0; i < variant->nr_servers; i++)
		create_listener(_metadata, self, variant, i);

	verify_priority(_metadata, self, variant);
}

TEST_F(reuseport_priority, descending_order)
{
	int i;

	for (i = variant->nr_servers - 1; i >= 0; i--)
		create_listener(_metadata, self, variant, i);

	verify_priority(_metadata, self, variant);
}

TEST_F(reuseport_priority, interleaved_order)
{
	int i;

	for (i = 0; i < variant->nr_servers; i += 2)
		create_listener(_metadata, self, variant, i);

	for (i = 1; i < variant->nr_servers; i += 2)
		create_listener(_metadata, self, variant, i);

	verify_priority(_metadata, self, variant);
}

TEST_HARNESS_MAIN
