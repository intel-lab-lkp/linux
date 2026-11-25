// SPDX-License-Identifier: GPL-2.0
/*
 * A cid-form root scheduler which grants and revokes caps to a child
 * sub-scheduler from its rq-locked ops.enqueue() and from ops.select_cid(), and
 * a child which calls scx_bpf_cidperf_set() on every cid from
 * ops.sub_caps_updated().
 *
 * ops.sub_caps_updated() must not inherit the parent's rq lock context. If it
 * did, scx_bpf_cidperf_set() on any cid other than the parent's locked rq's
 * would fail with "Invalid target CPU" and abort the child.
 */
#include <scx/common.bpf.h>

char _license[] SEC("license") = "GPL";

#define MAX_CIDS	1024

struct {
	__uint(type, BPF_MAP_TYPE_ARENA);
	__uint(map_flags, BPF_F_MMAPABLE);
	__uint(max_entries, 1 << 8);
#if defined(__TARGET_ARCH_arm64) || defined(__aarch64__)
	__ulong(map_extra, 0x1ull << 32);
#else
	__ulong(map_extra, 0x1ull << 44);
#endif
} arena SEC(".maps");

struct sub_caps_ctx_cmask {
	union {
		struct scx_cmask mask;
		u64 words[CMASK_NR_WORDS(MAX_CIDS) + 2];
	};
};

struct sub_caps_ctx_cmask __arena_global all_cids;

u64 child_cgid;
u64 nr_enqueued, nr_selected, nr_grants, nr_revokes, nr_caps_updated, nr_perf_set;

UEI_DEFINE(uei);

/*
 * Toggle @cap on all cids of the child every 8th call. ops.select_cid() and
 * ops.enqueue() toggle different caps so that neither turns the other's grant
 * or revoke into a no-op.
 */
static void toggle_child_cap(u64 cap, u64 seq)
{
	u64 cgid = child_cgid;

	if (!cgid || (seq & 7) || nr_grants + nr_revokes >= 4096)
		return;

	if ((seq >> 3) & 1) {
		scx_bpf_sub_revoke(cgid, cap, &all_cids.mask);
		__sync_fetch_and_add(&nr_revokes, 1);
	} else {
		scx_bpf_sub_grant(cgid, cap, &all_cids.mask, NULL);
		__sync_fetch_and_add(&nr_grants, 1);
	}
}

/* grant / revoke from the ops.select_cid() context */
s32 BPF_STRUCT_OPS(sub_caps_ctx_select_cid, struct task_struct *p, s32 prev_cid, u64 wake_flags)
{
	toggle_child_cap(SCX_CAP_PREEMPT, __sync_fetch_and_add(&nr_selected, 1));
	return prev_cid;
}

/* grant / revoke while holding the enqueue rq lock */
void BPF_STRUCT_OPS(sub_caps_ctx_enqueue, struct task_struct *p, u64 enq_flags)
{
	scx_bpf_dsq_insert(p, SCX_DSQ_GLOBAL, SCX_SLICE_DFL, enq_flags);
	toggle_child_cap(SCX_CAP_PERF, __sync_fetch_and_add(&nr_enqueued, 1));
}

void BPF_STRUCT_OPS(sub_caps_ctx_sub_caps_updated, const struct scx_cmask *cmask, u64 caps)
{
	u32 nr_cids = scx_bpf_nr_cids();
	s32 cid;

	/* @cmask is an arena pointer, associate the arena */
	asm volatile("" :: "r"(&arena));

	__sync_fetch_and_add(&nr_caps_updated, 1);

	/* any cid must be accepted when no rq lock is held */
	bpf_for(cid, 0, nr_cids) {
		if (!scx_bpf_cidperf_set(cid, SCX_CPUPERF_ONE))
			__sync_fetch_and_add(&nr_perf_set, 1);
	}
}

s32 BPF_STRUCT_OPS(sub_caps_ctx_sub_attach, struct scx_sub_attach_args *args)
{
	child_cgid = args->ops->sub_cgroup_id;
	return 0;
}

void BPF_STRUCT_OPS(sub_caps_ctx_sub_detach, struct scx_sub_detach_args *args)
{
	child_cgid = 0;
}

s32 BPF_STRUCT_OPS_SLEEPABLE(sub_caps_ctx_init)
{
	u32 nr_cids = scx_bpf_nr_cids();
	s32 cid;

	if (nr_cids > MAX_CIDS) {
		scx_bpf_error("nr_cids=%u exceeds MAX_CIDS=%d", nr_cids, MAX_CIDS);
		return -EINVAL;
	}

	cmask_init(&all_cids.mask, 0, nr_cids);
	bpf_for(cid, 0, nr_cids)
		cmask_set(cid, &all_cids.mask);

	return 0;
}

void BPF_STRUCT_OPS(sub_caps_ctx_exit, struct scx_exit_info *ei)
{
	UEI_RECORD(uei, ei);
}

SCX_OPS_CID_DEFINE(sub_caps_ctx_ops,
		   .select_cid		= (void *)sub_caps_ctx_select_cid,
		   .enqueue		= (void *)sub_caps_ctx_enqueue,
		   .sub_caps_updated	= (void *)sub_caps_ctx_sub_caps_updated,
		   .sub_attach		= (void *)sub_caps_ctx_sub_attach,
		   .sub_detach		= (void *)sub_caps_ctx_sub_detach,
		   .init		= (void *)sub_caps_ctx_init,
		   .exit		= (void *)sub_caps_ctx_exit,
		   .name		= "sub_caps_ctx");
