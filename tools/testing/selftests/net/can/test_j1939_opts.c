// SPDX-License-Identifier: (GPL-2.0-only OR BSD-3-Clause)
/*
 * J1939 socket option and metadata selftests.
 *
 * On top of the basic transport, cover the user-visible J1939 socket options
 * and addressing: the SO_J1939_FILTER PGN whitelist, the SO_J1939_SEND_PRIO
 * send priority seen in the CAN id (via a CAN_RAW peer, including the kernel's
 * default), unconnected sendto(2), a wrong-family bind rejection,
 * SO_J1939_ERRQUEUE TX-completion notifications, the SO_J1939_PROMISC receive
 * effect, and set/getsockopt round-trips of SO_J1939_SEND_PRIO,
 * SO_J1939_PROMISC and SO_J1939_ERRQUEUE.
 *
 * Run by test_j1939_opts.sh, see j1939_tests.h.
 */
#include <errno.h>
#include <time.h>

#include "kselftest_harness.h"
#include "j1939_tests.h"

/* arbitrary addresses */
#define SA_TX			0x80
#define SA_RX			0x90
#define SA_OTHER		0x50	/* neither SA_TX nor SA_RX */
_Static_assert(SA_OTHER != SA_TX && SA_OTHER != SA_RX && SA_TX != SA_RX,
	       "test addresses overlap");

/* two different destination-specific PGNs, otherwise arbitrary */
#define PGN_A			0x0ab00
#define PGN_B			0x0cd00
_Static_assert(J1939_IS_PDU1(PGN_A) && J1939_IS_PDU1(PGN_B) && PGN_A != PGN_B,
	       "PGN_A and PGN_B must be two different PDU1 PGNs");

/* any valid priority but the default */
#define PRIO_SET		3
_Static_assert(PRIO_SET != J1939_PRIO_DEFAULT,
	       "PRIO_SET must differ from the default");

/* a message that needs TP, so that the kernel runs a session to ACK */
#define ERRQUEUE_MSG_SIZE	128
_Static_assert(ERRQUEUE_MSG_SIZE > J1939_SF_MAX_SIZE,
	       "ERRQUEUE_MSG_SIZE must need TP");
_Static_assert(ERRQUEUE_MSG_SIZE <= J1939_TP_MAX_SIZE,
	       "ERRQUEUE_MSG_SIZE must fit TP");

/* Read the next CAN frame from a raw socket and return its J1939 priority. */
static int raw_prio(int raw, int timeout_ms)
{
	struct can_frame frame;

	if (!recv_frame_ok(raw, &frame, timeout_ms) ||
	    !j1939_is_data_frame(frame.can_id))
		return -1;
	return j1939_id_prio(frame.can_id);
}

/* Set an int J1939 sockopt, read it back, and return the value (or -1). */
static int sockopt_roundtrip(int s, int optname, int val)
{
	int got = -1;
	socklen_t len = sizeof(got);

	if (setsockopt(s, SOL_CAN_J1939, optname, &val, sizeof(val)) < 0)
		return -1;
	if (getsockopt(s, SOL_CAN_J1939, optname, &got, &len) < 0)
		return -1;
	return got;
}

FIXTURE(j1939_opts)
{
	int ifindex;
	int tx;
	int rx;
	int raw;
};

FIXTURE_SETUP(j1939_opts)
{
	self->tx = -1;
	self->rx = -1;
	self->raw = -1;

	J1939_SETUP_IFINDEX(self);

	J1939_SETUP_RAW(self, J1939_RAW_RCVBUF_DEFAULT);
}

FIXTURE_TEARDOWN(j1939_opts)
{
	if (self->tx >= 0)
		close(self->tx);
	if (self->rx >= 0)
		close(self->rx);
	if (self->raw >= 0)
		close(self->raw);
}

/* SO_J1939_FILTER whitelists PGN_A; PGN_A is received, PGN_B is dropped. */
TEST_F(j1939_opts, filter_pgn)
{
	struct j1939_filter filt = {
		.pgn = PGN_A,
		.pgn_mask = J1939_PGN_MAX,
	};
	uint8_t tx_buf[CAN_MAX_DLEN];
	uint8_t rx_buf[CAN_MAX_DLEN];

	fill_pattern(tx_buf, sizeof(tx_buf));

	self->rx = j1939_open(self->ifindex, SA_RX, J1939_NO_PGN);
	ASSERT_GE(self->rx, 0);
	ASSERT_EQ(setsockopt(self->rx, SOL_CAN_J1939, SO_J1939_FILTER,
			     &filt, sizeof(filt)), 0)
		TH_LOG("SO_J1939_FILTER failed: %d", errno);

	self->tx = j1939_open(self->ifindex, SA_TX, J1939_NO_PGN);
	ASSERT_GE(self->tx, 0);

	/* PGN_A must pass the filter */
	ASSERT_TRUE(j1939_sendto_ok(self->tx, tx_buf, sizeof(tx_buf),
				    self->ifindex, J1939_NO_NAME, SA_RX, PGN_A))
		TH_LOG("sendto PGN_A failed: %d", errno);
	EXPECT_TRUE(recv_verify_ok(self->rx, tx_buf, sizeof(tx_buf),
				   J1939_RECV_TIMEOUT_MS))
		TH_LOG("PGN_A was not received despite matching filter");

	/* PGN_B must be dropped by the filter */
	ASSERT_TRUE(j1939_sendto_ok(self->tx, tx_buf, sizeof(tx_buf),
				    self->ifindex, J1939_NO_NAME, SA_RX, PGN_B))
		TH_LOG("sendto PGN_B failed: %d", errno);
	EXPECT_EQ(recv_timeout(self->rx, rx_buf, sizeof(rx_buf),
			       J1939_NEG_RECV_TIMEOUT_MS), -1)
		TH_LOG("PGN_B was received but should have been filtered out");
}

/*
 * Frames that a socket bound to (SA_RX, PGN_A) must not get without
 * SO_J1939_PROMISC: each misses one of the two, so each filter is tested on
 * its own.
 */
static const struct {
	uint8_t da;
	pgn_t pgn;
} promisc_probes[] = {
	{ SA_RX, PGN_B },	/* the bound address, another PGN */
	{ SA_OTHER, PGN_A },	/* another address, the bound PGN */
};

/* SO_J1939_PROMISC delivers frames that do not match the bound (addr, pgn). */
TEST_F(j1939_opts, promisc_receive)
{
	uint8_t tx_buf[CAN_MAX_DLEN];
	uint8_t rx_buf[CAN_MAX_DLEN];
	int enable = 1;
	size_t i;

	fill_pattern(tx_buf, sizeof(tx_buf));

	self->rx = j1939_open(self->ifindex, SA_RX, PGN_A);
	ASSERT_GE(self->rx, 0);
	self->tx = j1939_open(self->ifindex, SA_TX, J1939_NO_PGN);
	ASSERT_GE(self->tx, 0);

	for (i = 0; i < ARRAY_SIZE(promisc_probes); i++) {
		ASSERT_TRUE(j1939_sendto_ok(self->tx, tx_buf, sizeof(tx_buf),
					    self->ifindex, J1939_NO_NAME,
					    promisc_probes[i].da,
					    promisc_probes[i].pgn))
			TH_LOG("sendto probe %zu failed: %d", i, errno);
		EXPECT_EQ(recv_timeout(self->rx, rx_buf, sizeof(rx_buf),
				       J1939_NEG_RECV_TIMEOUT_MS), -1)
			TH_LOG("probe %zu was received without promisc", i);
	}

	/* SO_J1939_PROMISC returns the flag value (1), not 0, on success. */
	ASSERT_GE(setsockopt(self->rx, SOL_CAN_J1939, SO_J1939_PROMISC,
			     &enable, sizeof(enable)), 0)
		TH_LOG("SO_J1939_PROMISC failed: %d", errno);

	for (i = 0; i < ARRAY_SIZE(promisc_probes); i++) {
		ASSERT_TRUE(j1939_sendto_ok(self->tx, tx_buf, sizeof(tx_buf),
					    self->ifindex, J1939_NO_NAME,
					    promisc_probes[i].da,
					    promisc_probes[i].pgn))
			TH_LOG("sendto probe %zu failed: %d", i, errno);
		EXPECT_TRUE(recv_verify_ok(self->rx, tx_buf, sizeof(tx_buf),
					   J1939_RECV_TIMEOUT_MS))
			TH_LOG("probe %zu not received despite promisc", i);
	}
}

/* Without SO_J1939_SEND_PRIO the kernel's default priority is used. */
TEST_F(j1939_opts, send_prio_default)
{
	uint8_t buf[CAN_MAX_DLEN] = {};

	self->tx = j1939_open(self->ifindex, SA_TX, J1939_NO_PGN);
	ASSERT_GE(self->tx, 0);

	ASSERT_TRUE(j1939_sendto_ok(self->tx, buf, sizeof(buf), self->ifindex,
				    J1939_NO_NAME, SA_RX, PGN_A));

	EXPECT_EQ(raw_prio(self->raw, J1939_RECV_TIMEOUT_MS),
		  J1939_PRIO_DEFAULT);
}

/* SO_J1939_SEND_PRIO changes the priority carried in the CAN id. */
TEST_F(j1939_opts, send_prio_set)
{
	int prio = PRIO_SET;
	uint8_t buf[CAN_MAX_DLEN] = {};

	self->tx = j1939_open(self->ifindex, SA_TX, J1939_NO_PGN);
	ASSERT_GE(self->tx, 0);
	ASSERT_EQ(setsockopt(self->tx, SOL_CAN_J1939, SO_J1939_SEND_PRIO,
			     &prio, sizeof(prio)), 0)
		TH_LOG("SO_J1939_SEND_PRIO failed: %d", errno);

	ASSERT_TRUE(j1939_sendto_ok(self->tx, buf, sizeof(buf), self->ifindex,
				    J1939_NO_NAME, SA_RX, PGN_A));

	EXPECT_EQ(raw_prio(self->raw, J1939_RECV_TIMEOUT_MS), PRIO_SET);
}

/* An unconnected socket can address a peer via sendto(2). */
TEST_F(j1939_opts, sendto_unconnected)
{
	uint8_t tx_buf[CAN_MAX_DLEN];

	fill_pattern(tx_buf, sizeof(tx_buf));

	self->rx = j1939_open(self->ifindex, SA_RX, PGN_A);
	ASSERT_GE(self->rx, 0);
	self->tx = j1939_open(self->ifindex, SA_TX, J1939_NO_PGN);
	ASSERT_GE(self->tx, 0);

	ASSERT_TRUE(j1939_sendto_ok(self->tx, tx_buf, sizeof(tx_buf),
				    self->ifindex, J1939_NO_NAME, SA_RX,
				    PGN_A));

	EXPECT_TRUE(recv_verify_ok(self->rx, tx_buf, sizeof(tx_buf),
				   J1939_RECV_TIMEOUT_MS));
}

/* A bind(2) with a wrong address family is rejected. */
TEST_F(j1939_opts, bind_wrong_family)
{
	struct sockaddr_can addr = {
		.can_family = AF_INET,
		.can_ifindex = self->ifindex,
	};
	int s;

	s = socket(PF_CAN, SOCK_DGRAM, CAN_J1939);
	ASSERT_GE(s, 0);
	EXPECT_LT(bind(s, (struct sockaddr *)&addr, sizeof(addr)), 0)
		TH_LOG("bind with AF_INET unexpectedly succeeded");
	EXPECT_EQ(errno, EINVAL);
	close(s);
}

/* SO_J1939_ERRQUEUE delivers TX completion notifications for a TP send. */
TEST_F(j1939_opts, errqueue_tx_completion)
{
	uint8_t tx_buf[ERRQUEUE_MSG_SIZE];

	fill_pattern(tx_buf, sizeof(tx_buf));

	self->tx = j1939_open(self->ifindex, SA_TX, J1939_NO_PGN);
	ASSERT_GE(self->tx, 0);

	ASSERT_TRUE(errqueue_enable_ack_ok(self->tx))
		TH_LOG("enabling the error queue failed: %d", errno);

	/* A receiver lets the TP session complete and be acknowledged. */
	self->rx = j1939_open(self->ifindex, SA_RX, PGN_A);
	ASSERT_GE(self->rx, 0);

	ASSERT_TRUE(j1939_sendto_ok(self->tx, tx_buf, sizeof(tx_buf),
				    self->ifindex, J1939_NO_NAME, SA_RX,
				    PGN_A));

	ASSERT_TRUE(recv_verify_ok(self->rx, tx_buf, sizeof(tx_buf),
				   J1939_RECV_TIMEOUT_MS));

	EXPECT_TRUE(errqueue_read_ack_ok(self->tx))
		TH_LOG("no SCM_TSTAMP_ACK TX completion on the error queue");
}

/* getsockopt(2) reads back SO_J1939_SEND_PRIO. */
TEST_F(j1939_opts, getsockopt_send_prio)
{
	self->tx = j1939_open(self->ifindex, SA_TX, J1939_NO_PGN);
	ASSERT_GE(self->tx, 0);
	EXPECT_EQ(sockopt_roundtrip(self->tx, SO_J1939_SEND_PRIO, PRIO_SET),
		  PRIO_SET)
		TH_LOG("SO_J1939_SEND_PRIO round-trip failed: %d", errno);
}

/* getsockopt(2) reads back the SO_J1939_PROMISC flag, set and cleared. */
TEST_F(j1939_opts, getsockopt_promisc)
{
	self->tx = j1939_open(self->ifindex, SA_TX, J1939_NO_PGN);
	ASSERT_GE(self->tx, 0);
	EXPECT_EQ(sockopt_roundtrip(self->tx, SO_J1939_PROMISC, true), true)
		TH_LOG("SO_J1939_PROMISC set round-trip failed: %d", errno);
	EXPECT_EQ(sockopt_roundtrip(self->tx, SO_J1939_PROMISC, false), false)
		TH_LOG("SO_J1939_PROMISC clear round-trip failed: %d", errno);
}

/* getsockopt(2) reads back the SO_J1939_ERRQUEUE flag, set and cleared. */
TEST_F(j1939_opts, getsockopt_errqueue)
{
	self->tx = j1939_open(self->ifindex, SA_TX, J1939_NO_PGN);
	ASSERT_GE(self->tx, 0);
	EXPECT_EQ(sockopt_roundtrip(self->tx, SO_J1939_ERRQUEUE, true), true)
		TH_LOG("SO_J1939_ERRQUEUE set round-trip failed: %d", errno);
	EXPECT_EQ(sockopt_roundtrip(self->tx, SO_J1939_ERRQUEUE, false), false)
		TH_LOG("SO_J1939_ERRQUEUE clear round-trip failed: %d", errno);
}

int main(int argc, char **argv)
{
	return j1939_test_main(argc, argv);
}
