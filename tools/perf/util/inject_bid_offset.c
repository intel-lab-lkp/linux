// SPDX-License-Identifier: GPL-2.0
#include "inject_bid_offset.h"

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <linux/compiler.h>
#include <linux/kernel.h>
#include <linux/overflow.h>
#include <linux/string.h>
#include <linux/zalloc.h>

#include "addr_location.h"
#include "debug.h"
#include "dso.h"
#include "event.h"
#include "evlist.h"
#include "evsel.h"
#include "hashmap.h"
#include "header.h"
#include "machine.h"
#include "map.h"
#include "namespaces.h"
#include "sample.h"
#include "session.h"
#include "symbol.h"
#include "synthetic-events.h"
#include "thread.h"
#include "tool.h"
#include "vdso.h"

static size_t dso_ptr_hash(long key, void *ctx __maybe_unused)
{
	return (size_t)key;
}

static bool dso_ptr_equal(long key1, long key2, void *ctx __maybe_unused)
{
	return key1 == key2;
}

struct inject_bid_offset_tool {
	struct delegate_tool tool;
	struct hashmap synthesized_dsos;
	char event_copy[PERF_SAMPLE_MAX_SIZE] __aligned(8);
};

int perf_event__rewrite_attr_for_build_id_offset(struct perf_event_attr *attr)
{
	if (attr->sample_type & (PERF_SAMPLE_BUILD_ID_OFFSET |
				 PERF_SAMPLE_CALLCHAIN_BUILD_ID_OFFSET)) {
		/*
		 * Expect to add build ID information from virtual address, if
		 * it is already present then things would be confused so fail.
		 */
		return -1;
	}
	if (attr->sample_type & PERF_SAMPLE_IP) {
		attr->sample_type &= ~PERF_SAMPLE_IP;
		attr->sample_type |= PERF_SAMPLE_BUILD_ID_OFFSET;
	}
	if (attr->sample_type & PERF_SAMPLE_CALLCHAIN) {
		attr->sample_type &= ~PERF_SAMPLE_CALLCHAIN;
		attr->sample_type |= PERF_SAMPLE_CALLCHAIN_BUILD_ID_OFFSET;
	}
	return 0;
}

int perf_event__rewrite_attr_for_sample_ip(struct perf_event_attr *attr)
{
	if (attr->sample_type & (PERF_SAMPLE_IP | PERF_SAMPLE_CALLCHAIN)) {
		/*
		 * Expect to remove build ID information for virtual address, if
		 * it is already present then things would be confused so fail.
		 */
		return -1;
	}
	if (attr->sample_type & PERF_SAMPLE_BUILD_ID_OFFSET) {
		attr->sample_type &= ~PERF_SAMPLE_BUILD_ID_OFFSET;
		attr->sample_type |= PERF_SAMPLE_IP;
	}
	if (attr->sample_type & PERF_SAMPLE_CALLCHAIN_BUILD_ID_OFFSET) {
		attr->sample_type &= ~PERF_SAMPLE_CALLCHAIN_BUILD_ID_OFFSET;
		attr->sample_type |= PERF_SAMPLE_CALLCHAIN;
	}
	return 0;
}

static int dso__read_build_id(struct dso *dso)
{
	struct nscookie nsc;
	struct build_id bid = { .size = 0, };

	if (dso__has_build_id(dso))
		return 0;

	mutex_lock(dso__lock(dso));
	nsinfo__mountns_enter(dso__nsinfo(dso), &nsc);
	if (filename__read_build_id(dso__long_name(dso), &bid) > 0)
		dso__set_build_id(dso, &bid);
	else if (dso__nsinfo(dso)) {
		char *new_name = dso__filename_with_chroot(dso, dso__long_name(dso));

		if (new_name && filename__read_build_id(new_name, &bid) > 0)
			dso__set_build_id(dso, &bid);
		free(new_name);
	}
	nsinfo__mountns_exit(&nsc);
	mutex_unlock(dso__lock(dso));

	return dso__has_build_id(dso) ? 0 : -1;
}

static void perf_event__inject_sample_buildid_array(struct thread *thread,
						    u64 ip, u8 cpumode,
						    __u64 *array)
{
	struct perf_build_id bid = { .size = 0 };
	u64 offset = ip;
	struct addr_location al;
	struct dso *dso;
	const struct build_id *dso_bid;

	struct perf_sample ps = { .ip = ip, .cpumode = cpumode };

	addr_location__init(&al);

	if (!thread ||
	    (cpumode != PERF_RECORD_MISC_USER &&
	     cpumode != PERF_RECORD_MISC_GUEST_USER))
		goto write_bid;

	if (!thread__find_map(thread, &ps, &al))
		goto write_bid;

	dso = al.map ? dso__get(map__dso(al.map)) : NULL;
	if (!dso)
		goto write_bid;
	if (!dso__has_build_id(dso))
		dso__read_build_id(dso);
	dso_bid = dso__bid(dso);
	if (!dso_bid || dso_bid->size == 0 ||
	    map__mapping_type(al.map) != MAPPING_TYPE__DSO) {
		dso__put(dso);
		goto write_bid;
	}

	bid.size = dso_bid->size;
	if (bid.size > sizeof(bid.data))
		bid.size = sizeof(bid.data);
	memcpy(bid.data, &dso_bid->data, bid.size);
	offset = map__dso_map_ip(al.map, offset);
	dso__put(dso);

write_bid:
	compiletime_assert(sizeof(struct perf_build_id) == 3 * sizeof(u64),
			   "Unexpected perf_build_id size");
	memcpy(&array[0], &bid, 3 * sizeof(u64));
	array[3] = offset;
	addr_location__exit(&al);
}

static size_t perf_event__inject_callchain_buildid_array(struct thread *thread,
							 const struct ip_callchain *callchain,
							 __u64 *out_array,
							 size_t max_words,
							 int *errp)
{
	u32 nr_offsets = callchain->nr;
	u32 nr_build_ids = 0;
	u32 build_ids_bytes = 0, aligned_bids_len;
	size_t total_words;
	u8 cpumode = PERF_RECORD_MISC_USER;
	u8 build_ids[254 * 21];
	u32 bid_offsets[254];
	u64 *offsets;
	union {
		u64 val64;
		u32 val32[2];
	} u;

	offsets = calloc(nr_offsets, sizeof(u64));
	if (!offsets && nr_offsets > 0) {
		*errp = -ENOMEM;
		return 0;
	}

	for (u32 x = 0; x < nr_offsets; x++) {
		u64 ip = callchain->ips[x];
		__u64 entry_words[4];
		struct perf_build_id *bid = (struct perf_build_id *)&entry_words[0];
		u64 offset;
		u8 bid_idx = 0;

		if (ip >= PERF_CONTEXT_MAX) {
			switch (ip) {
			case PERF_CONTEXT_HV:
				cpumode = PERF_RECORD_MISC_HYPERVISOR;
				break;
			case PERF_CONTEXT_KERNEL:
				cpumode = PERF_RECORD_MISC_KERNEL;
				break;
			case PERF_CONTEXT_USER:
				cpumode = PERF_RECORD_MISC_USER;
				break;
			case PERF_CONTEXT_GUEST:
			case PERF_CONTEXT_GUEST_KERNEL:
				cpumode = PERF_RECORD_MISC_GUEST_KERNEL;
				break;
			case PERF_CONTEXT_GUEST_USER:
				cpumode = PERF_RECORD_MISC_GUEST_USER;
				break;
			case PERF_CONTEXT_USER_DEFERRED:
				cpumode = PERF_RECORD_MISC_USER;
				offsets[x] = ip;
				if (x + 1 < nr_offsets) {
					x++;
					offsets[x] = callchain->ips[x];
				}
				continue;
			default:
				break;
			}
			offsets[x] = ip;
			continue;
		}

		perf_event__inject_sample_buildid_array(thread, ip, cpumode, entry_words);
		offset = entry_words[3];
		if (bid->size > 0 && bid->size <= 20 && (offset >> 56) == 0) {
			for (u32 j = 0; j < nr_build_ids; j++) {
				u32 pos = bid_offsets[j];

				if (build_ids[pos] == bid->size &&
				    !memcmp(&build_ids[pos + 1], bid->data, bid->size)) {
					bid_idx = j + 1;
					break;
				}
			}
			if (!bid_idx && nr_build_ids < 254) {
				bid_offsets[nr_build_ids] = build_ids_bytes;
				build_ids[build_ids_bytes++] = bid->size;
				memcpy(&build_ids[build_ids_bytes], bid->data, bid->size);
				build_ids_bytes += bid->size;
				nr_build_ids++;
				bid_idx = nr_build_ids;
			}
		}
		if (bid_idx)
			offsets[x] = (offset & ((1ULL << 56) - 1)) | ((u64)bid_idx << 56);
		else if (cpumode == PERF_RECORD_MISC_USER ||
			 cpumode == PERF_RECORD_MISC_GUEST_USER)
			offsets[x] = ip & ((1ULL << 56) - 1);
		else
			offsets[x] = ip;
	}

	aligned_bids_len = ALIGN(build_ids_bytes, sizeof(u64));
	total_words = 1 + aligned_bids_len / sizeof(u64) + nr_offsets;
	if (total_words > max_words) {
		free(offsets);
		*errp = -E2BIG;
		return 0;
	}
	u.val32[0] = nr_build_ids;
	u.val32[1] = nr_offsets;
	out_array[0] = u.val64;
	if (aligned_bids_len > 0) {
		memset(&out_array[1], 0, aligned_bids_len);
		memcpy(&out_array[1], build_ids, build_ids_bytes);
	}
	if (nr_offsets > 0) {
		memcpy(&out_array[1 + aligned_bids_len / sizeof(u64)],
		       offsets, nr_offsets * sizeof(u64));
	}
	free(offsets);
	return total_words;
}

static int inject_bid_offset_tool__process_build_id(const struct perf_tool *tool,
						    union perf_event *event,
						    struct perf_sample *sample __maybe_unused,
						    struct machine *machine __maybe_unused)
{
	return tool->build_id(tool, NULL, event);
}

static bool dso__is_in_kernel_space(struct dso *dso)
{
	if (dso__is_vdso(dso))
		return false;

	return dso__is_kcore(dso) ||
	       dso__kernel(dso) ||
	       is_kernel_module(dso__long_name(dso), PERF_RECORD_MISC_CPUMODE_UNKNOWN);
}

static void mark_dso_hit(struct inject_bid_offset_tool *ibo,
			 struct perf_sample *sample, struct machine *machine,
			 struct thread *thread, u64 ip, u8 cpumode)
{
	struct perf_sample ps = { .ip = ip, .cpumode = cpumode };
	const struct perf_tool *tool = ibo->tool.delegate;
	const struct build_id *bid;
	struct addr_location al;
	struct dso *dso;

	addr_location__init(&al);
	if (!thread__find_map(thread, &ps, &al))
		goto out;

	dso = al.map ? dso__get(map__dso(al.map)) : NULL;
	if (!dso)
		goto out;

	if (!hashmap__find(&ibo->synthesized_dsos, RC_CHK_ACCESS(dso), NULL)) {
		struct dso *saved_dso = dso__get(dso);

		if (hashmap__add(&ibo->synthesized_dsos, RC_CHK_ACCESS(dso),
				 saved_dso))
			dso__put(saved_dso);
		dso__set_hit(dso);
		if (!dso__has_build_id(dso))
			dso__read_build_id(dso);
		bid = dso__bid(dso);
		if (bid && bid->size > 0) {
			bool in_kernel = dso__is_in_kernel_space(dso);
			const char *name;
			__u16 misc;

			if (dso__is_vdso(dso))
				name = dso__short_name(dso);
			else if (dso__is_kcore(dso))
				name = machine->mmap_name;
			else
				name = dso__long_name(dso);

			if (machine__is_host(machine)) {
				misc = in_kernel ? PERF_RECORD_MISC_KERNEL
						 : PERF_RECORD_MISC_USER;
			} else {
				misc = in_kernel ? PERF_RECORD_MISC_GUEST_KERNEL
						 : PERF_RECORD_MISC_GUEST_USER;
			}
			perf_event__synthesize_build_id(tool, sample, machine,
				inject_bid_offset_tool__process_build_id,
				misc, bid, name);
		}
	}
	dso__put(dso);
out:
	addr_location__exit(&al);
}

static bool read_u64(const u8 **inp, const u8 *in_end, u64 *val)
{
	if ((size_t)(in_end - *inp) < sizeof(u64))
		return false;
	memcpy(val, *inp, sizeof(u64));
	*inp += sizeof(u64);
	return true;
}

static bool copy_bytes(const u8 **inp, const u8 *in_end,
		       u8 **outp, const u8 *out_end, size_t len)
{
	if ((size_t)(in_end - *inp) < len || (size_t)(out_end - *outp) < len)
		return false;
	if (len)
		memcpy(*outp, *inp, len);
	*inp += len;
	*outp += len;
	return true;
}

static bool copy_sample_regs(const u8 **inp, const u8 *in_end,
			     u8 **outp, const u8 *out_end, u64 reg_mask)
{
	u64 abi;

	if ((size_t)(in_end - *inp) < sizeof(u64))
		return false;
	memcpy(&abi, *inp, sizeof(u64));
	if (!copy_bytes(inp, in_end, outp, out_end, sizeof(u64)))
		return false;
	if (abi == PERF_SAMPLE_REGS_ABI_NONE)
		return true;

	if (!copy_bytes(inp, in_end, outp, out_end,
			hweight64(reg_mask) * sizeof(u64)))
		return false;

	if (abi & PERF_SAMPLE_REGS_ABI_SIMD) {
		u64 hdr[4], vec_qwords, pred_qwords, simd_qwords;

		if ((size_t)(in_end - *inp) < sizeof(hdr))
			return false;
		memcpy(hdr, *inp, sizeof(hdr));
		if (!copy_bytes(inp, in_end, outp, out_end, sizeof(hdr)))
			return false;
		if (check_mul_overflow(hdr[0], hdr[1], &vec_qwords) ||
		    check_mul_overflow(hdr[2], hdr[3], &pred_qwords) ||
		    check_add_overflow(vec_qwords, pred_qwords, &simd_qwords) ||
		    simd_qwords > (size_t)(in_end - *inp) / sizeof(u64) ||
		    !copy_bytes(inp, in_end, outp, out_end,
				(size_t)simd_qwords * sizeof(u64)))
			return false;
	}
	return true;
}

static int inject_bid_offset_tool__sample(const struct perf_tool *tool,
					  union perf_event *event,
					  struct perf_sample *sample,
					  struct machine *machine)
{
	struct delegate_tool *dt =
		container_of(tool, struct delegate_tool, tool);
	struct inject_bid_offset_tool *ibo =
		container_of(dt, struct inject_bid_offset_tool, tool);
	const struct ip_callchain *raw_callchain = NULL;
	struct evsel *evsel = sample->evsel;
	__u64 sample_type = evsel->core.attr.sample_type;
	const u8 *in, *in_end, *out_end;
	struct perf_sample new_sample;
	union perf_event *ev;
	struct thread *thread;
	u64 raw_ip = 0;
	u8 *out;
	int orig_sample_size, ret = -EFAULT;

	if ((sample_type & (PERF_SAMPLE_IP | PERF_SAMPLE_CALLCHAIN)) == 0)
		return ibo->tool.delegate->sample(ibo->tool.delegate, event,
						  sample, machine);

	if (event->header.size < sizeof(event->header))
		return -EFAULT;

	if (symbol_conf.guest_code && !machine__is_host(machine))
		thread = machine__findnew_guest_code(machine, sample->pid);
	else
		thread = machine__findnew_thread(machine, sample->pid,
						 sample->tid);

	ev = (union perf_event *)ibo->event_copy;
	ev->sample.header = event->header;

	in = (const u8 *)event->sample.array;
	in_end = (const u8 *)event + event->header.size;
	out = (u8 *)ev->sample.array;
	out_end = (const u8 *)ev + PERF_SAMPLE_MAX_SIZE - sizeof(u64);

	if (sample_type & PERF_SAMPLE_IDENTIFIER) {
		if (!copy_bytes(&in, in_end, &out, out_end, sizeof(u64)))
			goto out_put;
	}
	if (sample_type & PERF_SAMPLE_IP) {
		if (!read_u64(&in, in_end, &raw_ip))
			goto out_put;
		if (thread)
			mark_dso_hit(ibo, sample, machine, thread, raw_ip,
				     sample->cpumode);
	}
	if (sample_type & PERF_SAMPLE_TID) {
		if (!copy_bytes(&in, in_end, &out, out_end, sizeof(u64)))
			goto out_put;
	}
	if (sample_type & PERF_SAMPLE_TIME) {
		if (!copy_bytes(&in, in_end, &out, out_end, sizeof(u64)))
			goto out_put;
	}
	if (sample_type & PERF_SAMPLE_ADDR) {
		if (!copy_bytes(&in, in_end, &out, out_end, sizeof(u64)))
			goto out_put;
	}
	if (sample_type & PERF_SAMPLE_ID) {
		if (!copy_bytes(&in, in_end, &out, out_end, sizeof(u64)))
			goto out_put;
	}
	if (sample_type & PERF_SAMPLE_STREAM_ID) {
		if (!copy_bytes(&in, in_end, &out, out_end, sizeof(u64)))
			goto out_put;
	}
	if (sample_type & PERF_SAMPLE_CPU) {
		if (!copy_bytes(&in, in_end, &out, out_end, sizeof(u64)))
			goto out_put;
	}
	if (sample_type & PERF_SAMPLE_PERIOD) {
		if (!copy_bytes(&in, in_end, &out, out_end, sizeof(u64)))
			goto out_put;
	}
	if (sample_type & PERF_SAMPLE_READ) {
		u64 read_format = evsel->core.attr.read_format;
		u64 first_word;

		if ((size_t)(in_end - in) < sizeof(u64))
			goto out_put;
		memcpy(&first_word, in, sizeof(u64));
		if (!copy_bytes(&in, in_end, &out, out_end, sizeof(u64)))
			goto out_put;
		if (read_format & PERF_FORMAT_TOTAL_TIME_ENABLED) {
			if (!copy_bytes(&in, in_end, &out, out_end, sizeof(u64)))
				goto out_put;
		}
		if (read_format & PERF_FORMAT_TOTAL_TIME_RUNNING) {
			if (!copy_bytes(&in, in_end, &out, out_end, sizeof(u64)))
				goto out_put;
		}
		/* PERF_FORMAT_ID is forced for PERF_SAMPLE_READ */
		if (read_format & PERF_FORMAT_GROUP) {
			size_t val_sz = sample_read_value_size(read_format);

			if (first_word > (size_t)(in_end - in) / val_sz ||
			    !copy_bytes(&in, in_end, &out, out_end,
					(size_t)first_word * val_sz))
				goto out_put;
		} else {
			if (!copy_bytes(&in, in_end, &out, out_end, sizeof(u64)))
				goto out_put;
			if (read_format & PERF_FORMAT_LOST) {
				if (!copy_bytes(&in, in_end, &out, out_end,
						sizeof(u64)))
					goto out_put;
			}
		}
	}
	if (sample_type & PERF_SAMPLE_CALLCHAIN) {
		u64 callchain_nr;

		if (!IS_ALIGNED((uintptr_t)in, sizeof(u64)) ||
		    (size_t)(in_end - in) < sizeof(u64))
			goto out_put;
		raw_callchain = (const struct ip_callchain *)in;
		callchain_nr = raw_callchain->nr;
		in += sizeof(u64);
		if (callchain_nr > (size_t)(in_end - in) / sizeof(u64))
			goto out_put;
		if (thread) {
			u8 cpumode = PERF_RECORD_MISC_USER;

			for (u64 x = 0; x < callchain_nr; x++) {
				u64 ip = raw_callchain->ips[x];

				if (ip >= PERF_CONTEXT_MAX) {
					switch (ip) {
					case PERF_CONTEXT_HV:
						cpumode = PERF_RECORD_MISC_HYPERVISOR;
						break;
					case PERF_CONTEXT_KERNEL:
						cpumode = PERF_RECORD_MISC_KERNEL;
						break;
					case PERF_CONTEXT_USER:
						cpumode = PERF_RECORD_MISC_USER;
						break;
					case PERF_CONTEXT_GUEST:
					case PERF_CONTEXT_GUEST_KERNEL:
						cpumode = PERF_RECORD_MISC_GUEST_KERNEL;
						break;
					case PERF_CONTEXT_GUEST_USER:
						cpumode = PERF_RECORD_MISC_GUEST_USER;
						break;
					case PERF_CONTEXT_USER_DEFERRED:
						cpumode = PERF_RECORD_MISC_USER;
						x++;
						break;
					default:
						break;
					}
					continue;
				}
				mark_dso_hit(ibo, sample, machine, thread, ip,
					     cpumode);
			}
		}
		in += (size_t)callchain_nr * sizeof(u64);
	}
	if (sample_type & PERF_SAMPLE_RAW) {
		u32 raw_size;

		if ((size_t)(in_end - in) < sizeof(u32))
			goto out_put;
		memcpy(&raw_size, in, sizeof(u32));
		if (!copy_bytes(&in, in_end, &out, out_end, sizeof(u32)) ||
		    raw_size > (size_t)(in_end - in) ||
		    !copy_bytes(&in, in_end, &out, out_end, raw_size))
			goto out_put;
	}
	if (sample_type & PERF_SAMPLE_BRANCH_STACK) {
		u64 nr;

		if ((size_t)(in_end - in) < sizeof(u64))
			goto out_put;
		memcpy(&nr, in, sizeof(u64));
		if (!copy_bytes(&in, in_end, &out, out_end, sizeof(u64)))
			goto out_put;
		if (evsel__has_branch_hw_idx(evsel)) {
			if (!copy_bytes(&in, in_end, &out, out_end, sizeof(u64)))
				goto out_put;
		}
		if (nr > (size_t)(in_end - in) / sizeof(struct branch_entry) ||
		    !copy_bytes(&in, in_end, &out, out_end,
				(size_t)nr * sizeof(struct branch_entry)))
			goto out_put;
		if (sample->branch_stack_cntr) {
			if (nr > (size_t)(in_end - in) / sizeof(u64) ||
			    !copy_bytes(&in, in_end, &out, out_end,
					(size_t)nr * sizeof(u64)))
				goto out_put;
		}
	}
	if (sample_type & PERF_SAMPLE_REGS_USER) {
		if (!copy_sample_regs(&in, in_end, &out, out_end,
				      evsel->core.attr.sample_regs_user))
			goto out_put;
	}
	if (sample_type & PERF_SAMPLE_STACK_USER) {
		u64 sz;

		if ((size_t)(in_end - in) < sizeof(u64))
			goto out_put;
		memcpy(&sz, in, sizeof(u64));
		if (!copy_bytes(&in, in_end, &out, out_end, sizeof(u64)))
			goto out_put;
		if (sz > 0) {
			if (sz > (size_t)(in_end - in) ||
			    !copy_bytes(&in, in_end, &out, out_end, (size_t)sz) ||
			    !copy_bytes(&in, in_end, &out, out_end, sizeof(u64)))
				goto out_put;
		}
	}
	if (sample_type & PERF_SAMPLE_WEIGHT_TYPE) {
		if (!copy_bytes(&in, in_end, &out, out_end, sizeof(u64)))
			goto out_put;
	}
	if (sample_type & PERF_SAMPLE_DATA_SRC) {
		if (!copy_bytes(&in, in_end, &out, out_end, sizeof(u64)))
			goto out_put;
	}
	if (sample_type & PERF_SAMPLE_TRANSACTION) {
		if (!copy_bytes(&in, in_end, &out, out_end, sizeof(u64)))
			goto out_put;
	}
	if (sample_type & PERF_SAMPLE_REGS_INTR) {
		if (!copy_sample_regs(&in, in_end, &out, out_end,
				      evsel->core.attr.sample_regs_intr))
			goto out_put;
	}
	if (sample_type & PERF_SAMPLE_PHYS_ADDR) {
		if (!copy_bytes(&in, in_end, &out, out_end, sizeof(u64)))
			goto out_put;
	}
	if (sample_type & PERF_SAMPLE_CGROUP) {
		if (!copy_bytes(&in, in_end, &out, out_end, sizeof(u64)))
			goto out_put;
	}
	if (sample_type & PERF_SAMPLE_DATA_PAGE_SIZE) {
		if (!copy_bytes(&in, in_end, &out, out_end, sizeof(u64)))
			goto out_put;
	}
	if (sample_type & PERF_SAMPLE_CODE_PAGE_SIZE) {
		if (!copy_bytes(&in, in_end, &out, out_end, sizeof(u64)))
			goto out_put;
	}
	if (!IS_ALIGNED((uintptr_t)out, sizeof(u64)))
		goto out_put;

	if (sample_type & PERF_SAMPLE_IP) {
		if ((size_t)(out_end - out) < 4 * sizeof(u64)) {
			ret = -E2BIG;
			goto out_put;
		}
		perf_event__inject_sample_buildid_array(thread, raw_ip,
							sample->cpumode,
							(__u64 *)out);
		out += 4 * sizeof(u64);
	}
	if (sample_type & PERF_SAMPLE_CALLCHAIN) {
		size_t cc_words = perf_event__inject_callchain_buildid_array(
			thread, raw_callchain, (__u64 *)out,
			(size_t)(out_end - out) / sizeof(u64), &ret);

		if (!cc_words)
			goto out_put;
		out += cc_words * sizeof(u64);
	}

	if (sample_type & PERF_SAMPLE_AUX) {
		u64 sz;

		if ((size_t)(in_end - in) < sizeof(u64))
			goto out_put;
		memcpy(&sz, in, sizeof(u64));
		if (!copy_bytes(&in, in_end, &out, out_end, sizeof(u64)) ||
		    sz > (size_t)(in_end - in) ||
		    !copy_bytes(&in, in_end, &out, out_end, (size_t)sz))
			goto out_put;
	}

	ev->sample.header.size = (u16)(out - (u8 *)ev);

	orig_sample_size = evsel->sample_size;
	if (perf_event__rewrite_attr_for_build_id_offset(&evsel->core.attr)) {
		ret = -EFAULT;
		goto out_put;
	}
	evsel->sample_size = __evsel__sample_size(evsel->core.attr.sample_type);
	perf_sample__init(&new_sample, /*all=*/true);
	ret = __evsel__parse_sample(evsel, ev, &new_sample, /*needs_swap=*/false);
	if (!ret) {
		new_sample.evsel = evsel;
		ret = ibo->tool.delegate->sample(ibo->tool.delegate, ev,
						 &new_sample, machine);
	}
	perf_sample__exit(&new_sample);
	evsel->core.attr.sample_type = sample_type;
	evsel->sample_size = orig_sample_size;
out_put:
	thread__put(thread);
	return ret;
}

static int
inject_bid_offset_tool__callchain_deferred(const struct perf_tool *tool,
					   union perf_event *event,
					   struct perf_sample *sample,
					   struct machine *machine)
{
	struct delegate_tool *dt =
		container_of(tool, struct delegate_tool, tool);
	struct inject_bid_offset_tool *ibo =
		container_of(dt, struct inject_bid_offset_tool, tool);
	size_t hdr_size = offsetof(struct perf_record_callchain_deferred,
				   nr_build_ids);
	size_t max_size = PERF_SAMPLE_MAX_SIZE - sizeof(u64);
	size_t orig_payload_size, id_size, new_size, max_words;
	union perf_event *ev;
	struct thread *thread;
	u64 nr;
	int ret = 0;

	if ((event->header.misc & PERF_RECORD_MISC_MMAP_BUILD_ID) ||
	    !sample->callchain) {
		return dt->delegate->callchain_deferred(dt->delegate, event,
							sample, machine);
	}

	nr = sample->callchain->nr;
	orig_payload_size = sizeof(event->callchain_deferred) + nr * sizeof(u64);
	if (event->header.size < orig_payload_size)
		return -EFAULT;
	id_size = event->header.size - orig_payload_size;
	if (hdr_size + id_size > max_size)
		return -E2BIG;
	max_words = (max_size - hdr_size - id_size) / sizeof(u64);

	if (symbol_conf.guest_code && !machine__is_host(machine))
		thread = machine__findnew_guest_code(machine, sample->pid);
	else
		thread = machine__findnew_thread(machine, sample->pid,
						 sample->tid);

	for (u64 x = 0; x < nr; x++) {
		u64 ip = sample->callchain->ips[x];

		if (thread)
			mark_dso_hit(ibo, sample, machine, thread, ip,
				     PERF_RECORD_MISC_USER);
	}

	ev = (union perf_event *)ibo->event_copy;
	new_size = perf_event__inject_callchain_buildid_array(
		thread, sample->callchain,
		(__u64 *)&ev->callchain_deferred.nr_build_ids,
		max_words, &ret);
	if (!new_size) {
		thread__put(thread);
		return ret;
	}
	new_size = hdr_size + new_size * sizeof(__u64);
	if (id_size) {
		memcpy((void *)ev + new_size,
		       &event->callchain_deferred.ips[nr], id_size);
		new_size += id_size;
	}
	ev->callchain_deferred.header = event->header;
	ev->callchain_deferred.header.misc |= PERF_RECORD_MISC_MMAP_BUILD_ID;
	ev->callchain_deferred.header.size = new_size;
	ev->callchain_deferred.cookie = event->callchain_deferred.cookie;

	ret = dt->delegate->callchain_deferred(dt->delegate, ev, sample, machine);
	thread__put(thread);
	return ret;
}

static int
inject_bid_offset_tool__build_id(const struct perf_tool *tool,
				 struct perf_session *session,
				 union perf_event *event)
{
	struct delegate_tool *dt =
		container_of(tool, struct delegate_tool, tool);

	if (session)
		perf_event__process_build_id(tool, session, event);
	return dt->delegate->build_id(dt->delegate, session, event);
}

static int
inject_bid_offset_tool__mmap(const struct perf_tool *tool,
			     union perf_event *event,
			     struct perf_sample *sample,
			     struct machine *machine)
{
	struct delegate_tool *dt =
		container_of(tool, struct delegate_tool, tool);
	u8 cpumode = event->header.misc & PERF_RECORD_MISC_CPUMODE_MASK;

	if (cpumode == PERF_RECORD_MISC_KERNEL ||
	    cpumode == PERF_RECORD_MISC_GUEST_KERNEL)
		return dt->delegate->mmap(dt->delegate, event, sample, machine);

	perf_event__process_mmap(tool, event, sample, machine);
	return 0; // Drop user mmap events from output stream
}
static int
inject_bid_offset_tool__mmap2(const struct perf_tool *tool,
			      union perf_event *event,
			      struct perf_sample *sample,
			      struct machine *machine)
{
	struct delegate_tool *dt =
		container_of(tool, struct delegate_tool, tool);
	u8 cpumode = event->header.misc & PERF_RECORD_MISC_CPUMODE_MASK;

	if (cpumode == PERF_RECORD_MISC_KERNEL ||
	    cpumode == PERF_RECORD_MISC_GUEST_KERNEL)
		return dt->delegate->mmap2(dt->delegate, event, sample, machine);

	perf_event__process_mmap2(tool, event, sample, machine);
	return 0; // Drop user mmap2 events from output stream
}

struct perf_tool *inject_bid_offset_tool__new(struct perf_tool *delegate)
{
	struct inject_bid_offset_tool *ibo = zalloc(sizeof(*ibo));

	if (!ibo)
		return NULL;

	hashmap__init(&ibo->synthesized_dsos, dso_ptr_hash, dso_ptr_equal, NULL);
	delegate_tool__init(&ibo->tool, delegate);
	ibo->tool.tool.sample = inject_bid_offset_tool__sample;
	ibo->tool.tool.callchain_deferred = inject_bid_offset_tool__callchain_deferred;
	ibo->tool.tool.build_id = inject_bid_offset_tool__build_id;
	ibo->tool.tool.mmap = inject_bid_offset_tool__mmap;
	ibo->tool.tool.mmap2 = inject_bid_offset_tool__mmap2;

	return &ibo->tool.tool;
}

void inject_bid_offset_tool__delete(struct perf_tool *tool)
{
	struct inject_bid_offset_tool *ibo;
	struct hashmap_entry *entry;
	struct delegate_tool *dt;
	size_t bkt;

	if (!tool)
		return;
	dt = container_of(tool, struct delegate_tool, tool);
	ibo = container_of(dt, struct inject_bid_offset_tool, tool);
	hashmap__for_each_entry((&ibo->synthesized_dsos), entry, bkt) {
		struct dso *dso = (struct dso *)entry->pvalue;

		dso__put(dso);
	}
	hashmap__clear(&ibo->synthesized_dsos);
	free(ibo);
}
