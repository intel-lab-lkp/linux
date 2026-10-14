// SPDX-License-Identifier: (GPL-2.0-only OR BSD-3-Clause)
/*
 * J1939 multi-frame wire selftests: TP and ETP against CAN_RAW.
 *
 * A CAN_RAW socket plays the transport peer and drives the full handshake
 * against the kernel J1939 stack over the wire, in both directions: for TP the
 * raw side answers RTS/CTS and exchanges DT frames with EOMA; ETP does the same
 * with a payload spanning several CTS blocks (DPO windows). The tests also
 * cover the CTS block limit and the abort and timeout paths. Those edge cases
 * are TP only; ETP has no equivalents here yet.
 *
 * Timing limitation: the abort/timeout tests wait with wide receive windows
 * rather than tight bounds, because timing over vcan under QEMU is not tightly
 * bounded. They catch a gross timer regression (e.g. a doubled timeout) but not
 * a subtle shift; see the per-test comments.
 *
 * Coverage limitation: a received Connection Abort is exercised RX-side only;
 * there is no kernel-as-transmitter received-abort test, matching the known
 * net-next limitation that a TX session ignores an incoming Connection Abort.
 *
 * The vcan interface is set up by the caller (see test_j1939_multi.sh); its name
 * is passed via the CANIF environment variable.
 */
#include <errno.h>

#include "kselftest_harness.h"
#include "j1939_tests.h"

#define SA_LOCAL		0x90	/* the J1939 socket under test */
#define SA_PEER			0x20	/* the CAN_RAW transport peer */
#define PGN_DATA		0x0feef	/* transported message PGN */
/*
 * Priority for frames this test injects as the CAN_RAW peer; the stack
 * does not check it. SAE J1939-21:2001 lists 7 as the TP.CM/TP.DT
 * default; the kernel defaults its own J1939 TX to 6 (J1939_PRIO_DEFAULT).
 */
#define PRIO			7

#define TP_CTL			0x0ec00
#define TP_DAT			0x0eb00
#define ETP_CTL			0x0c800
#define ETP_DAT			0x0c700

#define TP_CMD_RTS		0x10
#define TP_CMD_CTS		0x11
#define TP_CMD_EOMA		0x13
#define TP_CMD_ABORT		0xff
#define ETP_CMD_RTS		0x14
#define ETP_CMD_CTS		0x15
#define ETP_CMD_DPO		0x16
#define ETP_CMD_EOMA		0x17

/* TP.Abort reason codes (not durations), from the kernel's enum j1939_xtp_abort */
#define ABORT_REASON_TIMEOUT	3	/* J1939_XTP_ABORT_TIMEOUT */
#define ABORT_REASON_BUSY	1	/* J1939_XTP_ABORT_BUSY */

/* TP responder T2: wait for the next DT after CTS (ISO 11783-3:1998 §3.10.2.4). */
#define TP_T2_MS		1250
#define TP_RX_ABORT_WAIT_MS	(TP_T2_MS * 2)	/* generous; floor check is the real test */

#define TP_SIZE			200
#define ETP_SIZE		6000		/* > TP max 1785 (255*7); several blocks */

FIXTURE(j1939_multi)
{
	int ifindex;
	int j1939;
	int raw;
};

FIXTURE_SETUP(j1939_multi)
{
	self->j1939 = -1;
	self->raw = -1;

	J1939_SETUP_IFINDEX(self);

	J1939_SETUP_RAW(self, J1939_RAW_BIG_RCVBUF);
}

FIXTURE_TEARDOWN(j1939_multi)
{
	if (self->j1939 >= 0)
		close(self->j1939);
	if (self->raw >= 0)
		close(self->raw);
}

/*
 * Finish a TP/ETP control frame by embedding its data PGN and sending it on the
 * control PGN. dat must already hold the command and its command-specific bytes.
 */
static int send_ctl_frame(int raw, uint8_t prio, pgn_t ctl_pgn, uint8_t da,
			  uint8_t sa, uint8_t *dat, pgn_t data_pgn)
{
	put_pgn(dat, data_pgn);
	return send_raw8(raw, prio, ctl_pgn, da, sa, dat);
}

/* Build and send a TP.CM_RTS: message size, total packets and max packets/CTS. */
static int send_tp_rts(int raw, uint8_t prio, pgn_t pgn, uint8_t da, uint8_t sa,
		       uint16_t size, uint8_t total_pkts, uint8_t max_cts_pkts)
{
	uint8_t dat[8];

	ctl_dat_init(dat, TP_CMD_RTS);
	put_le16(&dat[1], size);
	dat[3] = total_pkts;
	dat[4] = max_cts_pkts;
	return send_ctl_frame(raw, prio, TP_CTL, da, sa, dat, pgn);
}

/*
 * Send a burst of @count DT frames for the block starting at the 1-based packet
 * @next, each carrying 7 payload bytes from the matching absolute offset. The DT
 * sequence byte differs by protocol: TP numbers packets absolutely across the
 * whole message, ETP numbers them 1-based within each DPO block (@seq_relative
 * selects the latter). Returns 0 on success, -1 on error.
 */
static int send_dt_burst(int raw, uint8_t prio, pgn_t dat_pgn, uint8_t da,
			 uint8_t sa, unsigned int next, unsigned int count,
			 const uint8_t *payload, size_t size, bool seq_relative)
{
	unsigned int i;

	for (i = 0; i < count; i++) {
		unsigned int abs_pkt = (next - 1) + i;
		uint8_t seq = seq_relative ? (i + 1) : (abs_pkt + 1);

		if (send_dt(raw, prio, dat_pgn, da, sa, seq, payload,
			    (size_t)abs_pkt * 7, size))
			return -1;
	}
	return 0;
}

/*
 * Answer each kernel CTS with its DT burst until num_pkts are delivered.
 * Returns the largest CTS packet count the kernel requested, or -1 on error.
 */
static int tp_serve_cts(int raw, uint8_t prio, uint8_t da, uint8_t sa,
			const uint8_t *payload, size_t size, unsigned int num_pkts)
{
	unsigned int sent = 0, max_want = 0;
	struct can_frame frame;

	while (sent < num_pkts) {
		unsigned int want, next;

		if (recv_ctl_cmd(raw, J1939_PF(TP_CTL), sa, &frame,
				 J1939_RECV_TIMEOUT_MS, TP_CMD_CTS))
			return -1;
		want = frame.data[1];
		next = frame.data[2];		/* 1-based packet number */
		if (want > max_want)
			max_want = want;
		if (send_dt_burst(raw, prio, TP_DAT, da, sa, next, want,
				  payload, size, false))
			return -1;
		sent = next - 1 + want;
	}
	return (int)max_want;
}

/*
 * Scatter a received DT frame's payload into buf at the offset implied by its
 * sequence number. base_pkt is the 0-based absolute packet the 1-based seq is
 * relative to (0 for TP, the DPO offset for ETP).
 */
static void unpack_dt_into(uint8_t *buf, size_t total, unsigned int base_pkt,
			   const struct can_frame *frame)
{
	unsigned int abs_pkt = base_pkt + (frame->data[0] - 1);
	size_t off = (size_t)abs_pkt * 7;
	size_t n;

	/*
	 * A bogus sequence number (e.g. data[0] == 0 wrapping abs_pkt) can put
	 * off past the buffer; total - off would then underflow size_t into a
	 * huge length. Drop such frames instead of overrunning buf.
	 */
	if (off >= total)
		return;
	n = total - off;
	if (n > 7)
		n = 7;
	memcpy(buf + off, &frame->data[1], n);
}

/* Open a TP RX j1939 socket and send the RTS that starts a receive session. */
static int tp_rx_open_and_send_rts(int *j1939, int raw, int ifindex,
				   unsigned int num_pkts,
				   unsigned int max_cts_pkts)
{
	*j1939 = j1939_open(ifindex, SA_LOCAL, PGN_DATA);
	if (*j1939 < 0)
		return -1;
	return send_tp_rts(raw, PRIO, PGN_DATA, SA_LOCAL, SA_PEER, TP_SIZE,
			   num_pkts, max_cts_pkts);
}

/*
 * Shared TP-RX round-trip: open the j1939 socket, drive a full TP receive from
 * the raw peer advertising max_cts_pkts per CTS, and verify the reassembled
 * payload against the sent pattern. The kernel's largest single-CTS packet
 * request is returned via *max_want_out and its EOMA frame via *eoma_out, so
 * each caller can assert the specific property it cares about. ASSERT_* cannot
 * be used here (the harness jump target lives in the TEST body), so failures
 * are reported through the return value. Returns 0 on success, -1 otherwise.
 */
static int tp_rx_roundtrip(FIXTURE_DATA(j1939_multi) *self,
			   unsigned int max_cts_pkts, int *max_want_out,
			   struct can_frame *eoma_out)
{
	uint8_t payload[TP_SIZE], rx_buf[TP_SIZE];
	unsigned int num_pkts = J1939_NUM_PKTS(TP_SIZE);
	int max_want;

	fill_pattern(payload, sizeof(payload));

	if (tp_rx_open_and_send_rts(&self->j1939, self->raw, self->ifindex,
				    num_pkts, max_cts_pkts))
		return -1;

	max_want = tp_serve_cts(self->raw, PRIO, SA_LOCAL, SA_PEER,
				payload, TP_SIZE, num_pkts);
	if (max_want < 0)
		return -1;
	*max_want_out = max_want;

	if (recv_ctl_cmd(self->raw, J1939_PF(TP_CTL), SA_PEER, eoma_out,
			 J1939_RECV_TIMEOUT_MS, TP_CMD_EOMA))
		return -1;

	if (recv_timeout(self->j1939, rx_buf, sizeof(rx_buf),
			 J1939_RECV_TIMEOUT_MS) != (int)sizeof(rx_buf))
		return -1;
	if (memcmp(payload, rx_buf, sizeof(payload)) != 0)
		return -1;

	return 0;
}

/*
 * TP RX: the CAN_RAW peer transmits a TP message to the J1939 socket.
 * raw sends RTS, then answers each CTS from the kernel with DT frames.
 */
TEST_F(j1939_multi, tp_rx_from_raw)
{
	unsigned int num_pkts = J1939_NUM_PKTS(TP_SIZE);
	struct can_frame frame;
	int max_want;

	ASSERT_EQ(tp_rx_roundtrip(self, num_pkts, &max_want, &frame), 0)
		TH_LOG("TP RX round-trip against the raw peer failed");

	/*
	 * The kernel (TP receiver) must acknowledge with a well-formed EOMA on
	 * the wire: command, the 16-bit message size and the total packet count.
	 */
	EXPECT_EQ(get_le16(&frame.data[1]), TP_SIZE);
	EXPECT_EQ(frame.data[3], num_pkts);
}

/*
 * Start a TP/ETP transmit session from the J1939 socket: open an unbound
 * socket, connect to the peer, send the payload and collect the kernel's RTS
 * from the raw peer (ctl_pf/rts_cmd select TP or ETP). *j1939 is set even on
 * open failure so the fixture teardown can close it. Returns 0 on success, -1
 * otherwise; the caller ASSERTs the result.
 */
static int tx_start_session(int *j1939, int ifindex, const void *payload,
			    size_t len, int raw, uint8_t ctl_pf,
			    uint8_t rts_cmd, struct can_frame *rts)
{
	*j1939 = j1939_open(ifindex, SA_LOCAL, J1939_NO_PGN);
	if (*j1939 < 0)
		return -1;
	if (j1939_connect(*j1939, ifindex, SA_PEER, PGN_DATA))
		return -1;
	if (send(*j1939, payload, len, 0) != (ssize_t)len)
		return -1;
	return recv_ctl_cmd(raw, ctl_pf, SA_PEER, rts,
			    J1939_RECV_TIMEOUT_MS, rts_cmd);
}

/*
 * TP TX: the J1939 socket transmits a TP message to the CAN_RAW peer.
 * raw answers the kernel's RTS with a CTS, collects the DT frames and
 * acknowledges with EOMA.
 */
TEST_F(j1939_multi, tp_tx_to_raw)
{
	uint8_t payload[TP_SIZE], rx_buf[TP_SIZE];
	unsigned int num_pkts = J1939_NUM_PKTS(TP_SIZE);
	struct can_frame frame;
	uint8_t dat[8];
	unsigned int got = 0;

	fill_pattern(payload, sizeof(payload));
	memset(rx_buf, 0, sizeof(rx_buf));

	ASSERT_EQ(tx_start_session(&self->j1939, self->ifindex, payload,
				   sizeof(payload), self->raw, J1939_PF(TP_CTL),
				   TP_CMD_RTS, &frame), 0);
	/* The kernel's TP RTS must carry the message size and packet count. */
	EXPECT_EQ(get_le16(&frame.data[1]), TP_SIZE);
	EXPECT_EQ(frame.data[3], num_pkts);

	/* request all packets in one CTS */
	ctl_dat_init(dat, TP_CMD_CTS);
	dat[1] = num_pkts;
	dat[2] = 1;
	ASSERT_EQ(send_ctl_frame(self->raw, PRIO, TP_CTL, SA_LOCAL, SA_PEER,
				 dat, PGN_DATA), 0);

	while (got < num_pkts) {
		ASSERT_EQ(recv_for_peer(self->raw, J1939_PF(TP_DAT), SA_PEER, &frame,
					J1939_RECV_TIMEOUT_MS), 0)
			TH_LOG("missing DT after %u/%u packets", got, num_pkts);
		unpack_dt_into(rx_buf, TP_SIZE, 0, &frame);
		got++;
	}

	/* acknowledge with EOMA */
	ctl_dat_init(dat, TP_CMD_EOMA);
	put_le16(&dat[1], TP_SIZE);
	dat[3] = num_pkts;
	ASSERT_EQ(send_ctl_frame(self->raw, PRIO, TP_CTL, SA_LOCAL, SA_PEER,
				 dat, PGN_DATA), 0);

	EXPECT_EQ(memcmp(payload, rx_buf, sizeof(payload)), 0);
}

/*
 * TP RX, per-CTS block limit: the RTS advertises a "max packets per CTS"
 * (RTS data byte 4, 0-based; the spec's byte 5) smaller than the total packet
 * count. The kernel must never request more than that many packets in a
 * single CTS.
 */
TEST_F(j1939_multi, tp_rx_cts_block_limit)
{
	const unsigned int limit = 3;
	unsigned int num_pkts = J1939_NUM_PKTS(TP_SIZE);
	struct can_frame frame;
	int max_want;

	ASSERT_GT(num_pkts, limit)
		TH_LOG("test needs more packets than the CTS limit");

	/* advertise a max packets/CTS (limit) smaller than the total */
	ASSERT_EQ(tp_rx_roundtrip(self, limit, &max_want, &frame), 0)
		TH_LOG("TP RX round-trip against the raw peer failed");

	EXPECT_LE(max_want, (int)limit)
		TH_LOG("kernel CTS requested %d packets, sender limit was %u",
		       max_want, limit);
}

/*
 * TP TX, RTS->CTS timeout: the J1939 socket starts a TP transmit; the raw peer
 * receives the RTS but never answers with a CTS. The kernel must give up (spec
 * T3 = 1250 ms, SAE J1939-21:2001 §5.12.3) and send a Connection Abort.
 *
 * The abort must arrive within 2000 ms (a doubled T3 would miss this window) but
 * no sooner than 800 ms, safely below the 1250 ms timer, so an instant-fire
 * regression (an abort emitted immediately on a zeroed timer) is caught too. The
 * bounds are wide, not tight, to stay reliable over vcan, so a subtle shift
 * (e.g. 1250->1800 ms) still escapes.
 */
TEST_F(j1939_multi, tp_tx_rts_cts_timeout)
{
	uint8_t payload[TP_SIZE];
	struct timespec t0, t1;
	struct can_frame frame;
	long elapsed_ms;

	fill_pattern(payload, sizeof(payload));

	ASSERT_EQ(tx_start_session(&self->j1939, self->ifindex, payload,
				   sizeof(payload), self->raw, J1939_PF(TP_CTL),
				   TP_CMD_RTS, &frame), 0);

	/* Deliberately send no CTS; expect the kernel to abort within 2000 ms. */
	clock_gettime(CLOCK_MONOTONIC, &t0);
	ASSERT_EQ(recv_ctl_cmd(self->raw, J1939_PF(TP_CTL), SA_PEER, &frame,
			       2000, TP_CMD_ABORT), 0)
		TH_LOG("kernel did not send a Connection Abort within 2000 ms");
	clock_gettime(CLOCK_MONOTONIC, &t1);
	elapsed_ms = timespec_diff_ms(&t0, &t1);
	/* must not fire instantly: the T3 timer has to run before the abort */
	ASSERT_GE(elapsed_ms, 800)
		TH_LOG("abort fired after only %ld ms, timer did not run", elapsed_ms);
	/* the T3 expiry must be reported as a timeout abort */
	EXPECT_EQ(frame.data[1], ABORT_REASON_TIMEOUT);
}

/*
 * ETP RX: the CAN_RAW peer transmits an ETP message to the J1939 socket.
 * The kernel requests blocks with ETP.CTS; raw answers each with a DPO and
 * the block's DT frames. The payload spans several 255-packet blocks.
 */
TEST_F(j1939_multi, etp_rx_from_raw)
{
	unsigned int num_pkts = J1939_NUM_PKTS(ETP_SIZE);
	uint8_t *payload, *rx_buf;
	struct can_frame frame;
	unsigned int sent = 0;
	uint8_t dat[8];

	payload = malloc(ETP_SIZE);
	rx_buf = malloc(ETP_SIZE);
	ASSERT_NE(payload, NULL);
	ASSERT_NE(rx_buf, NULL);
	fill_pattern(payload, ETP_SIZE);

	self->j1939 = j1939_open(self->ifindex, SA_LOCAL, PGN_DATA);
	ASSERT_GE(self->j1939, 0);

	ctl_dat_init(dat, ETP_CMD_RTS);
	put_le32(&dat[1], ETP_SIZE);
	ASSERT_EQ(send_ctl_frame(self->raw, PRIO, ETP_CTL, SA_LOCAL, SA_PEER,
				 dat, PGN_DATA), 0);

	while (sent < num_pkts) {
		unsigned int num, next;

		ASSERT_EQ(recv_ctl_cmd(self->raw, J1939_PF(ETP_CTL), SA_PEER,
				       &frame, J1939_RECV_TIMEOUT_MS,
				       ETP_CMD_CTS), 0)
			TH_LOG("no ETP CTS after %u/%u packets", sent,
			       num_pkts);
		num = frame.data[1];
		next = get_le24(&frame.data[2]);	/* 1-based */

		ctl_dat_init(dat, ETP_CMD_DPO);
		dat[1] = num;
		put_le24(&dat[2], next - 1);
		ASSERT_EQ(send_ctl_frame(self->raw, PRIO, ETP_CTL, SA_LOCAL,
					 SA_PEER, dat, PGN_DATA), 0);

		/* ETP numbers DT packets 1-based within each DPO block */
		ASSERT_EQ(send_dt_burst(self->raw, PRIO, ETP_DAT, SA_LOCAL,
					SA_PEER, next, num, payload, ETP_SIZE,
					true), 0);
		sent = (next - 1) + num;
	}

	/*
	 * The kernel (ETP receiver) must acknowledge with a well-formed ETP EOMA
	 * carrying the 32-bit total message size in bytes 1..4.
	 */
	ASSERT_EQ(recv_ctl_cmd(self->raw, J1939_PF(ETP_CTL), SA_PEER, &frame,
			       J1939_RECV_TIMEOUT_MS, ETP_CMD_EOMA), 0)
		TH_LOG("no well-formed ETP EOMA from kernel after last DT");
	EXPECT_EQ(get_le32(&frame.data[1]), (uint32_t)ETP_SIZE);

	ASSERT_EQ(recv_timeout(self->j1939, rx_buf, ETP_SIZE,
			       J1939_RECV_TIMEOUT_MS), (int)ETP_SIZE);
	EXPECT_EQ(memcmp(payload, rx_buf, ETP_SIZE), 0);

	free(payload);
	free(rx_buf);
}

/*
 * ETP TX: the J1939 socket transmits an ETP message to the CAN_RAW peer.
 * raw requests the data in 255-packet blocks (ETP.CTS); for each block the
 * kernel sends a DPO followed by the DT frames, acknowledged by EOMA.
 */
TEST_F(j1939_multi, etp_tx_to_raw)
{
	unsigned int num_pkts = J1939_NUM_PKTS(ETP_SIZE);
	const unsigned int block = 255;
	uint8_t *payload, *rx_buf;
	struct can_frame frame;
	unsigned int got = 0;
	uint8_t dat[8];

	payload = malloc(ETP_SIZE);
	rx_buf = malloc(ETP_SIZE);
	ASSERT_NE(payload, NULL);
	ASSERT_NE(rx_buf, NULL);
	fill_pattern(payload, ETP_SIZE);
	memset(rx_buf, 0, ETP_SIZE);

	ASSERT_EQ(tx_start_session(&self->j1939, self->ifindex, payload,
				   ETP_SIZE, self->raw, J1939_PF(ETP_CTL),
				   ETP_CMD_RTS, &frame), 0);
	/* The kernel's ETP RTS must carry the correct 32-bit message size. */
	EXPECT_EQ(get_le32(&frame.data[1]), (uint32_t)ETP_SIZE);

	while (got < num_pkts) {
		unsigned int req = num_pkts - got;
		unsigned int next = got + 1;		/* 1-based */
		unsigned int i, dpo_num, dpo_off;

		if (req > block)
			req = block;

		ctl_dat_init(dat, ETP_CMD_CTS);
		dat[1] = req;
		put_le24(&dat[2], next);
		ASSERT_EQ(send_ctl_frame(self->raw, PRIO, ETP_CTL, SA_LOCAL,
					 SA_PEER, dat, PGN_DATA), 0);

		ASSERT_EQ(recv_ctl_cmd(self->raw, J1939_PF(ETP_CTL), SA_PEER,
				       &frame, J1939_RECV_TIMEOUT_MS,
				       ETP_CMD_DPO), 0)
			TH_LOG("no DPO after %u/%u packets", got, num_pkts);
		dpo_num = frame.data[1];
		dpo_off = get_le24(&frame.data[2]);

		for (i = 0; i < dpo_num; i++) {
			ASSERT_EQ(recv_for_peer(self->raw, J1939_PF(ETP_DAT),
						SA_PEER, &frame,
						J1939_RECV_TIMEOUT_MS), 0)
				TH_LOG("missing ETP DT %u in block", i);
			unpack_dt_into(rx_buf, ETP_SIZE, dpo_off, &frame);
		}
		got += dpo_num;
	}

	ctl_dat_init(dat, ETP_CMD_EOMA);
	put_le32(&dat[1], ETP_SIZE);
	ASSERT_EQ(send_ctl_frame(self->raw, PRIO, ETP_CTL, SA_LOCAL, SA_PEER,
				 dat, PGN_DATA), 0);

	EXPECT_EQ(memcmp(payload, rx_buf, ETP_SIZE), 0);

	free(payload);
	free(rx_buf);
}

/* Send a TP.CM_Abort control frame. */
static int send_abort(int raw, uint8_t da, uint8_t sa, uint8_t reason)
{
	uint8_t dat[8];

	ctl_dat_init(dat, TP_CMD_ABORT);
	dat[1] = reason;
	return send_ctl_frame(raw, PRIO, TP_CTL, da, sa, dat, PGN_DATA);
}

/* Open a TP RX j1939 socket, send a full RTS, consume the first CTS. */
static int tp_rx_start_session(int *j1939, int raw, int ifindex,
			       unsigned int num_pkts, struct can_frame *cts)
{
	if (tp_rx_open_and_send_rts(j1939, raw, ifindex, num_pkts,
				   num_pkts /* no per-CTS cap */))
		return -1;
	return recv_ctl_cmd(raw, J1939_PF(TP_CTL), SA_PEER, cts,
			    J1939_RECV_TIMEOUT_MS, TP_CMD_CTS);
}

/*
 * TP RX timeout: the CAN_RAW peer opens a session with RTS but never sends the
 * data; the kernel's rx timer must abort the session and emit a TP.CM_Abort.
 * The wait uses wide bounds (not a tight window) to stay reliable over vcan: the
 * lower bound catches an instant-fire regression; the upper bound is a generous
 * T2 multiple, so timer shifts within it escape.
 */
TEST_F(j1939_multi, tp_rx_timeout)
{
	unsigned int num_pkts = J1939_NUM_PKTS(TP_SIZE);
	struct timespec t0, t1;
	struct can_frame frame;
	long elapsed_ms;

	ASSERT_EQ(tp_rx_start_session(&self->j1939, self->raw, self->ifindex,
				      num_pkts, &frame), 0)
		TH_LOG("failed to open and start the TP rx session");

	/*
	 * No data follows the CTS; the kernel's rx timer (T2, see TP_T2_MS) must
	 * fire and abort; the wait is a generous TP_T2_MS * 2, the floor below is
	 * the real check.
	 */
	clock_gettime(CLOCK_MONOTONIC, &t0);
	ASSERT_EQ(recv_ctl_cmd(self->raw, J1939_PF(TP_CTL), SA_PEER, &frame,
			       TP_RX_ABORT_WAIT_MS, TP_CMD_ABORT), 0)
		TH_LOG("kernel did not abort the stalled rx session");
	clock_gettime(CLOCK_MONOTONIC, &t1);
	elapsed_ms = timespec_diff_ms(&t0, &t1);
	/*
	 * Must not fire instantly: the T2 timer (1250 ms) has to run before the
	 * abort, so 800 ms is a floor safely below it.
	 */
	ASSERT_GE(elapsed_ms, 800)
		TH_LOG("abort fired after only %ld ms, timer did not run", elapsed_ms);
	EXPECT_EQ(frame.data[1], ABORT_REASON_TIMEOUT);
}

/*
 * TP RX abort: the CAN_RAW peer aborts an open session; the kernel must cancel
 * it and deliver nothing to the J1939 socket.
 */
TEST_F(j1939_multi, tp_rx_abort_from_raw)
{
	uint8_t payload[TP_SIZE];
	unsigned int num_pkts = J1939_NUM_PKTS(TP_SIZE);
	struct can_frame frame;
	struct pollfd pfd;
	unsigned int i;

	fill_pattern(payload, sizeof(payload));

	ASSERT_EQ(tp_rx_start_session(&self->j1939, self->raw, self->ifindex,
				      num_pkts, &frame), 0)
		TH_LOG("failed to open and start the TP rx session");

	ASSERT_EQ(send_abort(self->raw, SA_LOCAL, SA_PEER, ABORT_REASON_BUSY), 0);
	/* let the kernel process the abort first; 100 ms is a generous
	 * empirical margin, not a spec value.
	 */
	usleep(100000);

	/*
	 * Send the full DT burst anyway. A kernel that honoured the abort has
	 * torn the session down and drops these; one that ignored it would
	 * reassemble them and deliver, so POLLIN below means the abort was not
	 * honoured.
	 */
	for (i = 1; i <= num_pkts; i++)
		ASSERT_EQ(send_dt(self->raw, PRIO, TP_DAT, SA_LOCAL, SA_PEER,
				  i, payload, (i - 1) * 7, TP_SIZE), 0);

	pfd.fd = self->j1939;
	pfd.events = POLLIN;
	/*
	 * Short negative-check window: nothing should arrive after the abort,
	 * so this is deliberately shorter than J1939_RECV_TIMEOUT_MS.
	 */
	EXPECT_EQ(poll(&pfd, 1, J1939_NEG_RECV_TIMEOUT_MS), 0)
		TH_LOG("socket delivered data despite the abort");
}

J1939_TEST_MAIN();
