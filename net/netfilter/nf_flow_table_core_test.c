// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>

static void nf_flow_test_teardown_repeat(struct kunit *test)
{
	struct flow_offload flow = {};
	struct nf_conn *ct;

	ct = kunit_kzalloc(test, sizeof(*ct), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ct);
	ct->tuplehash[0].tuple.dst.protonum = IPPROTO_ICMP;
	flow.ct = ct;
	set_bit(IPS_OFFLOAD_BIT, &ct->status);
	flow_offload_teardown(&flow);
	KUNIT_EXPECT_TRUE(test, test_bit(IPS_OFFLOAD_BIT, &ct->status));
	clear_bit(IPS_OFFLOAD_BIT, &ct->status);
	/* A late notification for this retired flow cannot clear a new claim. */
	set_bit(IPS_OFFLOAD_BIT, &ct->status);
	flow_offload_teardown(&flow);
	KUNIT_EXPECT_TRUE(test, test_bit(IPS_OFFLOAD_BIT, &ct->status));
}

static void nf_flow_test_hardware_retirement(struct kunit *test)
{
	struct nf_flowtable table = {};
	struct flow_offload *flow;
	struct nf_conn *ct;
	unsigned int dir;
	int err;

	ct = kunit_kzalloc(test, sizeof(*ct), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ct);
	err = rhashtable_init(&table.rhashtable, &nf_flow_offload_rhash_params);
	KUNIT_ASSERT_EQ(test, err, 0);
	flow = kzalloc_obj(*flow);
	if (!flow) {
		rhashtable_destroy(&table.rhashtable);
		KUNIT_FAIL(test, "flow allocation failed");
		return;
	}
	ct->tuplehash[0].tuple.dst.protonum = IPPROTO_ICMP;
	refcount_set(&ct->ct_general.use, 2);
	flow->ct = ct;
	set_bit(NF_FLOW_HW, &flow->flags);
	set_bit(IPS_OFFLOAD_BIT, &ct->status);
	set_bit(IPS_HW_OFFLOAD_BIT, &ct->status);
	for (dir = 0; dir < FLOW_OFFLOAD_DIR_MAX; dir++) {
		flow->tuplehash[dir].tuple.src_port = htons(10000 + dir);
		err = rhashtable_insert_fast(&table.rhashtable,
					     &flow->tuplehash[dir].node,
					     nf_flow_offload_rhash_params);
		KUNIT_EXPECT_EQ(test, err, 0);
	}
	flow_offload_teardown(flow);
	/* nft_flow_offload must not admit another owner during async DESTROY. */
	KUNIT_EXPECT_TRUE(test, test_and_set_bit(IPS_OFFLOAD_BIT, &ct->status));
	flow_offload_teardown(flow);
	KUNIT_EXPECT_TRUE(test, test_bit(IPS_OFFLOAD_BIT, &ct->status));
	/* Model completed hardware deletion before the GC removes the hashes. */
	clear_bit(IPS_HW_OFFLOAD_BIT, &ct->status);
	set_bit(NF_FLOW_HW_DEAD, &flow->flags);
	rcu_read_lock();
	flow_offload_del(&table, flow);
	KUNIT_EXPECT_FALSE(test, test_bit(IPS_OFFLOAD_BIT, &ct->status));
	/* Re-enrolment is safe now; an old RCU reader still cannot undo it. */
	set_bit(IPS_OFFLOAD_BIT, &ct->status);
	flow_offload_teardown(flow);
	KUNIT_EXPECT_TRUE(test, test_bit(IPS_OFFLOAD_BIT, &ct->status));
	rcu_read_unlock();
	rcu_barrier();
	KUNIT_EXPECT_EQ(test, refcount_read(&ct->ct_general.use), 1);
	rhashtable_destroy(&table.rhashtable);
}

static struct kunit_case nf_flow_lifetime_cases[] = {
	KUNIT_CASE(nf_flow_test_teardown_repeat),
	KUNIT_CASE(nf_flow_test_hardware_retirement),
	{}
};

static struct kunit_suite nf_flow_lifetime_suite = {
	.name = "nf-flow-lifetime",
	.test_cases = nf_flow_lifetime_cases,
};

kunit_test_suite(nf_flow_lifetime_suite);
