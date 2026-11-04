// SPDX-License-Identifier: (GPL-2.0-only OR BSD-3-Clause)
/*
 * J1939 base functional selftests.
 *
 * Run two SOCK_DGRAM/CAN_J1939 sockets (a sender and a receiver) over a vcan
 * interface and verify payload integrity across the transport-size transitions:
 * a single frame (PDU1), Transport Protocol, Extended Transport Protocol, the
 * exact boundaries between them, and single-frame and BAM broadcast (PDU2).
 *
 * Run by test_j1939_base.sh, see j1939_tests.h.
 */
#include <errno.h>

#include "kselftest_harness.h"
#include "j1939_tests.h"

/* arbitrary addresses and PGNs; only the PDU class of the PGNs matters */
#define SA_TX			0x80
#define SA_RX			0x90
#define PGN_PDU1		0x0ab00	/* destination specific */
#define PGN_PDU2		0x0feee	/* broadcast */
_Static_assert(J1939_IS_PDU1(PGN_PDU1) && !J1939_IS_PDU1(PGN_PDU2),
	       "PGN_PDU1 must be PDU1 and PGN_PDU2 must be PDU2");

/* An arbitrary TP size inside the TP range, and one that needs ETP. */
#define TP_SIZE			128
#define ETP_SIZE		2000
_Static_assert(TP_SIZE > J1939_SF_MAX_SIZE, "TP_SIZE must need TP");
_Static_assert(TP_SIZE < J1939_TP_MAX_SIZE, "TP_SIZE must fit TP");
_Static_assert(ETP_SIZE > J1939_TP_MAX_SIZE, "ETP_SIZE must need ETP");

FIXTURE(j1939_base)
{
	int ifindex;
	int tx;
	int rx;
};

FIXTURE_SETUP(j1939_base)
{
	self->tx = -1;
	self->rx = -1;
	J1939_SETUP_IFINDEX(self);
}

FIXTURE_TEARDOWN(j1939_base)
{
	if (self->tx >= 0)
		close(self->tx);
	if (self->rx >= 0)
		close(self->rx);
}

/*
 * Set up a receiver bound to (rx_addr, pgn) and a sender bound to SA_TX and
 * connected to (tx_dst, pgn). Any pair opened by a previous call is closed
 * first. bcast opens both sockets with J1939_OPEN_BCAST, for the PDU2 and BAM
 * tests.
 */
static bool pair_up_ok(FIXTURE_DATA(j1939_base) *self, uint8_t rx_addr,
		       uint8_t tx_dst, pgn_t pgn, bool bcast)
{
	int flags = bcast ? J1939_OPEN_BCAST : J1939_OPEN_NONE;

	if (self->tx >= 0) {
		close(self->tx);
		self->tx = -1;
	}
	if (self->rx >= 0) {
		close(self->rx);
		self->rx = -1;
	}

	self->rx = j1939_open_flags(self->ifindex, J1939_NO_NAME, rx_addr, pgn,
				    flags);
	if (self->rx < 0) {
		fprintf(stderr, "# open rx failed: %d\n", errno);
		return false;
	}

	self->tx = j1939_open_flags(self->ifindex, J1939_NO_NAME, SA_TX,
				    J1939_NO_PGN, flags);
	if (self->tx < 0) {
		fprintf(stderr, "# open tx failed: %d\n", errno);
		return false;
	}

	if (!j1939_connect_ok(self->tx, self->ifindex, tx_dst, pgn)) {
		fprintf(stderr, "# connect tx failed: %d\n", errno);
		return false;
	}

	return true;
}

/*
 * Send a deterministic payload of the given size on tx and verify it is
 * received byte for byte on rx.
 */
static bool roundtrip_ok(FIXTURE_DATA(j1939_base) *self, size_t size)
{
	uint8_t *tx_buf;
	bool ok;

	tx_buf = malloc(size);
	if (!tx_buf) {
		fprintf(stderr, "# alloc failed\n");
		return false;
	}
	fill_pattern(tx_buf, size);

	errno = 0;
	ok = send_recv_verify_ok(self->tx, self->rx, tx_buf, size,
				 J1939_RECV_TIMEOUT_MS);
	if (!ok)
		fprintf(stderr, "# round-trip failed at size %zu: %s\n", size,
			errno ? strerror(errno) : "no or wrong data");

	free(tx_buf);
	return ok;
}

/* Largest single frame, unicast PDU1. */
TEST_F(j1939_base, single_frame_pdu1)
{
	ASSERT_TRUE(pair_up_ok(self, SA_RX, SA_RX, PGN_PDU1, false));
	EXPECT_TRUE(roundtrip_ok(self, J1939_SF_MAX_SIZE));
}

/* Transport Protocol, unicast. */
TEST_F(j1939_base, tp_roundtrip)
{
	ASSERT_TRUE(pair_up_ok(self, SA_RX, SA_RX, PGN_PDU1, false));
	EXPECT_TRUE(roundtrip_ok(self, TP_SIZE));
}

/* Extended Transport Protocol, unicast. */
TEST_F(j1939_base, etp_roundtrip)
{
	ASSERT_TRUE(pair_up_ok(self, SA_RX, SA_RX, PGN_PDU1, false));
	EXPECT_TRUE(roundtrip_ok(self, ETP_SIZE));
}

/*
 * Sizes on both sides of the single frame / TP and TP / ETP limits. Only the
 * payload is checked here, not which transport carried it.
 */
TEST_F(j1939_base, size_boundaries)
{
	static const size_t sizes[] = {
		J1939_SF_MAX_SIZE, J1939_SF_MAX_SIZE + 1,
		J1939_TP_MAX_SIZE, J1939_TP_MAX_SIZE + 1,
	};
	size_t k;

	for (k = 0; k < ARRAY_SIZE(sizes); k++) {
		ASSERT_TRUE(pair_up_ok(self, SA_RX, SA_RX, PGN_PDU1, false));
		EXPECT_TRUE(roundtrip_ok(self, sizes[k]))
			TH_LOG("failed at boundary size %zu", sizes[k]);
	}
}

/* Single-frame broadcast, PDU2. */
TEST_F(j1939_base, single_frame_broadcast_pdu2)
{
	ASSERT_TRUE(pair_up_ok(self, SA_RX, J1939_NO_ADDR, PGN_PDU2, true));
	EXPECT_TRUE(roundtrip_ok(self, J1939_SF_MAX_SIZE));
}

/* BAM (broadcast transport). */
TEST_F(j1939_base, bam_broadcast)
{
	ASSERT_TRUE(pair_up_ok(self, SA_RX, J1939_NO_ADDR, PGN_PDU2, true));
	EXPECT_TRUE(roundtrip_ok(self, TP_SIZE));
}

int main(int argc, char **argv)
{
	return j1939_test_main(argc, argv);
}
