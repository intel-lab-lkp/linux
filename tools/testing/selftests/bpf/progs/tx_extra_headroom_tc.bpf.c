// SPDX-License-Identifier: GPL-2.0
/*
 * tc-egress pusher for the tx_extra_headroom data-plane selftest.
 *
 * On egress, pushes OUTER_LEN bytes of outer header via
 * bpf_skb_adjust_room(..., BPF_ADJ_ROOM_MAC, ...). On an skb allocated with only
 * LL_RESERVED_SPACE() of headroom this forces skb_cow_head() ->
 * pskb_expand_head() (a realloc-and-copy) on every packet; when the device has
 * reserved extra headroom via tx_extra_headroom the push finds room already
 * present and no realloc happens. The reallocation is counted by the companion
 * fentry program in tx_extra_headroom_probe.bpf.c.
 *
 * UDP only, so TCP control traffic and IPv6 NDP are not corrupted. OUTER_LEN
 * defaults to 20 (one IPv4 header) and can be overridden at build time.
 */
#include <linux/bpf.h>
#include <linux/if_ether.h>
#include <linux/in.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/pkt_cls.h>
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_endian.h>

#ifndef OUTER_LEN
#define OUTER_LEN 20
#endif

SEC("tc")
int push_outer(struct __sk_buff *skb)
{
	void *data = (void *)(long)skb->data;
	void *data_end = (void *)(long)skb->data_end;
	struct ethhdr *eth = data;
	__u8 l4 = 0;

	if ((void *)(eth + 1) > data_end)
		return TC_ACT_OK;

	if (eth->h_proto == bpf_htons(ETH_P_IP)) {
		struct iphdr *ip = (void *)(eth + 1);

		if ((void *)(ip + 1) > data_end)
			return TC_ACT_OK;
		l4 = ip->protocol;
	} else if (eth->h_proto == bpf_htons(ETH_P_IPV6)) {
		struct ipv6hdr *ip6 = (void *)(eth + 1);

		if ((void *)(ip6 + 1) > data_end)
			return TC_ACT_OK;
		l4 = ip6->nexthdr;
	} else {
		return TC_ACT_OK;
	}

	/* UDP only: do not corrupt TCP or ICMPv6/NDP control traffic. */
	if (l4 != IPPROTO_UDP)
		return TC_ACT_OK;

	/*
	 * Grow at the MAC layer by OUTER_LEN. The helper's internal
	 * skb_cow_head() reallocates when headroom is insufficient; that
	 * realloc is exactly what tx_extra_headroom is meant to avoid.
	 */
	bpf_skb_adjust_room(skb, OUTER_LEN, BPF_ADJ_ROOM_MAC, 0);
	return TC_ACT_OK;
}

char _license[] SEC("license") = "GPL";
