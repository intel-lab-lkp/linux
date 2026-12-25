// SPDX-License-Identifier: GPL-2.0
/*
 * Helper of test_vxcan_gw.sh: the CAN gateway's netlink interface and raw CAN
 * sockets, so that the test needs nothing but ip(8).
 *
 *   test_vxcan_gw check-raw
 *	exit with 0 when raw CAN sockets are available and with the skip
 *	status of the selftests when the kernel has none
 *   test_vxcan_gw add-job SRC DST [echo]
 *	add a can-gw job that routes frames from SRC to DST
 *   test_vxcan_gw handled SRC DST
 *	print the number of frames that job has handled
 *   test_vxcan_gw deleted SRC DST
 *	print the number of frames that job has deleted at the hop limit
 *   test_vxcan_gw no-jobs
 *	exit with 0 when this namespace has no can-gw jobs
 *   test_vxcan_gw send IF COUNT
 *	send COUNT frames on IF
 *   test_vxcan_gw send-count-rx IF COUNT TIMEOUT_MS
 *	send COUNT frames on IF and print how many frames come in over IF
 *	until it has been quiet for TIMEOUT_MS milliseconds
 */

#include <errno.h>
#include <poll.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/socket.h>
#include <sys/uio.h>
#include <net/if.h>

#include <linux/build_bug.h>
#include <linux/can.h>
#include <linux/can/gw.h>
#include <linux/can/raw.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>

#include "kselftest.h"

#define TEST_CAN_ID 0x123

/* The request for a new job, laid out as in j1939_gw.c. */
struct gw_job_request {
	struct nlmsghdr nh;
	struct rtcanmsg rtcan;
	struct rtattr src_attr;
	__u32 src_ifindex;
	struct rtattr dst_attr;
	__u32 dst_ifindex;
};

static_assert(offsetof(struct gw_job_request, src_attr) ==
	      NLMSG_SPACE(sizeof(struct rtcanmsg)),
	      "the attributes must follow the aligned rtcanmsg");
static_assert(offsetof(struct gw_job_request, dst_attr) ==
	      offsetof(struct gw_job_request, src_attr) +
	      RTA_SPACE(sizeof(__u32)),
	      "the attributes must be packed as netlink aligns them");

struct gw_ack {
	struct nlmsghdr nh;
	struct nlmsgerr err;
};

struct gw_dump_request {
	struct nlmsghdr nh;
	struct rtcanmsg rtcan;
};

/* A receive buffer with the alignment of the netlink headers read from it. */
union gw_dump_reply {
	struct nlmsghdr nh;
	char bytes[8192];
};

static unsigned int ifindex_of(const char *ifname)
{
	unsigned int ifindex = if_nametoindex(ifname);

	if (!ifindex) {
		fprintf(stderr, "%s: no such interface\n", ifname);
		exit(1);
	}

	return ifindex;
}

static int check_raw(void)
{
	int sock = socket(PF_CAN, SOCK_RAW, CAN_RAW);

	if (sock >= 0) {
		close(sock);
		return 0;
	}
	if (errno == EAFNOSUPPORT || errno == EPROTONOSUPPORT) {
		printf("SKIP: no raw CAN sockets (CONFIG_CAN_RAW)\n");
		return KSFT_SKIP;
	}
	perror("CAN socket");

	return 1;
}

static int open_can_socket(const char *ifname)
{
	struct sockaddr_can addr = {
		.can_family = AF_CAN,
		.can_ifindex = ifindex_of(ifname),
	};
	int sock;

	sock = socket(PF_CAN, SOCK_RAW, CAN_RAW);
	if (sock < 0 ||
	    bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		perror("CAN socket");
		exit(1);
	}

	return sock;
}

static int open_netlink_socket(void)
{
	int sock;

	sock = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	if (sock < 0) {
		perror("netlink socket");
		exit(1);
	}

	return sock;
}

static void send_frames(int sock, int count)
{
	struct can_frame frame = {
		.can_id = TEST_CAN_ID,
		.len = 1,
	};
	int i;

	for (i = 0; i < count; i++) {
		frame.data[0] = i;
		if (write(sock, &frame, sizeof(frame)) != sizeof(frame)) {
			perror("write");
			exit(1);
		}
	}
}

/*
 * Count the frames that come in over the interface. A frame that another
 * local socket sent on it is delivered as well and carries MSG_DONTROUTE.
 */
static int count_received(int sock, int timeout_ms)
{
	struct pollfd pfd = {
		.fd = sock,
		.events = POLLIN,
	};
	struct can_frame frame;
	int received = 0;
	int ready;

	for (;;) {
		struct iovec iov = {
			.iov_base = &frame,
			.iov_len = sizeof(frame),
		};
		struct msghdr msg = {
			.msg_iov = &iov,
			.msg_iovlen = 1,
		};

		ready = poll(&pfd, 1, timeout_ms);
		if (ready < 0 && errno == EINTR)
			continue;
		if (ready < 0) {
			perror("poll");
			exit(1);
		}
		if (!ready)
			break;

		if (recvmsg(sock, &msg, 0) < 0) {
			perror("recvmsg");
			exit(1);
		}
		if (!(msg.msg_flags & MSG_DONTROUTE))
			received++;
	}

	return received;
}

static void add_job(const char *src, const char *dst, int echo)
{
	struct gw_job_request req = {
		.nh = {
			.nlmsg_len = sizeof(req),
			.nlmsg_type = RTM_NEWROUTE,
			.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK,
		},
		.rtcan = {
			.can_family = AF_CAN,
			.gwtype = CGW_TYPE_CAN_CAN,
			.flags = echo ? CGW_FLAGS_CAN_ECHO : 0,
		},
		.src_attr = {
			.rta_len = RTA_LENGTH(sizeof(req.src_ifindex)),
			.rta_type = CGW_SRC_IF,
		},
		.src_ifindex = ifindex_of(src),
		.dst_attr = {
			.rta_len = RTA_LENGTH(sizeof(req.dst_ifindex)),
			.rta_type = CGW_DST_IF,
		},
		.dst_ifindex = ifindex_of(dst),
	};
	int sock = open_netlink_socket();
	struct gw_ack ack;
	int len;

	if (send(sock, &req, sizeof(req), 0) < 0) {
		perror("netlink");
		exit(1);
	}
	len = recv(sock, &ack, sizeof(ack), 0);
	if (len < 0) {
		perror("netlink");
		exit(1);
	}
	if (len < (int)sizeof(ack) || ack.nh.nlmsg_type != NLMSG_ERROR) {
		fprintf(stderr, "unexpected answer to the job from %s to %s\n",
			src, dst);
		exit(1);
	}
	if (ack.err.error) {
		fprintf(stderr, "adding the job from %s to %s failed: %s\n",
			src, dst, strerror(-ack.err.error));
		exit(1);
	}

	close(sock);
}

/*
 * Go through a dump of all jobs of this namespace. Return the number of jobs
 * and put one counter of the job from src to dst into *value, which is left
 * alone when there is no such job. The counter is CGW_HANDLED or CGW_DELETED.
 */
static int dump_jobs(__u32 src, __u32 dst, unsigned short counter, long *value)
{
	struct gw_dump_request req = {
		.nh = {
			.nlmsg_len = sizeof(req),
			.nlmsg_type = RTM_GETROUTE,
			.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP,
		},
		.rtcan.can_family = AF_CAN,
	};
	int sock = open_netlink_socket();
	union gw_dump_reply reply;
	int jobs = 0;

	if (send(sock, &req, sizeof(req), 0) < 0) {
		perror("netlink");
		exit(1);
	}

	for (;;) {
		int len = recv(sock, &reply, sizeof(reply), 0);
		struct nlmsghdr *nh = &reply.nh;

		if (len <= 0) {
			perror("netlink");
			exit(1);
		}

		for (; NLMSG_OK(nh, len); nh = NLMSG_NEXT(nh, len)) {
			__u32 job_src = 0, job_dst = 0, job_counter = 0;
			struct rtcanmsg *rtcan = NLMSG_DATA(nh);
			struct rtattr *rta;
			int rta_len;

			if (nh->nlmsg_type == NLMSG_DONE) {
				close(sock);
				return jobs;
			}
			if (nh->nlmsg_type != RTM_NEWROUTE) {
				fprintf(stderr, "cannot dump the jobs\n");
				exit(1);
			}
			/* without can-gw the dump holds the routes of others */
			if (rtcan->can_family != AF_CAN)
				continue;

			rta = (struct rtattr *)((char *)NLMSG_DATA(nh) +
				NLMSG_ALIGN(sizeof(struct rtcanmsg)));
			rta_len = NLMSG_PAYLOAD(nh, sizeof(struct rtcanmsg));
			for (; RTA_OK(rta, rta_len);
			     rta = RTA_NEXT(rta, rta_len)) {
				__u32 data;

				if (RTA_PAYLOAD(rta) != sizeof(data))
					continue;
				memcpy(&data, RTA_DATA(rta), sizeof(data));
				if (rta->rta_type == CGW_SRC_IF)
					job_src = data;
				else if (rta->rta_type == CGW_DST_IF)
					job_dst = data;
				else if (rta->rta_type == counter)
					job_counter = data;
			}

			jobs++;
			if (job_src == src && job_dst == dst)
				*value = job_counter;
		}
	}
}

static void print_counter(const char *src, const char *dst,
			  unsigned short counter)
{
	long value = -1;

	dump_jobs(ifindex_of(src), ifindex_of(dst), counter, &value);
	if (value < 0) {
		fprintf(stderr, "no job from %s to %s\n", src, dst);
		exit(1);
	}
	printf("%ld\n", value);
}

int main(int argc, char **argv)
{
	if (argc == 2 && !strcmp(argv[1], "check-raw")) {
		return check_raw();
	} else if ((argc == 4 || (argc == 5 && !strcmp(argv[4], "echo"))) &&
		   !strcmp(argv[1], "add-job")) {
		add_job(argv[2], argv[3], argc == 5);
	} else if (argc == 4 && !strcmp(argv[1], "handled")) {
		print_counter(argv[2], argv[3], CGW_HANDLED);
	} else if (argc == 4 && !strcmp(argv[1], "deleted")) {
		print_counter(argv[2], argv[3], CGW_DELETED);
	} else if (argc == 2 && !strcmp(argv[1], "no-jobs")) {
		long unused;

		return dump_jobs(0, 0, CGW_HANDLED, &unused) ? 1 : 0;
	} else if (argc == 4 && !strcmp(argv[1], "send")) {
		send_frames(open_can_socket(argv[2]), atoi(argv[3]));
	} else if (argc == 5 && !strcmp(argv[1], "send-count-rx")) {
		int rx_sock = open_can_socket(argv[2]);

		send_frames(open_can_socket(argv[2]), atoi(argv[3]));
		printf("%d\n", count_received(rx_sock, atoi(argv[4])));
	} else {
		fprintf(stderr,
			"usage: %s check-raw | add-job SRC DST [echo] |\n"
			"       handled SRC DST | deleted SRC DST | no-jobs |\n"
			"       send IF COUNT | send-count-rx IF COUNT TIMEOUT_MS\n",
			argv[0]);
		return 1;
	}

	return 0;
}
