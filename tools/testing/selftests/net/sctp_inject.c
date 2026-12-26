// SPDX-License-Identifier: GPL-2.0
/*
 * Helper for sctp_inject.sh: a scripted SCTP peer, to send exact chunk
 * sequences at the kernel's SCTP receiver.
 *
 * The receiver is a SOCK_SEQPACKET socket in the current network namespace,
 * at SRV_ADDR. The peer sends and receives raw frames on veth0 in the
 * namespace given on the command line, which has no address, so that its
 * own SCTP stack never sees the association. Each chunk goes in a packet
 * of its own, and the receiver is read after every step. A test passes
 * if the reads match, the receiver never sends an ABORT, partial delivery
 * is aborted as often as expected, and the receiver holds no data at the
 * end.
 *
 * Notation in the tests below: DATA(tsn, flags, sid, ssn, len),
 * IDATA(tsn, flags, sid, mid, fsn, len), FWD(cum, sid, ssn), FWD_TSN(cum)
 * and IFWD(cum, sid, unordered, mid), with TSNs relative to the peer's
 * initial TSN. A read is its length, negative if it ended a message.
 *
 * Usage: sctp_inject <peer netns> <test>
 * Exit status: 0 pass, 1 fail, 4 skip.
 */
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <linux/if_packet.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <linux/sctp.h>

#include "kselftest.h"

#ifndef SOL_SCTP
#define SOL_SCTP	132
#endif

#define SRV_ADDR	"10.0.0.1"
#define PEER_ADDR	"10.0.0.2"
#define SRV_PORT	5000
#define PEER_PORT	5001
#define PEER_TAG	0x11223344
#define PEER_TSN	1000
#define PD_POINT	1000
#define FRAG		1200	/* payload of a fragment */
#define LAST		100	/* payload of a last fragment or whole message */
#define STEP_MS		30
#define MAX_READS	16
#define MAX_STEPS	8
#define NO_SID		0xffff	/* a FORWARD TSN that names no stream */

#define F_E		0x01
#define F_B		0x02
#define F_U		0x04

#define CHUNK_DATA	0
#define CHUNK_INIT	1
#define CHUNK_INIT_ACK	2
#define CHUNK_SACK	3
#define CHUNK_ABORT	6
#define CHUNK_COOKIE	10
#define CHUNK_COOKIE_ACK 11
#define CHUNK_IDATA	64
#define CHUNK_FWD	192
#define CHUNK_IFWD	194

enum step_type { STEP_END, DATA, IDATA, FWD, IFWD, RESTART };

struct step {
	enum step_type type;
	uint32_t tsn;		/* cumulative TSN for FWD and IFWD */
	uint8_t flags;		/* the unordered flag for IFWD */
	uint16_t sid;
	uint32_t seq;		/* SSN or MID */
	uint32_t fsn;
	int len;
};

struct test {
	const char *name;
	bool intl;		/* negotiate I-DATA */
	struct step steps[MAX_STEPS];
	int reads[MAX_READS];	/* expected; 0 ends the list */
	int any_reads;		/* or: this many bytes, last read ending it */
	int pd_aborts;		/* expected partial delivery aborts */
};

#define S_DATA(t, f, s, n, l)	  { DATA, t, f, s, n, 0, l }
#define S_IDATA(t, f, s, m, n, l) { IDATA, t, f, s, m, n, l }
#define S_FWD(c, s, n)		  { FWD, c, 0, s, n, 0, 0 }
#define S_FWD_TSN(c)		  { FWD, c, 0, NO_SID, 0, 0, 0 }
#define S_IFWD(c, s, u, m)	  { IFWD, c, u, s, m, 0, 0 }
#define S_RESTART		  { RESTART }	/* new tag and TSNs */

static const struct test tests[] = {
	/* The middle of a skipped ordered message arrives after the
	 * FORWARD TSN. It is late, not a protocol violation. The first
	 * fragment is past the partial delivery point, so the skip aborts
	 * its partial delivery.
	 */
	{ .name = "late_ordered_data",
	  .steps = { S_DATA(0, F_B, 1, 0, FRAG), S_FWD(0, 1, 0),
		     S_DATA(2, 0, 1, 0, FRAG), S_DATA(1, F_B | F_E, 0, 0, LAST),
		     S_DATA(3, F_B | F_E, 1, 1, LAST) },
	  .reads = { FRAG, -LAST, -LAST }, .pd_aborts = 1 },
	{ .name = "late_ordered_idata", .intl = true,
	  .steps = { S_IDATA(0, F_B, 1, 0, 0, FRAG), S_IFWD(0, 1, 0, 0),
		     S_IDATA(2, 0, 1, 0, 2, FRAG),
		     S_IDATA(1, F_B | F_E, 0, 0, 0, LAST),
		     S_IDATA(3, F_B | F_E, 1, 1, 0, LAST) },
	  .reads = { FRAG, -LAST, -LAST }, .pd_aborts = 1 },
	/* Fragments of a skipped message that arrived before the FORWARD
	 * TSN, above its cumulative TSN, must go with the skip. Once the
	 * late ones move the cumulative TSN past them, nothing else frees
	 * them, and the next message can't start a partial delivery.
	 */
	{ .name = "early_ordered_data",
	  .steps = { S_DATA(3, 0, 1, 0, FRAG), S_FWD(1, 1, 0),
		     S_DATA(2, 0, 1, 0, FRAG), S_DATA(4, F_E, 1, 0, LAST),
		     S_DATA(5, F_B, 2, 0, FRAG), S_DATA(6, F_E, 2, 0, LAST) },
	  .reads = { FRAG, -LAST } },
	/* Late fragments of a skipped unordered message must be dropped,
	 * also after another message on the stream.
	 */
	{ .name = "late_unordered_idata", .intl = true,
	  .steps = { S_IDATA(0, F_U | F_B, 1, 0, 0, FRAG),
		     S_IFWD(0, 1, 1, 0),
		     S_IDATA(1, F_U | F_B | F_E, 1, 1, 0, LAST),
		     S_IDATA(2, F_U, 1, 0, 1, FRAG),
		     S_IDATA(3, F_U | F_E, 1, 0, 2, LAST) },
	  .reads = { FRAG, -LAST }, .pd_aborts = 1 },
	/* An older I-FORWARD-TSN arriving after a newer one doesn't make
	 * the receiver forget the newer skip: a late fragment of MID 5 is
	 * still dropped.
	 */
	{ .name = "unordered_skip_highest", .intl = true,
	  .steps = { S_IFWD(1, 1, 1, 5), S_IFWD(0, 1, 1, 3),
		     S_IDATA(2, F_U, 1, 5, 1, FRAG),
		     S_IDATA(3, F_U | F_B | F_E, 1, 6, 0, LAST) },
	  .reads = { -LAST } },
	/* The skip is still remembered just short of that distance. */
	{ .name = "unordered_skip_remembered", .intl = true,
	  .steps = { S_IFWD(0, 1, 1, 0),
		     S_IDATA(1, F_U | F_B | F_E, 1, (1U << 30) - 1, 0, LAST),
		     S_IDATA(2, F_U | F_E, 1, 0, 1, LAST) },
	  .reads = { -LAST } },
	/* A skipped unordered MID can be sent again 2^32 messages later,
	 * so the skip is forgotten once the stream is 2^30 messages past
	 * it, the shortest distance that does so.  MID 0 is then delivered,
	 * not dropped as a late fragment.
	 */
	{ .name = "unordered_skip_expires", .intl = true,
	  .steps = { S_IFWD(0, 1, 1, 0),
		     S_IDATA(1, F_U | F_B | F_E, 1, 1U << 30, 0, LAST),
		     S_IDATA(2, F_U | F_B | F_E, 1, 0, 0, LAST) },
	  .reads = { -LAST, -LAST } },
	/* A FORWARD TSN about an earlier message, sent twice, must not
	 * abort the partial delivery of a live one.
	 */
	{ .name = "fwdtsn_beside_live_pd",
	  .steps = { S_DATA(1, F_B, 1, 0, FRAG), S_DATA(2, 0, 1, 0, FRAG),
		     S_FWD(0, 0, 0), S_DATA(3, 0, 1, 0, FRAG), S_FWD(0, 0, 0),
		     S_DATA(4, F_E, 1, 0, LAST) },
	  .any_reads = 3 * FRAG + LAST },
	/* A FORWARD TSN that skips the rest of a message in partial
	 * delivery must abort it, once. An unordered message can only be
	 * skipped by TSN: this one names an abandoned message on another
	 * stream.
	 */
	{ .name = "fwdtsn_skips_unordered_pd",
	  .steps = { S_DATA(0, F_U | F_B, 1, 0, FRAG), S_FWD(2, 2, 0),
		     S_DATA(3, F_U | F_B | F_E, 1, 0, LAST) },
	  .reads = { FRAG, -LAST }, .pd_aborts = 1 },
	/* A sender that frees the unsent rest of an abandoned message
	 * without TSNs skips it up to the last fragment it sent. The next
	 * TSN is then the first fragment of the next message.
	 */
	{ .name = "fwdtsn_reaches_unordered_pd",
	  .steps = { S_DATA(0, F_U | F_B, 1, 0, FRAG), S_FWD_TSN(0),
		     S_DATA(1, F_U | F_B, 1, 0, FRAG),
		     S_DATA(2, F_U | F_E, 1, 0, LAST) },
	  .reads = { FRAG, FRAG, -LAST }, .pd_aborts = 1 },
	/* The same when more than one fragment was handed over: the
	 * cumulative TSN reaches the first one, and the rest was freed.
	 */
	{ .name = "fwdtsn_reaches_pd_start",
	  .steps = { S_DATA(0, F_U | F_B, 1, 0, FRAG),
		     S_DATA(1, F_U, 1, 0, FRAG), S_FWD_TSN(0),
		     S_DATA(2, F_U | F_B | F_E, 1, 0, LAST) },
	  .reads = { FRAG, FRAG, -LAST }, .pd_aborts = 1 },
	/* An ordered one is skipped by TSN and named. */
	{ .name = "fwdtsn_skips_ordered_pd",
	  .steps = { S_DATA(0, F_B, 1, 0, FRAG), S_FWD(1, 1, 0),
		     S_DATA(2, F_B | F_E, 1, 1, LAST) },
	  .reads = { FRAG, -LAST }, .pd_aborts = 1 },
	/* The same when the FORWARD TSN reaches only the first of the
	 * fragments handed over.
	 */
	{ .name = "fwdtsn_names_ordered_pd",
	  .steps = { S_DATA(0, F_B, 1, 0, FRAG), S_DATA(1, 0, 1, 0, FRAG),
		     S_FWD(0, 1, 0), S_DATA(2, F_B | F_E, 1, 1, LAST) },
	  .reads = { FRAG, FRAG, -LAST }, .pd_aborts = 1 },
	/* A peer can also name the message without its cumulative TSN
	 * reaching it, against RFC 3758. Partial delivery must still end,
	 * or the next message waits behind it.
	 */
	{ .name = "fwdtsn_names_pd_only",
	  .steps = { S_DATA(0, F_B | F_E, 2, 0, LAST),
		     S_DATA(1, F_B, 1, 0, FRAG), S_FWD(0, 1, 0),
		     S_DATA(2, F_B | F_E, 1, 1, LAST) },
	  .reads = { -LAST, FRAG, -LAST }, .pd_aborts = 1 },
	/* Partial delivery of SSN 1 must wait for SSN 0, here a whole
	 * message that fills the gap below it.
	 */
	{ .name = "pd_waits_for_whole",
	  .steps = { S_DATA(1, F_B, 1, 1, FRAG),
		     S_DATA(0, F_B | F_E, 1, 0, LAST),
		     S_DATA(2, 0, 1, 1, FRAG), S_DATA(3, F_E, 1, 1, LAST) },
	  .reads = { -LAST, 2 * FRAG, -LAST } },
	/* The same when the message below is fragmented: it can't be
	 * reassembled during partial delivery.
	 */
	{ .name = "pd_waits_for_fragmented",
	  .steps = { S_DATA(2, F_B, 1, 1, FRAG), S_DATA(0, F_B, 1, 0, FRAG),
		     S_DATA(1, F_E, 1, 0, LAST), S_DATA(3, F_E, 1, 1, LAST) },
	  .reads = { -(FRAG + LAST), -(FRAG + LAST) } },
	{ .name = "pd_other_stream",
	  .steps = { S_DATA(1, F_B, 2, 0, FRAG), S_DATA(2, F_E, 2, 0, LAST),
		     S_DATA(0, F_B | F_E, 1, 0, LAST) },
	  .reads = { -(FRAG + LAST), -LAST } },
	{ .name = "pd_unordered",
	  .steps = { S_DATA(1, F_U | F_B, 1, 0, FRAG),
		     S_DATA(2, F_U | F_E, 1, 0, LAST),
		     S_DATA(0, F_B | F_E, 1, 0, LAST) },
	  .reads = { -(FRAG + LAST), -LAST } },
	{ .name = "pd_after_fwdtsn",
	  .steps = { S_DATA(1, F_B, 1, 1, FRAG), S_FWD(0, 1, 0),
		     S_DATA(2, 0, 1, 1, FRAG), S_DATA(3, F_E, 1, 1, LAST) },
	  .reads = { 2 * FRAG, -LAST } },
	/* A message with a later SSN must not be handed over first. */
	{ .name = "pd_ssn_ahead",
	  .steps = { S_DATA(0, F_B, 1, 1, FRAG), S_DATA(1, 0, 1, 1, FRAG),
		     S_DATA(3, F_B | F_E, 1, 0, LAST),
		     S_DATA(2, F_E, 1, 1, LAST) },
	  .reads = { -LAST, -(2 * FRAG + LAST) } },
	/* Partial delivery must go on once a whole message fills the gap
	 * before it.
	 */
	{ .name = "pd_after_gap",
	  .steps = { S_DATA(1, F_B, 2, 0, FRAG),
		     S_DATA(0, F_B | F_E, 1, 0, LAST),
		     S_DATA(2, 0, 2, 0, FRAG), S_DATA(3, F_E, 2, 0, LAST) },
	  .reads = { -LAST, 2 * FRAG, -LAST } },
	/* A whole fragmented message that a FORWARD TSN releases from the
	 * ordering lobby must wait for the partial delivery on another
	 * stream, not be read as its end.
	 */
	{ .name = "pd_lobby_reaped",
	  .steps = { S_DATA(0, F_B, 2, 1, LAST), S_DATA(1, F_E, 2, 1, LAST),
		     S_DATA(2, F_B, 1, 0, FRAG), S_FWD(1, 2, 0),
		     S_DATA(3, F_E, 1, 0, LAST) },
	  .reads = { FRAG, -LAST, -(2 * LAST) } },
	/* Messages that waited in the lobby during partial delivery go
	 * first when it ends, in order.
	 */
	{ .name = "pd_lobby_first",
	  .steps = { S_DATA(0, F_B, 1, 0, FRAG),
		     S_DATA(3, F_B | F_E, 2, 0, LAST),
		     S_DATA(4, F_B, 2, 1, FRAG), S_DATA(5, F_E, 2, 1, LAST),
		     S_DATA(1, 0, 1, 0, FRAG), S_DATA(2, F_E, 1, 0, LAST) },
	  .reads = { FRAG, FRAG, -LAST, -LAST, -(FRAG + LAST) } },
	/* A restart frees the rest of the message in partial delivery.
	 * Messages after it, whole or fragmented, must not wait for it.
	 */
	{ .name = "restart_ends_pd",
	  .steps = { S_DATA(0, F_B, 1, 0, FRAG), S_RESTART,
		     S_DATA(0, F_B | F_E, 1, 0, LAST),
		     S_DATA(1, F_B, 1, 1, FRAG), S_DATA(2, F_E, 1, 1, LAST) },
	  .reads = { FRAG, -LAST, FRAG, -LAST }, .pd_aborts = 1 },
	{ .name = "restart_ends_pd_idata", .intl = true,
	  .steps = { S_IDATA(0, F_B, 1, 0, 0, FRAG), S_RESTART,
		     S_IDATA(0, F_B | F_E, 1, 0, 0, LAST),
		     S_IDATA(1, F_B, 1, 1, 0, FRAG),
		     S_IDATA(2, F_E, 1, 1, 0, LAST) },
	  .reads = { FRAG, -LAST, FRAG, -LAST }, .pd_aborts = 1 },
};

static const struct test *t;

static int pkt_fd, ifindex;
static uint8_t peer_mac[ETH_ALEN];
static uint8_t srv_mac[ETH_ALEN];
static uint32_t srv_tag;
static uint32_t peer_tag = PEER_TAG;
static uint32_t peer_tsn = PEER_TSN;	/* step TSNs count from here */
static int aborts;

struct reads {
	int len[MAX_READS];
	int n;
	int bytes;
	bool eor;		/* the last read ended a message */
	int pd_aborts;
	int pd_bad;		/* other partial delivery events */
};

static void die(const char *what)
{
	fprintf(stderr, "%s: %s\n", what, strerror(errno));
	exit(KSFT_FAIL);
}

static uint32_t crc32c(const uint8_t *p, size_t len)
{
	uint32_t crc = ~0U;
	int i;

	while (len--) {
		crc ^= *p++;
		for (i = 0; i < 8; i++)
			crc = crc & 1 ? (crc >> 1) ^ 0x82f63b78 : crc >> 1;
	}
	return ~crc;
}

static uint16_t ip_csum(const void *buf, int len)
{
	const uint16_t *p = buf;
	uint32_t sum = 0;

	for (; len > 1; len -= 2)
		sum += *p++;
	while (sum >> 16)
		sum = (sum & 0xffff) + (sum >> 16);
	return ~sum;
}

static void put16(uint8_t *p, uint16_t v)
{
	v = htons(v);
	memcpy(p, &v, 2);
}

static void put32(uint8_t *p, uint32_t v)
{
	v = htonl(v);
	memcpy(p, &v, 4);
}

static uint16_t get16(const uint8_t *p)
{
	uint16_t v;

	memcpy(&v, p, 2);
	return ntohs(v);
}

static uint32_t get32(const uint8_t *p)
{
	uint32_t v;

	memcpy(&v, p, 4);
	return ntohl(v);
}

/* Send one SCTP packet carrying @len bytes of chunks, padded already. */
static void send_pkt(uint32_t tag, const uint8_t *chunks, size_t len)
{
	uint8_t buf[ETH_HLEN + 20 + 12 + 2048] = {};
	struct sockaddr_ll sll = {
		.sll_family = AF_PACKET,
		.sll_ifindex = ifindex,
		.sll_halen = ETH_ALEN,
	};
	uint8_t *ip = buf + ETH_HLEN;
	uint8_t *sh = ip + 20;

	if (len > sizeof(buf) - (sh + 12 - buf))
		die("chunk too long");
	memcpy(buf, srv_mac, ETH_ALEN);
	memcpy(buf + ETH_ALEN, peer_mac, ETH_ALEN);
	put16(buf + 2 * ETH_ALEN, ETH_P_IP);

	ip[0] = 0x45;
	put16(ip + 2, 20 + 12 + len);
	ip[6] = 0x40;		/* DF */
	ip[8] = 64;
	ip[9] = IPPROTO_SCTP;
	inet_pton(AF_INET, PEER_ADDR, ip + 12);
	inet_pton(AF_INET, SRV_ADDR, ip + 16);
	memcpy(ip + 10, &(uint16_t){ ip_csum(ip, 20) }, 2);

	put16(sh, PEER_PORT);
	put16(sh + 2, SRV_PORT);
	put32(sh + 4, tag);
	memcpy(sh + 12, chunks, len);
	/* The CRC32c is stored little endian. */
	memcpy(sh + 8, &(uint32_t){ htole32(crc32c(sh, 12 + len)) }, 4);

	memcpy(sll.sll_addr, srv_mac, ETH_ALEN);
	if (sendto(pkt_fd, buf, sh + 12 + len - buf, 0,
		   (struct sockaddr *)&sll, sizeof(sll)) < 0)
		die("sendto");
}

/* Receive the chunks of one SCTP packet from the receiver, or return 0
 * once @ms pass without one.
 */
static int recv_pkt(uint8_t *chunks, size_t size, int ms)
{
	struct pollfd pfd = { .fd = pkt_fd, .events = POLLIN };
	uint8_t buf[ETH_HLEN + 20 + 12 + 4096];

	while (poll(&pfd, 1, ms) > 0) {
		uint8_t *ip = buf + ETH_HLEN;
		struct sockaddr_ll sll;
		socklen_t slen = sizeof(sll);
		ssize_t n;
		int ihl, len;

		n = recvfrom(pkt_fd, buf, sizeof(buf), 0,
			     (struct sockaddr *)&sll, &slen);
		/* Skip the peer's own packets. */
		if (n < ETH_HLEN + 20 + 12 ||
		    sll.sll_pkttype == PACKET_OUTGOING ||
		    get16(buf + 2 * ETH_ALEN) != ETH_P_IP ||
		    ip[9] != IPPROTO_SCTP)
			continue;
		ihl = (ip[0] & 0xf) * 4;
		len = n - ETH_HLEN - ihl - 12;
		if (len < 0 || (size_t)len > size)
			continue;
		memcpy(chunks, ip + ihl + 12, len);
		return len;
	}
	return 0;
}

/* Count any ABORT among the chunks the receiver sent. */
static void note_chunks(const uint8_t *c, int len)
{
	int off = 0;

	while (off + 4 <= len) {
		int clen = get16(c + off + 2);

		if (clen < 4)
			break;
		if (c[off] == CHUNK_ABORT) {
			printf("receiver sent an ABORT\n");
			aborts++;
		}
		off += (clen + 3) & ~3;
	}
}

static int pad4(int len)
{
	return (len + 3) & ~3;
}

static bool handshake(void);

static void send_step(const struct step *s)
{
	uint8_t c[2048];
	int len = 0;

	memset(c, 0x5a, sizeof(c));
	switch (s->type) {
	case STEP_END:
		return;
	case RESTART:
		/* A new INIT tag makes the COOKIE ECHO a restart. */
		peer_tag++;
		peer_tsn += 0x10000;
		if (!handshake())
			die("restart");
		return;
	case DATA:
		len = 16 + s->len;
		c[0] = CHUNK_DATA;
		c[1] = s->flags;
		put16(c + 2, len);
		put32(c + 4, peer_tsn + s->tsn);
		put16(c + 8, s->sid);
		put16(c + 10, s->seq);
		put32(c + 12, 0);
		break;
	case IDATA:
		len = 20 + s->len;
		c[0] = CHUNK_IDATA;
		c[1] = s->flags;
		put16(c + 2, len);
		put32(c + 4, peer_tsn + s->tsn);
		put16(c + 8, s->sid);
		put16(c + 10, 0);
		put32(c + 12, s->seq);
		/* The PPID in a first fragment, the FSN in the others. */
		put32(c + 16, s->fsn);
		break;
	case FWD:
		len = s->sid == NO_SID ? 8 : 12;
		c[0] = CHUNK_FWD;
		c[1] = 0;
		put16(c + 2, len);
		put32(c + 4, peer_tsn + s->tsn);
		if (s->sid != NO_SID) {
			put16(c + 8, s->sid);
			put16(c + 10, s->seq);
		}
		break;
	case IFWD:
		len = 16;
		c[0] = CHUNK_IFWD;
		c[1] = 0;
		put16(c + 2, len);
		put32(c + 4, peer_tsn + s->tsn);
		put16(c + 8, s->sid);
		put16(c + 10, s->flags ? 1 : 0);
		put32(c + 12, s->seq);
		break;
	}
	memset(c + len, 0, pad4(len) - len);
	send_pkt(srv_tag, c, pad4(len));
}

/* Every partial delivery here is on stream 1. Without I-DATA, the event
 * always says stream 0.
 */
static void note_pdapi(const struct sctp_pdapi_event *pe, struct reads *r)
{
	if (pe->pdapi_indication != SCTP_PARTIAL_DELIVERY_ABORTED ||
	    (t->intl && pe->pdapi_stream != 1)) {
		printf("unexpected partial delivery event %u on stream %u\n",
		       pe->pdapi_indication, pe->pdapi_stream);
		r->pd_bad++;
		return;
	}
	printf("partial delivery aborted\n");
	r->pd_aborts++;
}

/* Bytes the receiver still holds for the association: unread, or kept in
 * its reassembly and ordering queues.
 */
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

/* Read everything the receiver has, then note what it sent the peer. */
static void drain(int rfd, struct reads *r)
{
	static uint8_t buf[1 << 16];
	uint8_t c[4096];
	int n;

	usleep(STEP_MS * 1000);
	for (;;) {
		struct iovec iov = { buf, sizeof(buf) };
		struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1 };
		ssize_t len = recvmsg(rfd, &msg, MSG_DONTWAIT);

		if (len < 0)
			break;
		if (msg.msg_flags & MSG_NOTIFICATION) {
			union sctp_notification *sn = (void *)buf;

			if (sn->sn_header.sn_type ==
			    SCTP_PARTIAL_DELIVERY_EVENT)
				note_pdapi(&sn->sn_pdapi_event, r);
			continue;
		}
		if (r->n < MAX_READS)
			r->len[r->n] = msg.msg_flags & MSG_EOR ? -len : len;
		r->n++;
		r->bytes += len;
		r->eor = msg.msg_flags & MSG_EOR;
	}
	while ((n = recv_pkt(c, sizeof(c), 1)) > 0)
		note_chunks(c, n);
}

static int receiver_socket(void)
{
	struct sockaddr_in sin = {
		.sin_family = AF_INET,
		.sin_port = htons(SRV_PORT),
	};
	struct sctp_assoc_value av = {
		.assoc_id = SCTP_FUTURE_ASSOC,
		.assoc_value = t->intl,
	};
	struct sctp_paddrparams pp = {
		.spp_assoc_id = SCTP_FUTURE_ASSOC,
		.spp_flags = SPP_HB_DISABLE,
	};
	struct sctp_event ev = {
		.se_assoc_id = SCTP_FUTURE_ASSOC,
		.se_type = SCTP_PARTIAL_DELIVERY_EVENT,
		.se_on = 1,
	};
	struct linger lin = { .l_onoff = 1, .l_linger = 0 };
	int fd, val;

	fd = socket(AF_INET, SOCK_SEQPACKET, IPPROTO_SCTP);
	if (fd < 0) {
		perror("socket");
		exit(errno == EPROTONOSUPPORT ? KSFT_SKIP : KSFT_FAIL);
	}
	val = 2;
	if (setsockopt(fd, SOL_SCTP, SCTP_FRAGMENT_INTERLEAVE, &val,
		       sizeof(val)))
		die("SCTP_FRAGMENT_INTERLEAVE");
	if (setsockopt(fd, SOL_SCTP, SCTP_INTERLEAVING_SUPPORTED, &av,
		       sizeof(av))) {
		perror("SCTP_INTERLEAVING_SUPPORTED");
		exit(KSFT_FAIL);
	}
	val = PD_POINT;
	if (setsockopt(fd, SOL_SCTP, SCTP_PARTIAL_DELIVERY_POINT, &val,
		       sizeof(val)))
		die("SCTP_PARTIAL_DELIVERY_POINT");
	if (setsockopt(fd, SOL_SCTP, SCTP_PEER_ADDR_PARAMS, &pp, sizeof(pp)))
		die("SCTP_PEER_ADDR_PARAMS");
	if (setsockopt(fd, SOL_SCTP, SCTP_EVENT, &ev, sizeof(ev)))
		die("SCTP_EVENT");
	val = 1 << 20;
	setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &val, sizeof(val));
	/* The peer never answers a SHUTDOWN, so end with an ABORT instead. */
	if (setsockopt(fd, SOL_SOCKET, SO_LINGER, &lin, sizeof(lin)))
		die("SO_LINGER");
	inet_pton(AF_INET, SRV_ADDR, &sin.sin_addr);
	if (bind(fd, (struct sockaddr *)&sin, sizeof(sin)) || listen(fd, 1))
		die("bind/listen");
	return fd;
}

/* Wait for a packet from the receiver whose first chunk is @type. */
static int expect_chunk(uint8_t type, uint8_t *c, size_t size)
{
	int n, tries;

	for (tries = 0; tries < 10; tries++) {
		n = recv_pkt(c, size, 500);
		if (n >= 4 && c[0] == type)
			return n;
	}
	printf("no chunk of type %u from the receiver\n", type);
	return -1;
}

/* INIT, INIT ACK, COOKIE ECHO, COOKIE ACK. */
static bool handshake(void)
{
	uint8_t c[2048];
	int n, off, len;

	memset(c, 0, sizeof(c));
	c[0] = CHUNK_INIT;
	put32(c + 4, peer_tag);
	put32(c + 8, 1 << 20);		/* a_rwnd */
	put16(c + 12, 4);		/* outbound streams */
	put16(c + 14, 4);		/* inbound streams */
	put32(c + 16, peer_tsn);
	off = 20;
	put16(c + off, 0xc000);		/* Forward-TSN-Supported */
	put16(c + off + 2, 4);
	off += 4;
	/* Supported Extensions */
	put16(c + off, 0x8008);
	c[off + 4] = CHUNK_FWD;
	len = 5;
	if (t->intl) {
		c[off + 5] = CHUNK_IDATA;
		c[off + 6] = CHUNK_IFWD;
		len = 7;
	}
	put16(c + off + 2, len);
	off += pad4(len);
	put16(c + 2, off);
	send_pkt(0, c, off);

	n = expect_chunk(CHUNK_INIT_ACK, c, sizeof(c));
	if (n < 20)
		return false;
	srv_tag = get32(c + 4);
	len = get16(c + 2);
	for (off = 20; off + 4 <= len && off + 4 <= n;
	     off += pad4(get16(c + off + 2))) {
		int plen = get16(c + off + 2);

		if (plen < 4 || off + plen > n)
			break;
		if (get16(c + off) == 7) {	/* State Cookie */
			uint8_t echo[2048];

			if (pad4(plen) > (int)sizeof(echo))
				break;
			echo[0] = CHUNK_COOKIE;
			echo[1] = 0;
			put16(echo + 2, plen);
			memcpy(echo + 4, c + off + 4, plen - 4);
			memset(echo + plen, 0, pad4(plen) - plen);
			send_pkt(srv_tag, echo, pad4(plen));
			return expect_chunk(CHUNK_COOKIE_ACK, c,
					    sizeof(c)) > 0;
		}
	}
	printf("no State Cookie in the INIT ACK\n");
	return false;
}

/* Open the packet socket on veth0 in @netns. */
static void peer_socket(const char *netns)
{
	struct sockaddr_ll sll = {
		.sll_family = AF_PACKET,
		.sll_protocol = htons(ETH_P_IP),
	};
	int self, other, fd;
	struct ifreq ifr = {};
	char path[256];

	snprintf(path, sizeof(path), "/run/netns/%s", netns);
	self = open("/proc/self/ns/net", O_RDONLY);
	other = open(path, O_RDONLY);
	if (self < 0 || other < 0)
		die("open netns");
	if (setns(other, CLONE_NEWNET))
		die("setns");

	pkt_fd = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_IP));
	if (pkt_fd < 0)
		die("AF_PACKET socket");
	strcpy(ifr.ifr_name, "veth0");
	if (ioctl(pkt_fd, SIOCGIFINDEX, &ifr))
		die("SIOCGIFINDEX");
	ifindex = ifr.ifr_ifindex;
	if (ioctl(pkt_fd, SIOCGIFHWADDR, &ifr))
		die("SIOCGIFHWADDR");
	memcpy(peer_mac, ifr.ifr_hwaddr.sa_data, ETH_ALEN);
	sll.sll_ifindex = ifindex;
	if (bind(pkt_fd, (struct sockaddr *)&sll, sizeof(sll)))
		die("bind AF_PACKET");

	if (setns(self, CLONE_NEWNET))
		die("setns");
	close(other);
	close(self);

	/* The receiver's MAC, from veth0 in this namespace. */
	fd = socket(AF_INET, SOCK_DGRAM, 0);
	strcpy(ifr.ifr_name, "veth0");
	if (fd < 0 || ioctl(fd, SIOCGIFHWADDR, &ifr))
		die("receiver SIOCGIFHWADDR");
	memcpy(srv_mac, ifr.ifr_hwaddr.sa_data, ETH_ALEN);
	close(fd);
}

static bool check_reads(const struct reads *r)
{
	int i, n = 0;

	if (t->any_reads) {
		if (r->bytes == t->any_reads && r->eor)
			return true;
		printf("read %d bytes%s, expected %d ending a message\n",
		       r->bytes, r->eor ? " ending a message" : "",
		       t->any_reads);
		return false;
	}
	while (n < MAX_READS && t->reads[n])
		n++;
	if (r->n == n && !memcmp(r->len, t->reads, n * sizeof(int)))
		return true;
	printf("reads:");
	for (i = 0; i < r->n && i < MAX_READS; i++)
		printf(" %d", r->len[i]);
	printf(", expected:");
	for (i = 0; i < n; i++)
		printf(" %d", t->reads[i]);
	printf("\n");
	return false;
}

int main(int argc, char **argv)
{
	struct reads r = {};
	int i, rfd;
	long rxq;
	bool ok;

	if (argc != 3) {
		fprintf(stderr, "usage: %s <peer netns> <test>\n", argv[0]);
		return KSFT_FAIL;
	}
	for (i = 0; i < (int)ARRAY_SIZE(tests); i++)
		if (!strcmp(argv[2], tests[i].name))
			t = &tests[i];
	if (!t) {
		fprintf(stderr, "unknown test %s\n", argv[2]);
		return KSFT_FAIL;
	}

	rfd = receiver_socket();
	peer_socket(argv[1]);
	if (!handshake())
		return KSFT_FAIL;
	drain(rfd, &r);

	for (i = 0; i < MAX_STEPS && t->steps[i].type != STEP_END; i++) {
		send_step(&t->steps[i]);
		drain(rfd, &r);
	}

	ok = check_reads(&r);
	if (aborts)
		ok = false;
	if (r.pd_aborts != t->pd_aborts || r.pd_bad) {
		printf("%d partial delivery aborts, expected %d\n",
		       r.pd_aborts, t->pd_aborts);
		ok = false;
	}
	rxq = assoc_rx_queue();
	if (rxq != 0) {
		printf("receiver holds %ld bytes\n", rxq);
		ok = false;
	}
	return ok ? KSFT_PASS : KSFT_FAIL;
}
