/* SPDX-License-Identifier: GPL-2.0 */
#include "sample.h"

#include <stdlib.h>
#include <string.h>

#include <elf.h>
#include <linux/bits.h>
#include <linux/zalloc.h>
#include <perf/event.h>

#include "../../arch/x86/include/asm/insn.h"
#include "debug.h"
#include "evsel.h"
#include "thread.h"

#ifndef EM_CSKY
#define EM_CSKY		252
#endif
#ifndef EM_LOONGARCH
#define EM_LOONGARCH	258
#endif

void perf_sample__init(struct perf_sample *sample, bool all)
{
	if (all) {
		memset(sample, 0, sizeof(*sample));
	} else {
		sample->ip = 0;
		sample->evsel = NULL;
		sample->user_regs = NULL;
		sample->intr_regs = NULL;
		sample->merged_callchain = false;
		sample->callchain = NULL;
		sample->ret_addr = 0;
		sample->allocated_callchain_bids = false;
		sample->merged_callchain_bids = false;
		memset(&sample->callchain_bid, 0, sizeof(sample->callchain_bid));
	}
}

void perf_sample__exit(struct perf_sample *sample)
{
	evsel__put(sample->evsel);
	sample->evsel = NULL;
	zfree(&sample->user_regs);
	zfree(&sample->intr_regs);
	if (sample->merged_callchain) {
		zfree(&sample->callchain);
		sample->merged_callchain = false;
	}
	if (sample->allocated_callchain_bids) {
		zfree(&sample->callchain_bid.build_ids);
		memset(&sample->callchain_bid, 0, sizeof(sample->callchain_bid));
		sample->allocated_callchain_bids = false;
		sample->merged_callchain_bids = false;
	}
}

void perf_sample__callchain_bid_entry(const struct perf_sample *sample,
				      u32 idx, struct perf_build_id *bid_out,
				      u64 *offset_out)
{
	bool is_user_ctx = true;
	u64 raw_offset;
	u8 bid_idx;
	u32 pos = 0;
	u8 sz;

	if (bid_out)
		memset(bid_out, 0, sizeof(*bid_out));
	if (idx >= sample->callchain_bid.nr_offsets ||
	    !sample->callchain_bid.offsets) {
		*offset_out = 0;
		return;
	}

	raw_offset = sample->callchain_bid.offsets[idx];
	if (raw_offset >= PERF_CONTEXT_MAX) {
		*offset_out = raw_offset;
		return;
	}

	for (u32 k = 0; k < idx; k++) {
		u64 v = sample->callchain_bid.offsets[k];

		if (v < PERF_CONTEXT_MAX)
			continue;
		if (v == PERF_CONTEXT_USER_DEFERRED) {
			is_user_ctx = true;
			if (!sample->merged_callchain_bids) {
				if (k + 1 == idx) {
					*offset_out = raw_offset;
					return;
				}
				k++;
			}
		} else if (v == PERF_CONTEXT_USER ||
			   v == PERF_CONTEXT_GUEST_USER) {
			is_user_ctx = true;
		} else {
			is_user_ctx = false;
		}
	}

	if (!is_user_ctx) {
		*offset_out = raw_offset;
		return;
	}

	bid_idx = raw_offset >> 56;
	if (bid_idx == 0 || bid_idx == 0xff ||
	    bid_idx > sample->callchain_bid.nr_build_ids ||
	    !sample->callchain_bid.build_ids) {
		*offset_out = raw_offset;
		return;
	}

	if (bid_out) {
		for (u32 b = 0; b < (u32)(bid_idx - 1); b++)
			pos += 1 + sample->callchain_bid.build_ids[pos];

		sz = sample->callchain_bid.build_ids[pos];
		if (sz > sizeof(bid_out->data))
			sz = sizeof(bid_out->data);
		bid_out->size = sz;
		memcpy(bid_out->data, &sample->callchain_bid.build_ids[pos + 1], sz);
	}
	*offset_out = raw_offset & GENMASK_ULL(55, 0);
}

struct regs_dump *perf_sample__user_regs(struct perf_sample *sample)
{
	if (!sample->user_regs) {
		sample->user_regs = zalloc(sizeof(*sample->user_regs));
		if (!sample->user_regs)
			pr_err("Failure to allocate sample user_regs");
	}
	return sample->user_regs;
}


struct regs_dump *perf_sample__intr_regs(struct perf_sample *sample)
{
	if (!sample->intr_regs) {
		sample->intr_regs = zalloc(sizeof(*sample->intr_regs));
		if (!sample->intr_regs)
			pr_err("Failure to allocate sample intr_regs");
	}
	return sample->intr_regs;
}

static int elf_machine_max_instruction_length(uint16_t e_machine)
{
	switch (e_machine) {
	/* Fixed 4-byte (32-bit) architectures */
	case EM_AARCH64:
	case EM_PPC:
	case EM_PPC64:
	case EM_MIPS:
	case EM_SPARC:
	case EM_SPARCV9:
	case EM_ALPHA:
	case EM_LOONGARCH:
	case EM_PARISC:
	case EM_SH:
		return 4;

	/* Variable length or mixed-mode architectures */
	case EM_ARM:    /* Variable due to Thumb/Thumb-2 */
	case EM_RISCV:  /* Variable due to Compressed (C) extension */
	case EM_CSKY:   /* Variable (16 or 32 bit) */
	case EM_ARC:    /* Variable (ARCompact) */
		return 4;
	case EM_S390:   /* Variable (2, 4, or 6 bytes) */
		return 6;
	case EM_68K:
		return 10;
	case EM_386:
	case EM_X86_64:
		return 15;
	case EM_XTENSA: /* Variable (FLIX) */
		return 16;
	default:
		return MAX_INSN;
	}
}

void perf_sample__fetch_insn(struct perf_sample *sample,
			     struct thread *thread,
			     struct machine *machine)
{
	int ret, len;
	bool is64bit = false;
	uint16_t e_machine;

	if (!sample->ip || sample->insn_len != 0)
		return;

	e_machine = thread__e_machine(thread, machine, /*e_flags=*/NULL);
	len = elf_machine_max_instruction_length(e_machine);
	len = thread__memcpy(thread, machine, sample->insn,
			     sample->ip, len,
			     &is64bit);
	if (len <= 0)
		return;

	sample->insn_len = len;

	if (e_machine == EM_386 || e_machine == EM_X86_64) {
		/* Refine the x86 instruction length with the decoder. */
		struct insn insn;

		ret = insn_decode(&insn, sample->insn, len,
				  is64bit ? INSN_MODE_64 : INSN_MODE_32);
		if (ret >= 0 && insn.length <= len)
			sample->insn_len = insn.length;
	}
}
