// SPDX-License-Identifier: GPL-2.0-only
/* Standalone CBS notifier regression test. Run as root. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/if_tun.h>
#include <linux/pkt_sched.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <netpacket/packet.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "kselftest.h"

#define DEV "cbstest0"
#define CONTROL_DEV "cbscontrol0"
#define COUNT 200
#define SIZE 1500
#define CMD(...) run((char *const[]){__VA_ARGS__, NULL})

static void fail(const char *what)
{
	perror(what);
	exit(KSFT_FAIL);
}

static bool have_command(const char *name)
{
	const char *env_path = getenv("PATH");
	char *path, *saved, *dir;
	bool found = false;

	if (!env_path)
		env_path = "/sbin:/usr/sbin:/bin:/usr/bin";

	path = strdup(env_path);
	if (!path)
		fail("strdup");

	for (dir = strtok_r(path, ":", &saved); dir;
	     dir = strtok_r(NULL, ":", &saved)) {
		char full[PATH_MAX];

		snprintf(full, sizeof(full), "%s/%s", dir, name);
		if (!access(full, X_OK)) {
			found = true;
			break;
		}
	}

	free(path);
	return found;
}

static void run(char *const argv[])
{
	pid_t pid = fork();
	int status;

	if (pid < 0)
		fail("fork");
	if (!pid) {
		execvp(argv[0], argv);
		fail(argv[0]);
	}
	if (waitpid(pid, &status, 0) != pid)
		fail("waitpid");
	if (!WIFEXITED(status) || WEXITSTATUS(status)) {
		fprintf(stderr, "command failed: %s\n", argv[0]);
		exit(KSFT_FAIL);
	}
}

static struct rtattr *add_attr(struct nlmsghdr *nh, unsigned short type,
			       const void *data, unsigned short len)
{
	struct rtattr *attr = (void *)nh + NLMSG_ALIGN(nh->nlmsg_len);

	attr->rta_type = type;
	attr->rta_len = RTA_LENGTH(len);
	if (len)
		memcpy(RTA_DATA(attr), data, len);
	nh->nlmsg_len = NLMSG_ALIGN(nh->nlmsg_len) + RTA_ALIGN(attr->rta_len);
	return attr;
}

/* Probe the kernel errno before treating any actual tc command failure as fatal. */
static void require_qdisc(const char *kind)
{
	struct {
		struct nlmsghdr nh;
		struct tcmsg tc;
		char attrs[128];
	} req = {
		.nh.nlmsg_len = NLMSG_LENGTH(sizeof(struct tcmsg)),
		.nh.nlmsg_type = RTM_NEWQDISC,
		.nh.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_EXCL,
		.nh.nlmsg_seq = 1,
		.tc.tcm_family = AF_UNSPEC,
		.tc.tcm_parent = TC_H_ROOT,
		.tc.tcm_handle = 0x10000,
	};
	struct sockaddr_nl addr = {.nl_family = AF_NETLINK};
	union {
		struct nlmsghdr nh;
		char buf[512];
	} reply;
	struct pollfd pfd = {.events = POLLIN};
	struct nlmsgerr *error;
	ssize_t len;
	int fd;

	req.tc.tcm_ifindex = if_nametoindex(DEV);
	if (!req.tc.tcm_ifindex)
		fail("prerequisite device");
	add_attr(&req.nh, TCA_KIND, kind, strlen(kind) + 1);
	if (!strcmp(kind, "cbs")) {
		struct tc_cbs_qopt opt = {
			.hicredit = 750,
			.locredit = -750,
			.idleslope = 50000,
			.sendslope = -50000,
		};
		struct rtattr *options = add_attr(&req.nh, TCA_OPTIONS, NULL, 0);

		add_attr(&req.nh, TCA_CBS_PARMS, &opt, sizeof(opt));
		options->rta_len = (void *)&req + req.nh.nlmsg_len - (void *)options;
	} else {
		struct tc_prio_qopt opt = {.bands = 3};

		add_attr(&req.nh, TCA_OPTIONS, &opt, sizeof(opt));
	}
	fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	if (fd < 0)
		fail("prerequisite netlink socket");
	if (sendto(fd, &req, req.nh.nlmsg_len, 0,
		   (struct sockaddr *)&addr, sizeof(addr)) != req.nh.nlmsg_len)
		fail("prerequisite qdisc request");
	pfd.fd = fd;
	if (poll(&pfd, 1, 5000) <= 0) {
		errno = ETIMEDOUT;
		fail("prerequisite qdisc timeout");
	}
	len = recv(fd, &reply, sizeof(reply), 0);
	if (len < 0)
		fail("prerequisite qdisc reply");
	close(fd);
	if (len < (ssize_t)NLMSG_LENGTH(sizeof(*error)) ||
	    reply.nh.nlmsg_len < NLMSG_LENGTH(sizeof(*error)) ||
	    reply.nh.nlmsg_len > len ||
	    reply.nh.nlmsg_type != NLMSG_ERROR || reply.nh.nlmsg_seq != 1) {
		errno = EPROTO;
		fail("prerequisite qdisc reply");
	}
	error = NLMSG_DATA(&reply.nh);
	if (error->error == -ENOENT || error->error == -EOPNOTSUPP) {
		ksft_print_msg("needs %s qdisc support\n", kind);
		exit(KSFT_SKIP);
	}
	if (error->error) {
		errno = -error->error;
		fail("prerequisite qdisc creation");
	}
	CMD("tc", "qdisc", "del", "dev", DEV, "root");
}

static void configure_cbs(char *verb, int band)
{
	char parent[16], handle[16];

	snprintf(parent, sizeof(parent), "1:%d", band);
	snprintf(handle, sizeof(handle), "%d0:", band);
	CMD("tc", "qdisc", verb, "dev", DEV, "parent", parent,
	    "handle", handle, "cbs", "idleslope", "50000",
	    "sendslope", "-50000", "hicredit", "750",
	    "locredit", "-750", "offload", "0");
}

struct sender {
	int fd;
	unsigned char frame[SIZE];
	int error;
};

static void *send_frames(void *arg)
{
	struct sender *tx = arg;
	int i;

	for (i = 0; i < COUNT; i++) {
		if (send(tx->fd, tx->frame, SIZE, 0) != SIZE) {
			tx->error = errno;
			break;
		}
	}
	return NULL;
}

static uint64_t timestamp(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts))
		fail("clock_gettime");
	return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static double measure(const char *dev, int tap, int band, const char *phase)
{
	struct sockaddr_ll addr = {
		.sll_family = AF_PACKET,
		.sll_protocol = htons(0x88b5),
	};
	struct sender tx = {};
	struct pollfd pfd = {.fd = tap, .events = POLLIN};
	unsigned char buffer[65536];
	uint64_t first = 0, last = 0;
	unsigned int priority = 0x10000 | band;
	pthread_t thread;
	double seconds, mbps;
	int n = 0;
	ssize_t len;

	while (poll(&pfd, 1, 0) > 0)
		if (read(tap, buffer, sizeof(buffer)) < 0)
			fail("drain TAP");
	tx.fd = socket(AF_PACKET, SOCK_RAW, htons(0x88b5));
	if (tx.fd < 0)
		fail("socket");
	addr.sll_ifindex = if_nametoindex(dev);
	if (bind(tx.fd, (struct sockaddr *)&addr, sizeof(addr)))
		fail("bind");
	if (setsockopt(tx.fd, SOL_SOCKET, SO_PRIORITY, &priority, sizeof(priority)))
		fail("SO_PRIORITY");
	memset(tx.frame, band, sizeof(tx.frame));
	memcpy(tx.frame, "\x02\x00\x00\x00\x00\x02"
	       "\x02\x00\x00\x00\x00\x01\x88\xb5", 14);
	if (pthread_create(&thread, NULL, send_frames, &tx))
		fail("pthread_create");
	while (n < COUNT) {
		if (poll(&pfd, 1, 10000) <= 0) {
			fprintf(stderr, "TAP timeout after %d frames\n", n);
			exit(KSFT_FAIL);
		}
		len = read(tap, buffer, sizeof(buffer));
		if (len < 0)
			fail("TAP read");
		if (len != SIZE || memcmp(buffer, tx.frame, SIZE))
			continue;
		last = timestamp();
		if (!n)
			first = last;
		n++;
	}
	pthread_join(thread, NULL);
	if (tx.error) {
		errno = tx.error;
		fail("send");
	}
	close(tx.fd);
	seconds = (last - first) / 1e9;
	mbps = (COUNT - 1) * SIZE * 8 / seconds / 1e6;
	ksft_print_msg("phase=%s dev=%s band=%d frames=%d seconds=%.6f mbps=%.3f\n",
		       phase, dev, band, n, seconds, mbps);
	fflush(stdout);
	return mbps;
}

static int open_tap(const char *dev)
{
	struct ifreq ifr = {.ifr_flags = IFF_TAP | IFF_NO_PI};
	char ipv6_path[128];
	FILE *setting;
	int tap;

	tap = open("/dev/net/tun", O_RDWR | O_CLOEXEC);
	if (tap < 0) {
		if (errno == ENOENT || errno == ENODEV || errno == ENXIO) {
			ksft_print_msg("needs /dev/net/tun\n");
			exit(KSFT_SKIP);
		}
		fail("open TAP");
	}
	snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", dev);
	if (ioctl(tap, TUNSETIFF, &ifr))
		fail("TUNSETIFF");
	snprintf(ipv6_path, sizeof(ipv6_path),
		 "/proc/sys/net/ipv6/conf/%s/disable_ipv6", dev);
	setting = fopen(ipv6_path, "w");
	if (setting) {
		fputs("1\n", setting);
		fclose(setting);
	}
	return tap;
}

static int link_monitor(void)
{
	struct sockaddr_nl addr = {
		.nl_family = AF_NETLINK,
		.nl_groups = RTMGRP_LINK,
	};
	int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);

	if (fd < 0 || bind(fd, (struct sockaddr *)&addr, sizeof(addr)))
		fail("link monitor");
	return fd;
}

static void set_carrier(int tap, int monitor, bool on)
{
	unsigned int carrier = on;
	unsigned int index = if_nametoindex(DEV);
	struct pollfd pfd = {.fd = monitor, .events = POLLIN};
	uint64_t deadline = timestamp() + 5000000000ULL;

	if (ioctl(tap, TUNSETCARRIER, &carrier))
		fail("TUNSETCARRIER");
	/* Wait for linkwatch's RTM_NEWLINK after its NETDEV_CHANGE notifier. */
	for (;;) {
		char buffer[8192];
		struct nlmsghdr *nh;
		ssize_t len;

		if (timestamp() >= deadline) {
			errno = ETIMEDOUT;
			fail("carrier notification");
		}
		if (poll(&pfd, 1, 1000) < 0)
			fail("link monitor poll");
		if (!(pfd.revents & POLLIN))
			continue;
		len = recv(monitor, buffer, sizeof(buffer), 0);
		if (len < 0)
			fail("link notification");
		for (nh = (struct nlmsghdr *)buffer; NLMSG_OK(nh, len);
		     nh = NLMSG_NEXT(nh, len)) {
			struct ifinfomsg *ifi = NLMSG_DATA(nh);
			struct rtattr *attr;
			int left;

			if (nh->nlmsg_type != RTM_NEWLINK ||
			    nh->nlmsg_len < NLMSG_LENGTH(sizeof(*ifi)) ||
			    ifi->ifi_index != (int)index)
				continue;
			left = IFLA_PAYLOAD(nh);
			for (attr = IFLA_RTA(ifi); RTA_OK(attr, left);
			     attr = RTA_NEXT(attr, left)) {
				if (attr->rta_type == IFLA_CARRIER &&
				    RTA_PAYLOAD(attr) >= 1 &&
				    *(unsigned char *)RTA_DATA(attr) == carrier) {
					if (!(ifi->ifi_flags & IFF_UP)) {
						fprintf(stderr, "link was administratively down\n");
						exit(KSFT_FAIL);
					}
					ksft_print_msg("carrier=%u RTM_NEWLINK IFF_UP=1\n",
						       carrier);
					return;
				}
			}
		}
	}
}

static int run_scenario(bool change)
{
	double notified[2], refreshed[2], control_before, control_after;
	int tap, band, monitor = -1, control;
	const char *phase;
	struct utsname uts;
	bool pass, control_pass;

	uname(&uts);
	ksft_print_msg("kernel=%s machine=%s event=%s\n",
		       uts.release, uts.machine,
		       change ? "NETDEV_CHANGE" : "NETDEV_UP");
	if (unshare(CLONE_NEWNET))
		fail("unshare");
	tap = open_tap(DEV);
	require_qdisc("prio");
	require_qdisc("cbs");
	CMD("ip", "link", "set", "dev", DEV, "txqueuelen", "1000");
	CMD("ethtool", "-s", DEV, "speed", "10", "duplex", "full", "autoneg", "off");
	/* The CHANGE case never changes IFF_UP once CBS instances exist. */
	if (change)
		CMD("ip", "link", "set", "dev", DEV, "up");
	CMD("tc", "qdisc", "add", "dev", DEV, "root", "handle", "1:",
	    "prio", "bands", "3");
	configure_cbs("add", 1);
	configure_cbs("add", 2);
	control = open_tap(CONTROL_DEV);
	CMD("ip", "link", "set", "dev", CONTROL_DEV, "txqueuelen", "1000");
	CMD("ethtool", "-s", CONTROL_DEV, "speed", "10",
	    "duplex", "full", "autoneg", "off");
	CMD("ip", "link", "set", "dev", CONTROL_DEV, "up");
	CMD("tc", "qdisc", "add", "dev", CONTROL_DEV, "root", "handle", "1:",
	    "prio", "bands", "3");
	CMD("tc", "qdisc", "add", "dev", CONTROL_DEV, "parent", "1:1",
	    "handle", "10:", "cbs", "idleslope", "5000",
	    "sendslope", "-5000", "hicredit", "750",
	    "locredit", "-750", "offload", "0");
	control_before = measure(CONTROL_DEV, control, 1, "unrelated_before");
	if (change) {
		monitor = link_monitor();
		set_carrier(tap, monitor, false);
	}
	CMD("ethtool", "-s", DEV, "speed", "100", "duplex", "full", "autoneg", "off");
	if (change) {
		set_carrier(tap, monitor, true);
		close(monitor);
	} else {
		CMD("ip", "link", "set", "dev", DEV, "up");
	}
	phase = change ? "after_NETDEV_CHANGE" : "after_NETDEV_UP";
	for (band = 1; band <= 2; band++)
		notified[band - 1] = measure(DEV, tap, band, phase);
	control_after = measure(CONTROL_DEV, control, 1, "unrelated_after");
	configure_cbs("change", 1);
	configure_cbs("change", 2);
	for (band = 1; band <= 2; band++)
		refreshed[band - 1] = measure(DEV, tap, band, "after_identical_tc_change");
	pass = true;
	for (band = 0; band < 2; band++) {
		/* Allow 20% scheduling jitter around the 50 Mbit/s idleslope. */
		bool rate_ok = refreshed[band] > 40 && refreshed[band] < 60;

		ksft_print_msg("%s: band=%d refreshed rate within 40..60 Mbit/s\n",
			       rate_ok ? "PASS" : "FAIL", band + 1);
		pass &= rate_ok && notified[band] > refreshed[band] * .6;
	}
	ksft_print_msg("%s: both CBS instances track the new link speed\n",
		       pass ? "PASS" : "FAIL");
	control_pass = control_after > control_before * .6 &&
		       control_after < control_before / .6;

	ksft_print_msg("%s: unrelated CBS instance keeps its own link speed\n",
		       control_pass ? "PASS" : "FAIL");
	pass &= control_pass;
	close(control);
	close(tap);
	return pass ? KSFT_PASS : KSFT_FAIL;
}

static int run_case(bool change)
{
	int status;
	pid_t pid;

	pid = fork();
	if (pid < 0)
		ksft_exit_fail_perror("fork");
	if (!pid)
		exit(run_scenario(change));
	if (waitpid(pid, &status, 0) != pid)
		ksft_exit_fail_perror("waitpid");
	if (!WIFEXITED(status))
		return KSFT_FAIL;

	switch (WEXITSTATUS(status)) {
	case KSFT_PASS:
		return KSFT_PASS;
	case KSFT_SKIP:
		return KSFT_SKIP;
	default:
		return KSFT_FAIL;
	}
}

int main(void)
{
	bool can_run = true;
	static const char * const cmds[] = { "ip", "tc", "ethtool" };
	unsigned int i;

	ksft_print_header();

	if (geteuid()) {
		ksft_print_msg("needs root privileges\n");
		can_run = false;
	}

	for (i = 0; i < ARRAY_SIZE(cmds); i++) {
		if (!have_command(cmds[i])) {
			ksft_print_msg("missing command: %s\n", cmds[i]);
			can_run = false;
		}
	}

	if (!can_run)
		ksft_exit_skip("missing prerequisites\n");

	ksft_set_plan(2);
	ksft_test_result_report(run_case(false),
				"NETDEV_UP updates all CBS instances\n");
	ksft_test_result_report(run_case(true),
				"NETDEV_CHANGE updates all CBS instances\n");

	if (ksft_get_xskip_cnt() == 2) {
		ksft_print_cnts();
		return KSFT_SKIP;
	}
	ksft_finished();
}
