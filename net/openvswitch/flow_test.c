// SPDX-License-Identifier: GPL-2.0
/* KUnit tests for Open vSwitch flow-key extraction. */

#include <kunit/test.h>
#include <linux/if_ether.h>
#include <linux/ipv6.h>
#include <linux/skbuff.h>
#include <net/ipv6.h>

#include "flow.h"

static struct sk_buff *ovs_test_ipv6_ext_hdrs(bool over_limit)
{
	struct ipv6hdr *nh;
	struct sk_buff *skb;
	unsigned int payload_len;
	unsigned int i;
	u8 *hdr;

	payload_len = IP6_MAX_EXT_HDRS_CNT * 8;
	if (over_limit)
		payload_len += 8;

	skb = alloc_skb(sizeof(*nh) + payload_len, GFP_KERNEL);
	if (!skb)
		return NULL;

	nh = skb_put_zero(skb, sizeof(*nh));
	nh->version = 6;
	nh->nexthdr = IPPROTO_DSTOPTS;
	nh->payload_len = htons(payload_len);

	for (i = 0; i < IP6_MAX_EXT_HDRS_CNT; i++) {
		hdr = skb_put_zero(skb, 8);
		hdr[0] = i == IP6_MAX_EXT_HDRS_CNT - 1 ?
			(over_limit ? IPPROTO_ROUTING : IPPROTO_NONE) :
			IPPROTO_DSTOPTS;
	}

	if (over_limit) {
		hdr = skb_put_zero(skb, 8);
		hdr[0] = IPPROTO_NONE;
	}

	skb->protocol = htons(ETH_P_IPV6);
	skb_reset_network_header(skb);
	return skb;
}

static void ovs_ipv6_ext_hdr_limit_test(struct kunit *test)
{
	struct sw_flow_key key = { .mac_proto = MAC_PROTO_NONE };
	struct sk_buff *skb;
	int err;

	skb = ovs_test_ipv6_ext_hdrs(false);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	err = ovs_flow_key_update(skb, &key);
	KUNIT_EXPECT_EQ(test, err, 0);
	kfree_skb(skb);

	memset(&key, 0, sizeof(key));
	key.mac_proto = MAC_PROTO_NONE;
	skb = ovs_test_ipv6_ext_hdrs(true);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	err = ovs_flow_key_update(skb, &key);
	KUNIT_EXPECT_EQ(test, err, -E2BIG);
	kfree_skb(skb);
}

static struct kunit_case ovs_flow_test_cases[] = {
	KUNIT_CASE(ovs_ipv6_ext_hdr_limit_test),
	{}
};

static struct kunit_suite ovs_flow_test_suite = {
	.name = "openvswitch-flow",
	.test_cases = ovs_flow_test_cases,
};

kunit_test_suite(ovs_flow_test_suite);
