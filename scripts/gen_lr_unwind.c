// SPDX-License-Identifier: GPL-2.0-only
/*
 * Generate .lr_unwind_fde and .lr_unwind_ranges sections from .eh_frame
 * for arm64 exception-boundary unwinding.
 */

#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../arch/arm64/include/asm/eh_frame.h"
#include "../arch/arm64/include/asm/lr_unwind.h"

#ifndef R_AARCH64_PREL32
#define R_AARCH64_PREL32	261
#endif

struct lr_run {
	enum lr_unwind_mode	mode;
	u32			len;
};

struct lr_unwind_ctx {
	const void	*map;
	size_t		map_size;

	const Elf64_Shdr *eh_sec;
	const Elf64_Shdr *rela_eh_sec;
	const Elf64_Shdr *fde_sec;
	unsigned int	symtab_shndx;

	const Elf64_Rela *eh_relas;
	size_t		nr_eh_relas;
	size_t		rela_cursor;

	struct lr_fde	*fdes;
	Elf64_Rela	*fde_relas;
	size_t		nr_fdes;
	size_t		cap_fdes;

	lr_range_t	*ranges;
	size_t		nr_ranges;
	size_t		cap_ranges;

	struct lr_run	*runs;
	size_t		cap_runs;
};

static int append_fde_entry(struct lr_unwind_ctx *ctx,
			    const Elf64_Rela *eh_rela,
			    s64 byte_off, u32 desc)
{
	size_t idx;

	if (ctx->nr_fdes == ctx->cap_fdes) {
		size_t cap = ctx->cap_fdes ? ctx->cap_fdes * 2 : 1024;
		struct lr_fde *fdes = realloc(ctx->fdes, cap * sizeof(*fdes));
		Elf64_Rela *relas;

		if (!fdes)
			return -1;
		ctx->fdes = fdes;

		relas = realloc(ctx->fde_relas, cap * sizeof(*relas));
		if (!relas)
			return -1;
		ctx->fde_relas = relas;
		ctx->cap_fdes = cap;
	}

	idx = ctx->nr_fdes++;
	ctx->fdes[idx].start_offset = 0;
	ctx->fdes[idx].range_desc = desc;

	ctx->fde_relas[idx].r_offset = idx * sizeof(struct lr_fde);
	ctx->fde_relas[idx].r_info = ELF64_R_INFO(ELF64_R_SYM(eh_rela->r_info),
						  R_AARCH64_PREL32);
	ctx->fde_relas[idx].r_addend = eh_rela->r_addend + byte_off;
	return 0;
}

static int append_ool_range(struct lr_unwind_ctx *ctx, lr_range_t entry)
{
	if (ctx->nr_ranges == ctx->cap_ranges) {
		size_t cap = ctx->cap_ranges ? ctx->cap_ranges * 2 : 65536;
		lr_range_t *tmp = realloc(ctx->ranges, cap * sizeof(*tmp));

		if (!tmp)
			return -1;
		ctx->ranges = tmp;
		ctx->cap_ranges = cap;
	}

	ctx->ranges[ctx->nr_ranges++] = entry;
	return 0;
}

static int push_run(struct lr_unwind_ctx *ctx, size_t *nr_runs,
		    enum lr_unwind_mode mode, u32 len)
{
	if (*nr_runs == ctx->cap_runs) {
		size_t cap = ctx->cap_runs ? ctx->cap_runs * 2 : 64;
		struct lr_run *tmp = realloc(ctx->runs, cap * sizeof(*tmp));

		if (!tmp)
			return -1;
		ctx->runs = tmp;
		ctx->cap_runs = cap;
	}

	ctx->runs[(*nr_runs)++] = (struct lr_run){ .mode = mode, .len = len };
	return 0;
}

static bool encode_inline(const struct lr_run *runs, size_t nr_runs,
			  u32 sp_off, u32 *desc_out)
{
	u32 r0 = 0, r1 = 0, r2 = 0, r3 = 0;
	bool body_sp = false;
	size_t k = 0;

	if (k < nr_runs && runs[k].mode == LR_UNWIND_LIVE) {
		if (runs[k].len > LR_INLINE_R0_MAX)
			return false;
		r0 = runs[k++].len;
	}
	if (k < nr_runs && (runs[k].mode == LR_UNWIND_FP ||
			    runs[k].mode == LR_UNWIND_SP)) {
		if (runs[k].len > LR_INLINE_R1_MAX)
			return false;
		body_sp = (runs[k].mode == LR_UNWIND_SP);
		r1 = runs[k++].len;
	}
	if (k < nr_runs && runs[k].mode == LR_UNWIND_SP) {
		if (runs[k].len > LR_INLINE_R2_MAX)
			return false;
		r2 = runs[k++].len;
	}
	if (k < nr_runs && runs[k].mode == LR_UNWIND_LIVE) {
		if (runs[k].len > LR_INLINE_R3_MAX)
			return false;
		r3 = runs[k++].len;
	}
	if (k != nr_runs)
		return false;

	*desc_out = LR_INLINE_MAKE(sp_off, body_sp, r0, r1, r2, r3);
	return true;
}

static int emit_fde(struct lr_unwind_ctx *ctx, const Elf64_Rela *eh_rela,
		    size_t nr_runs, u32 sp_off)
{
	size_t start_idx = ctx->nr_ranges;
	s64 byte_off = 0;
	size_t total_ool;
	u32 desc;

	if (encode_inline(ctx->runs, nr_runs, sp_off, &desc))
		return append_fde_entry(ctx, eh_rela, 0, desc);

	for (size_t k = 0; k < nr_runs; k++) {
		u32 rem = ctx->runs[k].len;

		while (rem > 0) {
			u32 chunk = rem > LR_RANGE_LEN_MAX ?
				    LR_RANGE_LEN_MAX : rem;

			if (append_ool_range(ctx, LR_RANGE_MAKE(ctx->runs[k].mode,
								chunk)) < 0)
				return -1;
			rem -= chunk;
		}
	}

	total_ool = ctx->nr_ranges - start_idx;
	for (size_t pos = 0; pos < total_ool; pos += LR_OOL_COUNT_MAX) {
		size_t slice_idx = start_idx + pos;
		size_t slice_cnt = total_ool - pos;
		u64 slice_insns = 0;

		if (slice_cnt > LR_OOL_COUNT_MAX)
			slice_cnt = LR_OOL_COUNT_MAX;
		if (slice_idx > LR_OOL_IDX_MAX)
			return -1;

		desc = LR_OOL_MAKE(sp_off, slice_idx, slice_cnt);
		if (append_fde_entry(ctx, eh_rela, byte_off, desc) < 0)
			return -1;

		for (size_t j = 0; j < slice_cnt; j++)
			slice_insns += LR_RANGE_LEN(ctx->ranges[slice_idx + j]);
		byte_off += (s64)(slice_insns << 2);
	}

	return 0;
}

static int classify_cfi_state(const struct eh_frame_reg_state *r,
			      enum lr_unwind_mode *mode, int *sp_off)
{
	s64 disp;

	if (r->fp_rule == EH_REG_UNSUPPORTED ||
	    r->lr_rule == EH_REG_UNSUPPORTED)
		return -1;

	if (r->lr_rule == EH_REG_UNMODIFIED) {
		if (r->fp_rule != EH_REG_UNMODIFIED)
			return -1;
		*mode = LR_UNWIND_LIVE;
		return 0;
	}

	/*
	 * When LR (x30) is saved on the stack, require a standard arm64 frame
	 * record {x29, x30} with x30 at fp_addr + 8. Functions that spill x30
	 * without x29 (e.g. leaf functions using x30 as a scratch GPR) are
	 * omitted so the unwinder treats them as unreliable.
	 */
	if (r->fp_rule != EH_REG_OFFSET || r->lr_off != r->fp_off + 8)
		return -1;

	disp = r->cfa_off + r->fp_off;

	if (r->cfa_reg == AARCH64_DWARF_FP) {
		if (disp != 0)
			return -1;
		*mode = LR_UNWIND_FP;
		return 0;
	}

	if (r->cfa_reg == AARCH64_DWARF_SP) {
		if (disp < 0 || (disp & 0xf) || (disp >> 4) > LR_FDE_SP_OFF_MAX)
			return -1;
		if (*sp_off >= 0 && *sp_off != (disp >> 4))
			return -1;
		*sp_off = disp >> 4;
		*mode = LR_UNWIND_SP;
		return 0;
	}

	return -1;
}

static int process_fde(struct lr_unwind_ctx *ctx,
		       const struct eh_frame_fde_iter *it, u64 fde_off)
{
	s64 raw_range = it->use_sdata8 ? it->fde->range64 : it->fde->range;
	struct eh_frame_cfi_state st = { .reg = it->cie_reg };
	const Elf64_Rela *eh_rela;
	size_t nr_runs = 0;
	int sp_off = -1;
	u32 range_bytes;
	u32 prev_loc = 0;
	const u8 *opcode;
	int size;

	while (ctx->rela_cursor < ctx->nr_eh_relas &&
	       ctx->eh_relas[ctx->rela_cursor].r_offset < fde_off + 8)
		ctx->rela_cursor++;

	if (ctx->rela_cursor >= ctx->nr_eh_relas ||
	    ctx->eh_relas[ctx->rela_cursor].r_offset != fde_off + 8)
		return -1;
	eh_rela = &ctx->eh_relas[ctx->rela_cursor++];

	if (raw_range < 4 || raw_range > U32_MAX)
		return 0;
	range_bytes = (u32)raw_range;

	if (eh_frame_fde_opcodes(it->fde, it->use_sdata8, &opcode, &size))
		return -1;

	for (;;) {
		struct eh_frame_reg_state span_reg = st.reg;
		bool done = (size <= 0);
		u32 clamped, insns;

		if (done)
			st.loc = range_bytes;
		else if (eh_frame_step_opcode(&opcode, &size, it, &st))
			return -1;

		clamped = st.loc < range_bytes ? (u32)st.loc : range_bytes;
		insns = clamped > prev_loc ? (clamped - prev_loc) >> 2 : 0;

		if (insns) {
			enum lr_unwind_mode mode;

			if (classify_cfi_state(&span_reg, &mode, &sp_off) < 0)
				return 0;

			if (nr_runs && ctx->runs[nr_runs - 1].mode == mode)
				ctx->runs[nr_runs - 1].len += insns;
			else if (push_run(ctx, &nr_runs, mode, insns) < 0)
				return -1;
			prev_loc += insns << 2;
		}

		if (done)
			break;
	}

	if (st.stack_depth != 0)
		return -1;
	if (!nr_runs)
		return 0;

	return emit_fde(ctx, eh_rela, nr_runs, sp_off < 0 ? 0 : (u32)sp_off);
}

static int parse_eh_frame(struct lr_unwind_ctx *ctx)
{
	const u8 *eh_base = ctx->map + ctx->eh_sec->sh_offset;
	struct eh_frame_fde_iter it =
		EH_FRAME_FDE_ITER_INIT(eh_base, ctx->eh_sec->sh_size);
	int ret;

	ctx->eh_relas = ctx->map + ctx->rela_eh_sec->sh_offset;
	ctx->nr_eh_relas = ctx->rela_eh_sec->sh_size / sizeof(Elf64_Rela);

	while (!(ret = eh_frame_next_fde(&it)) && it.fde) {
		u64 fde_off = (const u8 *)it.fde - eh_base;

		if (process_fde(ctx, &it, fde_off) < 0)
			return -1;
	}

	return ret ? -1 : 0;
}

static int emit_lr_unwind_sections(const char *fname, struct lr_unwind_ctx *ctx,
				   unsigned int orig_shnum,
				   unsigned int shstrndx)
{
	/* TODO: Emit .lr_unwind_fde, .rela.lr_unwind_fde, and .lr_unwind_ranges */
	(void)fname;
	(void)ctx;
	(void)orig_shnum;
	(void)shstrndx;
	return 0;
}

int main(int argc, char *argv[])
{
	struct lr_unwind_ctx ctx = { 0 };
	unsigned int shnum, shstrndx;
	const Elf64_Ehdr *ehdr;
	const Elf64_Shdr *shdrs;
	const char *shstrtab;
	struct stat sb;
	int fd, ret = 1;

	if (argc != 2) {
		fprintf(stderr, "Usage: %s <file>\n", argv[0]);
		return 1;
	}

	fd = open(argv[1], O_RDONLY);
	if (fd < 0) {
		fprintf(stderr, "gen_lr_unwind: cannot open %s: %s\n",
			argv[1], strerror(errno));
		return 1;
	}
	if (fstat(fd, &sb) < 0 || (size_t)sb.st_size < sizeof(Elf64_Ehdr)) {
		fprintf(stderr, "gen_lr_unwind: invalid file %s\n", argv[1]);
		close(fd);
		return 1;
	}

	ctx.map_size = sb.st_size;
	ctx.map = mmap(NULL, ctx.map_size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (ctx.map == MAP_FAILED) {
		fprintf(stderr, "gen_lr_unwind: mmap failed on %s: %s\n",
			argv[1], strerror(errno));
		return 1;
	}

	ehdr = ctx.map;
	if (memcmp(ehdr->e_ident, ELFMAG, SELFMAG) ||
	    ehdr->e_ident[EI_CLASS] != ELFCLASS64 ||
	    ehdr->e_ident[EI_DATA] != ELFDATA2LSB ||
	    ehdr->e_type != ET_REL ||
	    ehdr->e_machine != EM_AARCH64) {
		fprintf(stderr, "gen_lr_unwind: %s is not an AArch64 ET_REL ELF\n",
			argv[1]);
		goto out;
	}

	shdrs = ctx.map + ehdr->e_shoff;
	shnum = ehdr->e_shnum == SHN_UNDEF ? shdrs[0].sh_size : ehdr->e_shnum;
	shstrndx = ehdr->e_shstrndx == SHN_XINDEX ?
		   shdrs[0].sh_link : ehdr->e_shstrndx;
	shstrtab = ctx.map + shdrs[shstrndx].sh_offset;

	for (unsigned int i = 0; i < shnum; i++) {
		const char *name = shstrtab + shdrs[i].sh_name;

		if (!strcmp(name, ".lr_unwind_fde"))
			ctx.fde_sec = &shdrs[i];
		else if (!strcmp(name, ".eh_frame") ||
			 !strcmp(name, ".init.eh_frame"))
			ctx.eh_sec = &shdrs[i];
		else if (!strcmp(name, ".rela.eh_frame") ||
			 !strcmp(name, ".rela.init.eh_frame"))
			ctx.rela_eh_sec = &shdrs[i];
		else if (!strcmp(name, ".symtab"))
			ctx.symtab_shndx = i;
	}

	if (ctx.fde_sec) {
		ret = 0;
		goto out;
	}

	if (!ctx.eh_sec || !ctx.rela_eh_sec || !ctx.symtab_shndx) {
		ret = 0;
		goto out;
	}

	if (!parse_eh_frame(&ctx) &&
	    (!ctx.nr_fdes ||
	     !emit_lr_unwind_sections(argv[1], &ctx, shnum, shstrndx)))
		ret = 0;
	else
		fprintf(stderr, "gen_lr_unwind: failed to generate .lr_unwind for %s\n",
			argv[1]);

out:
	if (ctx.map)
		munmap((void *)ctx.map, ctx.map_size);
	free(ctx.fdes);
	free(ctx.fde_relas);
	free(ctx.ranges);
	free(ctx.runs);
	return ret;
}
