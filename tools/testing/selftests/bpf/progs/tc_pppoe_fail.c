// SPDX-License-Identifier: GPL-2.0
/* Copyright (c) 2026 ThisSeanZhang */

#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_endian.h>

#define TC_ACT_SHOT_TEST	2

extern int bpf_skb_pppoe_encap(struct __sk_buff *skb,
			       __be16 sid, u64 flags) __ksym;

/*
 * bpf_skb_pppoe_encap() may reallocate the skb head, so the packet
 * pointer checked before the call is stale afterwards: this program
 * has to fail verification.
 */
SEC("tc")
int tc_pppoe_stale_ptr(struct __sk_buff *skb)
{
	char *data = (char *)(long)skb->data;
	char *data_end = (char *)(long)skb->data_end;
	__u8 b = 0;

	if (data + 1 > data_end)
		return TC_ACT_SHOT_TEST;

	if (bpf_skb_pppoe_encap(skb, bpf_htons(0xdead), 0))
		return TC_ACT_SHOT_TEST;

	b = *data;

	return b;
}

char _license[] SEC("license") = "GPL";
