// SPDX-License-Identifier: GPL-2.0
/*
 * Performance events callchain code, extracted from core.c:
 *
 *  Copyright (C) 2008 Linutronix GmbH, Thomas Gleixner <tglx@kernel.org>
 *  Copyright (C) 2008-2011 Red Hat, Inc., Ingo Molnar
 *  Copyright (C) 2008-2011 Red Hat, Inc., Peter Zijlstra
 *  Copyright  ©  2009 Paul Mackerras, IBM Corp. <paulus@au1.ibm.com>
 */

#include <linux/perf_event.h>
#include <linux/bpf.h>
#include <linux/slab.h>
#include <linux/sched/task_stack.h>
#include <linux/uprobes.h>

#include "internal.h"

struct callchain_cpus_entries {
	struct rcu_head			rcu_head;
	struct perf_callchain_entry	*cpu_entries[];
};

int sysctl_perf_event_max_stack __read_mostly = PERF_MAX_STACK_DEPTH;
int sysctl_perf_event_max_contexts_per_stack __read_mostly = PERF_MAX_CONTEXTS_PER_STACK;
static const int six_hundred_forty_kb = 640 * 1024;

static inline size_t perf_callchain_entry__sizeof(void)
{
	return (sizeof(struct perf_callchain_entry) +
		sizeof(__u64) * (sysctl_perf_event_max_stack +
				 sysctl_perf_event_max_contexts_per_stack));
}

static inline size_t perf_callchain_build_id_entry__sizeof(void)
{
	return (sizeof(struct perf_callchain_build_id_entry) +
		sizeof(__u64) * (sysctl_perf_event_max_stack +
				 sysctl_perf_event_max_contexts_per_stack));
}

static inline size_t perf_callchain_bpf_build_id__sizeof(void)
{
	return sizeof(struct bpf_stack_build_id) *
	       (sysctl_perf_event_max_stack + 1);
}

static inline size_t perf_callchain_build_id_slot__sizeof(void)
{
	return perf_callchain_build_id_entry__sizeof() +
	       perf_callchain_bpf_build_id__sizeof();
}

static DEFINE_PER_CPU(u8, callchain_recursion[PERF_NR_CONTEXTS]);
static atomic_t nr_callchain_events;
static atomic_t nr_callchain_build_id_events;
static DEFINE_MUTEX(callchain_mutex);
static struct callchain_cpus_entries *callchain_cpus_entries;
static struct callchain_cpus_entries *callchain_build_id_cpus_entries;


__weak void perf_callchain_kernel(struct perf_callchain_entry_ctx *entry,
				  struct pt_regs *regs)
{
}

__weak void perf_callchain_user(struct perf_callchain_entry_ctx *entry,
				struct pt_regs *regs)
{
}

static void release_callchain_buffers_rcu(struct rcu_head *head)
{
	struct callchain_cpus_entries *entries;
	int cpu;

	entries = container_of(head, struct callchain_cpus_entries, rcu_head);

	for_each_possible_cpu(cpu)
		kfree(entries->cpu_entries[cpu]);

	kfree(entries);
}

static void release_callchain_buffers(void)
{
	struct callchain_cpus_entries *entries;

	entries = callchain_cpus_entries;
	RCU_INIT_POINTER(callchain_cpus_entries, NULL);
	call_rcu(&entries->rcu_head, release_callchain_buffers_rcu);
}

static void release_callchain_build_id_buffers(void)
{
	struct callchain_cpus_entries *entries;

	entries = callchain_build_id_cpus_entries;
	RCU_INIT_POINTER(callchain_build_id_cpus_entries, NULL);
	call_rcu(&entries->rcu_head, release_callchain_buffers_rcu);
}

static struct callchain_cpus_entries *
alloc_callchain_cpus_entries(size_t slot_size)
{
	struct callchain_cpus_entries *entries;
	size_t size;
	int cpu;

	/*
	 * We can't use the percpu allocation API for data that can be
	 * accessed from NMI. Use a temporary manual per cpu allocation
	 * until that gets sorted out.
	 */
	size = offsetof(struct callchain_cpus_entries, cpu_entries[nr_cpu_ids]);

	entries = kzalloc(size, GFP_KERNEL);
	if (!entries)
		return NULL;

	size = slot_size * PERF_NR_CONTEXTS;

	for_each_possible_cpu(cpu) {
		entries->cpu_entries[cpu] = kmalloc_node(size, GFP_KERNEL,
							 cpu_to_node(cpu));
		if (!entries->cpu_entries[cpu])
			goto fail;
	}

	return entries;

fail:
	for_each_possible_cpu(cpu)
		kfree(entries->cpu_entries[cpu]);
	kfree(entries);

	return NULL;
}

static int alloc_callchain_buffers(void)
{
	struct callchain_cpus_entries *entries;

	entries = alloc_callchain_cpus_entries(perf_callchain_entry__sizeof());
	if (!entries)
		return -ENOMEM;

	rcu_assign_pointer(callchain_cpus_entries, entries);

	return 0;
}

static int alloc_callchain_build_id_buffers(void)
{
	struct callchain_cpus_entries *entries;

	entries = alloc_callchain_cpus_entries(
			perf_callchain_build_id_slot__sizeof());
	if (!entries)
		return -ENOMEM;

	rcu_assign_pointer(callchain_build_id_cpus_entries, entries);

	return 0;
}

int get_callchain_buffers(int event_max_stack)
{
	int err = 0;
	int count;

	mutex_lock(&callchain_mutex);

	count = atomic_inc_return(&nr_callchain_events);
	if (WARN_ON_ONCE(count < 1)) {
		err = -EINVAL;
		goto exit;
	}

	/*
	 * If requesting per event more than the global cap,
	 * return a different error to help userspace figure
	 * this out.
	 *
	 * And also do it here so that we have &callchain_mutex held.
	 */
	if (event_max_stack > sysctl_perf_event_max_stack) {
		err = -EOVERFLOW;
		goto exit;
	}

	if (count == 1)
		err = alloc_callchain_buffers();
exit:
	if (err)
		atomic_dec(&nr_callchain_events);

	mutex_unlock(&callchain_mutex);

	return err;
}

void put_callchain_buffers(void)
{
	if (atomic_dec_and_mutex_lock(&nr_callchain_events, &callchain_mutex)) {
		release_callchain_buffers();
		mutex_unlock(&callchain_mutex);
	}
}

int get_callchain_build_id_buffers(int event_max_stack)
{
	int err = 0;
	int count;

	mutex_lock(&callchain_mutex);

	count = atomic_inc_return(&nr_callchain_build_id_events);
	if (WARN_ON_ONCE(count < 1)) {
		err = -EINVAL;
		goto exit;
	}

	if (event_max_stack > sysctl_perf_event_max_stack) {
		err = -EOVERFLOW;
		goto exit;
	}

	if (count == 1)
		err = alloc_callchain_build_id_buffers();
exit:
	if (err)
		atomic_dec(&nr_callchain_build_id_events);

	mutex_unlock(&callchain_mutex);

	return err;
}

void put_callchain_build_id_buffers(void)
{
	if (atomic_dec_and_mutex_lock(&nr_callchain_build_id_events,
				      &callchain_mutex)) {
		release_callchain_build_id_buffers();
		mutex_unlock(&callchain_mutex);
	}
}

struct perf_callchain_entry *get_callchain_entry(int *rctx)
{
	int cpu;
	struct callchain_cpus_entries *entries;

	*rctx = get_recursion_context(this_cpu_ptr(callchain_recursion));
	if (*rctx == -1)
		return NULL;

	entries = rcu_dereference(callchain_cpus_entries);
	if (!entries) {
		put_recursion_context(this_cpu_ptr(callchain_recursion), *rctx);
		return NULL;
	}

	cpu = smp_processor_id();

	return (((void *)entries->cpu_entries[cpu]) +
		(*rctx * perf_callchain_entry__sizeof()));
}

struct perf_callchain_build_id_entry *
get_callchain_build_id_entry(int *rctx, struct bpf_stack_build_id **bpf_bids)
{
	struct callchain_cpus_entries *entries;
	void *base;
	int cpu;

	*rctx = get_recursion_context(this_cpu_ptr(callchain_recursion));
	if (*rctx == -1)
		return NULL;

	entries = rcu_dereference(callchain_build_id_cpus_entries);
	if (!entries) {
		put_recursion_context(this_cpu_ptr(callchain_recursion), *rctx);
		return NULL;
	}

	cpu = smp_processor_id();
	base = ((void *)entries->cpu_entries[cpu]) +
	       (*rctx * perf_callchain_build_id_slot__sizeof());
	if (bpf_bids)
		*bpf_bids = base + perf_callchain_build_id_entry__sizeof();

	return base;
}

void
put_callchain_entry(int rctx)
{
	put_recursion_context(this_cpu_ptr(callchain_recursion), rctx);
}

void perf_callchain_encode_build_ids(struct perf_callchain_build_id_entry *entry,
				     const u64 *ips, u32 nr, u32 user_start,
				     const struct bpf_stack_build_id *bpf_bids,
				     u32 nr_bpf_bids, u32 max_size)
{
	u32 nr_build_ids = 0, nr_offsets = 0;
	u32 raw_bids_len = 0, aligned_bids_len = 0;

	static_assert(BUILD_ID_SIZE_MAX == PERF_CALLCHAIN_BUILD_ID_MAX_SIZE);

	for (u32 i = 0; i < nr; i++) {
		u64 ip = ips[i];
		u64 encoded_offset;
		const struct bpf_stack_build_id *bpf_bid = NULL;

		if (i >= user_start && i - user_start < nr_bpf_bids)
			bpf_bid = &bpf_bids[i - user_start];

		if (bpf_bid && bpf_bid->status == BPF_STACK_BUILD_ID_VALID) {
			u32 pos = 0, found_idx = 0;

			for (u32 b = 0; b < nr_build_ids; b++) {
				u8 sz = entry->build_ids[pos];

				if (sz == BUILD_ID_SIZE_MAX &&
				    !memcmp(&entry->build_ids[pos + 1],
					    bpf_bid->build_id,
					    BUILD_ID_SIZE_MAX)) {
					found_idx = b + 1;
					break;
				}
				pos += 1 + sz;
			}

			if (!found_idx &&
			    nr_build_ids < PERF_CALLCHAIN_BUILD_ID_MAX_NRS) {
				u32 next_raw_len = raw_bids_len + 1 + BUILD_ID_SIZE_MAX;
				u32 next_aligned_len = ALIGN(next_raw_len, sizeof(u64));

				if (next_aligned_len + (i + 1) * sizeof(u64) > max_size)
					break;
				entry->build_ids[raw_bids_len] = BUILD_ID_SIZE_MAX;
				memcpy(&entry->build_ids[raw_bids_len + 1],
				       bpf_bid->build_id, BUILD_ID_SIZE_MAX);
				nr_build_ids++;
				raw_bids_len = next_raw_len;
				aligned_bids_len = next_aligned_len;
				found_idx = nr_build_ids;
			}

			if (aligned_bids_len + (i + 1) * sizeof(u64) > max_size)
				break;

			if (found_idx) {
				encoded_offset = ((u64)found_idx << 56) |
						 (bpf_bid->offset & GENMASK_ULL(55, 0));
			} else {
				encoded_offset = ip & GENMASK_ULL(55, 0);
			}
		} else {
			if (aligned_bids_len + (i + 1) * sizeof(u64) > max_size)
				break;
			if (i >= user_start && ip < PERF_CONTEXT_MAX)
				encoded_offset = ip & GENMASK_ULL(55, 0);
			else
				encoded_offset = ip;
		}

		entry->offsets[i] = encoded_offset;
		nr_offsets = i + 1;
	}

	if (nr_offsets > 0 && nr_offsets <= user_start &&
	    entry->offsets[nr_offsets - 1] == PERF_CONTEXT_USER_DEFERRED &&
	    (nr_offsets < 2 ||
	     entry->offsets[nr_offsets - 2] != PERF_CONTEXT_USER_DEFERRED))
		nr_offsets--;

	if (aligned_bids_len > raw_bids_len) {
		memset(&entry->build_ids[raw_bids_len], 0,
		       aligned_bids_len - raw_bids_len);
	}
	entry->nr_build_ids = nr_build_ids;
	entry->nr_offsets = nr_offsets;
	entry->build_ids_len = aligned_bids_len;
}

static struct perf_callchain_build_id_entry __empty_callchain_build_id = {};

struct perf_callchain_build_id_entry *
perf_callchain_build_id(struct perf_event *event,
			struct perf_callchain_entry *callchain,
			u64 ip, bool resolve_ip, u32 max_size)
{
	bool crosstask = event->ctx->task && event->ctx->task != current;
	bool has_user_ctx = is_user_task(current) && current->mm && !crosstask;
	struct perf_callchain_build_id_entry *entry;
	struct bpf_stack_build_id *bpf_bids;
	u32 nr, user_start, nr_bpf_bids = 0, ip_slot = 0;
	int rctx;

	if (!callchain || !callchain->nr || max_size < sizeof(u64))
		return &__empty_callchain_build_id;

	entry = get_callchain_build_id_entry(&rctx, &bpf_bids);
	if (!entry)
		return &__empty_callchain_build_id;

	entry->has_ip_bid = false;
	nr = min_t(u64, callchain->nr,
		   sysctl_perf_event_max_stack +
		   sysctl_perf_event_max_contexts_per_stack);
	user_start = nr;
	if (has_user_ctx) {
		for (u32 i = 0; i < nr; i++) {
			if (callchain->ip[i] == PERF_CONTEXT_USER) {
				user_start = i + 1;
				break;
			}
		}
		if (user_start < nr) {
			nr_bpf_bids = min_t(u32, nr - user_start,
					    sysctl_perf_event_max_stack);
			nr_bpf_bids = min_t(u32, nr_bpf_bids,
					    max_size / sizeof(u64));
		}
		if (nr_bpf_bids > 0) {
			if (resolve_ip) {
				bpf_bids[0].ip = ip;
				ip_slot = 1;
			}
			for (u32 i = 0; i < nr_bpf_bids; i++) {
				bpf_bids[ip_slot + i].ip =
					callchain->ip[user_start + i];
			}
			stack_map_get_build_id_offset(bpf_bids,
						      ip_slot + nr_bpf_bids,
						      true, false);
			if (resolve_ip) {
				memset(&entry->ip_bid, 0,
				       sizeof(entry->ip_bid));
				if (bpf_bids[0].status ==
				    BPF_STACK_BUILD_ID_VALID) {
					entry->ip_bid.size =
						BUILD_ID_SIZE_MAX;
					memcpy(entry->ip_bid.build_id,
					       bpf_bids[0].build_id,
					       BUILD_ID_SIZE_MAX);
					entry->ip_bid.offset =
						bpf_bids[0].offset;
				} else {
					entry->ip_bid.offset = ip;
				}
				entry->has_ip_bid = true;
			}
		}
	}

	perf_callchain_encode_build_ids(entry, callchain->ip, nr, user_start,
					bpf_bids + ip_slot, nr_bpf_bids,
					max_size);
	put_callchain_entry(rctx);

	return entry;
}

static void fixup_uretprobe_trampoline_entries(struct perf_callchain_entry *entry,
					       int start_entry_idx)
{
#ifdef CONFIG_UPROBES
	struct uprobe_task *utask = current->utask;
	struct return_instance *ri;
	__u64 *cur_ip, *last_ip, tramp_addr;

	if (likely(!utask || !utask->return_instances))
		return;

	cur_ip = &entry->ip[start_entry_idx];
	last_ip = &entry->ip[entry->nr - 1];
	ri = utask->return_instances;
	tramp_addr = uprobe_get_trampoline_vaddr();

	/*
	 * If there are pending uretprobes for the current thread, they are
	 * recorded in a list inside utask->return_instances; each such
	 * pending uretprobe replaces traced user function's return address on
	 * the stack, so when stack trace is captured, instead of seeing
	 * actual function's return address, we'll have one or many uretprobe
	 * trampoline addresses in the stack trace, which are not helpful and
	 * misleading to users.
	 * So here we go over the pending list of uretprobes, and each
	 * encountered trampoline address is replaced with actual return
	 * address.
	 */
	while (ri && cur_ip <= last_ip) {
		if (*cur_ip == tramp_addr) {
			*cur_ip = ri->orig_ret_vaddr;
			ri = ri->next;
		}
		cur_ip++;
	}
#endif
}

struct perf_callchain_entry *
get_perf_callchain(struct pt_regs *regs, bool kernel, bool user,
		   u32 max_stack, bool crosstask, bool add_mark, u64 defer_cookie)
{
	struct perf_callchain_entry *entry;
	struct perf_callchain_entry_ctx ctx;
	int rctx, start_entry_idx;

	/* crosstask is not supported for user stacks */
	if (crosstask && user && !kernel)
		return NULL;

	entry = get_callchain_entry(&rctx);
	if (!entry)
		return NULL;

	ctx.entry		= entry;
	ctx.max_stack		= max_stack;
	ctx.nr			= entry->nr = 0;
	ctx.contexts		= 0;
	ctx.contexts_maxed	= false;

	if (kernel && !user_mode(regs)) {
		if (add_mark)
			perf_callchain_store_context(&ctx, PERF_CONTEXT_KERNEL);
		perf_callchain_kernel(&ctx, regs);
	}

	if (user && !crosstask) {
		if (!user_mode(regs)) {
			if (!is_user_task(current))
				goto exit_put;
			regs = task_pt_regs(current);
		}

		if (defer_cookie) {
			/*
			 * Foretell the coming of PERF_RECORD_CALLCHAIN_DEFERRED
			 * which can be stitched to this one, and add
			 * the cookie after it (it will be cut off when the
			 * user stack is copied to the callchain).
			 */
			perf_callchain_store_context(&ctx, PERF_CONTEXT_USER_DEFERRED);
			perf_callchain_store_context(&ctx, defer_cookie);
			goto exit_put;
		}

		if (add_mark)
			perf_callchain_store_context(&ctx, PERF_CONTEXT_USER);

		start_entry_idx = entry->nr;
		perf_callchain_user(&ctx, regs);
		fixup_uretprobe_trampoline_entries(entry, start_entry_idx);
	}

exit_put:
	put_callchain_entry(rctx);

	return entry;
}

static int perf_event_max_stack_handler(const struct ctl_table *table, int write,
					void *buffer, size_t *lenp, loff_t *ppos)
{
	int *value = table->data;
	int new_value = *value, ret;
	struct ctl_table new_table = *table;

	new_table.data = &new_value;
	ret = proc_dointvec_minmax(&new_table, write, buffer, lenp, ppos);
	if (ret || !write)
		return ret;

	mutex_lock(&callchain_mutex);
	if (atomic_read(&nr_callchain_events) ||
	    atomic_read(&nr_callchain_build_id_events))
		ret = -EBUSY;
	else
		*value = new_value;

	mutex_unlock(&callchain_mutex);

	return ret;
}

static const struct ctl_table callchain_sysctl_table[] = {
	{
		.procname	= "perf_event_max_stack",
		.data		= &sysctl_perf_event_max_stack,
		.maxlen		= sizeof(sysctl_perf_event_max_stack),
		.mode		= 0644,
		.proc_handler	= perf_event_max_stack_handler,
		.extra1		= SYSCTL_ZERO,
		.extra2		= (void *)&six_hundred_forty_kb,
	},
	{
		.procname	= "perf_event_max_contexts_per_stack",
		.data		= &sysctl_perf_event_max_contexts_per_stack,
		.maxlen		= sizeof(sysctl_perf_event_max_contexts_per_stack),
		.mode		= 0644,
		.proc_handler	= perf_event_max_stack_handler,
		.extra1		= SYSCTL_ZERO,
		.extra2		= SYSCTL_ONE_THOUSAND,
	},
};

static int __init init_callchain_sysctls(void)
{
	register_sysctl_init("kernel", callchain_sysctl_table);
	return 0;
}
core_initcall(init_callchain_sysctls);

