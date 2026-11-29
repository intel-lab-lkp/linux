// SPDX-License-Identifier: GPL-2.0
/*
 * Helper for xfrm_iptfs_truesize.sh. Addresses are IPv4 or IPv6.
 *   out|in SRC DST
 *        add one side of an IP-TFS SA from SRC to DST, with AES-GCM and a
 *        zero key, and a policy for packets to DST through it
 *   send DST COUNT SIZE...
 *        send COUNT times one datagram of each SIZE to DST, port 5000, one
 *        per millisecond, allowing fragmentation
 *   queue
 *        let the datagrams for port 5000 queue up without reading them
 *        until none has arrived for 3 s; pass if the socket was charged at
 *        least the bytes it held
 *   wire NETNS DEV TAP
 *        copy every frame that arrives on DEV in NETNS into a new tap
 *        device TAP, here, which gives skbs with a page fragment head
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/if_packet.h>
#include <linux/if_tun.h>
#include <linux/rtnetlink.h>
#include <linux/sock_diag.h>
#include <linux/xfrm.h>
#include <net/if.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include "../kselftest.h"

static char buf[65536];
static struct nlmsghdr *nh = (void *)buf;

/* Start a request with a payload of len bytes and return the payload. */
static void *request(int type, int flags, int len)
{
	memset(buf, 0, 4096);
	nh->nlmsg_type = type;
	nh->nlmsg_flags = NLM_F_REQUEST | flags;
	nh->nlmsg_len = NLMSG_LENGTH(len);
	return NLMSG_DATA(nh);
}

/* Append an attribute with len bytes of data and return the data. */
static void *attr(int type, int len)
{
	struct rtattr *a = (void *)buf + NLMSG_ALIGN(nh->nlmsg_len);

	a->rta_type = type;
	a->rta_len = RTA_LENGTH(len);
	nh->nlmsg_len = NLMSG_ALIGN(nh->nlmsg_len) + RTA_ALIGN(a->rta_len);
	return RTA_DATA(a);
}

/* Send the request and read the reply into buf. Return 0 or -errno. */
static int talk(int nl)
{
	if (send(nl, buf, nh->nlmsg_len, 0) < 0 ||
	    recv(nl, buf, sizeof(buf), 0) < 0)
		return -errno;
	if (nh->nlmsg_type == NLMSG_ERROR)
		return ((struct nlmsgerr *)NLMSG_DATA(nh))->error;
	return 0;
}

/* Parse an IPv4 or IPv6 address into a, return its family or 0. */
static int addr(const char *s, xfrm_address_t *a)
{
	memset(a, 0, sizeof(*a));
	if (inet_pton(AF_INET, s, &a->a4) == 1)
		return AF_INET;
	if (inet_pton(AF_INET6, s, a->a6) == 1)
		return AF_INET6;
	return 0;
}

/* Add one side of the SA and its policy. Return 0 or -errno. */
static int add_sa(char **argv)
{
	struct xfrm_lifetime_cfg unlimited = {
		.soft_byte_limit = XFRM_INF, .hard_byte_limit = XFRM_INF,
		.soft_packet_limit = XFRM_INF, .hard_packet_limit = XFRM_INF,
	};
	int nl = socket(AF_NETLINK, SOCK_RAW, NETLINK_XFRM);
	int out = !strcmp(argv[1], "out"), family, err, len;
	struct xfrm_userpolicy_info *pol;
	struct xfrm_usersa_info *sa;
	struct xfrm_algo_aead *aead;
	struct xfrm_user_tmpl *tmpl;
	xfrm_address_t src, dst;
	struct rtattr *a;

	family = addr(argv[2], &src);
	if (nl < 0 || !family || addr(argv[3], &dst) != family)
		return -EINVAL;
	sa = request(XFRM_MSG_NEWSA, NLM_F_ACK, sizeof(*sa));
	sa->id.daddr = dst;
	sa->id.spi = htonl(0x1000);
	sa->id.proto = IPPROTO_ESP;
	sa->saddr = src;
	sa->family = family;
	sa->mode = XFRM_MODE_IPTFS;
	sa->lft = unlimited;
	*(__u8 *)attr(XFRMA_SA_DIR, 1) = out ? XFRM_SA_DIR_OUT : XFRM_SA_DIR_IN;
	aead = attr(XFRMA_ALG_AEAD, sizeof(*aead) + 20);
	strcpy(aead->alg_name, "rfc4106(gcm(aes))");
	aead->alg_key_len = 160;
	aead->alg_icv_len = 128;
	/* pack the inner packets into outer ones, splitting many of them */
	if (out)
		*(__u32 *)attr(XFRMA_IPTFS_INIT_DELAY, 4) = 5000;
	err = talk(nl);
	if (err)
		return err;

	/*
	 * A kernel without IP-TFS may accept the SA and then warn on its
	 * first packet: the SA is IP-TFS only if the kernel reports its
	 * IP-TFS options.
	 */
	request(XFRM_MSG_GETSA, NLM_F_DUMP, 0);
	err = talk(nl);
	if (err)
		return err;
	a = (void *)buf + NLMSG_SPACE(sizeof(*sa));
	len = nh->nlmsg_len - NLMSG_SPACE(sizeof(*sa));
	for (; RTA_OK(a, len); a = RTA_NEXT(a, len))
		if (a->rta_type >= XFRMA_IPTFS_DROP_TIME &&
		    a->rta_type <= XFRMA_IPTFS_PKT_SIZE)
			break;
	if (!RTA_OK(a, len))
		return -ENOPROTOOPT;

	pol = request(XFRM_MSG_NEWPOLICY, NLM_F_ACK, sizeof(*pol));
	pol->sel.family = family;
	pol->sel.daddr = dst;
	pol->sel.prefixlen_d = family == AF_INET ? 32 : 128;
	pol->lft = unlimited;
	pol->dir = out ? XFRM_POLICY_OUT : XFRM_POLICY_IN;
	tmpl = attr(XFRMA_TMPL, sizeof(*tmpl));
	tmpl->id.daddr = dst;
	tmpl->id.proto = IPPROTO_ESP;
	tmpl->saddr = src;
	tmpl->family = family;
	tmpl->mode = XFRM_MODE_IPTFS;
	tmpl->aalgos = ~0;
	tmpl->ealgos = ~0;
	tmpl->calgos = ~0;
	return talk(nl);
}

static int cmd_send(int argc, char **argv)
{
	struct sockaddr_in6 to6 = { .sin6_family = AF_INET6, .sin6_port = htons(5000) };
	struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(5000) };
	int count = atoi(argv[3]), i, j, size, udp, val = IP_PMTUDISC_DONT;
	int salen = sizeof(to);
	void *sa = &to;

	if (inet_pton(AF_INET, argv[2], &to.sin_addr) == 1) {
		udp = socket(AF_INET, SOCK_DGRAM, 0);
		setsockopt(udp, IPPROTO_IP, IP_MTU_DISCOVER, &val, sizeof(val));
	} else if (inet_pton(AF_INET6, argv[2], &to6.sin6_addr) == 1) {
		udp = socket(AF_INET6, SOCK_DGRAM, 0);
		sa = &to6;
		salen = sizeof(to6);
	} else {
		return KSFT_FAIL;
	}
	for (j = 0; j < count; j++) {
		for (i = 4; i < argc; i++) {
			size = atoi(argv[i]);
			if (sendto(udp, buf, size, 0, sa, salen) != size) {
				perror("sendto");
				return KSFT_FAIL;
			}
		}
		usleep(1000);
	}
	return KSFT_PASS;
}

static int sock(void)
{
	struct sockaddr_in6 addr = { .sin6_family = AF_INET6, .sin6_port = htons(5000) };
	int udp = socket(AF_INET6, SOCK_DGRAM, 0), val = 0;

	setsockopt(udp, IPPROTO_IPV6, IPV6_V6ONLY, &val, sizeof(val));
	val = 32 << 20;
	setsockopt(udp, SOL_SOCKET, SO_RCVBUFFORCE, &val, sizeof(val));
	if (bind(udp, (void *)&addr, sizeof(addr)))
		exit(KSFT_FAIL);
	return udp;
}

static unsigned int rmem(int udp)
{
	__u32 mem[SK_MEMINFO_VARS];
	socklen_t len = sizeof(mem);

	if (getsockopt(udp, SOL_SOCKET, SO_MEMINFO, mem, &len))
		exit(KSFT_FAIL);
	return mem[SK_MEMINFO_RMEM_ALLOC];
}

static int cmd_queue(void)
{
	unsigned int charged, last = 0, quiet = 0;
	long long bytes = 0;
	int udp = sock(), n = 0, len;

	/* wait for the queue to stop growing */
	while (quiet < 30) {
		usleep(100000);
		charged = rmem(udp);
		quiet = charged == last ? quiet + 1 : 0;
		last = charged;
	}
	while ((len = recv(udp, buf, sizeof(buf), MSG_DONTWAIT)) >= 0) {
		bytes += len;
		n++;
	}
	printf("%d datagrams of %lld bytes in all were charged %u bytes\n",
	       n, bytes, charged);
	return n && charged >= bytes ? KSFT_PASS : KSFT_FAIL;
}

static int cmd_wire(char **argv)
{
	struct sockaddr_ll sll = { .sll_family = AF_PACKET,
				   .sll_protocol = htons(ETH_P_ALL) };
	int tap = open("/dev/net/tun", O_RDWR | O_NONBLOCK);
	int ns = open(argv[2], O_RDONLY);
	struct ifreq ifr = { };
	socklen_t slen;
	int pkt, len;

	if (tap < 0 || ns < 0 || setns(ns, CLONE_NEWNET)) {
		perror("wire");
		return KSFT_FAIL;
	}
	pkt = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
	sll.sll_ifindex = if_nametoindex(argv[3]);
	if (pkt < 0 || !sll.sll_ifindex || bind(pkt, (void *)&sll, sizeof(sll))) {
		perror(argv[3]);
		return KSFT_FAIL;
	}
	/*
	 * The tap appears in the namespace the helper started in, where
	 * /dev/net/tun was opened.
	 */
	ifr.ifr_flags = IFF_TAP | IFF_NO_PI;
	strncpy(ifr.ifr_name, argv[4], IFNAMSIZ - 1);
	if (ioctl(tap, TUNSETIFF, &ifr)) {
		perror("TUNSETIFF");
		return KSFT_FAIL;
	}
	for (;;) {
		slen = sizeof(sll);
		len = recvfrom(pkt, buf, sizeof(buf), 0, (void *)&sll, &slen);
		if (len < 0)
			return KSFT_FAIL;
		if (sll.sll_pkttype == PACKET_OUTGOING)
			continue;
		/* A nonblocking write: tun builds an skb with a page frag head. */
		if (write(tap, buf, len) < 0 && errno != EIO)
			return KSFT_FAIL;
	}
}

int main(int argc, char **argv)
{
	int err;

	if (argc == 4 && (!strcmp(argv[1], "out") || !strcmp(argv[1], "in"))) {
		err = add_sa(argv);
		if (err) {
			printf("SKIP: no IP-TFS SA: %s\n", strerror(-err));
			return KSFT_SKIP;
		}
		return KSFT_PASS;
	}
	if (argc >= 5 && !strcmp(argv[1], "send"))
		return cmd_send(argc, argv);
	if (argc == 2 && !strcmp(argv[1], "queue"))
		return cmd_queue();
	if (argc == 5 && !strcmp(argv[1], "wire"))
		return cmd_wire(argv);
	fprintf(stderr, "%s: unknown command, see the comment at its top\n", argv[0]);
	return KSFT_FAIL;
}
