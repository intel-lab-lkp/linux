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

static struct dst_entry *nf_flow_test_gc_dst_check(struct dst_entry *dst, u32 cookie)
{
	return dst->error ? NULL : dst;
}

static void nf_flow_test_gc_routes(struct kunit *test)
{
	static const struct {
		const char *name;
		enum flow_offload_xmit_type type;
		bool keep_dst;
		bool tunnel;
		bool check;
	} cases[] = {
		{ "software direct", FLOW_OFFLOAD_XMIT_DIRECT, false, false, false },
		{ "validation only", FLOW_OFFLOAD_XMIT_DIRECT, true, false, false },
		{ "direct tunnel", FLOW_OFFLOAD_XMIT_DIRECT, false, true, true },
		{ "HW direct tunnel", FLOW_OFFLOAD_XMIT_DIRECT, true, true, true },
		{ "neighbour", FLOW_OFFLOAD_XMIT_NEIGH, false, false, true },
		{ "HW neighbour", FLOW_OFFLOAD_XMIT_NEIGH, true, false, true },
		{ "XFRM", FLOW_OFFLOAD_XMIT_XFRM, true, false, true },
	};
	static struct dst_ops ops = {
		.family = AF_INET,
		.check = nf_flow_test_gc_dst_check,
	};
	static struct nf_flowtable_type type;
	unsigned int i, dir;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		struct nf_flowtable table = { .type = &type };
		struct nf_flow_route route = {};
		struct flow_offload *flow;
		struct net_device *dev;
		struct rtable *rt;
		struct nf_conn *ct;

		flow = kunit_kzalloc(test, sizeof(*flow), GFP_KERNEL);
		dev = kunit_kzalloc(test, sizeof(*dev), GFP_KERNEL);
		rt = kunit_kcalloc(test, FLOW_OFFLOAD_DIR_MAX, sizeof(*rt), GFP_KERNEL);
		ct = kunit_kzalloc(test, sizeof(*ct), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, flow);
		KUNIT_ASSERT_NOT_NULL(test, dev);
		KUNIT_ASSERT_NOT_NULL(test, rt);
		KUNIT_ASSERT_NOT_NULL(test, ct);
		dev_net_set(dev, &init_net);
		dev->mtu = 1500;
		ct->tuplehash[0].tuple.dst.protonum = IPPROTO_ICMP;
		refcount_set(&ct->ct_general.use, 2);
		flow->ct = ct;
		flow->timeout = nf_flowtable_time_stamp + NF_FLOW_TIMEOUT;
		/* Avoid queuing real DELETE/STATS work from this private GC test. */
		set_bit(NF_FLOW_HW, &flow->flags);
		set_bit(NF_FLOW_HW_DYING, &flow->flags);
		set_bit(IPS_OFFLOAD_BIT, &ct->status);
		for (dir = 0; dir < FLOW_OFFLOAD_DIR_MAX; dir++) {
			struct dst_entry *dst = &rt[dir].dst;

			dst->dev = dev;
			dst->ops = &ops;
			dst->obsolete = DST_OBSOLETE_FORCE_CHK;
			dst_init_metrics(dst, dst_default_metrics.metrics, true);
			/* One fixture reference and one transferred route reference. */
			rcuref_init(&dst->__rcuref, 2);
			flow->tuplehash[dir].tuple.l3proto = NFPROTO_IPV4;
			route.tuple[dir].dst = dst;
			route.tuple[dir].xmit_type = cases[i].type;
			route.tuple[dir].in.num_tuns = cases[i].tunnel;
		}
		flow_offload_route_init(flow, &route, cases[i].keep_dst);
		/* Simulate the expired dst returned after an IPv4 generation change. */
		rt[0].dst.error = ENETUNREACH;
		KUNIT_EXPECT_EQ_MSG(test,
				    !nf_flow_dst_check(&flow->tuplehash[0].tuple), cases[i].check,
				    "packet path: %s", cases[i].name);
		nf_flow_offload_gc_step(&table, flow, NULL);
		KUNIT_EXPECT_EQ_MSG(test, test_bit(NF_FLOW_TEARDOWN, &flow->flags),
				    cases[i].check, "GC path: %s", cases[i].name);
		flow_offload_route_release(flow);
		for (dir = 0; dir < FLOW_OFFLOAD_DIR_MAX; dir++)
			KUNIT_EXPECT_EQ(test, rcuref_read(&rt[dir].dst.__rcuref), 1);
	}
}

static struct kunit_case nf_flow_lifetime_cases[] = {
	KUNIT_CASE(nf_flow_test_teardown_repeat),
	KUNIT_CASE(nf_flow_test_hardware_retirement),
	KUNIT_CASE(nf_flow_test_gc_routes),
	{}
};

static struct kunit_suite nf_flow_lifetime_suite = {
	.name = "nf-flow-lifetime",
	.test_cases = nf_flow_lifetime_cases,
};

kunit_test_suite(nf_flow_lifetime_suite);
