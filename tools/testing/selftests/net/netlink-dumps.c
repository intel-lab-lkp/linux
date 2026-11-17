// SPDX-License-Identifier: GPL-2.0

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>

#include <linux/genetlink.h>
#include <linux/neighbour.h>
#include <linux/netdevice.h>
#include <linux/netlink.h>
#include <linux/mqueue.h>
#include <linux/rtnetlink.h>

#include "kselftest_harness.h"

#include <ynl.h>

struct ext_ack {
	int err;

	__u32 attr_offs;
	__u32 miss_type;
	__u32 miss_nest;
	const char *str;
};

enum get_ea_ret {
	ERROR = -1,
	NO_CTRL = 0,
	FOUND_DONE,
	FOUND_ERR,
	FOUND_EXTACK,
};

static enum get_ea_ret
nl_get_extack(char *buf, size_t n, struct ext_ack *ea)
{
	enum get_ea_ret ret = NO_CTRL;
	const struct nlmsghdr *nlh;
	const struct nlattr *attr;
	ssize_t rem;

	for (rem = n; rem > 0; NLMSG_NEXT(nlh, rem)) {
		nlh = (struct nlmsghdr *)&buf[n - rem];
		if (!NLMSG_OK(nlh, rem))
			return ERROR;

		if (nlh->nlmsg_type == NLMSG_ERROR)
			ret = FOUND_ERR;
		else if (nlh->nlmsg_type == NLMSG_DONE)
			ret = FOUND_DONE;
		else
			continue;

		ea->err = -*(int *)NLMSG_DATA(nlh);

		if (!(nlh->nlmsg_flags & NLM_F_ACK_TLVS))
			return ret;

		ynl_attr_for_each(attr, nlh, sizeof(int)) {
			switch (ynl_attr_type(attr)) {
			case NLMSGERR_ATTR_OFFS:
				ea->attr_offs = ynl_attr_get_u32(attr);
				break;
			case NLMSGERR_ATTR_MISS_TYPE:
				ea->miss_type = ynl_attr_get_u32(attr);
				break;
			case NLMSGERR_ATTR_MISS_NEST:
				ea->miss_nest = ynl_attr_get_u32(attr);
				break;
			case NLMSGERR_ATTR_MSG:
				ea->str = ynl_attr_get_str(attr);
				break;
			}
		}

		return FOUND_EXTACK;
	}

	return ret;
}

static const struct {
	struct nlmsghdr nlhdr;
	struct ndmsg ndm;
	struct nlattr ahdr;
	__u32 val;
} dump_neigh_bad = {
	.nlhdr = {
		.nlmsg_len	= sizeof(dump_neigh_bad),
		.nlmsg_type	= RTM_GETNEIGH,
		.nlmsg_flags	= NLM_F_REQUEST | NLM_F_ACK | NLM_F_DUMP,
		.nlmsg_seq	= 1,
	},
	.ndm = {
		.ndm_family	= 123,
	},
	.ahdr = {
		.nla_len	= 4 + 4,
		.nla_type	= NDA_FLAGS_EXT,
	},
	.val = -1, // should fail MASK validation
};

TEST(dump_extack)
{
	int netlink_sock;
	int i, cnt, ret;
	char buf[8192];
	int one = 1;
	ssize_t n;

	netlink_sock = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	ASSERT_GE(netlink_sock, 0);

	n = setsockopt(netlink_sock, SOL_NETLINK, NETLINK_CAP_ACK,
		       &one, sizeof(one));
	ASSERT_EQ(n, 0);
	n = setsockopt(netlink_sock, SOL_NETLINK, NETLINK_EXT_ACK,
		       &one, sizeof(one));
	ASSERT_EQ(n, 0);
	n = setsockopt(netlink_sock, SOL_NETLINK, NETLINK_GET_STRICT_CHK,
		       &one, sizeof(one));
	ASSERT_EQ(n, 0);

	/* Dump so many times we fill up the buffer */
	cnt = 80;
	for (i = 0; i < cnt; i++) {
		n = send(netlink_sock, &dump_neigh_bad,
			 sizeof(dump_neigh_bad), 0);
		ASSERT_EQ(n, sizeof(dump_neigh_bad));
	}

	/* Read out the ENOBUFS */
	n = recv(netlink_sock, buf, sizeof(buf), MSG_DONTWAIT);
	EXPECT_EQ(n, -1);
	EXPECT_EQ(errno, ENOBUFS);

	ret = NO_CTRL;
	for (i = 0; i < cnt; i++) {
		struct ext_ack ea = {};

		n = recv(netlink_sock, buf, sizeof(buf), MSG_DONTWAIT);
		if (n < 0) {
			ASSERT_GE(i, 10);
			break;
		}
		ASSERT_GE(n, (ssize_t)sizeof(struct nlmsghdr));

		ret = nl_get_extack(buf, n, &ea);
		/* Once we fill the buffer we'll see one ENOBUFS followed
		 * by a number of EBUSYs. Then the last recv() will finally
		 * trigger and complete the dump.
		 */
		if (ret == FOUND_ERR && (ea.err == ENOBUFS || ea.err == EBUSY))
			continue;
		EXPECT_EQ(ret, FOUND_EXTACK);
		EXPECT_EQ(ea.err, EINVAL);
		EXPECT_EQ(ea.attr_offs,
			  sizeof(struct nlmsghdr) + sizeof(struct ndmsg));
	}
	/* Make sure last message was a full DONE+extack */
	EXPECT_EQ(ret, FOUND_EXTACK);
}

static const struct {
	struct nlmsghdr nlhdr;
	struct genlmsghdr genlhdr;
	struct nlattr ahdr;
	__u16 val;
	__u16 pad;
} dump_policies = {
	.nlhdr = {
		.nlmsg_len	= sizeof(dump_policies),
		.nlmsg_type	= GENL_ID_CTRL,
		.nlmsg_flags	= NLM_F_REQUEST | NLM_F_ACK | NLM_F_DUMP,
		.nlmsg_seq	= 1,
	},
	.genlhdr = {
		.cmd		= CTRL_CMD_GETPOLICY,
		.version	= 2,
	},
	.ahdr = {
		.nla_len	= 6,
		.nla_type	= CTRL_ATTR_FAMILY_ID,
	},
	.val = GENL_ID_CTRL,
	.pad = 0,
};

// Sanity check for the test itself, make sure the dump doesn't fit in one msg
TEST(test_sanity)
{
	int netlink_sock;
	char buf[8192];
	ssize_t n;

	netlink_sock = socket(AF_NETLINK, SOCK_RAW, NETLINK_GENERIC);
	ASSERT_GE(netlink_sock, 0);

	n = send(netlink_sock, &dump_policies, sizeof(dump_policies), 0);
	ASSERT_EQ(n, sizeof(dump_policies));

	n = recv(netlink_sock, buf, sizeof(buf), MSG_DONTWAIT);
	ASSERT_GE(n, (ssize_t)sizeof(struct nlmsghdr));

	n = recv(netlink_sock, buf, sizeof(buf), MSG_DONTWAIT);
	ASSERT_GE(n, (ssize_t)sizeof(struct nlmsghdr));

	close(netlink_sock);
}

TEST(close_in_progress)
{
	int netlink_sock;
	ssize_t n;

	netlink_sock = socket(AF_NETLINK, SOCK_RAW, NETLINK_GENERIC);
	ASSERT_GE(netlink_sock, 0);

	n = send(netlink_sock, &dump_policies, sizeof(dump_policies), 0);
	ASSERT_EQ(n, sizeof(dump_policies));

	close(netlink_sock);
}

TEST(close_with_ref)
{
	char cookie[NOTIFY_COOKIE_LEN] = {};
	int netlink_sock, mq_fd;
	struct sigevent sigev;
	ssize_t n;

	netlink_sock = socket(AF_NETLINK, SOCK_RAW, NETLINK_GENERIC);
	ASSERT_GE(netlink_sock, 0);

	n = send(netlink_sock, &dump_policies, sizeof(dump_policies), 0);
	ASSERT_EQ(n, sizeof(dump_policies));

	mq_fd = syscall(__NR_mq_open, "sed", O_CREAT | O_WRONLY, 0600, 0);
	ASSERT_GE(mq_fd, 0);

	memset(&sigev, 0, sizeof(sigev));
	sigev.sigev_notify		= SIGEV_THREAD;
	sigev.sigev_value.sival_ptr	= cookie;
	sigev.sigev_signo		= netlink_sock;

	syscall(__NR_mq_notify, mq_fd, &sigev);

	close(netlink_sock);

	// give mqueue time to fire
	usleep(100 * 1000);
}

static int if_set_up(int sock, const char *name, bool up)
{
	struct ifreq ifr = {};

	strcpy(ifr.ifr_name, name);
	if (ioctl(sock, SIOCGIFFLAGS, &ifr))
		return -1;
	if (up)
		ifr.ifr_flags |= IFF_UP;
	else
		ifr.ifr_flags &= ~IFF_UP;
	return ioctl(sock, SIOCSIFFLAGS, &ifr);
}

static const struct {
	struct nlmsghdr nlhdr;
	struct ifinfomsg ifm;
} dump_links = {
	.nlhdr = {
		.nlmsg_len	= sizeof(dump_links),
		.nlmsg_type	= RTM_GETLINK,
		.nlmsg_flags	= NLM_F_REQUEST | NLM_F_ACK | NLM_F_DUMP,
		.nlmsg_seq	= 1,
	},
	.ifm = {
		.ifi_family	= AF_UNSPEC,
	},
};

// A dump started while a notification is still queued must make progress
// for a reader which peeks before reading, like libnl does
TEST(dump_with_queued_ntf)
{
	struct sockaddr_nl addr = {
		.nl_family	= AF_NETLINK,
		.nl_groups	= RTMGRP_LINK,
	};
	int netlink_sock, inet_sock, i, ret, links = 0;
	int rcvbuf = 2048;
	bool done = false;
	char buf[32768];
	ssize_t n;

	ret = unshare(CLONE_NEWNET);
	if (ret && errno == EPERM)
		SKIP(return, "Needs CAP_SYS_ADMIN for a netns");
	ASSERT_EQ(ret, 0);

	inet_sock = socket(AF_INET, SOCK_DGRAM, 0);
	ASSERT_GE(inet_sock, 0);
	netlink_sock = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	ASSERT_GE(netlink_sock, 0);
	ASSERT_EQ(setsockopt(netlink_sock, SOL_SOCKET, SO_RCVBUF,
			     &rcvbuf, sizeof(rcvbuf)), 0);
	ASSERT_EQ(bind(netlink_sock, (struct sockaddr *)&addr,
		       sizeof(addr)), 0);

	// A large read makes the kernel attempt large dump skbs
	ASSERT_EQ(if_set_up(inet_sock, "lo", true), 0);
	n = recv(netlink_sock, buf, sizeof(buf), 0);
	ASSERT_GE(n, (ssize_t)sizeof(struct nlmsghdr));

	// Leave one notification queued, then start the dump
	ASSERT_EQ(if_set_up(inet_sock, "lo", false), 0);
	n = send(netlink_sock, &dump_links, sizeof(dump_links), 0);
	ASSERT_EQ(n, sizeof(dump_links));

	for (i = 0; i < 100 && !done; i++) {
		struct nlmsghdr *nlh;

		n = recv(netlink_sock, buf, sizeof(buf),
			 MSG_PEEK | MSG_TRUNC | MSG_DONTWAIT);
		if (n < 0)
			continue;
		n = recv(netlink_sock, buf, sizeof(buf), MSG_DONTWAIT);
		if (n < 0)
			continue;

		for (nlh = (struct nlmsghdr *)buf; NLMSG_OK(nlh, n);
		     nlh = NLMSG_NEXT(nlh, n)) {
			if (nlh->nlmsg_seq != dump_links.nlhdr.nlmsg_seq)
				continue;
			if (nlh->nlmsg_type == NLMSG_ERROR)
				EXPECT_EQ(*(int *)NLMSG_DATA(nlh), 0);
			if (nlh->nlmsg_type == RTM_NEWLINK)
				links++;
			if (nlh->nlmsg_type == NLMSG_DONE) {
				EXPECT_EQ(*(int *)NLMSG_DATA(nlh), 0);
				done = true;
			}
		}
	}
	EXPECT_TRUE(done);
	EXPECT_GE(links, 1);

	close(netlink_sock);
	close(inet_sock);
}

#define BIG_RT_TABLE	100
#define BIG_RT_IFINDEX	100
#define BIG_RT4_NH	400
#define BIG_RT6_NH	500

static const struct {
	struct nlmsghdr nlhdr;
	struct ifinfomsg ifm;
	struct nlattr name_hdr;
	char name[8];
	struct nlattr linkinfo_hdr;
	struct nlattr kind_hdr;
	char kind[8];
} new_dummy = {
	.nlhdr = {
		.nlmsg_len	= sizeof(new_dummy),
		.nlmsg_type	= RTM_NEWLINK,
		.nlmsg_flags	= NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE |
				  NLM_F_EXCL,
		.nlmsg_seq	= 1,
	},
	.ifm = {
		.ifi_family	= AF_UNSPEC,
		.ifi_index	= BIG_RT_IFINDEX,
	},
	.name_hdr = {
		.nla_len	= 4 + sizeof("dummy0"),
		.nla_type	= IFLA_IFNAME,
	},
	.name = "dummy0",
	.linkinfo_hdr = {
		.nla_len	= 4 + 4 + 8,
		.nla_type	= IFLA_LINKINFO,
	},
	.kind_hdr = {
		.nla_len	= 4 + sizeof("dummy"),
		.nla_type	= IFLA_INFO_KIND,
	},
	.kind = "dummy",
};

struct rtnexthop4 {
	struct rtnexthop rtnh;
	struct nlattr gw_hdr;
	__u8 gw[4];
};

static struct {
	struct nlmsghdr nlhdr;
	struct rtmsg rtm;
	struct nlattr dst_hdr;
	__u8 dst[4];
	struct nlattr table_hdr;
	__u32 table;
	struct nlattr mp_hdr;
	struct rtnexthop4 nh[BIG_RT4_NH];
} new_route4 = {
	.nlhdr = {
		.nlmsg_len	= sizeof(new_route4),
		.nlmsg_type	= RTM_NEWROUTE,
		.nlmsg_flags	= NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE |
				  NLM_F_EXCL,
		.nlmsg_seq	= 1,
	},
	.rtm = {
		.rtm_family	= AF_INET,
		.rtm_dst_len	= 24,
		.rtm_protocol	= RTPROT_STATIC,
		.rtm_scope	= RT_SCOPE_UNIVERSE,
		.rtm_type	= RTN_UNICAST,
	},
	.dst_hdr = {
		.nla_len	= 4 + 4,
		.nla_type	= RTA_DST,
	},
	.dst = { 198, 51, 100, 0 },
	.table_hdr = {
		.nla_len	= 4 + 4,
		.nla_type	= RTA_TABLE,
	},
	.table = BIG_RT_TABLE,
	.mp_hdr = {
		.nla_len	= 4 + sizeof(new_route4.nh),
		.nla_type	= RTA_MULTIPATH,
	},
};

struct rtnexthop6 {
	struct rtnexthop rtnh;
	struct nlattr gw_hdr;
	__u8 gw[16];
};

static struct {
	struct nlmsghdr nlhdr;
	struct rtmsg rtm;
	struct nlattr dst_hdr;
	__u8 dst[16];
	struct nlattr table_hdr;
	__u32 table;
	struct nlattr mp_hdr;
	struct rtnexthop6 nh[BIG_RT6_NH];
} new_route6 = {
	.nlhdr = {
		.nlmsg_len	= sizeof(new_route6),
		.nlmsg_type	= RTM_NEWROUTE,
		.nlmsg_flags	= NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE |
				  NLM_F_EXCL,
		.nlmsg_seq	= 1,
	},
	.rtm = {
		.rtm_family	= AF_INET6,
		.rtm_dst_len	= 64,
		.rtm_protocol	= RTPROT_STATIC,
		.rtm_scope	= RT_SCOPE_UNIVERSE,
		.rtm_type	= RTN_UNICAST,
	},
	.dst_hdr = {
		.nla_len	= 4 + 16,
		.nla_type	= RTA_DST,
	},
	.dst = { 0x20, 0x01, 0x0d, 0xb8 }, // 2001:db8::/64
	.table_hdr = {
		.nla_len	= 4 + 4,
		.nla_type	= RTA_TABLE,
	},
	.table = BIG_RT_TABLE,
	.mp_hdr = {
		.nla_len	= 4 + sizeof(new_route6.nh),
		.nla_type	= RTA_MULTIPATH,
	},
};

static struct {
	struct nlmsghdr nlhdr;
	struct rtmsg rtm;
} dump_routes = {
	.nlhdr = {
		.nlmsg_len	= sizeof(dump_routes),
		.nlmsg_type	= RTM_GETROUTE,
		.nlmsg_flags	= NLM_F_REQUEST | NLM_F_DUMP,
		.nlmsg_seq	= 2,
	},
	.rtm = {
		.rtm_table	= BIG_RT_TABLE,
	},
};

static int nl_request_ack(int sock, const void *req, size_t len)
{
	struct nlmsghdr *nlh;
	char buf[4096];
	ssize_t n;

	if (send(sock, req, len, 0) != (ssize_t)len)
		return -errno;
	n = recv(sock, buf, sizeof(buf), 0);
	if (n < 0)
		return -errno;
	nlh = (struct nlmsghdr *)buf;
	if (!NLMSG_OK(nlh, n) || nlh->nlmsg_type != NLMSG_ERROR)
		return -EPROTO;
	return *(int *)NLMSG_DATA(nlh);
}

// Dump table BIG_RT_TABLE on a fresh socket, so the first dump skb is
// small, and count routes. The table holds only one route, too large for
// that skb. Returns the status from NLMSG_DONE or NLMSG_ERROR.
static int dump_big_table(struct __test_metadata *_metadata, int family,
			  int *routes)
{
	int netlink_sock, i, ret = 1;
	char buf[32768];
	int one = 1;
	ssize_t n;

	netlink_sock = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	ASSERT_GE(netlink_sock, 0);
	ASSERT_EQ(setsockopt(netlink_sock, SOL_NETLINK, NETLINK_GET_STRICT_CHK,
			     &one, sizeof(one)), 0);

	dump_routes.rtm.rtm_family = family;
	n = send(netlink_sock, &dump_routes, sizeof(dump_routes), 0);
	ASSERT_EQ(n, sizeof(dump_routes));

	*routes = 0;
	for (i = 0; i < 100 && ret > 0; i++) {
		struct nlmsghdr *nlh;

		n = recv(netlink_sock, buf, sizeof(buf), 0);
		ASSERT_GE(n, 0);

		for (nlh = (struct nlmsghdr *)buf; NLMSG_OK(nlh, n);
		     nlh = NLMSG_NEXT(nlh, n)) {
			if (nlh->nlmsg_type == RTM_NEWROUTE)
				(*routes)++;
			if (nlh->nlmsg_type == NLMSG_DONE ||
			    nlh->nlmsg_type == NLMSG_ERROR) {
				ret = *(int *)NLMSG_DATA(nlh);
				break;
			}
		}
	}
	EXPECT_LE(ret, 0);

	close(netlink_sock);
	return ret;
}

// A route that doesn't fit in the first dump skb must either be dumped or
// end the dump with EMSGSIZE. It must not end the dump as if complete.
TEST(dump_large_route)
{
	int netlink_sock, inet_sock, i, ret, routes;
	int one = 1;

	ret = unshare(CLONE_NEWNET);
	if (ret && errno == EPERM)
		SKIP(return, "Needs CAP_SYS_ADMIN for a netns");
	ASSERT_EQ(ret, 0);

	inet_sock = socket(AF_INET, SOCK_DGRAM, 0);
	ASSERT_GE(inet_sock, 0);
	netlink_sock = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	ASSERT_GE(netlink_sock, 0);

	// Without this an error ACK echoes the whole request back, which
	// does not fit in the buffer in nl_request_ack(), hiding the errno.
	ASSERT_EQ(setsockopt(netlink_sock, SOL_NETLINK, NETLINK_CAP_ACK,
			     &one, sizeof(one)), 0);

	ret = nl_request_ack(netlink_sock, &new_dummy, sizeof(new_dummy));
	if (ret == -EOPNOTSUPP)
		SKIP(return, "Needs CONFIG_DUMMY");
	ASSERT_EQ(ret, 0);
	ASSERT_EQ(if_set_up(inet_sock, "lo", true), 0);
	ASSERT_EQ(if_set_up(inet_sock, "dummy0", true), 0);

	for (i = 0; i < BIG_RT4_NH; i++) {
		struct rtnexthop4 *nh = &new_route4.nh[i];

		// Gateways make each dumped nexthop larger, so fewer
		// kernel side fib_nh entries are needed to overflow the
		// first dump skb. RTNH_F_ONLINK avoids needing a route
		// to reach them.
		nh->rtnh.rtnh_len = sizeof(*nh);
		nh->rtnh.rtnh_flags = RTNH_F_ONLINK;
		nh->rtnh.rtnh_ifindex = BIG_RT_IFINDEX;
		nh->gw_hdr.nla_len = sizeof(nh->gw_hdr) + sizeof(nh->gw);
		nh->gw_hdr.nla_type = RTA_GATEWAY;
		nh->gw[0] = 198; // 198.18.x.x, unique per nexthop
		nh->gw[1] = 18;
		nh->gw[2] = (i + 1) >> 8;
		nh->gw[3] = (i + 1) & 0xff;
	}
	ASSERT_EQ(nl_request_ack(netlink_sock, &new_route4,
				 sizeof(new_route4)), 0);

	for (i = 0; i < BIG_RT6_NH; i++) {
		struct rtnexthop6 *nh = &new_route6.nh[i];

		nh->rtnh.rtnh_len = sizeof(*nh);
		nh->rtnh.rtnh_ifindex = BIG_RT_IFINDEX;
		nh->gw_hdr.nla_len = sizeof(nh->gw_hdr) + sizeof(nh->gw);
		nh->gw_hdr.nla_type = RTA_GATEWAY;
		nh->gw[0] = 0xfe; // fe80::<i + 1>
		nh->gw[1] = 0x80;
		nh->gw[14] = (i + 1) >> 8;
		nh->gw[15] = (i + 1) & 0xff;
	}
	ASSERT_EQ(nl_request_ack(netlink_sock, &new_route6,
				 sizeof(new_route6)), 0);

	// A socket remembers the largest read done on it and uses that
	// for later dump skbs, so dump on fresh sockets to keep the
	// first dump skb at NLMSG_GOODSIZE.
	close(netlink_sock);

	ret = dump_big_table(_metadata, AF_INET, &routes);
	if (ret != -EMSGSIZE)
		EXPECT_EQ(routes, 1);

	ret = dump_big_table(_metadata, AF_INET6, &routes);
	if (ret != -EMSGSIZE)
		EXPECT_EQ(routes, 1);

	close(inet_sock);
}

TEST_HARNESS_MAIN
