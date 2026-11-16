// SPDX-License-Identifier: GPL-2.0-only
/* Included in tag_brcm.c: test the real receive path with a minimal DSA tree. */
#include <kunit/test.h>

struct brcm_fa_test_ctx {
	struct dsa_switch_tree tree;
	struct dsa_switch ds;
	struct dsa_port cpu, user;
	struct net_device *conduit, *port;
};

static void brcm_fa_test_free_netdev(void *ptr)
{
	free_netdev(ptr);
}

static int brcm_fa_test_init(struct kunit *test)
{
	struct brcm_fa_test_ctx *ctx;
	struct dsa_user_priv *priv;
	int err;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	ctx->conduit = alloc_etherdev(0);
	KUNIT_ASSERT_NOT_NULL(test, ctx->conduit);
	err = kunit_add_action_or_reset(test, brcm_fa_test_free_netdev, ctx->conduit);
	if (err)
		return err;
	ctx->port = alloc_etherdev(sizeof(*priv));
	KUNIT_ASSERT_NOT_NULL(test, ctx->port);
	err = kunit_add_action_or_reset(test, brcm_fa_test_free_netdev, ctx->port);
	if (err)
		return err;
	INIT_LIST_HEAD(&ctx->tree.ports);
	ctx->ds.dst = &ctx->tree;
	ctx->cpu.index = 8;
	ctx->cpu.type = DSA_PORT_TYPE_CPU;
	ctx->cpu.ds = &ctx->ds;
	ctx->cpu.dst = &ctx->tree;
	ctx->user.ds = &ctx->ds;
	ctx->user.dst = &ctx->tree;
	ctx->user.index = 3;
	ctx->user.type = DSA_PORT_TYPE_USER;
	ctx->user.user = ctx->port;
	list_add(&ctx->user.list, &ctx->tree.ports);
	ctx->conduit->dsa_ptr = &ctx->cpu;
	priv = netdev_priv(ctx->port);
	priv->dp = &ctx->user;
	test->priv = ctx;
	return 0;
}

static struct sk_buff *brcm_fa_test_skb(u8 opcode, u8 status, u8 port)
{
	struct sk_buff *skb = alloc_skb(64, GFP_KERNEL);
	u8 *data;

	if (!skb)
		return NULL;
	data = skb_put_zero(skb, 64);
	data[0] = opcode << BRCM_OPCODE_SHIFT;
	data[1] = 0xff; /* Hash: not a classification identifier. */
	data[2] = status;
	data[3] = port;
	/* Reproduce eth_type_trans(): the tagger gets data after ETH_HLEN. */
	skb_reset_mac_header(skb);
	skb_pull(skb, ETH_HLEN);
	return skb;
}

static void brcm_fa_test_miss(struct kunit *test)
{
	struct brcm_fa_test_ctx *ctx = test->priv;
	struct sk_buff *skb, *result;
	u8 *start;

	/* A parser failure is for the software IP stack to handle; it must
	 * not be confused with the reserved bits in a normal switch reason.
	 */
	skb = brcm_fa_test_skb(BRCM_FA_OPCODE_MISS, 0xff, 3);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	start = skb->data;
	result = brcm_fa_tag_rcv(skb, ctx->conduit);
	KUNIT_ASSERT_NOT_NULL(test, result);
	KUNIT_EXPECT_PTR_EQ(test, result->dev, ctx->port);
	KUNIT_EXPECT_PTR_EQ(test, result->data, start + BRCM_TAG_LEN);
	KUNIT_EXPECT_EQ(test, result->len, 64U - ETH_HLEN - BRCM_TAG_LEN);
	kfree_skb(result);
}

static void brcm_fa_test_opcodes(struct kunit *test)
{
	struct brcm_fa_test_ctx *ctx = test->priv;
	struct sk_buff *skb, *result;
	int opcode;

	for (opcode = 0; opcode < 8; opcode++) {
		skb = brcm_fa_test_skb(opcode, 0, 3);
		KUNIT_ASSERT_NOT_NULL(test, skb);
		result = brcm_fa_tag_rcv(skb, ctx->conduit);
		if (!opcode || opcode == BRCM_FA_OPCODE_MISS) {
			KUNIT_ASSERT_NOT_NULL(test, result);
			kfree_skb(result);
		} else {
			KUNIT_EXPECT_PTR_EQ(test, result, NULL);
		}
	}
}

static void brcm_fa_test_strict_normal_tag(struct kunit *test)
{
	struct brcm_fa_test_ctx *ctx = test->priv;
	struct sk_buff *skb;

	skb = brcm_fa_test_skb(BRCM_FA_OPCODE_MISS, 0, 3);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	KUNIT_EXPECT_PTR_EQ(test, brcm_tag_rcv_ll(skb, ctx->conduit, ETH_HLEN, false), NULL);
	skb = brcm_fa_test_skb(0, BRCM_EG_RC_RSVD, 3);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	KUNIT_EXPECT_PTR_EQ(test, brcm_fa_tag_rcv(skb, ctx->conduit), NULL);
	skb = brcm_fa_test_skb(BRCM_FA_OPCODE_MISS, 0, 7);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	KUNIT_EXPECT_PTR_EQ(test, brcm_fa_tag_rcv(skb, ctx->conduit), NULL);
}

struct brcm_fa_control_test {
	unsigned int calls, port;
	__be16 protocol;
};

static void brcm_fa_test_receive(void *priv, struct sk_buff *skb, unsigned int port)
{
	struct brcm_fa_control_test *state = priv;

	state->calls++;
	state->port = port;
	state->protocol = eth_hdr(skb)->h_proto;
}

static void brcm_fa_test_auxiliary_control(struct kunit *test)
{
	struct brcm_fa_test_ctx *ctx = test->priv;
	struct brcm_fa_control_test state = {};
	struct brcm_fa_control control = {
		.conduit = ctx->port,
		.receive = brcm_fa_test_receive,
		.priv = &state,
	};
	struct dsa_port *data_cpu;
	struct sk_buff *skb, *result;
	u8 *data;

	data_cpu = kunit_kzalloc(test, sizeof(*data_cpu), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, data_cpu);
	data_cpu->ds = &ctx->ds;
	data_cpu->type = DSA_PORT_TYPE_CPU;
	data_cpu->index = 8;
	data_cpu->conduit = ctx->port;
	list_add(&data_cpu->list, &ctx->tree.ports);
	ctx->cpu.index = 5;
	skb = alloc_skb(64, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	data = skb_put_zero(skb, 64);
	data[0] = 2;
	data[6] = 2;
	data[13] = 1; /* Classification ID. */
	data[14] = BRCM_EG_RC_PROT_TERM;
	data[15] = 3;
	put_unaligned_be16(ETH_P_IP, data + 16);
	skb_reset_mac_header(skb);
	skb_pull(skb, ETH_HLEN);
	brcm_fa_control_register(&control);
	result = brcm_fa_tag_rcv(skb, ctx->conduit);
	brcm_fa_control_unregister(&control);
	KUNIT_ASSERT_NOT_NULL(test, result);
	KUNIT_EXPECT_PTR_EQ(test, result->dev, ctx->port);
	KUNIT_EXPECT_EQ(test, result->len, 64U - ETH_HLEN - BRCM_TAG_LEN);
	KUNIT_EXPECT_EQ(test, state.calls, 1U);
	KUNIT_EXPECT_EQ(test, state.port, 3U);
	KUNIT_EXPECT_EQ(test, state.protocol, htons(ETH_P_IP));
	kfree_skb(result);
}

static struct kunit_case brcm_fa_test_cases[] = {
	KUNIT_CASE(brcm_fa_test_miss),
	KUNIT_CASE(brcm_fa_test_auxiliary_control),
	KUNIT_CASE(brcm_fa_test_opcodes),
	KUNIT_CASE(brcm_fa_test_strict_normal_tag),
	{}
};

static struct kunit_suite brcm_fa_test_suite = {
	.name = "brcm-fa-tag",
	.init = brcm_fa_test_init,
	.test_cases = brcm_fa_test_cases,
};

kunit_test_suite(brcm_fa_test_suite);
