// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests for conntrack TCP sequence adjustment. */

#include <kunit/test.h>
#include <linux/in.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <net/netfilter/nf_conntrack_seqadj.h>

KUNIT_DEFINE_ACTION_WRAPPER(seqadj_free_ext, kfree, void *);

static int seqadj_test_init(struct kunit *test)
{
	struct nf_conn *ct;

	ct = kunit_kzalloc(test, sizeof(*ct), GFP_KERNEL);
	if (!ct)
		return -ENOMEM;

	spin_lock_init(&ct->lock);
	ct->tuplehash[IP_CT_DIR_ORIGINAL].tuple.dst.protonum = IPPROTO_TCP;
	if (!nfct_seqadj_ext_add(ct))
		return -ENOMEM;

	test->priv = ct;
	return kunit_add_action_or_reset(test, seqadj_free_ext, ct->ext);
}

static void seqadj_correction_boundary(struct kunit *test)
{
	struct nf_conn *ct = test->priv;

	nf_ct_seqadj_set(ct, IP_CT_ESTABLISHED, htonl(900), 0);
	KUNIT_EXPECT_FALSE(test, test_bit(IPS_SEQ_ADJUST_BIT, &ct->status));

	nf_ct_seqadj_set(ct, IP_CT_ESTABLISHED, htonl(1000), 8);
	nf_ct_seqadj_set(ct, IP_CT_ESTABLISHED, htonl(1100), 0);

	KUNIT_EXPECT_TRUE(test, test_bit(IPS_SEQ_ADJUST_BIT, &ct->status));
	KUNIT_EXPECT_EQ(test, nf_ct_seq_offset(ct, IP_CT_DIR_ORIGINAL, 999), 0);
	KUNIT_EXPECT_EQ(test, nf_ct_seq_offset(ct, IP_CT_DIR_ORIGINAL, 1000), 0);
	KUNIT_EXPECT_EQ(test, nf_ct_seq_offset(ct, IP_CT_DIR_ORIGINAL, 1001), 8);
}

static void seqadj_retransmission(struct kunit *test)
{
	struct nf_conn *ct = test->priv;

	nf_ct_seqadj_set(ct, IP_CT_ESTABLISHED, htonl(1000), 8);
	nf_ct_seqadj_set(ct, IP_CT_ESTABLISHED, htonl(1000), 8);

	KUNIT_EXPECT_EQ(test, nf_ct_seq_offset(ct, IP_CT_DIR_ORIGINAL, 1000), 0);
	KUNIT_EXPECT_EQ(test, nf_ct_seq_offset(ct, IP_CT_DIR_ORIGINAL, 1001), 8);
}

static void seqadj_out_of_order(struct kunit *test)
{
	struct nf_conn *ct = test->priv;

	nf_ct_seqadj_set(ct, IP_CT_ESTABLISHED, htonl(1000), 8);
	nf_ct_seqadj_set(ct, IP_CT_ESTABLISHED, htonl(900), 3);

	KUNIT_EXPECT_EQ(test, nf_ct_seq_offset(ct, IP_CT_DIR_ORIGINAL, 950), 0);
	KUNIT_EXPECT_EQ(test, nf_ct_seq_offset(ct, IP_CT_DIR_ORIGINAL, 1000), 0);
	KUNIT_EXPECT_EQ(test, nf_ct_seq_offset(ct, IP_CT_DIR_ORIGINAL, 1001), 8);
}

static void seqadj_signed_accumulation(struct kunit *test)
{
	struct nf_conn *ct = test->priv;

	nf_ct_seqadj_set(ct, IP_CT_ESTABLISHED, htonl(1000), 8);
	nf_ct_seqadj_set(ct, IP_CT_ESTABLISHED, htonl(2000), -12);

	KUNIT_EXPECT_EQ(test, nf_ct_seq_offset(ct, IP_CT_DIR_ORIGINAL, 1999), 8);
	KUNIT_EXPECT_EQ(test, nf_ct_seq_offset(ct, IP_CT_DIR_ORIGINAL, 2000), 8);
	KUNIT_EXPECT_EQ(test, nf_ct_seq_offset(ct, IP_CT_DIR_ORIGINAL, 2001), -4);
}

static void seqadj_wraparound(struct kunit *test)
{
	struct nf_conn *ct = test->priv;

	nf_ct_seqadj_set(ct, IP_CT_ESTABLISHED, htonl(0xfffffff0), 4);
	KUNIT_EXPECT_EQ(test, nf_ct_seq_offset(ct, IP_CT_DIR_ORIGINAL, 0), 4);

	nf_ct_seqadj_set(ct, IP_CT_ESTABLISHED, htonl(0x10), 3);
	KUNIT_EXPECT_EQ(test, nf_ct_seq_offset(ct, IP_CT_DIR_ORIGINAL, 0x10), 4);
	KUNIT_EXPECT_EQ(test, nf_ct_seq_offset(ct, IP_CT_DIR_ORIGINAL, 0x11), 7);
}

static void seqadj_direction_isolation(struct kunit *test)
{
	struct nf_conn *ct = test->priv;

	nf_ct_seqadj_init(ct, IP_CT_ESTABLISHED, 6);
	nf_ct_seqadj_init(ct, IP_CT_ESTABLISHED_REPLY, -3);
	nf_ct_seqadj_set(ct, IP_CT_ESTABLISHED_REPLY, htonl(500), 2);

	KUNIT_EXPECT_EQ(test, nf_ct_seq_offset(ct, IP_CT_DIR_REPLY, 500), -3);
	KUNIT_EXPECT_EQ(test, nf_ct_seq_offset(ct, IP_CT_DIR_REPLY, 501), -1);
	KUNIT_EXPECT_EQ(test, nf_ct_seq_offset(ct, IP_CT_DIR_ORIGINAL, 500), 6);
	KUNIT_EXPECT_EQ(test, nf_ct_seq_offset(ct, IP_CT_DIR_ORIGINAL, 501), 6);
}

static void seqadj_reset_reuse(struct kunit *test)
{
	struct nf_conn *ct = test->priv;

	nf_ct_seqadj_init(ct, IP_CT_ESTABLISHED, 5);
	nf_ct_seqadj_set(ct, IP_CT_ESTABLISHED, htonl(1000), 8);
	nf_ct_seqadj_init(ct, IP_CT_ESTABLISHED_REPLY, -3);
	KUNIT_ASSERT_EQ(test, nf_ct_seq_offset(ct, IP_CT_DIR_ORIGINAL, 1000), 5);
	KUNIT_ASSERT_EQ(test, nf_ct_seq_offset(ct, IP_CT_DIR_ORIGINAL, 1001), 13);

	/* A reopened connection can start with a zero offset. */
	nf_ct_seqadj_reset(ct, IP_CT_ESTABLISHED);
	nf_ct_seqadj_init(ct, IP_CT_ESTABLISHED, 0);
	KUNIT_EXPECT_EQ(test, nf_ct_seq_offset(ct, IP_CT_DIR_ORIGINAL, 1000), 0);
	KUNIT_EXPECT_EQ(test, nf_ct_seq_offset(ct, IP_CT_DIR_ORIGINAL, 1001), 0);
	KUNIT_EXPECT_EQ(test, nf_ct_seq_offset(ct, IP_CT_DIR_REPLY, 1001), -3);

	/* The old correction position must not block the first new change. */
	nf_ct_seqadj_set(ct, IP_CT_ESTABLISHED, htonl(100), 2);
	KUNIT_EXPECT_EQ(test, nf_ct_seq_offset(ct, IP_CT_DIR_ORIGINAL, 100), 0);
	KUNIT_EXPECT_EQ(test, nf_ct_seq_offset(ct, IP_CT_DIR_ORIGINAL, 101), 2);
}

static struct kunit_case seqadj_cases[] = {
	KUNIT_CASE(seqadj_correction_boundary),
	KUNIT_CASE(seqadj_retransmission),
	KUNIT_CASE(seqadj_out_of_order),
	KUNIT_CASE(seqadj_signed_accumulation),
	KUNIT_CASE(seqadj_wraparound),
	KUNIT_CASE(seqadj_direction_isolation),
	KUNIT_CASE(seqadj_reset_reuse),
	{}
};

static struct kunit_suite seqadj_suite = {
	.name = "nf_conntrack_seqadj",
	.init = seqadj_test_init,
	.test_cases = seqadj_cases,
};

kunit_test_suite(seqadj_suite);

MODULE_DESCRIPTION("KUnit tests for conntrack TCP sequence adjustment");
MODULE_LICENSE("GPL");
