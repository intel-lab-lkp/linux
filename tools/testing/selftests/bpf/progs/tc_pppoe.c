// SPDX-License-Identifier: GPL-2.0
/* Copyright (c) 2026 ThisSeanZhang */

#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_endian.h>

#define ETH_P_PPP_SES_TEST	0x8864

#define TC_ACT_OK_TEST		0
#define TC_ACT_SHOT_TEST	2

extern int bpf_skb_pppoe_encap(struct __sk_buff *skb,
			       __be16 sid, u64 flags) __ksym;
extern int bpf_skb_pppoe_decap(struct __sk_buff *skb, u64 flags) __ksym;

/* skb->protocol as observed after the kfunc call. */
int encap_proto;
int decap_proto;

SEC("tc")
int tc_pppoe_encap(struct __sk_buff *skb)
{
	struct ethhdr eth;

	if (bpf_skb_pppoe_encap(skb, bpf_htons(0xdead), 0))
		return TC_ACT_SHOT_TEST;

	encap_proto = skb->protocol;

	if (bpf_skb_load_bytes(skb, 0, &eth, sizeof(eth)))
		return TC_ACT_SHOT_TEST;
	eth.h_proto = bpf_htons(ETH_P_PPP_SES_TEST);
	if (bpf_skb_store_bytes(skb, 0, &eth, sizeof(eth), 0))
		return TC_ACT_SHOT_TEST;

	return TC_ACT_OK_TEST;
}

SEC("tc")
int tc_pppoe_decap(struct __sk_buff *skb)
{
	struct ethhdr eth;

	if (bpf_skb_pppoe_decap(skb, 0))
		return TC_ACT_SHOT_TEST;

	decap_proto = skb->protocol;

	/*
	 * Restore the ethertype to the protocol of the decapsulated
	 * payload, as picked by the kernel from the PPP protocol field.
	 */
	if (bpf_skb_load_bytes(skb, 0, &eth, sizeof(eth)))
		return TC_ACT_SHOT_TEST;
	eth.h_proto = (__be16)skb->protocol;
	if (bpf_skb_store_bytes(skb, 0, &eth, sizeof(eth), 0))
		return TC_ACT_SHOT_TEST;

	return TC_ACT_OK_TEST;
}

/* BPF_F_ADJ_ROOM_FIXED_GSO is accepted; any other flag is rejected. */
SEC("tc")
int tc_pppoe_encap_fixed_gso(struct __sk_buff *skb)
{
	return bpf_skb_pppoe_encap(skb, bpf_htons(0xdead),
				   BPF_F_ADJ_ROOM_FIXED_GSO);
}

SEC("tc")
int tc_pppoe_encap_bad_flags(struct __sk_buff *skb)
{
	return bpf_skb_pppoe_encap(skb, bpf_htons(0xdead), 1ULL << 32);
}

char _license[] SEC("license") = "GPL";
