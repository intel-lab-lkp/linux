// SPDX-License-Identifier: (GPL-2.0-only OR BSD-3-Clause)
/*
 * J1939 base functional selftests.
 *
 * Run two SOCK_DGRAM/CAN_J1939 sockets (a sender and a receiver) over a vcan
 * interface and verify payload integrity across the transport-size transitions:
 * a single frame (PDU1), Transport Protocol, Extended Transport Protocol, the
 * exact boundaries between them, and single-frame and BAM broadcast (PDU2).
 *
 * The vcan interface is set up by the caller (see test_j1939_base.sh); its name
 * is passed via the CANIF environment variable.
 */
#include <errno.h>

#include "kselftest_harness.h"
#include "j1939_tests.h"

#define SA_TX			0x80
#define SA_RX			0x90
#define PGN_PDU1		0x0ab00	/* PF 0xab (< 240): destination specific */
#define PGN_PDU2		0x0feee	/* PF 0xfe (>= 240): broadcast */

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
 * first. Returns 0 on success, -1 otherwise.
 */
static int pair_up(FIXTURE_DATA(j1939_base) *self, uint8_t rx_addr,
		   uint8_t tx_dst, pgn_t pgn, int bcast)
{
	int flags = bcast ? J1939_OPEN_BCAST : 0;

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
		return -1;
	}

	self->tx = j1939_open_flags(self->ifindex, J1939_NO_NAME, SA_TX,
				   J1939_NO_PGN, flags);
	if (self->tx < 0) {
		fprintf(stderr, "# open tx failed: %d\n", errno);
		return -1;
	}

	if (j1939_connect(self->tx, self->ifindex, tx_dst, pgn)) {
		fprintf(stderr, "# connect tx failed: %d\n", errno);
		return -1;
	}

	return 0;
}

/*
 * Send a deterministic payload of the given size on tx and verify it is
 * received byte for byte on rx. Returns 0 on success, -1 otherwise.
 */
static int roundtrip(FIXTURE_DATA(j1939_base) *self, size_t size)
{
	uint8_t *tx_buf;
	int rc;

	tx_buf = malloc(size);
	if (!tx_buf) {
		fprintf(stderr, "# alloc failed\n");
		return -1;
	}
	fill_pattern(tx_buf, size);

	rc = send_recv_verify(self->tx, self->rx, tx_buf, size,
			      J1939_RECV_TIMEOUT_MS);
	if (rc)
		fprintf(stderr, "# round-trip failed at size %zu, errno %d\n",
			size, errno);

	free(tx_buf);
	return rc;
}

/* single frame (<= 8 bytes), unicast PDU1. */
TEST_F(j1939_base, single_frame_pdu1)
{
	ASSERT_EQ(pair_up(self, SA_RX, SA_RX, PGN_PDU1, 0), 0);
	EXPECT_EQ(roundtrip(self, 8), 0);
}

/* Transport Protocol (9 .. 1785 bytes), unicast. */
TEST_F(j1939_base, tp_roundtrip)
{
	ASSERT_EQ(pair_up(self, SA_RX, SA_RX, PGN_PDU1, 0), 0);
	EXPECT_EQ(roundtrip(self, 128), 0);
}

/* Extended Transport Protocol (> 1785 bytes), unicast. */
TEST_F(j1939_base, etp_roundtrip)
{
	ASSERT_EQ(pair_up(self, SA_RX, SA_RX, PGN_PDU1, 0), 0);
	EXPECT_EQ(roundtrip(self, 2000), 0);
}

/* exact size boundaries around single / TP / ETP transitions. */
TEST_F(j1939_base, size_boundaries)
{
	static const size_t sizes[] = { 8, 9, 1785, 1786 };
	size_t k;

	for (k = 0; k < ARRAY_SIZE(sizes); k++) {
		ASSERT_EQ(pair_up(self, SA_RX, SA_RX, PGN_PDU1, 0), 0);
		EXPECT_EQ(roundtrip(self, sizes[k]), 0)
			TH_LOG("failed at boundary size %zu", sizes[k]);
	}
}

/* single-frame broadcast, PDU2. */
TEST_F(j1939_base, single_frame_broadcast_pdu2)
{
	ASSERT_EQ(pair_up(self, SA_RX, J1939_NO_ADDR, PGN_PDU2, 1), 0);
	EXPECT_EQ(roundtrip(self, 8), 0);
}

/* BAM (broadcast transport). */
TEST_F(j1939_base, bam_broadcast)
{
	ASSERT_EQ(pair_up(self, SA_RX, J1939_NO_ADDR, PGN_PDU2, 1), 0);
	EXPECT_EQ(roundtrip(self, 128), 0);
}

J1939_TEST_MAIN();
