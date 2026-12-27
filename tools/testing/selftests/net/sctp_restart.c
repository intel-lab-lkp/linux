// SPDX-License-Identifier: GPL-2.0
/*
 * Helper for sctp_restart.sh: restart the client while the association of the
 * server is in SHUTDOWN-RECEIVED state, and check if it stays up.
 *
 * Runs in the server's netns, the client's sockets are created in the other.
 */
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <linux/sctp.h>

#include "kselftest.h"

#ifndef SOL_SCTP
#define SOL_SCTP	132
#endif

#define SRV_ADDR	"10.0.0.1"
#define CLI_ADDR	"10.0.0.2"
#define SRV_PORT	5000
#define CLI_PORT	5001

static void die(const char *what)
{
	fprintf(stderr, "%s: %s\n", what, strerror(errno));
	exit(KSFT_FAIL);
}

static void set_loss(const char *ns, bool on)
{
	char cmd[256];

	if (on)
		snprintf(cmd, sizeof(cmd),
			 "tc -n %s qdisc add dev veth0 root netem loss 100%%",
			 ns);
	else
		snprintf(cmd, sizeof(cmd), "tc -n %s qdisc del dev veth0 root",
			 ns);
	if (system(cmd)) {
		fprintf(stderr, "failed: %s\n", cmd);
		exit(KSFT_FAIL);
	}
}

static int sctp_socket(const char *addr, int port)
{
	struct sockaddr_in sa = {
		.sin_family = AF_INET,
		.sin_port = htons(port),
	};
	/* Don't retransmit the lost data during the test. */
	struct sctp_rtoinfo rto = {
		.srto_assoc_id = SCTP_FUTURE_ASSOC,
		.srto_initial = 30000,
		.srto_min = 30000,
		.srto_max = 60000,
	};
	struct timeval tv = { .tv_sec = 2 };
	int fd, one = 1;

	fd = socket(AF_INET, SOCK_STREAM, IPPROTO_SCTP);
	if (fd < 0)
		die("socket");
	if (setsockopt(fd, SOL_SCTP, SCTP_RTOINFO, &rto, sizeof(rto)))
		die("SCTP_RTOINFO");
	if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)))
		die("SO_REUSEADDR");
	if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)))
		die("SO_RCVTIMEO");
	inet_pton(AF_INET, addr, &sa.sin_addr);
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)))
		die("bind");
	return fd;
}

static void do_connect(int fd)
{
	struct sockaddr_in sa = {
		.sin_family = AF_INET,
		.sin_port = htons(SRV_PORT),
	};

	inet_pton(AF_INET, SRV_ADDR, &sa.sin_addr);
	if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)))
		die("connect");
}

int main(int argc, char **argv)
{
	struct linger abort_on_close = { .l_onoff = 1 };
	int lfd, sfd, cfd, srv_ns, cli_ns;
	const char *srv, *cli, *mode;
	bool up, want_up;
	char path[256];
	char buf[100];
	ssize_t n;

	if (argc != 4) {
		fprintf(stderr, "usage: %s <server netns> <client netns> <close|shutdown|open>\n",
			argv[0]);
		return KSFT_FAIL;
	}
	srv = argv[1];
	cli = argv[2];
	mode = argv[3];
	want_up = !strcmp(mode, "open");

	srv_ns = open("/proc/self/ns/net", O_RDONLY);
	snprintf(path, sizeof(path), "/run/netns/%s", cli);
	cli_ns = open(path, O_RDONLY);
	if (srv_ns < 0 || cli_ns < 0)
		die("open netns");

	lfd = sctp_socket(SRV_ADDR, SRV_PORT);
	if (listen(lfd, 1))
		die("listen");

	if (setns(cli_ns, CLONE_NEWNET))
		die("setns");
	cfd = sctp_socket(CLI_ADDR, CLI_PORT);
	do_connect(cfd);
	sfd = accept(lfd, NULL, NULL);
	if (sfd < 0)
		die("accept");

	/* The data is lost: the server stays in SHUTDOWN-RECEIVED. */
	set_loss(srv, true);
	memset(buf, 0, sizeof(buf));
	if (send(sfd, buf, sizeof(buf), 0) != sizeof(buf))
		die("send");
	if (shutdown(cfd, SHUT_WR))
		die("client shutdown");
	n = recv(sfd, buf, sizeof(buf), 0);
	if (n) {
		fprintf(stderr, "server: no end of file after the client's SHUTDOWN\n");
		return KSFT_FAIL;
	}

	if (!strcmp(mode, "close")) {
		if (close(sfd))
			die("server close");
	} else if (!strcmp(mode, "shutdown")) {
		if (shutdown(sfd, SHUT_WR))
			die("server shutdown");
	}

	/* The ABORT is lost: the server doesn't see the client going away. */
	set_loss(cli, true);
	if (setsockopt(cfd, SOL_SOCKET, SO_LINGER, &abort_on_close,
		       sizeof(abort_on_close)))
		die("SO_LINGER");
	close(cfd);
	set_loss(cli, false);
	set_loss(srv, false);

	cfd = sctp_socket(CLI_ADDR, CLI_PORT);
	do_connect(cfd);
	n = recv(cfd, buf, sizeof(buf), 0);
	up = n < 0 && errno == EAGAIN;
	if (up != want_up) {
		fprintf(stderr, "%s: the restarted association %s\n", mode,
			up ? "stays up" : "was shut down");
		return KSFT_FAIL;
	}
	return KSFT_PASS;
}
