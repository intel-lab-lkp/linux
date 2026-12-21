// SPDX-License-Identifier: GPL-2.0
/*
 * Helper for sctp_ifwdtsn.sh: partial reliability (RFC 3758), with SCTP
 * user message interleaving (RFC 8260) and I-FORWARD-TSN, or in the _data
 * tests with DATA and FORWARD TSN.
 *
 * Runs both endpoints of one association: the server socket is created in
 * the current network namespace, the client socket in the namespace given
 * on the command line. The caller sets up the link and any nft rule that
 * drops chunks. Messages sent by the client:
 *
 *   big:    64KB on stream 0, reliable, fragmented into ~66 I-DATA chunks
 *   small:  on stream 1, PR-SCTP "RTX" policy allowing one retransmission;
 *           the nft rule drops (part of) it, so it gets abandoned
 *   marker: short ordered message on stream 0
 *
 * The unsent_tail tests instead send a warmup on stream 0, then one PR-SCTP
 * message on stream 1 that is abandoned while the client still has most of
 * it queued: its lifetime runs out, or in the unsent_tail_prio tests big,
 * sent right after it, prunes it. Then the marker, and an ordered marker
 * on stream 1. When the lifetime runs out, the client has to report the
 * fragments it never sent as unsent. In the unsent_tail_long tests the
 * message has more fragments than the server's TSN map can hold. In the
 * unsent_tail_t3 and unsent_tail_rtxq tests the round trip is longer than
 * the RTO, so T3-rtx fires while the first fragments are on their way, and
 * the message expires when T3-rtx finds it or on the retransmit queue.
 *
 * The rtt_abandon tests abandon the chunk the client is timing for RTT,
 * raise the link delay, and check that the client measures the new RTT.
 *
 * The reset_skip tests abandon an unordered message on stream 1, reset the
 * streams or the association, and send a new unordered message on stream
 * 1, which takes the abandoned message's MID again.
 *
 * The reset_pending tests instead leave a partly received PR-SCTP message
 * on each stream, the one on stream 1 in partial delivery, before the
 * reset; the pdapi tests abandon two messages on stream 1, the first one
 * in partial delivery.
 *
 * Usage: sctp_ifwdtsn <client netns> <test>
 * Exit status: 0 pass, 1 fail, 4 skip.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <linux/sctp.h>

#include "kselftest.h"

#ifndef SOL_SCTP
#define SOL_SCTP	132
#endif

#define SRV_ADDR	"10.0.0.1"
#define CLI_ADDR	"10.0.0.2"
#define SRV_PORT	5000
#define BIG_LEN		(64 * 1024)
#define BUF_LEN		(BIG_LEN + 1024)
#define MAXSEG		1000
#define TIMEOUT_MS	5000
#define MARKER		"marker"
#define UO_MARKER	"uo-marker"
#define WARMUP		"warmup"
#define RTT_PINGS	8	/* RTT samples taken after the delay change */
#define RTT_DELAY	"150ms"	/* each way, up from 50ms */
#define RTT_RTO		1000	/* ms, above the new RTT, so no ping is resent */
#define RTT_PRIO_LEN	20000	/* half the send buffer in rtt_abandon_prio */
#define PD_LEN		20000	/* message in partial delivery on stream 1 */
#define UNSENT_LEN	20000	/* unsent_tail message: 20 fragments */
/* unsent_tail_long message: more fragments than the 4096 TSN map */
#define UNSENT_LONG_LEN	(4500 * MAXSEG)
/* unsent_tail_prio send buffer: room for big, but not with small too */
#define UNSENT_PRIO_BUF	40000
#define UNSENT_TTL	30	/* ms, well below the 100 ms round trip */
#define UNSENT_LONG_TTL	700	/* ms, with a 1 s round trip */
#define UNSENT_LONG_RTO	2000	/* ms, so no T3-rtx before the first SACK */
/* unsent_tail_t3 and _rtxq: after the warmup, a round trip of over 500 ms
 * with an RTO of 200 ms, backed off to 400 ms after the first T3-rtx.
 */
#define UNSENT_RTX_DELAY "250ms"	/* each way, up from 5ms */
#define UNSENT_RTX_RTO	200
#define UNSENT_T3_TTL	100	/* ms, expired at the first T3-rtx */
#define UNSENT_RTXQ_TTL	280	/* ms, expires on the retransmit queue */
#define UNSENT_RTXQ_FLUSH 380	/* ms, when a send flushes that queue */

struct test {
	const char *name;
	bool big_uo;		/* send big unordered */
	int small_len;		/* 0: don't send the small message */
	bool small_uo;		/* send small unordered */
	int pd_point;		/* server SCTP_PARTIAL_DELIVERY_POINT */
	bool expect_pd_abort;	/* PD on stream 1 must be aborted */
	bool uo_marker;		/* then send a marker on 1, unordered
				 * unless unsent_tail
				 */
	bool reset;		/* SSN/TSN association reset after big */
	int reset_pending;	/* reset with data pending, requested by
				 * 1: the server, 2: the client
				 */
	int reset_skip;		/* reset after an unordered skip, see below */
	bool pdapi;		/* two messages skipped on stream 1 */
	int unsent_tail;	/* small is abandoned partly sent, see below */
	bool no_intl;		/* DATA instead of I-DATA */
	int ttl;		/* PR-SCTP lifetime if not UNSENT_TTL */
	int rto;		/* RTO.Initial and RTO.Min, and twice that
				 * RTO.Max, if not the defaults
				 */
	int rtt_abandon;	/* abandon the chunk timed for RTT, see below */
};

/* How the unsent_tail message is abandoned. */
enum {
	TAIL_TTL = 1,	/* its lifetime runs out */
	TAIL_PRIO,	/* pruned for a message of higher priority */
	TAIL_T3,	/* T3-rtx finds it expired */
	TAIL_RTXQ,	/* it expires on the retransmit queue */
};

/* How the streams are reset after an unordered message is skipped. */
enum {
	SKIP_STREAMS = 1,	/* the client resets its outgoing streams */
	SKIP_ASSOC_CLI,		/* the client resets the association */
	SKIP_ASSOC_SRV,		/* the server resets the association */
};

/* Where the chunk timed for RTT is abandoned. */
enum {
	RTT_SACK = 1,	/* the SACK acking it finds it expired */
	RTT_T3,		/* T3-rtx finds it expired */
	RTT_PRIO,	/* pruned for a message of higher priority */
};

static const struct test tests[] = {
	{ .name = "ordered", .small_len = 3000 },
	{ .name = "unordered", .big_uo = true, .small_len = 3000 },
	{ .name = "leading_edge", .small_len = 1000, .pd_point = 2000 },
	{ .name = "leading_edge_nopd", .small_len = 1000 },
	{ .name = "uo_pd", .small_len = 20000, .small_uo = true,
	  .pd_point = 2000, .expect_pd_abort = true, .uo_marker = true },
	{ .name = "reset", .reset = true },
	{ .name = "reset_pending_srv", .reset = true, .reset_pending = 1,
	  .pd_point = 3000, .expect_pd_abort = true },
	{ .name = "reset_pending_cli", .reset = true, .reset_pending = 2,
	  .pd_point = 3000, .expect_pd_abort = true },
	{ .name = "reset_skip_streams", .reset = true,
	  .reset_skip = SKIP_STREAMS, .small_len = 1000, .uo_marker = true },
	{ .name = "reset_skip_cli", .reset = true,
	  .reset_skip = SKIP_ASSOC_CLI, .small_len = 1000, .uo_marker = true },
	{ .name = "reset_skip_srv", .reset = true,
	  .reset_skip = SKIP_ASSOC_SRV, .small_len = 1000, .uo_marker = true },
	{ .name = "pdapi", .pdapi = true, .pd_point = 2000,
	  .expect_pd_abort = true },
	{ .name = "pdapi_uo", .pdapi = true, .small_uo = true, .pd_point = 2000,
	  .expect_pd_abort = true },
	{ .name = "unsent_tail", .small_len = UNSENT_LEN, .uo_marker = true,
	  .unsent_tail = TAIL_TTL },
	{ .name = "unsent_tail_data", .small_len = UNSENT_LEN, .uo_marker = true,
	  .unsent_tail = TAIL_TTL, .no_intl = true },
	{ .name = "unsent_tail_long", .small_len = UNSENT_LONG_LEN,
	  .uo_marker = true, .unsent_tail = TAIL_TTL, .ttl = UNSENT_LONG_TTL,
	  .rto = UNSENT_LONG_RTO },
	{ .name = "unsent_tail_long_data", .small_len = UNSENT_LONG_LEN,
	  .uo_marker = true, .unsent_tail = TAIL_TTL, .no_intl = true,
	  .ttl = UNSENT_LONG_TTL, .rto = UNSENT_LONG_RTO },
	{ .name = "unsent_tail_prio", .small_len = UNSENT_LEN,
	  .uo_marker = true, .unsent_tail = TAIL_PRIO },
	{ .name = "unsent_tail_prio_data", .small_len = UNSENT_LEN,
	  .uo_marker = true, .unsent_tail = TAIL_PRIO, .no_intl = true },
	{ .name = "unsent_tail_t3", .small_len = UNSENT_LEN, .uo_marker = true,
	  .unsent_tail = TAIL_T3, .ttl = UNSENT_T3_TTL, .rto = UNSENT_RTX_RTO },
	{ .name = "unsent_tail_t3_data", .small_len = UNSENT_LEN,
	  .uo_marker = true, .unsent_tail = TAIL_T3, .no_intl = true,
	  .ttl = UNSENT_T3_TTL, .rto = UNSENT_RTX_RTO },
	{ .name = "unsent_tail_rtxq", .small_len = UNSENT_LEN,
	  .uo_marker = true, .unsent_tail = TAIL_RTXQ, .ttl = UNSENT_RTXQ_TTL,
	  .rto = UNSENT_RTX_RTO },
	{ .name = "unsent_tail_rtxq_data", .small_len = UNSENT_LEN,
	  .uo_marker = true, .unsent_tail = TAIL_RTXQ, .no_intl = true,
	  .ttl = UNSENT_RTXQ_TTL, .rto = UNSENT_RTX_RTO },
	{ .name = "rtt_abandon", .rtt_abandon = RTT_SACK, .rto = RTT_RTO },
	{ .name = "rtt_abandon_data", .rtt_abandon = RTT_SACK, .no_intl = true,
	  .rto = RTT_RTO },
	{ .name = "rtt_abandon_t3", .rtt_abandon = RTT_T3, .rto = RTT_RTO },
	{ .name = "rtt_abandon_prio", .rtt_abandon = RTT_PRIO, .rto = RTT_RTO },
};

static const struct test *t;

static void die(const char *what)
{
	fprintf(stderr, "%s: %s\n", what, strerror(errno));
	exit(KSFT_FAIL);
}

static void setopt(int fd, int opt, const void *val, socklen_t len,
		   const char *name)
{
	if (setsockopt(fd, SOL_SCTP, opt, val, len) < 0) {
		fprintf(stderr, "setsockopt(%s): %s\n", name, strerror(errno));
		/* Interleaving disabled, or option not supported. */
		exit(errno == EPERM || errno == ENOPROTOOPT ?
		     KSFT_SKIP : KSFT_FAIL);
	}
}

static void set_assoc_opt(int fd, int opt, unsigned int val, const char *name)
{
	struct sctp_assoc_value av = {
		.assoc_id = SCTP_FUTURE_ASSOC,
		.assoc_value = val,
	};

	setopt(fd, opt, &av, sizeof(av), name);
}

static void subscribe(int fd, int type)
{
	struct sctp_event ev = {
		.se_assoc_id = SCTP_FUTURE_ASSOC,
		.se_type = type,
		.se_on = 1,
	};

	setopt(fd, SCTP_EVENT, &ev, sizeof(ev), "SCTP_EVENT");
}

static int sctp_socket(void)
{
	struct sctp_initmsg im = {
		.sinit_num_ostreams = 2,
		.sinit_max_instreams = 2,
	};
	struct sctp_paddrparams pp = {
		.spp_assoc_id = SCTP_FUTURE_ASSOC,
		.spp_flags = SPP_HB_DISABLE,
	};
	struct sctp_rtoinfo rto = {
		.srto_assoc_id = SCTP_FUTURE_ASSOC,
		.srto_initial = 300,
		.srto_min = 300,
		.srto_max = 1000,
	};
	int fd, val;

	if (t->rto) {
		rto.srto_initial = t->rto;
		rto.srto_min = t->rto;
		rto.srto_max = 2 * t->rto;
	}

	fd = socket(AF_INET, SOCK_STREAM, IPPROTO_SCTP);
	if (fd < 0) {
		perror("socket");
		exit(errno == EPROTONOSUPPORT ? KSFT_SKIP : KSFT_FAIL);
	}
	val = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &val, sizeof(val));

	setopt(fd, SCTP_INITMSG, &im, sizeof(im), "SCTP_INITMSG");
	setopt(fd, SCTP_RTOINFO, &rto, sizeof(rto), "SCTP_RTOINFO");
	/* No HEARTBEATs: the nft rules only look at the first chunk of a
	 * packet, and a HEARTBEAT bundled in front of DATA would bypass them.
	 */
	setopt(fd, SCTP_PEER_ADDR_PARAMS, &pp, sizeof(pp),
	       "SCTP_PEER_ADDR_PARAMS");
	set_assoc_opt(fd, SCTP_PR_SUPPORTED, 1, "SCTP_PR_SUPPORTED");
	if (!t->no_intl) {
		val = 2;
		setopt(fd, SCTP_FRAGMENT_INTERLEAVE, &val, sizeof(val),
		       "SCTP_FRAGMENT_INTERLEAVE");
		set_assoc_opt(fd, SCTP_INTERLEAVING_SUPPORTED, 1,
			      "SCTP_INTERLEAVING_SUPPORTED");
	}
	if (t->reset) {
		set_assoc_opt(fd, SCTP_RECONFIG_SUPPORTED, 1,
			      "SCTP_RECONFIG_SUPPORTED");
		set_assoc_opt(fd, SCTP_ENABLE_STREAM_RESET,
			      SCTP_ENABLE_RESET_ASSOC_REQ |
			      SCTP_ENABLE_RESET_STREAM_REQ,
			      "SCTP_ENABLE_STREAM_RESET");
		subscribe(fd, SCTP_ASSOC_RESET_EVENT);
		subscribe(fd, SCTP_STREAM_RESET_EVENT);
	}
	val = 1;
	setopt(fd, SCTP_RECVRCVINFO, &val, sizeof(val), "SCTP_RECVRCVINFO");

	return fd;
}

/* @pr: 0 for a reliable message, else the PR-SCTP policy, with a lifetime
 * of the test's ttl, or else UNSENT_TTL, for SCTP_PR_SCTP_TTL, one
 * retransmission for SCTP_PR_SCTP_RTX, and for SCTP_PR_SCTP_PRIO a
 * priority that lets a message on stream 0 prune one on stream 1.
 */
static void send_msg(int fd, int sid, bool uo, const void *buf, size_t len,
		     int pr)
{
	union {
		char buf[CMSG_SPACE(sizeof(struct sctp_sndinfo)) +
			 CMSG_SPACE(sizeof(struct sctp_prinfo))];
		struct cmsghdr align;
	} cbuf = {};
	struct iovec iov = { .iov_base = (void *)buf, .iov_len = len };
	struct msghdr msg = {
		.msg_iov = &iov,
		.msg_iovlen = 1,
		.msg_control = cbuf.buf,
		.msg_controllen = CMSG_SPACE(sizeof(struct sctp_sndinfo)),
	};
	struct sctp_sndinfo *si;
	struct sctp_prinfo *pi;
	struct cmsghdr *cm;

	cm = CMSG_FIRSTHDR(&msg);
	cm->cmsg_level = IPPROTO_SCTP;
	cm->cmsg_type = SCTP_SNDINFO;
	cm->cmsg_len = CMSG_LEN(sizeof(*si));
	si = (struct sctp_sndinfo *)CMSG_DATA(cm);
	si->snd_sid = sid;
	si->snd_flags = uo ? SCTP_UNORDERED : 0;

	if (pr) {
		msg.msg_controllen += CMSG_SPACE(sizeof(*pi));
		cm = CMSG_NXTHDR(&msg, cm);
		cm->cmsg_level = IPPROTO_SCTP;
		cm->cmsg_type = SCTP_PRINFO;
		cm->cmsg_len = CMSG_LEN(sizeof(*pi));
		pi = (struct sctp_prinfo *)CMSG_DATA(cm);
		pi->pr_policy = pr;
		if (pr == SCTP_PR_SCTP_TTL)
			pi->pr_value = t->ttl ?: UNSENT_TTL;
		else if (pr == SCTP_PR_SCTP_PRIO)
			pi->pr_value = sid + 1;
		else
			pi->pr_value = 1;
	}

	if (sendmsg(fd, &msg, 0) != (ssize_t)len)
		die("sendmsg");
}

static unsigned char pattern(size_t i)
{
	return (i * 7 + (i >> 8)) & 0xff;
}

static long long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

/* When to give up waiting, allowing for a T3-rtx backoff at a longer RTO. */
static long long deadline(void)
{
	return now_ms() + TIMEOUT_MS + 2 * t->rto;
}

/* Wait until the client has abandoned @n messages under @policy, counting
 * the ones abandoned before they were sent as well if @unsent.
 */
static bool wait_abandoned_policy(int fd, unsigned int n, int policy,
				  bool unsent)
{
	long long end = deadline();
	struct sctp_prstatus ps;
	socklen_t len;

	while (now_ms() < end) {
		memset(&ps, 0, sizeof(ps));
		ps.sprstat_policy = policy;
		len = sizeof(ps);
		if (getsockopt(fd, SOL_SCTP, SCTP_PR_ASSOC_STATUS, &ps,
			       &len) < 0)
			die("SCTP_PR_ASSOC_STATUS");
		if (ps.sprstat_abandoned_sent +
		    (unsent ? ps.sprstat_abandoned_unsent : 0) >= n)
			return true;
		usleep(10000);
	}
	return false;
}

/* The number of chunks abandoned unsent under @policy. */
static unsigned long long abandoned_unsent(int fd, int policy)
{
	struct sctp_prstatus ps = { .sprstat_policy = policy };
	socklen_t len = sizeof(ps);

	if (getsockopt(fd, SOL_SCTP, SCTP_PR_ASSOC_STATUS, &ps, &len) < 0)
		die("SCTP_PR_ASSOC_STATUS");
	return ps.sprstat_abandoned_unsent;
}

/* Wait until the client has abandoned @n sent messages. */
static bool wait_abandoned(int fd, unsigned int n)
{
	return wait_abandoned_policy(fd, n, SCTP_PR_SCTP_RTX, false);
}

/* Wait for a notification of @type on @fd, discarding anything else. */
static bool wait_event(int fd, int type)
{
	long long end = deadline();
	union {
		char data[256];
		union sctp_notification sn;
	} buf;

	for (;;) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		struct iovec iov = { buf.data, sizeof(buf.data) };
		struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1 };
		union sctp_notification *sn = &buf.sn;
		long long left = end - now_ms();

		if (left <= 0 || poll(&pfd, 1, left) <= 0)
			break;
		if (recvmsg(fd, &msg, 0) <= 0)
			break;
		if (!(msg.msg_flags & MSG_NOTIFICATION) ||
		    sn->sn_header.sn_type != type)
			continue;
		if (type == SCTP_ASSOC_RESET_EVENT &&
		    sn->sn_assocreset_event.assocreset_flags &
		    (SCTP_ASSOC_RESET_DENIED | SCTP_ASSOC_RESET_FAILED)) {
			printf("association reset denied or failed\n");
			return false;
		}
		if (type == SCTP_STREAM_RESET_EVENT &&
		    sn->sn_strreset_event.strreset_flags &
		    (SCTP_STREAM_RESET_DENIED | SCTP_STREAM_RESET_FAILED)) {
			printf("stream reset denied or failed\n");
			return false;
		}
		return true;
	}
	return false;
}

/* Count the SCTP_SEND_FAILED_EVENTs of one message by whether each
 * fragment was sent. They are queued together, when the message is freed.
 */
static void count_send_failed(int fd, int *sent, int *unsent)
{
	long long end = deadline();
	union {
		char data[4096];
		union sctp_notification sn;
	} buf;
	int flags = 0;

	*sent = 0;
	*unsent = 0;
	for (;;) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		struct iovec iov = { buf.data, sizeof(buf.data) };
		struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1 };
		long long left = end - now_ms();

		if (!flags && (left <= 0 || poll(&pfd, 1, left) <= 0))
			break;
		if (recvmsg(fd, &msg, flags) <= 0)
			break;
		if (!(msg.msg_flags & MSG_NOTIFICATION) ||
		    buf.sn.sn_header.sn_type != SCTP_SEND_FAILED_EVENT)
			continue;
		if (buf.sn.sn_send_failed_event.ssf_flags == SCTP_DATA_UNSENT)
			(*unsent)++;
		else
			(*sent)++;
		/* The rest are queued already. */
		flags = MSG_DONTWAIT;
	}
}

/* The number of ordered DATA or I-DATA chunks sent, not counting
 * retransmissions.
 */
static unsigned long long ordered_chunks_sent(int fd)
{
	struct sctp_assoc_stats st = {};
	socklen_t len = sizeof(st);

	if (getsockopt(fd, SOL_SCTP, SCTP_GET_ASSOC_STATS, &st, &len))
		die("SCTP_GET_ASSOC_STATS");
	return st.sas_oodchunks;
}

/* Request an SSN/TSN association reset. The sender refuses while it still
 * has data queued or in flight, so retry until that has been acked.
 */
static void reset_assoc(int fd)
{
	long long end = deadline();
	sctp_assoc_t id = 0;

	while (setsockopt(fd, SOL_SCTP, SCTP_RESET_ASSOC, &id, sizeof(id))) {
		if (errno != EAGAIN || now_ms() >= end)
			die("SCTP_RESET_ASSOC");
		usleep(10000);
	}
}

/* Reset outgoing stream 1. The sender refuses while it still has data
 * queued on it, so retry until that has been sent.
 */
static void reset_stream_1(int fd)
{
	__u32 buf[4] = {};	/* room for the request and one stream */
	struct sctp_reset_streams *srs = (void *)buf;
	long long end = deadline();

	srs->srs_flags = SCTP_STREAM_RESET_OUTGOING;
	srs->srs_number_streams = 1;
	srs->srs_stream_list[0] = 1;
	while (setsockopt(fd, SOL_SCTP, SCTP_RESET_STREAMS, srs,
			  sizeof(*srs) + sizeof(__u16))) {
		if (errno != EAGAIN || now_ms() >= end)
			die("SCTP_RESET_STREAMS");
		usleep(10000);
	}
}

/* Wait until all data sent on @fd has been acked. The receiver's
 * cumulative TSN only moves past an abandoned message once it has
 * processed the I-FORWARD-TSN for it.
 */
static bool wait_acked(int fd)
{
	long long end = deadline();
	struct sctp_status st;
	socklen_t len;

	while (now_ms() < end) {
		memset(&st, 0, sizeof(st));
		len = sizeof(st);
		/* Fails once the association has been aborted. */
		if (getsockopt(fd, SOL_SCTP, SCTP_STATUS, &st, &len) < 0)
			return false;
		if (!st.sstat_unackdata)
			return true;
		usleep(10000);
	}
	return false;
}

/* Bytes held by the server association (/proc/net/sctp/assocs RX_QUEUE). */
static long assoc_rx_queue(void)
{
	/* 7 columns, TX_QUEUE, RX_QUEUE, UID, INODE, LPORT */
	const char *fmt = "%*s %*s %*s %*s %*s %*s %*s %*u %lu %*s %*s %d";
	unsigned long rxq;
	char line[512];
	long ret = -1;
	FILE *f;
	int lport;

	f = fopen("/proc/net/sctp/assocs", "r");
	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		if (sscanf(line, fmt, &rxq, &lport) == 2 && lport == SRV_PORT)
			ret = rxq;
	}
	fclose(f);
	return ret;
}

struct server_state {
	unsigned char *buf[2];	/* message being received, per stream */
	size_t len[2];
	bool big, marker, uo_marker, reset_event;
	int pd_aborts[2];
	unsigned int pd_seq[2];	/* pdapi_seq of the last abort */
	int errors;
};

static void check_msg(struct server_state *s, int sid)
{
	unsigned char *m = s->buf[sid];
	size_t len = s->len[sid];
	size_t i;

	s->len[sid] = 0;
	if (sid == 0 && len == sizeof(WARMUP) && !memcmp(m, WARMUP, len))
		return;
	if (sid == 0 && len == sizeof(MARKER) && !memcmp(m, MARKER, len)) {
		s->marker = true;
		return;
	}
	if (sid == 1 && len == sizeof(UO_MARKER) &&
	    !memcmp(m, UO_MARKER, len)) {
		s->uo_marker = true;
		return;
	}
	if (sid == 0 && len == BIG_LEN) {
		for (i = 0; i < BIG_LEN && m[i] == pattern(i); i++)
			;
		if (i == BIG_LEN) {
			s->big = true;
			return;
		}
		printf("big message corrupted at offset %zu\n", i);
	} else if (sid == 1 && len > sizeof(UO_MARKER) &&
		   !memcmp(m + len - sizeof(UO_MARKER), UO_MARKER,
			   sizeof(UO_MARKER))) {
		printf("marker on stream 1 appended to the abandoned message\n");
	} else if (sid == 1 && t->small_len) {
		printf("abandoned message delivered (%zu bytes)\n", len);
	} else {
		printf("unexpected %zu byte message on stream %d\n", len, sid);
	}
	s->errors++;
}

/* Receive until @done(s) is true or the timeout expires. */
static bool server_recv(int fd, struct server_state *s,
			bool (*done)(const struct server_state *s))
{
	long long end = deadline();
	static union {
		char buf[CMSG_SPACE(sizeof(struct sctp_rcvinfo))];
		struct cmsghdr align;
	} cbuf;
	static union {
		unsigned char data[BUF_LEN];
		union sctp_notification sn;
	} buf;

	while (!done(s)) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		struct iovec iov = { buf.data, sizeof(buf.data) };
		struct msghdr msg = {
			.msg_iov = &iov,
			.msg_iovlen = 1,
			.msg_control = cbuf.buf,
			.msg_controllen = sizeof(cbuf.buf),
		};
		union sctp_notification *sn = &buf.sn;
		struct sctp_rcvinfo *ri = NULL;
		struct cmsghdr *cm;
		long long left;
		ssize_t n;
		int sid;

		left = end - now_ms();
		if (left <= 0 || poll(&pfd, 1, left) <= 0) {
			printf("timeout waiting for data\n");
			return false;
		}
		n = recvmsg(fd, &msg, 0);
		if (n <= 0) {
			printf("recvmsg: %s\n", n ? strerror(errno) : "EOF");
			return false;
		}

		if (msg.msg_flags & MSG_NOTIFICATION) {
			int type = sn->sn_header.sn_type;

			if (type == SCTP_PARTIAL_DELIVERY_EVENT) {
				struct sctp_pdapi_event *pe = &sn->sn_pdapi_event;

				sid = pe->pdapi_stream;
				if (sid > 1 || pe->pdapi_indication !=
					       SCTP_PARTIAL_DELIVERY_ABORTED) {
					printf("unexpected pdapi event %u on stream %d\n",
					       pe->pdapi_indication, sid);
					return false;
				}
				s->pd_aborts[sid]++;
				s->pd_seq[sid] = pe->pdapi_seq;
				s->len[sid] = 0;
			} else if (type == SCTP_ASSOC_RESET_EVENT) {
				s->reset_event = true;
			}
			continue;
		}

		for (cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm))
			if (cm->cmsg_level == IPPROTO_SCTP &&
			    cm->cmsg_type == SCTP_RCVINFO)
				ri = (struct sctp_rcvinfo *)CMSG_DATA(cm);
		sid = ri ? ri->rcv_sid : 0;
		if (sid > 1 || s->len[sid] + n > BUF_LEN) {
			printf("unexpected data on stream %d\n", sid);
			return false;
		}
		memcpy(s->buf[sid] + s->len[sid], buf.data, n);
		s->len[sid] += n;
		if (msg.msg_flags & MSG_EOR)
			check_msg(s, sid);
	}
	return true;
}

static bool got_reset(const struct server_state *s)
{
	return s->reset_event || s->errors;
}

static bool got_big(const struct server_state *s)
{
	return s->big || s->errors;
}

static bool got_all(const struct server_state *s)
{
	return ((s->big || t->pdapi || t->reset_skip ||
		 (t->unsent_tail && t->unsent_tail != TAIL_PRIO)) &&
		s->marker &&
		(!t->uo_marker || s->uo_marker) &&
		(!t->expect_pd_abort || s->pd_aborts[1])) || s->errors;
}

/* Let the nft rules that match the client address in set "hold" pass. */
static bool release_hold(void)
{
	if (system("nft delete element ip sctp_test hold { " CLI_ADDR " }")) {
		printf("failed to release the nft hold\n");
		return false;
	}
	return true;
}

/* Whether set "hold" is empty, as a rule that deletes the client from it
 * leaves it once it has matched.
 */
static bool hold_empty(void)
{
	FILE *f = popen("nft list set ip sctp_test hold", "r");
	bool found = false;
	char line[256];

	if (!f)
		return false;
	while (fgets(line, sizeof(line), f))
		if (strstr(line, CLI_ADDR))
			found = true;
	return !pclose(f) && !found;
}

/* Set the netem delay on veth0 in the server's netns and in @netns. */
static bool set_delay(const char *netns, const char *delay)
{
	const char *fmt = "tc %s %s qdisc change dev veth0 root netem delay %s";
	char cmd[256];

	snprintf(cmd, sizeof(cmd), fmt, "", "", delay);
	if (!system(cmd)) {
		snprintf(cmd, sizeof(cmd), fmt, "-n", netns, delay);
		if (!system(cmd))
			return true;
	}
	printf("failed to change the link delay\n");
	return false;
}

/* The client's smoothed RTT to the server, in jiffies. */
static int client_srtt(int fd)
{
	struct sctp_paddrinfo pi = {};
	socklen_t len = sizeof(pi);
	struct sockaddr_in *sin = (struct sockaddr_in *)&pi.spinfo_address;

	sin->sin_family = AF_INET;
	sin->sin_port = htons(SRV_PORT);
	inet_pton(AF_INET, SRV_ADDR, &sin->sin_addr);
	if (getsockopt(fd, SOL_SCTP, SCTP_GET_PEER_ADDR_INFO, &pi, &len) < 0)
		die("SCTP_GET_PEER_ADDR_INFO");
	return pi.spinfo_srtt;
}

/* After the chunk being timed is abandoned, the client has to time later
 * chunks and pick up the higher RTT.
 */
static int test_rtt_abandon(int cfd, const char *netns,
			    const unsigned char *small)
{
	int i, srtt, new_srtt, policy = SCTP_PR_SCTP_TTL;

	switch (t->rtt_abandon) {
	case RTT_SACK:	/* acked only after the lifetime runs out */
	case RTT_T3:	/* nft drops it, so no SACK comes before T3-rtx */
		send_msg(cfd, 1, false, small, 3 * MAXSEG, SCTP_PR_SCTP_TTL);
		break;
	case RTT_PRIO:
		/* nft drops the first, and the second doesn't fit in the
		 * send buffer with it.
		 */
		policy = SCTP_PR_SCTP_PRIO;
		send_msg(cfd, 1, false, small, RTT_PRIO_LEN, policy);
		send_msg(cfd, 0, false, small, RTT_PRIO_LEN, policy);
		break;
	}
	if (!wait_abandoned_policy(cfd, 1, policy, true) ||
	    !wait_acked(cfd)) {
		printf("client: message was not abandoned\n");
		return KSFT_FAIL;
	}
	/* Only a chunk that was sent can have been timed.  A message with
	 * a lifetime can expire first; the prioritized one can't.
	 */
	if (!wait_abandoned_policy(cfd, 1, policy, false)) {
		printf("client: message was abandoned before it was sent\n");
		return t->rtt_abandon == RTT_PRIO ? KSFT_FAIL : KSFT_SKIP;
	}
	srtt = client_srtt(cfd);
	if (!set_delay(netns, RTT_DELAY))
		return KSFT_FAIL;
	for (i = 0; i < RTT_PINGS; i++) {
		send_msg(cfd, 0, false, MARKER, sizeof(MARKER), 0);
		if (!wait_acked(cfd)) {
			printf("client: data not acked\n");
			return KSFT_FAIL;
		}
	}
	/* spinfo_srtt is in jiffies, so compare it with itself: the new
	 * round trip is three times the old, and the pings take the SRTT
	 * to about twice its old value, as little as exactly twice at
	 * HZ=100 after rounding, so check for 1.5 times.
	 */
	new_srtt = client_srtt(cfd);
	printf("srtt %d before the delay change, %d after\n", srtt, new_srtt);
	if (new_srtt <= srtt || 2 * new_srtt < 3 * srtt) {
		printf("client did not measure the new RTT\n");
		return KSFT_FAIL;
	}
	return KSFT_PASS;
}

static int client_socket(const char *netns)
{
	int self, other, fd;
	char path[256];

	snprintf(path, sizeof(path), "/run/netns/%s", netns);
	self = open("/proc/self/ns/net", O_RDONLY);
	other = open(path, O_RDONLY);
	if (self < 0 || other < 0)
		die("open netns");
	if (setns(other, CLONE_NEWNET))
		die("setns");
	fd = sctp_socket();
	if (setns(self, CLONE_NEWNET))
		die("setns");
	close(other);
	close(self);
	return fd;
}

int main(int argc, char **argv)
{
	struct sockaddr_in sa = {
		.sin_family = AF_INET,
		.sin_port = htons(SRV_PORT),
	};
	struct server_state s = {};
	unsigned char *big, *small;
	int lfd, sfd, cfd, i;
	unsigned long long frags_sent = 0;
	long long start = 0, left;
	bool ok, skip = false;
	long rxq;

	if (argc != 3) {
		fprintf(stderr, "usage: %s <client netns> <test>\n", argv[0]);
		return KSFT_FAIL;
	}
	for (i = 0; i < (int)ARRAY_SIZE(tests); i++)
		if (!strcmp(argv[2], tests[i].name))
			t = &tests[i];
	if (!t) {
		fprintf(stderr, "unknown test %s\n", argv[2]);
		return KSFT_FAIL;
	}
	inet_pton(AF_INET, SRV_ADDR, &sa.sin_addr);

	lfd = sctp_socket();
	if (t->pd_point) {
		setopt(lfd, SCTP_PARTIAL_DELIVERY_POINT, &t->pd_point,
		       sizeof(t->pd_point), "SCTP_PARTIAL_DELIVERY_POINT");
		subscribe(lfd, SCTP_PARTIAL_DELIVERY_EVENT);
	}
	if (t->unsent_tail || t->rtt_abandon) {
		/* One SACK for the first flight, so that none of it is still
		 * in flight when the message is abandoned.
		 */
		struct sctp_sack_info si = {
			.sack_assoc_id = SCTP_FUTURE_ASSOC,
			.sack_delay = 10,
			.sack_freq = 64,
		};

		setopt(lfd, SCTP_DELAYED_SACK, &si, sizeof(si),
		       "SCTP_DELAYED_SACK");
	}
	if (bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) || listen(lfd, 1))
		die("bind/listen");

	cfd = client_socket(argv[1]);
	if (t->unsent_tail)
		subscribe(cfd, SCTP_SEND_FAILED_EVENT);
	if (t->rtt_abandon == RTT_PRIO || t->unsent_tail == TAIL_PRIO) {
		i = t->unsent_tail ? UNSENT_PRIO_BUF : RTT_PRIO_LEN;
		if (setsockopt(cfd, SOL_SOCKET, SO_SNDBUFFORCE, &i, sizeof(i)))
			die("SO_SNDBUFFORCE");
	}
	if (t->small_len > PD_LEN) {
		/* Room for the whole message, and for a SEND_FAILED event,
		 * with its data, for each fragment.
		 */
		i = 4 * t->small_len;
		if (setsockopt(cfd, SOL_SOCKET, SO_SNDBUFFORCE, &i, sizeof(i)) ||
		    setsockopt(cfd, SOL_SOCKET, SO_RCVBUFFORCE, &i, sizeof(i)))
			die("SO_SNDBUFFORCE/SO_RCVBUFFORCE");
	}
	set_assoc_opt(cfd, SCTP_MAXSEG, MAXSEG, "SCTP_MAXSEG");
	/* Round robin, so that the small message is sent between fragments
	 * of the big one.
	 */
	set_assoc_opt(cfd, SCTP_STREAM_SCHEDULER, SCTP_SS_RR,
		      "SCTP_STREAM_SCHEDULER");
	if (t->pdapi) {
		/* Send the marker right away. Held back by Nagle, it could
		 * go out bundled behind an I-FORWARD-TSN, and nft would
		 * drop both.
		 */
		i = 1;
		setopt(cfd, SCTP_NODELAY, &i, sizeof(i), "SCTP_NODELAY");
	}
	if (connect(cfd, (struct sockaddr *)&sa, sizeof(sa)))
		die("connect");
	sfd = accept(lfd, NULL, NULL);
	if (sfd < 0)
		die("accept");

	big = malloc(BIG_LEN);
	small = malloc(t->small_len > PD_LEN ? t->small_len : PD_LEN);
	s.buf[0] = malloc(BUF_LEN);
	s.buf[1] = malloc(BUF_LEN);
	if (!big || !small || !s.buf[0] || !s.buf[1])
		die("malloc");
	for (i = 0; i < BIG_LEN; i++)
		big[i] = pattern(i);
	memset(small, 's', t->small_len > PD_LEN ? t->small_len : PD_LEN);

	if (t->reset_pending) {
		/* A message partly received on stream 0, not in partial
		 * delivery, and one in partial delivery on stream 1. Until
		 * the hold is released, nft drops a fragment of each and
		 * every I-FORWARD-TSN, so both are still pending on the
		 * server when the reset is done.
		 */
		send_msg(cfd, 0, false, small, 2500, SCTP_PR_SCTP_RTX);
		send_msg(cfd, 1, false, small, PD_LEN, SCTP_PR_SCTP_RTX);
		if (!wait_abandoned(cfd, 2)) {
			printf("client: messages were not abandoned\n");
			return KSFT_FAIL;
		}
		reset_assoc(t->reset_pending == 1 ? sfd : cfd);
		if (!wait_event(cfd, SCTP_ASSOC_RESET_EVENT)) {
			printf("client: no association reset event\n");
			return KSFT_FAIL;
		}
		/* Once the server has seen the reset too, every packet the
		 * client sent before it has arrived.
		 */
		if (!server_recv(sfd, &s, got_reset) || s.errors ||
		    !release_hold())
			return KSFT_FAIL;
		/* MIDs start again from 0, so big reuses the MID of the
		 * message left on stream 0 and must not be mixed with it.
		 */
		send_msg(cfd, 0, false, big, BIG_LEN, 0);
	} else if (t->reset_skip) {
		/* nft drops the message, and the server records the
		 * I-FORWARD-TSN that skips its MID. The client has sent it
		 * once everything is acked.
		 */
		send_msg(cfd, 1, true, small, t->small_len, SCTP_PR_SCTP_RTX);
		if (!wait_abandoned(cfd, 1) || !wait_acked(cfd)) {
			printf("client: message was not abandoned\n");
			return KSFT_FAIL;
		}
		if (t->reset_skip == SKIP_STREAMS)
			reset_stream_1(cfd);
		else
			reset_assoc(t->reset_skip == SKIP_ASSOC_SRV ? sfd : cfd);
		if (!wait_event(cfd, t->reset_skip == SKIP_STREAMS ?
				SCTP_STREAM_RESET_EVENT :
				SCTP_ASSOC_RESET_EVENT)) {
			printf("client: no reset event\n");
			return KSFT_FAIL;
		}
		/* The unordered marker below takes the skipped MID again. */
		if (!release_hold())
			return KSFT_FAIL;
	} else if (t->pdapi) {
		/* Two messages on stream 1, the first one in partial
		 * delivery. nft drops a fragment of each and holds back
		 * I-FORWARD-TSNs until the marker, sent once both are
		 * abandoned, arrives. The client then sends one
		 * I-FORWARD-TSN naming both messages, below the marker's
		 * TSN.
		 */
		send_msg(cfd, 1, t->small_uo, small, PD_LEN, SCTP_PR_SCTP_RTX);
		send_msg(cfd, 1, t->small_uo, small, 3000, SCTP_PR_SCTP_RTX);
		if (!wait_abandoned(cfd, 2)) {
			printf("client: messages were not abandoned\n");
			return KSFT_FAIL;
		}
	} else if (t->rtt_abandon) {
		send_msg(cfd, 0, false, WARMUP, sizeof(WARMUP), 0);
		if (!wait_acked(cfd)) {
			printf("client: warmup not acked\n");
			return KSFT_FAIL;
		}
		return test_rtt_abandon(cfd, argv[1], small);
	} else if (t->unsent_tail) {
		int policy = SCTP_PR_SCTP_TTL;

		/* The first DATA chunk of an association is acked right
		 * away, so get it out of the way first.
		 */
		send_msg(cfd, 0, false, WARMUP, sizeof(WARMUP), 0);
		if (!wait_acked(cfd)) {
			printf("client: warmup not acked\n");
			return KSFT_FAIL;
		}
		/* The warmup left the RTO at its minimum. Now make the round
		 * trip longer than that.
		 */
		if ((t->unsent_tail == TAIL_T3 || t->unsent_tail == TAIL_RTXQ) &&
		    !set_delay(argv[1], UNSENT_RTX_DELAY))
			return KSFT_FAIL;
		if (t->unsent_tail == TAIL_PRIO) {
			/* big doesn't fit in the send buffer with small, so
			 * it prunes small while the first flight is in
			 * flight. That flight arrives and is acked, and the
			 * rest of small is never sent.
			 */
			policy = SCTP_PR_SCTP_PRIO;
			send_msg(cfd, 1, false, small, t->small_len, policy);
			send_msg(cfd, 0, false, big, BIG_LEN, policy);
		} else {
			/* The first flight is acked after the lifetime runs
			 * out, and the rest of the message is never sent.
			 * In the T3 tests, T3-rtx abandons the first flight
			 * while it is still on its way. nft drops the
			 * FORWARD TSN sent right then, and the first flight
			 * arrives and is acked.
			 */
			frags_sent = ordered_chunks_sent(cfd);
			start = now_ms();
			send_msg(cfd, 1, false, small, t->small_len, policy);
		}
		if (t->unsent_tail == TAIL_RTXQ) {
			/* T3-rtx moved the first flight to the retransmit
			 * queue and resent one packet of it. The rest
			 * expires there, and this send, before any SACK,
			 * finds it expired when it flushes that queue.
			 */
			left = start + UNSENT_RTXQ_FLUSH - now_ms();
			if (left > 0)
				usleep(left * 1000);
			frags_sent = ordered_chunks_sent(cfd) - frags_sent;
			send_msg(cfd, 0, false, WARMUP, sizeof(WARMUP), 0);
		}
		if (!wait_abandoned_policy(cfd, 1, policy, true)) {
			printf("client: message was not abandoned\n");
			return KSFT_FAIL;
		}
		if (t->unsent_tail == TAIL_TTL || t->unsent_tail == TAIL_T3)
			frags_sent = ordered_chunks_sent(cfd) - frags_sent;
		/* Pruning counts the unsent fragments too. */
		if (t->unsent_tail == TAIL_PRIO &&
		    !wait_abandoned_policy(cfd, 1, policy, false)) {
			printf("client: no sent fragment was pruned\n");
			return KSFT_FAIL;
		}
		if (t->unsent_tail == TAIL_PRIO &&
		    abandoned_unsent(cfd, policy) < UNSENT_LEN / MAXSEG / 2) {
			printf("client: %llu unsent fragments counted as pruned\n",
			       abandoned_unsent(cfd, policy));
			return KSFT_FAIL;
		}
		/* The send buffer is still full, and any message without
		 * a priority would prune big too.
		 */
		if (t->unsent_tail == TAIL_PRIO &&
		    (!server_recv(sfd, &s, got_big) || !wait_acked(cfd))) {
			printf("client: big not delivered and acked\n");
			return KSFT_FAIL;
		}
	} else {
		send_msg(cfd, 0, t->big_uo, big, BIG_LEN, 0);
		if (t->small_len)
			send_msg(cfd, 1, t->small_uo, small, t->small_len,
				 SCTP_PR_SCTP_RTX);
	}

	if (t->reset && !t->reset_pending && !t->reset_skip) {
		ok = server_recv(sfd, &s, got_big);
		if (ok)
			reset_assoc(sfd);
		/* Only send the marker once the reset is done. */
		if (ok && !wait_event(cfd, SCTP_ASSOC_RESET_EVENT)) {
			printf("client: no association reset event\n");
			return KSFT_FAIL;
		}
	}
	send_msg(cfd, 0, false, MARKER, sizeof(MARKER), 0);

	if (t->small_len && !t->unsent_tail && !wait_abandoned(cfd, 1)) {
		printf("client: small message was not abandoned\n");
		return KSFT_FAIL;
	}
	if (t->uo_marker)
		send_msg(cfd, 1, !t->unsent_tail, UO_MARKER,
			 sizeof(UO_MARKER), 0);

	ok = server_recv(sfd, &s, got_all);
	if (!wait_acked(cfd)) {
		printf("client: data not acked\n");
		ok = false;
	}
	rxq = assoc_rx_queue();

	/* Without the drop, the FORWARD TSN sent at T3-rtx skipped the
	 * message, and the case tested nothing.
	 */
	if (t->unsent_tail == TAIL_T3 && !hold_empty()) {
		printf("client: nft dropped no FORWARD TSN\n");
		skip = true;
	}
	if (t->unsent_tail) {
		int frags = t->small_len / MAXSEG;
		int sent, unsent;

		/* One event per fragment.  Pruning doesn't say how many were
		 * sent, as big was sent at the same time.
		 */
		count_send_failed(cfd, &sent, &unsent);
		if (!sent && unsent == frags && !frags_sent &&
		    t->unsent_tail != TAIL_PRIO) {
			/* Skip, unless the other checks fail. */
			printf("client: message expired before any of it was sent\n");
			skip = true;
		} else if (!sent || !unsent || sent + unsent != frags ||
			   (t->unsent_tail != TAIL_PRIO && sent != frags_sent)) {
			printf("client: %d of %d fragments reported sent, %d unsent; %llu sent\n",
			       sent, frags, unsent, frags_sent);
			ok = false;
		}
	}

	if (!s.big && !t->pdapi && !t->reset_skip &&
	    (!t->unsent_tail || t->unsent_tail == TAIL_PRIO))
		printf("big message not delivered intact\n");
	if (!s.marker)
		printf("marker not delivered\n");
	if (t->uo_marker && !s.uo_marker)
		printf("marker on stream 1 not delivered as its own message\n");
	if (s.pd_aborts[0] || (s.pd_aborts[1] && !t->expect_pd_abort)) {
		printf("unexpected partial delivery abort\n");
		ok = false;
	}
	if (t->expect_pd_abort && !s.pd_aborts[1]) {
		printf("partial delivery on stream 1 not aborted\n");
		ok = false;
	} else if (t->expect_pd_abort && (s.pd_aborts[1] > 1 || s.pd_seq[1])) {
		printf("%d partial delivery aborts, last for MID %u, expected one for MID 0\n",
		       s.pd_aborts[1], s.pd_seq[1]);
		ok = false;
	}
	if (t->reset && t->reset_skip != SKIP_STREAMS && !s.reset_event) {
		printf("server: no association reset event\n");
		ok = false;
	}
	if (rxq < 0) {
		printf("association is gone\n");
		ok = false;
	} else if (rxq > 0) {
		printf("%ld bytes left queued on the association\n", rxq);
		ok = false;
	}

	if (!ok || s.errors)
		return KSFT_FAIL;
	return skip ? KSFT_SKIP : KSFT_PASS;
}
