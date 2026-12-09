// SPDX-License-Identifier: GPL-2.0
#include <arpa/inet.h>
#include <errno.h>
#include <inttypes.h>
#include <linux/genetlink.h>
#include <linux/psample.h>
#include <linux/seg6.h>
#include <net/if.h>
#include <netinet/icmp6.h>
#include <netinet/ip6.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "../kselftest.h"

#define NETLINK_BUFFER_SIZE 65536
#define NSEC_PER_MSEC 1000000
#define MSEC_PER_SEC 1000

static void print_timestamp(uint64_t stamp)
{
	uint64_t millis = stamp / NSEC_PER_MSEC;
	time_t seconds = millis / MSEC_PER_SEC;
	char utc[sizeof("YYYY-MM-DDTHH:MM:SS")];
	struct tm tm;

	printf("timestamp=%" PRIu64 " ms", millis);
	if ((uint64_t)seconds == millis / MSEC_PER_SEC &&
	    gmtime_r(&seconds, &tm) &&
	    strftime(utc, sizeof(utc), "%Y-%m-%dT%H:%M:%S", &tm))
		printf(" utc=%s.%03" PRIu64 "Z", utc, millis % MSEC_PER_SEC);
}

static const void *attr_data(const struct nlattr *attr)
{
	return (const char *)attr + NLA_HDRLEN;
}

static unsigned int attr_len(const struct nlattr *attr)
{
	return attr->nla_len - NLA_HDRLEN;
}

static const struct nlattr *next_attr(const void **data, int *len)
{
	const struct nlattr *attr = *data;
	int step;

	if (*len < NLA_HDRLEN || attr->nla_len < NLA_HDRLEN)
		return NULL;
	step = NLA_ALIGN(attr->nla_len);
	if (step > *len)
		return NULL;
	*data = (const char *)*data + step;
	*len -= step;
	return attr;
}

static void parse_attrs(const void *data, int len,
			const struct nlattr **attrs, unsigned int max)
{
	const struct nlattr *attr;

	while ((attr = next_attr(&data, &len))) {
		unsigned int type = attr->nla_type & NLA_TYPE_MASK;

		if (type <= max)
			attrs[type] = attr;
	}
}

static int subscribe(int fd, struct nlmsghdr *reply, size_t size)
{
	struct {
		struct nlmsghdr nlh;
		struct genlmsghdr genl;
		struct nlattr attr;
		char name[NLA_ALIGN(sizeof(PSAMPLE_GENL_NAME))];
	} request = {
		.nlh = {
			.nlmsg_len = sizeof(request),
			.nlmsg_type = GENL_ID_CTRL,
			.nlmsg_flags = NLM_F_REQUEST,
			.nlmsg_seq = 1,
		},
		.genl = { .cmd = CTRL_CMD_GETFAMILY, .version = 1 },
		.attr = {
			.nla_len = NLA_HDRLEN + sizeof(PSAMPLE_GENL_NAME),
			.nla_type = CTRL_ATTR_FAMILY_NAME,
		},
		.name = PSAMPLE_GENL_NAME,
	};

	const struct sockaddr_nl kernel = { .nl_family = AF_NETLINK };
	const struct nlattr *attrs[CTRL_ATTR_MAX + 1] = {};
	const struct nlattr *group;
	const void *groups;
	uint16_t family;
	int len;

	if (sendto(fd, &request, sizeof(request), 0,
		   (const struct sockaddr *)&kernel, sizeof(kernel)) < 0)
		return -errno;

	len = recv(fd, reply, size, 0);
	if (len < 0)
		return -errno;
	if (!NLMSG_OK(reply, len))
		return -EPROTO;

	if (reply->nlmsg_type == NLMSG_ERROR &&
	    reply->nlmsg_len >= NLMSG_LENGTH(sizeof(struct nlmsgerr))) {
		const struct nlmsgerr *err = NLMSG_DATA(reply);

		return err->error ?: -EPROTO;
	}

	if (reply->nlmsg_type != GENL_ID_CTRL ||
	    reply->nlmsg_len < NLMSG_HDRLEN + GENL_HDRLEN)
		return -EPROTO;

	parse_attrs((char *)NLMSG_DATA(reply) + GENL_HDRLEN,
		    reply->nlmsg_len - NLMSG_HDRLEN - GENL_HDRLEN,
		    attrs, CTRL_ATTR_MAX);

	if (!attrs[CTRL_ATTR_FAMILY_ID] || !attrs[CTRL_ATTR_MCAST_GROUPS])
		return -EPROTO;

	memcpy(&family, attr_data(attrs[CTRL_ATTR_FAMILY_ID]), sizeof(family));
	groups = attr_data(attrs[CTRL_ATTR_MCAST_GROUPS]);
	len = attr_len(attrs[CTRL_ATTR_MCAST_GROUPS]);

	while ((group = next_attr(&groups, &len))) {
		const struct nlattr *entry[CTRL_ATTR_MCAST_GRP_MAX + 1] = {};
		const struct nlattr *name, *id;

		parse_attrs(attr_data(group), attr_len(group), entry,
			    CTRL_ATTR_MCAST_GRP_MAX);

		name = entry[CTRL_ATTR_MCAST_GRP_NAME];
		id = entry[CTRL_ATTR_MCAST_GRP_ID];

		if (!name || attr_len(name) != sizeof(PSAMPLE_NL_MCGRP_SAMPLE_NAME) ||
		    memcmp(attr_data(name), PSAMPLE_NL_MCGRP_SAMPLE_NAME,
			   sizeof(PSAMPLE_NL_MCGRP_SAMPLE_NAME)))
			continue;

		if (!id || attr_len(id) != sizeof(uint32_t))
			return -EPROTO;

		if (setsockopt(fd, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP,
			       attr_data(id), attr_len(id)))
			return -errno;

		return family;
	}

	return -EPROTO;
}

static bool check_sample(const struct nlmsghdr *nlh, unsigned int sample)
{
	const struct nlattr *attrs[PSAMPLE_ATTR_TIMESTAMP + 1] = {};
	char src[INET6_ADDRSTRLEN], dst[INET6_ADDRSTRLEN];
	static const char * const expected_sids[] = {
		"cafe::2", "fc00::2", "fc00::1",
	};
	const struct icmp6_hdr *icmp6;
	const struct ipv6_sr_hdr *srh;
	const struct nlattr *data;
	const struct ip6_hdr *ip6;
	unsigned int srh_len, i;
	uint16_t ingress;
	uint64_t stamp;
	bool ok;

	parse_attrs((const char *)NLMSG_DATA(nlh) + GENL_HDRLEN,
		    nlh->nlmsg_len - NLMSG_HDRLEN - GENL_HDRLEN,
		    attrs, PSAMPLE_ATTR_TIMESTAMP);

	data = attrs[PSAMPLE_ATTR_DATA];
	if (!attrs[PSAMPLE_ATTR_IIFINDEX] || !attrs[PSAMPLE_ATTR_TIMESTAMP] ||
	    !data || attr_len(data) < sizeof(*ip6) + sizeof(*srh))
		return false;

	memcpy(&ingress, attr_data(attrs[PSAMPLE_ATTR_IIFINDEX]), sizeof(ingress));
	memcpy(&stamp, attr_data(attrs[PSAMPLE_ATTR_TIMESTAMP]), sizeof(stamp));

	ip6 = attr_data(data);
	srh = (const void *)(ip6 + 1);
	srh_len = (srh->hdrlen + 1) * 8;
	if (ip6->ip6_vfc >> 4 != 6 || ip6->ip6_nxt != IPPROTO_ROUTING ||
	    srh->type != 4 || sizeof(*ip6) + srh_len + sizeof(*icmp6) > attr_len(data) ||
	    sizeof(*srh) + (srh->first_segment + 1) * sizeof(struct in6_addr) > srh_len)
		return false;

	icmp6 = (const void *)((const char *)srh + srh_len);
	inet_ntop(AF_INET6, &ip6->ip6_src, src, sizeof(src));
	inet_ntop(AF_INET6, &ip6->ip6_dst, dst, sizeof(dst));

	printf("in_ifindex=%u ", ingress);
	print_timestamp(stamp);
	printf(" src=%s dst=%s\n", src, dst);

	printf("  SRH next_header=%u hdrlen=%u type=%u segments_left=%u last_entry=%u flags=0x%02x tag=%u\n",
	       srh->nexthdr, srh->hdrlen, srh->type, srh->segments_left,
	       srh->first_segment, srh->flags, ntohs(srh->tag));

	ok = stamp && !strcmp(src, "fd00::1") &&
	     !strcmp(dst, expected_sids[sample]) &&
	     srh->nexthdr == IPPROTO_ICMPV6 &&
	     icmp6->icmp6_type == ICMP6_ECHO_REQUEST &&
	     srh->segments_left == sample && (srh->flags & SR6_FLAG1_OAM) &&
	     srh->first_segment == 2;

	for (i = 0; i <= srh->first_segment; i++) {
		char sid[INET6_ADDRSTRLEN];

		inet_ntop(AF_INET6, &srh->segments[i], sid, sizeof(sid));
		printf("    SID[%u]=%s\n", i, sid);
		if (i < 3 && strcmp(sid, expected_sids[i]))
			ok = false;
	}

	return ok;
}

int main(int argc, char **argv)
{
	const struct timeval timeout = { .tv_sec = 5 };
	union {
		struct nlmsghdr nlh;
		char data[NETLINK_BUFFER_SIZE];
	} buf;
	unsigned int remaining = 2;
	int fd, family;

	fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_GENERIC);
	if (fd < 0 || setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO,
				 &timeout, sizeof(timeout)))
		ksft_exit_fail_msg("Cannot open psample socket: %s\n", strerror(errno));

	family = subscribe(fd, &buf.nlh, sizeof(buf));
	if (family == -ENOENT)
		ksft_exit_skip("psample family unavailable\n");
	if (family < 0)
		ksft_exit_fail_msg("Cannot subscribe to psample: %s\n", strerror(-family));

	printf("Ready\n");
	fflush(stdout);
	while (remaining) {
		const struct nlmsghdr *nlh = &buf.nlh;
		int len = recv(fd, buf.data, sizeof(buf), 0);

		if (len < 0)
			ksft_exit_fail_msg("Receiving psample: %s\n", strerror(errno));

		for (; remaining && NLMSG_OK(nlh, len); nlh = NLMSG_NEXT(nlh, len)) {
			const struct genlmsghdr *genl = NLMSG_DATA(nlh);

			if (nlh->nlmsg_type != family ||
			    nlh->nlmsg_len < NLMSG_HDRLEN + GENL_HDRLEN ||
			    genl->cmd != PSAMPLE_CMD_SAMPLE)
				continue;

			if (!check_sample(nlh, remaining))
				ksft_exit_fail_msg("Unexpected SRv6 OAM sample\n");
			remaining--;
		}
	}

	close(fd);
	return KSFT_PASS;
}
