// SPDX-License-Identifier: GPL-2.0
/*
 * fentry realloc counter for the tx_extra_headroom data-plane selftest.
 *
 * count_realloc (fentry/pskb_expand_head) increments realloc_cnt[0] each time
 * pskb_expand_head() runs for an skb whose egress device ifindex matches
 * cfg_ifindex[0]. The ifindex filter scopes the count to the test interface so
 * unrelated background reallocs are not counted. fentry is BTF/CO-RE based, so
 * this attaches by its SEC name via "bpftool prog loadall ... autoattach" with
 * no raw kprobe name, no bpftrace, and no user-space loader.
 *
 * The companion tc program (tx_extra_headroom_tc.bpf.c) is what forces the
 * reallocation this program observes. Userspace writes cfg_ifindex[0] (the
 * device under test) and resets realloc_cnt[0] before each run via bpftool,
 * then reads realloc_cnt[0] after.
 */
#include <vmlinux.h>
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_core_read.h>
#include <bpf/bpf_tracing.h>

/* realloc_cnt[0] = number of pskb_expand_head calls on the test interface. */
struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__uint(max_entries, 1);
	__type(key, __u32);
	__type(value, __u64);
} realloc_cnt SEC(".maps");

/* cfg_ifindex[0] = ifindex of the device under test (set by userspace). */
struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__uint(max_entries, 1);
	__type(key, __u32);
	__type(value, __u32);
} cfg_ifindex SEC(".maps");

/*
 * BPF_PROG unpacks the trampoline args, so skb is the first argument of
 * pskb_expand_head(struct sk_buff *, int, int, gfp_t). Count only reallocs
 * whose egress device matches the configured ifindex.
 */
SEC("fentry/pskb_expand_head")
int BPF_PROG(count_realloc, struct sk_buff *skb)
{
	__u32 key = 0;
	__u32 *want;
	__u64 *cnt;
	__u32 ifi;

	want = bpf_map_lookup_elem(&cfg_ifindex, &key);
	if (!want || *want == 0)
		return 0;

	/* CO-RE read: skb->dev may be NULL on some paths. */
	if (!BPF_CORE_READ(skb, dev))
		return 0;
	ifi = BPF_CORE_READ(skb, dev, ifindex);
	if (ifi != *want)
		return 0;

	cnt = bpf_map_lookup_elem(&realloc_cnt, &key);
	if (cnt)
		__sync_fetch_and_add(cnt, 1);
	return 0;
}

char _license[] SEC("license") = "GPL";
