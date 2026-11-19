// SPDX-License-Identifier: GPL-2.0-only
/* CAN_RAW socket option tests that do not require a CAN interface. */

#include <errno.h>
#include <sys/socket.h>
#include <unistd.h>

#include <linux/can.h>
#include <linux/can/raw.h>

#include "kselftest_harness.h"

static const struct can_raw_vcid_options vcid_opts = {
	.flags = CAN_RAW_XL_VCID_TX_SET | CAN_RAW_XL_VCID_TX_PASS |
		 CAN_RAW_XL_VCID_RX_FILTER,
	.tx_vcid = 0x5a,
	.rx_vcid = 0xa5,
	.rx_vcid_mask = 0xf0,
};

FIXTURE(can_raw_vcid)
{
	int sock;
};

FIXTURE_SETUP(can_raw_vcid)
{
	int ret;

	self->sock = socket(PF_CAN, SOCK_RAW, CAN_RAW);
	if (self->sock < 0 &&
	    (errno == EAFNOSUPPORT || errno == EPROTONOSUPPORT))
		SKIP(return, "CAN_RAW sockets are not supported");
	ASSERT_GE(self->sock, 0);

	ret = setsockopt(self->sock, SOL_CAN_RAW, CAN_RAW_XL_VCID_OPTS,
			 &vcid_opts, sizeof(vcid_opts));
	if (ret < 0 && errno == ENOPROTOOPT) {
		close(self->sock);
		SKIP(return, "CAN_RAW_XL_VCID_OPTS is not supported");
	}
	ASSERT_EQ(0, ret);
}

FIXTURE_TEARDOWN(can_raw_vcid)
{
	close(self->sock);
}

TEST_F(can_raw_vcid, getsockopt_roundtrip)
{
	struct can_raw_vcid_options opts = { };
	socklen_t len = sizeof(opts);
	int ret;

	ret = getsockopt(self->sock, SOL_CAN_RAW, CAN_RAW_XL_VCID_OPTS,
			 &opts, &len);
	ASSERT_EQ(0, ret);
	EXPECT_EQ(sizeof(opts), len);
	EXPECT_EQ(vcid_opts.flags, opts.flags);
	EXPECT_EQ(vcid_opts.tx_vcid, opts.tx_vcid);
	EXPECT_EQ(vcid_opts.rx_vcid, opts.rx_vcid);
	EXPECT_EQ(vcid_opts.rx_vcid_mask, opts.rx_vcid_mask);
}

TEST_F(can_raw_vcid, getsockopt_short_buffer)
{
	struct can_raw_vcid_options opts = { };
	socklen_t len = sizeof(opts) - 1;
	int ret, saved_errno;

	ret = getsockopt(self->sock, SOL_CAN_RAW, CAN_RAW_XL_VCID_OPTS,
			 &opts, &len);
	saved_errno = errno;
	ASSERT_EQ(-1, ret);
	EXPECT_EQ(ERANGE, saved_errno);
	EXPECT_EQ(sizeof(opts), len);
}

TEST_HARNESS_MAIN
