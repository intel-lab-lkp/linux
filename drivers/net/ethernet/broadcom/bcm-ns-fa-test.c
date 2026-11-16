// SPDX-License-Identifier: GPL-2.0-only
/* Included in bcm-ns-fa.c to exercise private table formats and validation. */
#include <kunit/test.h>
#include <net/lwtunnel.h>
#include <net/nexthop.h>
#include <linux/rtnetlink.h>

static const struct net_device_ops fa_test_netdev_ops;

static void fa_test_free_netdev(void *data)
{
	struct net_device *dev = data;

	if (dev->reg_state == NETREG_REGISTERED)
		unregister_netdev(dev);
	free_netdev(dev);
}

static void fa_test_upper_device_rcu(struct kunit *test)
{
	struct net_device *lower, *upper;
	bool has_upper;
	int err;

	lower = alloc_etherdev(0);
	KUNIT_ASSERT_NOT_NULL(test, lower);
	err = kunit_add_action_or_reset(test, fa_test_free_netdev, lower);
	KUNIT_ASSERT_EQ(test, err, 0);
	upper = alloc_etherdev(0);
	KUNIT_ASSERT_NOT_NULL(test, upper);
	err = kunit_add_action_or_reset(test, fa_test_free_netdev, upper);
	KUNIT_ASSERT_EQ(test, err, 0);
	lower->netdev_ops = &fa_test_netdev_ops;
	upper->netdev_ops = &fa_test_netdev_ops;
	eth_hw_addr_random(lower);
	eth_hw_addr_random(upper);
	KUNIT_ASSERT_EQ(test, register_netdev(lower), 0);
	KUNIT_ASSERT_EQ(test, register_netdev(upper), 0);

	/* Rule workers inspect topology under RCU without taking RTNL. */
	rcu_read_lock();
	has_upper = fa_has_upper_dev_rcu(lower);
	rcu_read_unlock();
	KUNIT_EXPECT_FALSE(test, has_upper);

	rtnl_lock();
	err = netdev_upper_dev_link(lower, upper, NULL);
	rtnl_unlock();
	KUNIT_ASSERT_EQ(test, err, 0);
	rcu_read_lock();
	has_upper = fa_has_upper_dev_rcu(lower);
	rcu_read_unlock();
	KUNIT_EXPECT_TRUE(test, has_upper);

	rtnl_lock();
	netdev_upper_dev_unlink(lower, upper);
	rtnl_unlock();
	rcu_read_lock();
	has_upper = fa_has_upper_dev_rcu(lower);
	rcu_read_unlock();
	KUNIT_EXPECT_FALSE(test, has_upper);
}

static u64 fa_test_bits(const u32 *data, unsigned int low, unsigned int width)
{
	u64 val = 0;
	unsigned int i;

	for (i = 0; i < width; i++)
		if (data[(low + i) / 32] & BIT((low + i) % 32))
			val |= BIT_ULL(i);
	return val;
}

static void fa_test_encode(struct kunit *test)
{
	struct fa_rule rule = {
		.tuple = { cpu_to_be32(0xc0000202), cpu_to_be32(0xc6336402),
			   cpu_to_be16(0x1234), cpu_to_be16(0xabcd) },
		.remap_ip = 0xcb007109,
		.remap_port = 0x5678,
		.action = FA_ACT_REMAP_IP | FA_ACT_REMAP_PORT,
		.direction = FA_DIR_DNAT,
	};
	u32 data[8] = {};

	fa_encode(&rule, 3, 127, 4, data);
	/* Compare against the bit ranges in the hardware table definition,
	 * including fields that straddle words and host/network byte order.
	 */
	KUNIT_EXPECT_EQ(test, fa_test_bits(data, 0, 35), 0ULL);
	KUNIT_EXPECT_EQ(test, fa_test_bits(data, 35, 2), 3ULL);
	KUNIT_EXPECT_EQ(test, fa_test_bits(data, 37, 1), 0ULL);
	KUNIT_EXPECT_EQ(test, fa_test_bits(data, 38, 2), 3ULL);
	KUNIT_EXPECT_EQ(test, fa_test_bits(data, 40, 7), 127ULL);
	KUNIT_EXPECT_EQ(test, fa_test_bits(data, 47, 32), 0xcb007109ULL);
	KUNIT_EXPECT_EQ(test, fa_test_bits(data, 79, 16), 0x5678ULL);
	KUNIT_EXPECT_EQ(test, fa_test_bits(data, 95, 16), 0xabcdULL);
	KUNIT_EXPECT_EQ(test, fa_test_bits(data, 111, 16), 0x1234ULL);
	KUNIT_EXPECT_EQ(test, fa_test_bits(data, 127, 1), 0ULL);
	KUNIT_EXPECT_EQ(test, fa_test_bits(data, 128, 32), 0xc6336402ULL);
	KUNIT_EXPECT_EQ(test, fa_test_bits(data, 160, 32), 0xc0000202ULL);
	KUNIT_EXPECT_EQ(test, fa_test_bits(data, 192, 1), 1ULL);
	KUNIT_EXPECT_EQ(test, fa_test_bits(data, 193, 10), 16ULL);
	KUNIT_EXPECT_EQ(test, fa_test_bits(data, 209, 3), 1ULL);
	KUNIT_EXPECT_EQ(test, fa_test_bits(data, 212, 1), 1ULL);
	KUNIT_EXPECT_EQ(test, fa_test_bits(data, 255, 1), 1ULL);
}

static void fa_test_mac_encode(struct kunit *test)
{
	const u8 addr[ETH_ALEN] = { 0xfe, 0xdc, 0xba, 0x98, 0x76, 0x54 };
	u32 data[8] = {};

	fa_mac_encode(addr, true, false, data);
	KUNIT_EXPECT_EQ(test, fa_test_bits(data, 0, 1), 1ULL);
	KUNIT_EXPECT_EQ(test, fa_test_bits(data, 1, 48), 0xfedcba987654ULL);
	KUNIT_EXPECT_EQ(test, fa_test_bits(data, 49, 15), 0ULL);
	memset(data, 0, sizeof(data));
	fa_mac_encode(addr, false, false, data);
	KUNIT_EXPECT_EQ(test, fa_test_bits(data, 0, 1), 0ULL);
	KUNIT_EXPECT_EQ(test, fa_test_bits(data, 1, 48), 0xfedcba987654ULL);
	memset(data, 0, sizeof(data));
	fa_mac_encode(addr, false, true, data);
	KUNIT_EXPECT_EQ(test, fa_test_bits(data, 0, 1), 0ULL);
	KUNIT_EXPECT_EQ(test, fa_test_bits(data, 1, 2), 2ULL);
	KUNIT_EXPECT_EQ(test, fa_test_bits(data, 3, 16), 0ULL);
	KUNIT_EXPECT_EQ(test, fa_test_bits(data, 19, 48), 0xfedcba987654ULL);
	KUNIT_EXPECT_EQ(test, fa_test_bits(data, 67, 29), 0ULL);
	/* Hit-count bits must exclude the adjacent timestamp and action bits. */
	data[0] = U32_MAX;
	data[1] = U32_MAX;
	KUNIT_EXPECT_EQ(test, fa_hits(data), U32_MAX);
	data[0] = 7;
	data[1] = ~7U;
	KUNIT_EXPECT_EQ(test, fa_hits(data), 0U);
}

static void fa_test_nat_actions(struct kunit *test)
{
	struct fa_rule rule = { .direction = FA_DIR_UNSET, .l4proto = IPPROTO_UDP };
	struct flow_action_entry act = {
		.mangle = {
			.htype = FLOW_ACT_MANGLE_HDR_TYPE_IP4,
			.offset = offsetof(struct iphdr, saddr),
			.val = (__force u32)cpu_to_be32(0xc0000201),
		},
	};

	KUNIT_ASSERT_EQ(test, fa_mangle(&rule, &act), 0);
	KUNIT_EXPECT_EQ(test, rule.remap_ip, 0xc0000201U);
	KUNIT_EXPECT_EQ(test, rule.direction, 0);
	act.mangle.htype = FLOW_ACT_MANGLE_HDR_TYPE_UDP;
	act.mangle.offset = 0;
	act.mangle.mask = (__force u32)cpu_to_be32(0x0000ffff);
	act.mangle.val = (__force u32)cpu_to_be32(0xabcd0000);
	KUNIT_ASSERT_EQ(test, fa_mangle(&rule, &act), 0);
	KUNIT_EXPECT_EQ(test, rule.remap_port, (u16)0xabcd);
	KUNIT_EXPECT_EQ(test, rule.action, (u8)3);
	/* Opposite-side rewrites cannot share a hardware entry. */
	act.mangle.mask = (__force u32)cpu_to_be32(0xffff0000);
	KUNIT_EXPECT_EQ(test, fa_mangle(&rule, &act), -EOPNOTSUPP);
	/* Partial IPv4 masks and arbitrary offsets must not be accepted. */
	act.mangle.htype = FLOW_ACT_MANGLE_HDR_TYPE_IP4;
	act.mangle.offset = offsetof(struct iphdr, daddr);
	act.mangle.mask = 1;
	KUNIT_EXPECT_EQ(test, fa_mangle(&rule, &act), -EOPNOTSUPP);
	act.mangle.mask = 0;
	act.mangle.offset = offsetof(struct iphdr, ttl);
	KUNIT_EXPECT_EQ(test, fa_mangle(&rule, &act), -EOPNOTSUPP);
}

static void fa_test_ethernet_actions(struct kunit *test)
{
	const u8 expected[12] = { 0x02, 1, 2, 3, 4, 5, 0x02, 6, 7, 8, 9, 10 };
	struct fa_rule rule = {};
	struct flow_action_entry act = {
		.mangle.htype = FLOW_ACT_MANGLE_HDR_TYPE_ETH,
	};
	int i;

	for (i = 0; i < sizeof(expected); i += 4) {
		act.mangle.offset = i;
		memcpy(&act.mangle.val, expected + i, 4);
		KUNIT_ASSERT_EQ(test, fa_mangle(&rule, &act), 0);
	}
	KUNIT_EXPECT_MEMEQ(test, rule.eth, expected, sizeof(expected));
	KUNIT_EXPECT_PTR_EQ(test, memchr_inv(rule.eth_mask, 0xff, 12), NULL);
	act.mangle.offset = 9;
	KUNIT_EXPECT_EQ(test, fa_mangle(&rule, &act), -EOPNOTSUPP);
}

static void fa_test_rx_learning(struct kunit *test)
{
	struct bcm_ns_fa *fa = kunit_kzalloc(test, sizeof(*fa), GFP_KERNEL);
	struct sk_buff *skb;
	struct ethhdr *eth;
	struct iphdr *ip;
	struct udphdr *udp;
	u8 *tag;

	KUNIT_ASSERT_NOT_NULL(test, fa);
	fa->learned = kunit_kcalloc(test, FA_SLOTS, sizeof(*fa->learned), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fa->learned);
	spin_lock_init(&fa->learn_lock);
	INIT_LIST_HEAD(&fa->entries);
	skb = alloc_skb(64, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	tag = skb_put_zero(skb, 4 + ETH_HLEN + sizeof(*ip) + sizeof(*udp));
	tag[0] = FA_MISS_OPCODE << 5;
	tag[1] = 0xfe;
	tag[3] = 3;
	eth = (void *)(tag + 4);
	eth->h_proto = htons(ETH_P_IP);
	eth->h_dest[0] = 2;
	ip = (void *)(eth + 1);
	ip->version = 4;
	ip->ihl = 5;
	ip->protocol = IPPROTO_UDP;
	ip->tot_len = htons(sizeof(*ip) + sizeof(*udp));
	ip->saddr = htonl(0xc0000201);
	ip->daddr = htonl(0xc6336402);
	udp = (void *)(ip + 1);
	udp->source = htons(1234);
	udp->dest = htons(5678);
	ip->check = ip_fast_csum(ip, ip->ihl);
	bcm_ns_fa_rx(fa, skb);
	KUNIT_EXPECT_EQ(test, fa->learn_next, 1U);
	KUNIT_EXPECT_TRUE(test, fa->learned[0].valid);
	KUNIT_EXPECT_EQ(test, fa->learned[0].hash, (u8)0xfe);
	KUNIT_EXPECT_EQ(test, fa->learned[0].port, (u8)3);
	KUNIT_EXPECT_EQ(test, fa->learned[0].tuple.src, htonl(0xc0000201));
	KUNIT_EXPECT_EQ(test, fa->learned[0].tuple.dport, htons(5678));
	/* Preserve metadata for the brcm-fa DSA tagger. */
	KUNIT_EXPECT_EQ(test, tag[0], (u8)(FA_MISS_OPCODE << 5));
	ip->frag_off = htons(IP_MF);
	ip->check = 0;
	ip->check = ip_fast_csum(ip, ip->ihl);
	bcm_ns_fa_rx(fa, skb);
	KUNIT_EXPECT_EQ(test, fa->learn_next, 1U);
	ip->frag_off = 0;
	ip->check = 0;
	ip->check = ip_fast_csum(ip, ip->ihl);
	tag[2] = 1;
	bcm_ns_fa_rx(fa, skb);
	KUNIT_EXPECT_EQ(test, fa->learn_next, 1U);
	tag[2] = 0;
	ip->protocol = IPPROTO_TCP;
	bcm_ns_fa_rx(fa, skb);
	KUNIT_EXPECT_EQ(test, fa->learn_next, 1U);
	ip->protocol = IPPROTO_UDP;
	eth->h_proto = htons(ETH_P_8021Q);
	bcm_ns_fa_rx(fa, skb);
	KUNIT_EXPECT_EQ(test, fa->learn_next, 1U);
	skb_trim(skb, 3);
	bcm_ns_fa_rx(fa, skb);
	KUNIT_EXPECT_EQ(test, fa->learn_next, 1U);
	kfree_skb(skb);
}

static void fa_test_tcp_encode_and_mangle(struct kunit *test)
{
	struct fa_rule rule = { .l4proto = IPPROTO_TCP, .direction = FA_DIR_UNSET };
	struct flow_action_entry act = {
		.mangle = {
			.htype = FLOW_ACT_MANGLE_HDR_TYPE_TCP,
			.mask = (__force u32)cpu_to_be32(0xffff0000),
			.val = (__force u32)cpu_to_be32(0x00001234),
		},
	};
	u32 data[8] = {};

	KUNIT_ASSERT_EQ(test, fa_mangle(&rule, &act), 0);
	KUNIT_EXPECT_EQ(test, rule.remap_port, (u16)0x1234);
	KUNIT_EXPECT_EQ(test, rule.direction, 1);
	act.mangle.htype = FLOW_ACT_MANGLE_HDR_TYPE_UDP;
	KUNIT_EXPECT_EQ(test, fa_mangle(&rule, &act), -EOPNOTSUPP);
	fa_encode(&rule, 1, 2, 3, data);
	KUNIT_EXPECT_EQ(test, fa_test_bits(data, 127, 1), 1ULL);
	rule.l4proto = IPPROTO_UDP;
	fa_encode(&rule, 1, 2, 3, data);
	KUNIT_EXPECT_EQ(test, fa_test_bits(data, 127, 1), 0ULL);
}

static void fa_test_tcp_identity(struct kunit *test)
{
	struct fa_rule rule = {
		.tuple = { cpu_to_be32(0xc0000202), cpu_to_be32(0xc6336402),
			   cpu_to_be16(40000), cpu_to_be16(5001) },
		.l4proto = IPPROTO_TCP,
		.remap_ip = 0xcb007101,
		.remap_port = 45000,
		.action = FA_ACT_REMAP_IP | FA_ACT_REMAP_PORT,
	};
	struct fa_flow entry = { .l4proto = IPPROTO_TCP, .in_port = 3 };
	struct fa_learned learn = { .valid = true, .l4proto = IPPROTO_UDP };
	struct fa_tuple reply, control;

	fa_reply_tuple(&rule, &reply);
	KUNIT_EXPECT_EQ(test, reply.src, rule.tuple.dst);
	KUNIT_EXPECT_EQ(test, reply.dst, htonl(rule.remap_ip));
	KUNIT_EXPECT_EQ(test, reply.sport, rule.tuple.dport);
	KUNIT_EXPECT_EQ(test, reply.dport, htons(rule.remap_port));
	rule.direction = FA_DIR_DNAT;
	fa_reply_tuple(&rule, &reply);
	KUNIT_EXPECT_EQ(test, reply.src, htonl(rule.remap_ip));
	KUNIT_EXPECT_EQ(test, reply.dst, rule.tuple.src);
	KUNIT_EXPECT_EQ(test, reply.sport, htons(rule.remap_port));
	KUNIT_EXPECT_EQ(test, reply.dport, rule.tuple.sport);

	entry.tuple = rule.tuple;
	control = rule.tuple;
	KUNIT_EXPECT_TRUE(test, fa_control_match(&entry, &control, 3, true));
	KUNIT_EXPECT_FALSE(test, fa_control_match(&entry, &control, 2, true));
	control.sport++;
	KUNIT_EXPECT_FALSE(test, fa_control_match(&entry, &control, 3, true));
	KUNIT_EXPECT_TRUE(test, fa_control_match(&entry, &control, 3, false));
	entry.l4proto = IPPROTO_UDP;
	KUNIT_EXPECT_FALSE(test, fa_control_match(&entry, &control, 3, false));

	/* Equal TCP/UDP four-tuples must never share a learned hash. A TCP
	 * control packet also invalidates observations from the old lifetime.
	 */
	learn.tuple = rule.tuple;
	KUNIT_EXPECT_FALSE(test, fa_learn_matches(&learn, &rule, 0));
	learn.l4proto = IPPROTO_TCP;
	KUNIT_EXPECT_TRUE(test, fa_learn_matches(&learn, &rule, 0));
	KUNIT_EXPECT_FALSE(test, fa_learn_matches(&learn, &rule, 1));
	rule.l4proto = IPPROTO_UDP;
	learn.l4proto = IPPROTO_UDP;
	/* UDP uses the route/neighbour epoch, independent of TCP controls. */
	KUNIT_EXPECT_TRUE(test, fa_learn_matches(&learn, &rule, 0));
	KUNIT_EXPECT_FALSE(test, fa_learn_matches(&learn, &rule, 1));
}

static void fa_test_tcp_rx_control(struct kunit *test)
{
	struct bcm_ns_fa *fa = kunit_kzalloc(test, sizeof(*fa), GFP_KERNEL);
	struct sk_buff *skb;
	struct ethhdr *eth;
	struct iphdr *ip;
	struct tcphdr *tcp;
	u8 *tag;

	KUNIT_ASSERT_NOT_NULL(test, fa);
	fa->learned = kunit_kcalloc(test, FA_SLOTS, sizeof(*fa->learned), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fa->learned);
	INIT_LIST_HEAD(&fa->entries);
	spin_lock_init(&fa->learn_lock);
	skb = alloc_skb(128, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	tag = skb_put_zero(skb, FA_TAG_LEN + ETH_HLEN + sizeof(*ip) + sizeof(*tcp));
	tag[0] = FA_MISS_OPCODE << 5;
	tag[1] = 0xab;
	tag[3] = 2;
	eth = (void *)(tag + FA_TAG_LEN);
	eth->h_proto = htons(ETH_P_IP);
	ip = (void *)(eth + 1);
	ip->version = 4;
	ip->ihl = 5;
	ip->protocol = IPPROTO_TCP;
	ip->tot_len = htons(sizeof(*ip) + sizeof(*tcp));
	ip->saddr = htonl(0xc0000202);
	ip->daddr = htonl(0xc6336402);
	ip->check = ip_fast_csum(ip, ip->ihl);
	tcp = (void *)(ip + 1);
	tcp->doff = 5;
	tcp->source = htons(40000);
	tcp->dest = htons(5001);
	tcp->syn = 1;
	bcm_ns_fa_rx(fa, skb);
	KUNIT_EXPECT_EQ(test, fa->learn_next, 0U);
	KUNIT_EXPECT_EQ(test, fa->control_generation, 1UL);
	tcp->syn = 0;
	tcp->ack = 1;
	bcm_ns_fa_rx(fa, skb);
	KUNIT_EXPECT_EQ(test, fa->learn_next, 1U);
	KUNIT_EXPECT_EQ(test, fa->learned[0].l4proto, (u8)IPPROTO_TCP);
	KUNIT_EXPECT_EQ(test, fa->learned[0].hash, (u8)0xab);
	KUNIT_EXPECT_EQ(test, fa->learned[0].generation, 1UL);
	/* Opcode-zero switch traps contain no hash, but still retire TCP. */
	tag[0] = 0;
	tag[1] = 1;
	tag[2] = BIT(3);
	tcp->fin = 1;
	bcm_ns_fa_rx(fa, skb);
	KUNIT_EXPECT_EQ(test, fa->learn_next, 1U);
	KUNIT_EXPECT_EQ(test, fa->control_generation, 2UL);
	tcp->fin = 0;
	tcp->rst = 1;
	bcm_ns_fa_rx(fa, skb);
	KUNIT_EXPECT_EQ(test, fa->control_generation, 3UL);
	tcp->doff = 4;
	bcm_ns_fa_rx(fa, skb);
	KUNIT_EXPECT_EQ(test, fa->control_generation, 3UL);
	kfree_skb(skb);
}

static void fa_test_tcp_control_readiness(struct kunit *test)
{
	struct bcm_ns_fa *fa = kunit_kzalloc(test, sizeof(*fa), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, fa);
	fa->regs = (void __iomem *)kunit_kzalloc(test, 0xc0, GFP_KERNEL);
	fa->learned = kunit_kcalloc(test, FA_SLOTS, sizeof(*fa->learned), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fa->regs);
	KUNIT_ASSERT_NOT_NULL(test, fa->learned);
	mutex_init(&fa->lock);
	spin_lock_init(&fa->learn_lock);
	fa_control_state_change(fa, true);
	KUNIT_EXPECT_TRUE(test, fa->tcp_ready);
	fa_control_state_change(fa, false);
	KUNIT_EXPECT_FALSE(test, fa->tcp_ready);
	fa->stopping = true;
	fa_control_state_change(fa, true);
	KUNIT_EXPECT_FALSE(test, fa->tcp_ready);
}

static void fa_test_lookup_gate_preserves_tags(struct kunit *test)
{
	struct bcm_ns_fa *fa = kunit_kzalloc(test, sizeof(*fa), GFP_KERNEL);
	u32 *regs = kunit_kzalloc(test, 0xc0, GFP_KERNEL);
	u32 control = FA_CTL_CRC_OVERWRITE | FA_CTL_NO_DA_CHECK;
	u32 header = FA_BRCM_HW | FA_BRCM_RX | FA_BRCM_TX | FA_BRCM_PARSE_EXCEPTIONS;

	KUNIT_ASSERT_NOT_NULL(test, fa);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	fa->regs = (void __iomem *)regs;
	writel(control, fa->regs + FA_CTL);
	writel(header, fa->regs + FA_BRCM_HDR);
	fa->enabled = true;
	fa->tcp_ready = true;
	fa->route_mtu_ok = true;
	fa_lookup_update(fa);
	KUNIT_EXPECT_EQ(test, readl(fa->regs + FA_L2_ETHERTYPE),
			(u32)(ETH_P_IP | ETH_P_IPV6 << 16));
	fa->control_pending = true;
	fa_lookup_update(fa);
	KUNIT_EXPECT_EQ(test, readl(fa->regs + FA_L2_ETHERTYPE), 0U);
	fa->control_pending = false;
	fa_lookup_update(fa);
	KUNIT_EXPECT_NE(test, readl(fa->regs + FA_L2_ETHERTYPE), 0U);
	fa->route_mtu_ok = false;
	fa_lookup_update(fa);
	KUNIT_EXPECT_EQ(test, readl(fa->regs + FA_L2_ETHERTYPE), 0U);
	fa->route_mtu_ok = true;
	fa->tcp_ready = false;
	fa_lookup_update(fa);
	KUNIT_EXPECT_EQ(test, readl(fa->regs + FA_L2_ETHERTYPE), 0U);
	fa->tcp_ready = true;
	fa->enabled = false;
	fa_lookup_update(fa);
	KUNIT_EXPECT_EQ(test, readl(fa->regs + FA_L2_ETHERTYPE), 0U);
	KUNIT_EXPECT_EQ(test, readl(fa->regs + FA_CTL), control);
	KUNIT_EXPECT_EQ(test, readl(fa->regs + FA_BRCM_HDR), header);
}

static void fa_test_mtu_cleanup(void *ptr)
{
	struct bcm_ns_fa *fa = ptr;

	fa_fib_reset(&fa->fib_nb);
}

static void fa_test_route_mtu(struct kunit *test)
{
	struct bcm_ns_fa *fa = kunit_kzalloc(test, sizeof(*fa), GFP_KERNEL);
	struct dst_metrics metrics = {};
	struct fib_info fi = { .fib_metrics = &metrics };
	struct fib_entry_notifier_info entry = {
		.info.family = AF_INET, .fi = &fi, .tb_id = RT_TABLE_MAIN,
		.dst = 0xc0000200, .dst_len = 24,
	};

	KUNIT_ASSERT_NOT_NULL(test, fa);
	spin_lock_init(&fa->learn_lock);
	hash_init(fa->mtu_routes);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, fa_test_mtu_cleanup, fa), 0);

	fa_mtu_route_update(fa, FIB_EVENT_ENTRY_REPLACE, &entry);
	KUNIT_EXPECT_TRUE(test, fa->route_mtu_ok);
	metrics.metrics[RTAX_MTU - 1] = 1500;
	fa_mtu_route_update(fa, FIB_EVENT_ENTRY_REPLACE, &entry);
	KUNIT_EXPECT_TRUE(test, fa->route_mtu_ok);
	metrics.metrics[RTAX_MTU - 1] = 1200;
	fa_mtu_route_update(fa, FIB_EVENT_ENTRY_REPLACE, &entry);
	KUNIT_EXPECT_FALSE(test, fa->route_mtu_ok);
	KUNIT_EXPECT_EQ(test, fa->nr_mtu_routes, 1U);
	/* Replays/replacements are idempotent; tables and prefixes are distinct. */
	fa_mtu_route_update(fa, FIB_EVENT_ENTRY_REPLACE, &entry);
	KUNIT_EXPECT_EQ(test, fa->nr_mtu_routes, 1U);
	entry.tb_id++;
	fa_mtu_route_update(fa, FIB_EVENT_ENTRY_REPLACE, &entry);
	entry.dst_len++;
	fa_mtu_route_update(fa, FIB_EVENT_ENTRY_REPLACE, &entry);
	KUNIT_EXPECT_EQ(test, fa->nr_mtu_routes, 3U);
	fa_mtu_route_update(fa, FIB_EVENT_ENTRY_DEL, &entry);
	entry.dst_len--;
	metrics.metrics[RTAX_MTU - 1] = 1500;
	fa_mtu_route_update(fa, FIB_EVENT_ENTRY_REPLACE, &entry);
	KUNIT_EXPECT_FALSE(test, fa->route_mtu_ok);
	entry.tb_id--;
	fa_mtu_route_update(fa, FIB_EVENT_ENTRY_REPLACE, &entry);
	KUNIT_EXPECT_EQ(test, fa->nr_mtu_routes, 0U);
	KUNIT_EXPECT_TRUE(test, fa->route_mtu_ok);
	/* A registration retry must discard a partial replay before starting over. */
	metrics.metrics[RTAX_MTU - 1] = 1000;
	fa_mtu_route_update(fa, FIB_EVENT_ENTRY_REPLACE, &entry);
	fa_fib_reset(&fa->fib_nb);
	KUNIT_EXPECT_TRUE(test, hash_empty(fa->mtu_routes));
	KUNIT_EXPECT_TRUE(test, fa->route_mtu_ok);
}

static void fa_test_route_mtu_capacity(struct kunit *test)
{
	struct bcm_ns_fa *fa = kunit_kzalloc(test, sizeof(*fa), GFP_KERNEL);
	struct dst_metrics metrics = {};
	struct fib_info fi = { .fib_metrics = &metrics };
	struct fib_entry_notifier_info entry = {
		.info.family = AF_INET, .fi = &fi, .tb_id = RT_TABLE_MAIN, .dst_len = 32,
	};
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, fa);
	spin_lock_init(&fa->learn_lock);
	hash_init(fa->mtu_routes);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, fa_test_mtu_cleanup, fa), 0);
	/* Ordinary routes consume no tracking memory, regardless of FIB size. */
	for (i = 0; i < 10000; i++) {
		entry.dst = i;
		fa_mtu_route_update(fa, FIB_EVENT_ENTRY_REPLACE, &entry);
	}
	KUNIT_EXPECT_EQ(test, fa->nr_mtu_routes, 0U);
	KUNIT_EXPECT_TRUE(test, fa->route_mtu_ok);
	metrics.metrics[RTAX_MTU - 1] = 1200;
	for (i = 0; i <= FA_MTU_ROUTES_MAX; i++) {
		entry.dst = i;
		fa_mtu_route_update(fa, FIB_EVENT_ENTRY_REPLACE, &entry);
	}
	KUNIT_EXPECT_EQ(test, fa->nr_mtu_routes, (unsigned int)FA_MTU_ROUTES_MAX);
	KUNIT_EXPECT_TRUE(test, fa->mtu_tracking_failed);
	for (i = 0; i < FA_MTU_ROUTES_MAX; i++) {
		entry.dst = i;
		fa_mtu_route_update(fa, FIB_EVENT_ENTRY_DEL, &entry);
	}
	KUNIT_EXPECT_EQ(test, fa->nr_mtu_routes, 0U);
	KUNIT_EXPECT_FALSE(test, fa->route_mtu_ok);
	fa_fib_reset(&fa->fib_nb);
	KUNIT_EXPECT_TRUE(test, fa->route_mtu_ok);
}

static void fa_test_route_suitability(struct kunit *test)
{
	struct dst_metrics metrics = {};
	struct fib_info fi = { .fib_metrics = &metrics, .fib_nhs = 1 };
	struct fib_nh_common nhc = {};
	struct fib_result res = { .fi = &fi, .nhc = &nhc, .type = RTN_UNICAST };
	struct fa_rule rule = {};

	rule.out = kunit_kzalloc(test, sizeof(*rule.out), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, rule.out);
	nhc.nhc_dev = rule.out;
	KUNIT_EXPECT_EQ(test, fa_route_supported(&rule, &res), 0);
	/* A partial driver-side lookup cannot establish a stale owner. */
	fi.fib_nhs = 2;
	KUNIT_EXPECT_EQ(test, fa_route_supported(&rule, &res), -EOPNOTSUPP);
	fi.fib_nhs = 1;
	fi.nh = kunit_kzalloc(test, sizeof(*fi.nh), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fi.nh);
	KUNIT_EXPECT_EQ(test, fa_route_supported(&rule, &res), -EOPNOTSUPP);
	fi.nh = NULL;
	nhc.nhc_lwtstate = kunit_kzalloc(test, sizeof(*nhc.nhc_lwtstate), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, nhc.nhc_lwtstate);
	KUNIT_EXPECT_EQ(test, fa_route_supported(&rule, &res), -EOPNOTSUPP);
	nhc.nhc_lwtstate = NULL;
	metrics.metrics[RTAX_MTU - 1] = 1200;
	KUNIT_EXPECT_EQ(test, fa_route_supported(&rule, &res), -EOPNOTSUPP);
	metrics.metrics[RTAX_MTU - 1] = 0;
	nhc.nhc_gw_family = AF_INET6;
	KUNIT_EXPECT_EQ(test, fa_route_supported(&rule, &res), -EOPNOTSUPP);
	nhc.nhc_gw_family = 0;
	nhc.nhc_dev = NULL;
	KUNIT_EXPECT_EQ(test, fa_route_supported(&rule, &res), -EOPNOTSUPP);
	nhc.nhc_dev = rule.out;
	res.type = RTN_BLACKHOLE;
	KUNIT_EXPECT_EQ(test, fa_route_supported(&rule, &res), -EOPNOTSUPP);
}

struct fa_test_owner {
	struct bcm_ns_fa *fa;
	unsigned int calls;
	bool lookup_stopped;
};

static void fa_test_owner_invalidate(unsigned long cookie)
{
	struct fa_test_owner *owner = (struct fa_test_owner *)cookie;

	owner->calls++;
	owner->lookup_stopped = !readl(owner->fa->regs + FA_L2_ETHERTYPE);
}

static void fa_test_empty_work(struct work_struct *work)
{
}

static void fa_test_invalidation(struct kunit *test)
{
	struct bcm_ns_fa *fa = kunit_kzalloc(test, sizeof(*fa), GFP_KERNEL);
	struct fa_test_owner owner = { .fa = fa };
	struct fa_flow entry = {
		.cookie = (unsigned long)&owner,
		.invalidate = fa_test_owner_invalidate,
	};

	KUNIT_ASSERT_NOT_NULL(test, fa);
	fa->regs = (void __iomem *)kunit_kzalloc(test, 0xc0, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fa->regs);
	spin_lock_init(&fa->learn_lock);
	INIT_WORK(&fa->control_work, fa_test_empty_work);
	INIT_LIST_HEAD(&fa->entries);
	list_add(&entry.list, &fa->entries);
	fa->enabled = true;
	fa->tcp_ready = true;
	fa->route_mtu_ok = true;
	fa_lookup_update(fa);
	fa_invalidate(fa);
	flush_work(&fa->control_work);
	KUNIT_EXPECT_EQ(test, owner.calls, 1U);
	KUNIT_EXPECT_TRUE(test, owner.lookup_stopped);
	KUNIT_EXPECT_TRUE(test, test_bit(FA_FLOW_CLOSING, &entry.flags));
	KUNIT_EXPECT_TRUE(test, fa->control_pending);
	KUNIT_EXPECT_TRUE(test, fa->route_mtu_ok);
	KUNIT_EXPECT_EQ(test, fa->invalidate_generation, 1UL);
}

static struct kunit_case fa_test_cases[] = {
	KUNIT_CASE(fa_test_upper_device_rcu),
	KUNIT_CASE(fa_test_encode),
	KUNIT_CASE(fa_test_mac_encode),
	KUNIT_CASE(fa_test_nat_actions),
	KUNIT_CASE(fa_test_ethernet_actions),
	KUNIT_CASE(fa_test_rx_learning),
	KUNIT_CASE(fa_test_tcp_encode_and_mangle),
	KUNIT_CASE(fa_test_tcp_identity),
	KUNIT_CASE(fa_test_tcp_rx_control),
	KUNIT_CASE(fa_test_tcp_control_readiness),
	KUNIT_CASE(fa_test_lookup_gate_preserves_tags),
	KUNIT_CASE(fa_test_route_mtu),
	KUNIT_CASE(fa_test_route_mtu_capacity),
	KUNIT_CASE(fa_test_route_suitability),
	KUNIT_CASE(fa_test_invalidation),
	{}
};

static struct kunit_suite fa_test_suite = {
	.name = "bcm-ns-fa",
	.test_cases = fa_test_cases,
};

kunit_test_suite(fa_test_suite);
