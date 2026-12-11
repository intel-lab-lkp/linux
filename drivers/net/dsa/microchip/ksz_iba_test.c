// SPDX-License-Identifier: GPL-2.0
#include <kunit/test.h>
#include <linux/etherdevice.h>
#include <linux/unaligned.h>

#include "ksz_iba.h"
#include "ksz9477_reg.h"

#define KSZ_IBA_TEST_UNTAGGED_FRAME_LEN	60
#define KSZ_IBA_TEST_TAGGED_FRAME_LEN	61

static const u8 ksz_iba_test_host[ETH_ALEN] = {
	0x02, 0x00, 0x00, 0x00, 0x00, 0x01
};

static const u8 ksz_iba_test_switch[ETH_ALEN] = {
	0x00, 0x10, 0xa1, 0xff, 0xff, 0xff
};

static void ksz_iba_test_response(u8 *frame, u8 sequence, u32 command)
{
	memset(frame, 0, KSZ_IBA_TEST_TAGGED_FRAME_LEN);
	ether_addr_copy(frame, ksz_iba_test_host);
	ether_addr_copy(frame + ETH_ALEN, ksz_iba_test_switch);
	put_unaligned_be16(0x40fe, frame + 12);
	frame[14] = 1;
	frame[15] = sequence;
	put_unaligned_be16(36, frame + 16);
	put_unaligned_be16(0x9800, frame + 18);
	put_unaligned_be16(1, frame + 22);
	put_unaligned_be32(command, frame + 24);
	put_unaligned_be32(0x12345678, frame + 28);
	frame[KSZ_IBA_TEST_TAGGED_FRAME_LEN - 1] = 0;
}

static void ksz_iba_response_validation_test(struct kunit *test)
{
	const u32 command = 0x28001000;
	struct ksz_iba_response_match match = {
		.destination = ksz_iba_test_host,
		.source = ksz_iba_test_switch,
		.sequence = 7,
		.command = command,
		.tail_tagging = true,
	};
	u8 frame[KSZ_IBA_TEST_TAGGED_FRAME_LEN + 1];
	bool init_req = false;

	ksz_iba_test_response(frame, match.sequence, command);
	frame[KSZ_IBA_TEST_TAGGED_FRAME_LEN] = 0;
	KUNIT_EXPECT_TRUE(test, ksz_iba_response_matches(frame,
							 KSZ_IBA_TEST_TAGGED_FRAME_LEN,
							 &init_req, &match));
	KUNIT_EXPECT_FALSE(test, ksz_iba_response_matches(frame,
							  sizeof(frame),
							  &init_req, &match));
	match.tail_tagging = false;
	KUNIT_EXPECT_TRUE(test, ksz_iba_response_matches(frame,
							 KSZ_IBA_TEST_UNTAGGED_FRAME_LEN,
							 &init_req, &match));
	KUNIT_EXPECT_FALSE(test, ksz_iba_response_matches(frame,
							  KSZ_IBA_TEST_TAGGED_FRAME_LEN,
							  &init_req, &match));
	match.tail_tagging = true;

	KUNIT_EXPECT_FALSE(test, ksz_iba_response_matches(frame, 32, &init_req,
							  &match));

	frame[5] ^= 1;
	KUNIT_EXPECT_FALSE(test, ksz_iba_response_matches(frame,
							  KSZ_IBA_TEST_TAGGED_FRAME_LEN,
							  &init_req, &match));
	frame[5] ^= 1;

	frame[ETH_ALEN + 5] ^= 1;
	KUNIT_EXPECT_FALSE(test, ksz_iba_response_matches(frame,
							  KSZ_IBA_TEST_TAGGED_FRAME_LEN,
							  &init_req, &match));
	frame[ETH_ALEN + 5] ^= 1;

	frame[15]++;
	KUNIT_EXPECT_FALSE(test, ksz_iba_response_matches(frame,
							  KSZ_IBA_TEST_TAGGED_FRAME_LEN,
							  &init_req, &match));
	frame[15]--;

	frame[27] ^= 1;
	KUNIT_EXPECT_FALSE(test, ksz_iba_response_matches(frame,
							  KSZ_IBA_TEST_TAGGED_FRAME_LEN,
							  &init_req, &match));
	frame[27] ^= 1;

	frame[KSZ_IBA_TEST_TAGGED_FRAME_LEN - 1] = 1;
	KUNIT_EXPECT_FALSE(test, ksz_iba_response_matches(frame,
							  KSZ_IBA_TEST_TAGGED_FRAME_LEN,
							  &init_req, &match));
	frame[KSZ_IBA_TEST_TAGGED_FRAME_LEN - 1] = 0;

	frame[12] ^= 1;
	KUNIT_EXPECT_FALSE(test, ksz_iba_response_matches(frame,
							  KSZ_IBA_TEST_TAGGED_FRAME_LEN,
							  &init_req, &match));
	frame[12] ^= 1;

	frame[14]++;
	KUNIT_EXPECT_FALSE(test, ksz_iba_response_matches(frame,
							  KSZ_IBA_TEST_TAGGED_FRAME_LEN,
							  &init_req, &match));
	frame[14]--;

	frame[16]++;
	KUNIT_EXPECT_FALSE(test, ksz_iba_response_matches(frame,
							  KSZ_IBA_TEST_TAGGED_FRAME_LEN,
							  &init_req, &match));
	frame[16]--;

	frame[18]++;
	KUNIT_EXPECT_FALSE(test, ksz_iba_response_matches(frame,
							  KSZ_IBA_TEST_TAGGED_FRAME_LEN,
							  &init_req, &match));
	frame[18]--;

	frame[22]++;
	KUNIT_EXPECT_FALSE(test, ksz_iba_response_matches(frame,
							  KSZ_IBA_TEST_TAGGED_FRAME_LEN,
							  &init_req, &match));
}

static void ksz_iba_codec_test(struct kunit *test)
{
	static const struct {
		unsigned int width;
		u32 reg;
		u32 value;
		u32 encoded;
	} cases[] = {
		{ 8, 0x1000, 0x12, 0x12000000 },
		{ 8, 0x1003, 0x34, 0x00000034 },
		{ 16, 0x1000, 0x1234, 0x12340000 },
		{ 16, 0x1001, 0x5678, 0x00567800 },
		{ 16, 0x1002, 0x9abc, 0x00009abc },
		{ 32, 0x1000, 0x12345678, 0x12345678 },
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		KUNIT_EXPECT_EQ(test, cases[i].encoded,
				ksz_iba_encode(cases[i].width, cases[i].reg,
					       cases[i].value));
		KUNIT_EXPECT_EQ(test, cases[i].value,
				ksz_iba_decode(cases[i].width, cases[i].reg,
					       cases[i].encoded));
	}
}

static void ksz_iba_retry_policy_test(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, 3U, ksz_iba_attempts(KSZ_IBA_CMD_READ));
	KUNIT_EXPECT_EQ(test, 1U, ksz_iba_attempts(KSZ_IBA_CMD_WRITE));
	KUNIT_EXPECT_EQ(test, 3U,
			ksz_iba_transfer_attempts(KSZ_IBA_CMD_READ, false));
	KUNIT_EXPECT_EQ(test, 1U,
			ksz_iba_transfer_attempts(KSZ_IBA_CMD_WRITE, false));
	KUNIT_EXPECT_EQ(test, 2U,
			ksz_iba_transfer_attempts(KSZ_IBA_CMD_WRITE, true));
}

static void ksz_iba_control_validation_test(struct kunit *test)
{
	const u32 port6_control = SW_IBA_ENABLE |
				  (6 << SW_IBA_PORT_S) | KSZ_IBA_ETHERTYPE;

	KUNIT_EXPECT_EQ(test, 0, ksz_iba_validate_control(port6_control, 6));
	KUNIT_EXPECT_EQ(test, -ENODEV,
			ksz_iba_validate_control(port6_control & ~SW_IBA_ENABLE,
						 6));
	KUNIT_EXPECT_EQ(test, -EINVAL,
			ksz_iba_validate_control(port6_control, 5));
}

static void ksz_iba_tail_tag_transition_test(struct kunit *test)
{
	const unsigned int write = KSZ_IBA_CMD_WRITE;
	const unsigned int read = KSZ_IBA_CMD_READ;
	const u32 cpu_port_ctrl = 0x7000;
	const u32 tail_enable = PORT_TAIL_TAG_ENABLE;
	bool enabled = false;
	bool transition;

	transition = ksz_iba_tail_tag_transition(read, 8, cpu_port_ctrl,
						 tail_enable, cpu_port_ctrl, &enabled);
	KUNIT_EXPECT_FALSE(test, transition);
	transition = ksz_iba_tail_tag_transition(write, 16, cpu_port_ctrl,
						 tail_enable, cpu_port_ctrl, &enabled);
	KUNIT_EXPECT_FALSE(test, transition);
	transition = ksz_iba_tail_tag_transition(write, 8, cpu_port_ctrl + 1,
						 tail_enable, cpu_port_ctrl, &enabled);
	KUNIT_EXPECT_FALSE(test, transition);
	transition = ksz_iba_tail_tag_transition(write, 8, cpu_port_ctrl,
						 tail_enable, cpu_port_ctrl, &enabled);
	KUNIT_EXPECT_TRUE(test, transition);
	KUNIT_EXPECT_TRUE(test, enabled);
	transition = ksz_iba_tail_tag_transition(write, 8, cpu_port_ctrl, 0,
						 cpu_port_ctrl, &enabled);
	KUNIT_EXPECT_TRUE(test, transition);
	KUNIT_EXPECT_FALSE(test, enabled);
}

static void ksz_iba_instance_isolation_test(struct kunit *test)
{
	static const u8 other_host[ETH_ALEN] = {
		0x02, 0x00, 0x00, 0x00, 0x00, 0x02
	};
	const u32 command = ksz_iba_command(KSZ_IBA_CMD_READ, 32, 0x1000);
	struct ksz_iba_response_match first = {
		.destination = ksz_iba_test_host,
		.source = ksz_iba_test_switch,
		.sequence = 7,
		.command = command,
		.tail_tagging = true,
	};
	struct ksz_iba_response_match second = first;
	u8 frame[KSZ_IBA_TEST_TAGGED_FRAME_LEN];
	bool init_req = false;

	second.destination = other_host;
	ksz_iba_test_response(frame, first.sequence, command);
	KUNIT_EXPECT_TRUE(test, ksz_iba_response_matches(frame, sizeof(frame),
							 &init_req, &first));
	KUNIT_EXPECT_FALSE(test, ksz_iba_response_matches(frame, sizeof(frame),
							  &init_req, &second));
}

static void ksz_iba_supplier_unbinding_test(struct kunit *test)
{
	KUNIT_EXPECT_FALSE(test,
			   ksz_iba_supplier_unbinding(DL_DEV_NO_DRIVER));
	KUNIT_EXPECT_FALSE(test,
			   ksz_iba_supplier_unbinding(DL_DEV_PROBING));
	KUNIT_EXPECT_FALSE(test,
			   ksz_iba_supplier_unbinding(DL_DEV_DRIVER_BOUND));
	KUNIT_EXPECT_TRUE(test,
			  ksz_iba_supplier_unbinding(DL_DEV_UNBINDING));
}

static struct kunit_case ksz_iba_test_cases[] = {
	KUNIT_CASE(ksz_iba_response_validation_test),
	KUNIT_CASE(ksz_iba_codec_test),
	KUNIT_CASE(ksz_iba_retry_policy_test),
	KUNIT_CASE(ksz_iba_control_validation_test),
	KUNIT_CASE(ksz_iba_tail_tag_transition_test),
	KUNIT_CASE(ksz_iba_instance_isolation_test),
	KUNIT_CASE(ksz_iba_supplier_unbinding_test),
	{ }
};

static struct kunit_suite ksz_iba_test_suite = {
	.name = "ksz-iba-response",
	.test_cases = ksz_iba_test_cases,
};

kunit_test_suite(ksz_iba_test_suite);

MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
