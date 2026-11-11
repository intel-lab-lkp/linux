/* SPDX-License-Identifier: (GPL-2.0-only OR BSD-3-Clause) */
/*
 * The parts of the J1939 selftest helpers that use the kselftest harness:
 * the fixture setup macros and j1939_test_main(). The other helpers are in
 * j1939_helpers.h, which this header includes.
 *
 * Each test binary is run by its .sh wrapper (see j1939_lib.sh), which sets up
 * the vcan interface and passes its name in the CANIF environment variable.
 *
 * The including .c file must include "kselftest_harness.h" before this
 * header.
 */
#ifndef __SELFTESTS_NET_CAN_J1939_TESTS_H__
#define __SELFTESTS_NET_CAN_J1939_TESTS_H__

#include "j1939_helpers.h"

/*
 * FIXTURE_SETUP helper: resolve CANIF's ifindex into self->ifindex and abort
 * the test if it cannot be found. Used as a statement:
 * J1939_SETUP_IFINDEX(self);
 */
#define J1939_SETUP_IFINDEX(self)					       \
	do {								       \
		(self)->ifindex = j1939_if_index();			       \
		ASSERT_GE((self)->ifindex, 0)				       \
			TH_LOG("failed to resolve ifindex for '%s': %d",       \
			       CANIF, errno);				       \
	} while (0)

/*
 * FIXTURE_SETUP helper: open a CAN_RAW socket on self->ifindex into self->raw
 * with the given SO_RCVBUFFORCE size (or J1939_RAW_RCVBUF_DEFAULT) and abort
 * the test if it cannot be opened. Used as a statement:
 * J1939_SETUP_RAW(self, rcvbuf);
 */
#define J1939_SETUP_RAW(self, rcvbuf)					       \
	do {								       \
		(self)->raw = open_raw_rcvbuf((self)->ifindex, (rcvbuf));      \
		ASSERT_GE((self)->raw, 0)				       \
			TH_LOG("failed to open raw socket: %d", errno);	       \
	} while (0)

/*
 * Body of each test's main(): require CANIF in the environment and a kernel
 * that supports CAN_J1939 and CAN_RAW, then run the harness. Skip when any
 * of them is missing.
 */
static inline int j1939_test_main(int argc, char **argv)
{
	char *ifname = getenv("CANIF");

	if (!ifname) {
		fprintf(stderr, "# CANIF must name the test interface\n");
		return KSFT_SKIP;
	}
	strncpy(CANIF, ifname, sizeof(CANIF) - 1);

	if (can_proto_missing(SOCK_DGRAM, CAN_J1939)) {
		fprintf(stderr, "# kernel lacks CAN_J1939\n");
		return KSFT_SKIP;
	}
	if (can_proto_missing(SOCK_RAW, CAN_RAW)) {
		fprintf(stderr, "# kernel lacks CAN_RAW\n");
		return KSFT_SKIP;
	}

	return test_harness_run(argc, argv);
}

#endif /* __SELFTESTS_NET_CAN_J1939_TESTS_H__ */
