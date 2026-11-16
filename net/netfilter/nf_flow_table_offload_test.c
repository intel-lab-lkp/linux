// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>

struct nf_flow_test_path {
	struct dst_entry dst;
	struct neighbour neigh;
};

struct nf_flow_test_ctx {
	struct flow_offload flow;
	struct nf_flow_test_path paths[FLOW_OFFLOAD_DIR_MAX];
	struct net_device *dev;
};

static struct dst_entry *nf_flow_test_dst_check(struct dst_entry *dst, u32 cookie)
{
	return !dst->error && cookie == 42 ? dst : NULL;
}

static struct neighbour *nf_flow_test_neigh(const struct dst_entry *dst,
					    struct sk_buff *skb, const void *address)
{
	struct nf_flow_test_path *path = container_of(dst, struct nf_flow_test_path, dst);

	return neigh_clone(&path->neigh);
}

static int nf_flow_test_init(struct kunit *test)
{
	static struct dst_ops ops = {
		.family = AF_INET,
		.check = nf_flow_test_dst_check,
		.neigh_lookup = nf_flow_test_neigh,
	};
	const u8 mac[ETH_ALEN] = { 2, 0, 0, 0, 0, 1 };
	struct nf_flow_test_ctx *ctx;
	unsigned int dir;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	ctx->dev = kunit_kzalloc(test, sizeof(*ctx->dev), GFP_KERNEL);
	if (!ctx->dev)
		return -ENOMEM;
	ctx->dev->ifindex = 10;
	ctx->dev->addr_len = ETH_ALEN;
	for (dir = 0; dir < FLOW_OFFLOAD_DIR_MAX; dir++) {
		struct flow_offload_tuple *tuple = &ctx->flow.tuplehash[dir].tuple;
		struct nf_flow_test_path *path = &ctx->paths[dir];

		path->dst.dev = ctx->dev;
		path->dst.ops = &ops;
		path->dst.obsolete = DST_OBSOLETE_FORCE_CHK;
		path->neigh.dev = ctx->dev;
		path->neigh.nud_state = NUD_REACHABLE;
		refcount_set(&path->neigh.refcnt, 1);
		seqlock_init(&path->neigh.ha_lock);
		ether_addr_copy(path->neigh.ha, mac);
		tuple->dir = dir;
		tuple->dst_cache = &path->dst;
		tuple->dst_cookie = 42;
		tuple->dst_validation_only = true;
		tuple->xmit_type = FLOW_OFFLOAD_XMIT_DIRECT;
		tuple->out.ifidx = ctx->dev->ifindex;
		ether_addr_copy(tuple->out.h_dest, mac);
	}
	test->priv = ctx;
	return 0;
}

static void nf_flow_test_cached_path(struct kunit *test)
{
	struct nf_flow_test_ctx *ctx = test->priv;
	unsigned long cookie = (unsigned long)&ctx->flow.tuplehash[0].tuple;

	/* Validation uses the selected dst and its cookie, without a new FIB
	 * lookup that could omit mark/DSCP/oif from the owner's routing context.
	 */
	KUNIT_EXPECT_EQ(test, nf_flow_offload_validate(cookie), 0);
	ctx->paths[1].dst.error = ENETUNREACH;
	/* On-demand validation still checks a driver-only reference. */
	KUNIT_EXPECT_TRUE(test, nf_flow_dst_check(&ctx->flow.tuplehash[1].tuple));
	KUNIT_EXPECT_EQ(test, nf_flow_offload_validate(cookie), -ESTALE);
	ctx->paths[1].dst.error = 0;
	ctx->flow.tuplehash[1].tuple.dst_cookie = 41;
	KUNIT_EXPECT_EQ(test, nf_flow_offload_validate(cookie), -ESTALE);
	KUNIT_EXPECT_EQ(test, refcount_read(&ctx->paths[0].neigh.refcnt), 1);
}

static void nf_flow_test_neighbour_change(struct kunit *test)
{
	struct nf_flow_test_ctx *ctx = test->priv;
	unsigned long cookie = (unsigned long)&ctx->flow.tuplehash[1].tuple;

	ctx->paths[0].neigh.ha[5]++;
	KUNIT_EXPECT_EQ(test, nf_flow_offload_validate(cookie), -ESTALE);
	ctx->paths[0].neigh.ha[5]--;
	ctx->paths[0].neigh.nud_state = NUD_FAILED;
	KUNIT_EXPECT_EQ(test, nf_flow_offload_validate(cookie), -ESTALE);
	KUNIT_EXPECT_EQ(test, refcount_read(&ctx->paths[0].neigh.refcnt), 1);
}

static void nf_flow_test_unsupported_context(struct kunit *test)
{
	struct nf_flow_test_ctx *ctx = test->priv;
	unsigned long cookie = (unsigned long)&ctx->flow.tuplehash[0].tuple;
	struct dst_entry *dst = ctx->flow.tuplehash[0].tuple.dst_cache;

	ctx->flow.tuplehash[0].tuple.dst_cache = NULL;
	KUNIT_EXPECT_EQ(test, nf_flow_offload_validate(cookie), -EOPNOTSUPP);
	ctx->flow.tuplehash[0].tuple.dst_cache = dst;
	ctx->flow.tuplehash[0].tuple.out.ifidx++;
	KUNIT_EXPECT_EQ(test, nf_flow_offload_validate(cookie), -EOPNOTSUPP);
}

static struct kunit_case nf_flow_path_cases[] = {
	KUNIT_CASE(nf_flow_test_cached_path),
	KUNIT_CASE(nf_flow_test_neighbour_change),
	KUNIT_CASE(nf_flow_test_unsupported_context),
	{}
};

static struct kunit_suite nf_flow_path_suite = {
	.name = "nf-flow-path",
	.init = nf_flow_test_init,
	.test_cases = nf_flow_path_cases,
};

kunit_test_suite(nf_flow_path_suite);
