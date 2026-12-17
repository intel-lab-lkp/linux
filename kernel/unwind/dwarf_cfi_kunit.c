// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for Minimal DWARF Call Frame Information (CFI) unwinder.
 */

#include <kunit/test.h>
#include <linux/kernel.h>
#include <linux/unaligned.h>
#include <linux/unwind_dwarf_cfi.h>

static const struct dwarf_cfi_arch test_x86_64_arch = {
	.ws	= 8,
	.sp_reg	= 7,	/* rsp */
	.fp_reg	= 6,	/* rbp */
	.ra_reg	= 16,	/* rip */
};

static const struct dwarf_cfi_arch test_i386_arch = {
	.ws	= 4,
	.sp_reg	= 4,	/* esp */
	.fp_reg	= 5,	/* ebp */
	.ra_reg	= 8,	/* eip */
};

static const struct dwarf_cfi_arch test_arm64_arch = {
	.ws	= 8,
	.sp_reg	= 31,	/* sp */
	.fp_reg	= 29,	/* x29 */
	.ra_reg	= 30,	/* x30 (lr) */
};

static const struct dwarf_cfi_arch test_riscv64_arch = {
	.ws	= 8,
	.sp_reg	= 2,	/* sp (x2) */
	.fp_reg	= 8,	/* s0/fp (x8) */
	.ra_reg	= 1,	/* ra (x1) */
};

static const struct dwarf_cfi_arch test_s390_arch = {
	.sp_off	= -160,
	.ws	= 8,
	.sp_reg	= 15,	/* r15 */
	.fp_reg	= 11,	/* r11 */
	.ra_reg	= 14,	/* r14 */
};

/*
 * Helper to construct a compact [CIE | FDE] .eh_frame blob in kernel memory
 * with absptr encoding so tests can use arbitrary synthetic PCs.
 */
struct test_eh_blob {
	u8 buf[256];
	size_t fde_off;
	size_t total_len;
};

static int eval_blob(const struct test_eh_blob *b, unsigned long pc,
		     const struct dwarf_cfi_arch *arch,
		     struct dwarf_cfi_row *row)
{
	memset(row, 0, sizeof(*row));
	return dwarf_cfi_eval_fde_kmem(b->buf + b->fde_off, b->buf,
				       b->buf + b->total_len, pc, arch, row);
}

static void build_arch_eh_blob(struct test_eh_blob *b,
			       const struct dwarf_cfi_arch *arch,
			       u8 code_align, u8 data_align_sleb,
			       const char *aug, u8 fde_enc,
			       const u8 *cie_insns, size_t cie_insns_len,
			       unsigned long init_pc, unsigned long pc_range,
			       const u8 *fde_insns, size_t fde_insns_len)
{
	u8 *p = b->buf;
	size_t cie_start = 0, cie_len_pos, fde_start, fde_len_pos;

	memset(b, 0, sizeof(*b));

	/* CIE */
	cie_len_pos = p - b->buf;
	p += 4;
	put_unaligned((u32)0, (u32 *)p);
	p += 4;
	*p++ = 1;
	memcpy(p, aug, strlen(aug) + 1);
	p += strlen(aug) + 1;
	*p++ = code_align;
	*p++ = data_align_sleb;
	*p++ = arch->ra_reg;
	if (aug[0] == 'z') {
		*p++ = 1;
		*p++ = fde_enc;
	}
	if (cie_insns_len) {
		memcpy(p, cie_insns, cie_insns_len);
		p += cie_insns_len;
	}
	while ((p - b->buf) & 3)
		*p++ = 0x00;
	put_unaligned((u32)((p - b->buf) - cie_start - 4),
		      (u32 *)(b->buf + cie_len_pos));

	/* FDE */
	fde_start = p - b->buf;
	b->fde_off = fde_start;
	fde_len_pos = fde_start;
	p += 4;
	put_unaligned((u32)((p - b->buf) - cie_start), (u32 *)p);
	p += 4;
	if ((fde_enc & 0x07) == 0x03 || (arch->ws == 4 && (fde_enc & 0x0f) == 0)) {
		put_unaligned((u32)init_pc, (u32 *)p);
		p += 4;
		put_unaligned((u32)pc_range, (u32 *)p);
		p += 4;
	} else {
		put_unaligned((u64)init_pc, (u64 *)p);
		p += 8;
		put_unaligned((u64)pc_range, (u64 *)p);
		p += 8;
	}
	if (aug[0] == 'z')
		*p++ = 0;
	if (fde_insns_len) {
		memcpy(p, fde_insns, fde_insns_len);
		p += fde_insns_len;
	}
	while ((p - b->buf) & 3)
		*p++ = 0x00;
	put_unaligned((u32)((p - b->buf) - fde_start - 4),
		      (u32 *)(b->buf + fde_len_pos));

	b->total_len = p - b->buf;
}

static void build_test_eh_blob(struct test_eh_blob *b, const char *aug,
			       u8 fde_enc, unsigned long init_pc,
			       unsigned long pc_range,
			       const u8 *fde_insns, size_t fde_insns_len)
{
	static const u8 x86_cie_insns[] = { 0x0c, 7, 8, 0x80 | 16, 1 };

	build_arch_eh_blob(b, &test_x86_64_arch, /*code_align=*/1,
			   /*data_align_sleb=*/0x78, aug, fde_enc,
			   x86_cie_insns, sizeof(x86_cie_insns),
			   init_pc, pc_range, fde_insns, fde_insns_len);
}

static void test_cfi_sp_and_ignored_gprs(struct kunit *test)
{
	/*
	 * Simulate a typical -fomit-frame-pointer function at 0x1000..0x1040:
	 *   +0..+1: push %r12 -> advance_loc 2, def_cfa_offset 16, offset r12 at cfa-16
	 *   +2..+2: push %rbx -> advance_loc 1, def_cfa_offset 24, offset rbx at cfa-24
	 *   +3..+6: sub $32, %rsp -> advance_loc 4, def_cfa_offset 56
	 *   +7:     GNU_args_size 16
	 */
	static const u8 insns[] = {
		0x40 | 2,		/* DW_CFA_advance_loc 2 -> 0x1002 */
		0x0e, 16,		/* DW_CFA_def_cfa_offset 16 */
		0x80 | 12, 2,		/* DW_CFA_offset r12, 2 (ignored) */
		0x40 | 1,		/* DW_CFA_advance_loc 1 -> 0x1003 */
		0x0e, 24,		/* DW_CFA_def_cfa_offset 24 */
		0x80 | 3, 3,		/* DW_CFA_offset rbx, 3 (ignored) */
		0x40 | 4,		/* DW_CFA_advance_loc 4 -> 0x1007 */
		0x0e, 56,		/* DW_CFA_def_cfa_offset 56 */
		0x2e, 16,		/* DW_CFA_GNU_args_size 16 (ignored) */
	};
	struct test_eh_blob blob;
	struct dwarf_cfi_row row;

	build_test_eh_blob(&blob, "zR", 0x04 /* udata8 abs */, 0x1000, 0x40,
			   insns, sizeof(insns));

	/* At entry (0x1000): CFA = rsp + 8, RA = cfa - 8, FP = same */
	KUNIT_ASSERT_EQ(test, 0, eval_blob(&blob, 0x1000, &test_x86_64_arch, &row));
	KUNIT_EXPECT_EQ(test, row.cfa_rule, DWARF_CFI_CFA_SP);
	KUNIT_EXPECT_EQ(test, row.cfa_off, 8);
	KUNIT_EXPECT_EQ(test, row.fp_rule, DWARF_CFI_RULE_SAME);
	KUNIT_EXPECT_EQ(test, row.ra_rule, DWARF_CFI_RULE_OFFSET);
	KUNIT_EXPECT_EQ(test, row.ra_off, -8);

	/* Mid-prologue (0x1002): CFA = rsp + 16 */
	KUNIT_ASSERT_EQ(test, 0, eval_blob(&blob, 0x1002, &test_x86_64_arch, &row));
	KUNIT_EXPECT_EQ(test, row.cfa_off, 16);
	KUNIT_EXPECT_EQ(test, row.fp_rule, DWARF_CFI_RULE_SAME);

	/* Body (0x1020): CFA = rsp + 56, r12/rbx spills ignored */
	KUNIT_ASSERT_EQ(test, 0, eval_blob(&blob, 0x1020, &test_x86_64_arch, &row));
	KUNIT_EXPECT_EQ(test, row.cfa_rule, DWARF_CFI_CFA_SP);
	KUNIT_EXPECT_EQ(test, row.cfa_off, 56);
	KUNIT_EXPECT_EQ(test, row.fp_rule, DWARF_CFI_RULE_SAME);

	/* Out-of-range PC (0x1040) returns -ENOENT */
	KUNIT_EXPECT_EQ(test, -ENOENT, eval_blob(&blob, 0x1040, &test_x86_64_arch, &row));
}

static void test_cfi_fp_and_remember_restore(struct kunit *test)
{
	/*
	 * Simulate an FP frame with a mid-function shrink-wrapped epilogue:
	 *   0x2001: def_cfa_offset 16, offset rbp at cfa-16
	 *   0x2004: def_cfa_register rbp
	 *   0x2010: remember_state; def_cfa rsp, 8; restore rbp (early ret)
	 *   0x2012: restore_state (cold tail still uses rbp frame)
	 */
	static const u8 insns[] = {
		0x40 | 1,		/* advance 1 -> 0x2001 */
		0x0e, 16,		/* def_cfa_offset 16 */
		0x80 | 6, 2,		/* offset rbp(6), cfa-16 */
		0x40 | 3,		/* advance 3 -> 0x2004 */
		0x0d, 6,		/* def_cfa_register rbp(6) */
		0x40 | 12,		/* advance 12 -> 0x2010 */
		0x0a,			/* DW_CFA_remember_state */
		0x0c, 7, 8,		/* def_cfa rsp(7), 8 */
		0xc0 | 6,		/* restore rbp(6) */
		0x40 | 2,		/* advance 2 -> 0x2012 */
		0x0b,			/* DW_CFA_restore_state */
	};
	struct test_eh_blob blob;
	struct dwarf_cfi_row row;

	build_test_eh_blob(&blob, "zR", 0x04, 0x2000, 0x30, insns, sizeof(insns));

	/* In body (0x2008): CFA = rbp + 16, FP = *(cfa - 16) */
	KUNIT_ASSERT_EQ(test, 0, eval_blob(&blob, 0x2008, &test_x86_64_arch, &row));
	KUNIT_EXPECT_EQ(test, row.cfa_rule, DWARF_CFI_CFA_FP);
	KUNIT_EXPECT_EQ(test, row.cfa_off, 16);
	KUNIT_EXPECT_EQ(test, row.fp_rule, DWARF_CFI_RULE_OFFSET);
	KUNIT_EXPECT_EQ(test, row.fp_off, -16);

	/* At early ret (0x2011): CFA = rsp + 8, FP restored to SAME */
	KUNIT_ASSERT_EQ(test, 0, eval_blob(&blob, 0x2011, &test_x86_64_arch, &row));
	KUNIT_EXPECT_EQ(test, row.cfa_rule, DWARF_CFI_CFA_SP);
	KUNIT_EXPECT_EQ(test, row.cfa_off, 8);
	KUNIT_EXPECT_EQ(test, row.fp_rule, DWARF_CFI_RULE_SAME);

	/* After restore_state (0x2020): back to CFA = rbp + 16, FP at cfa-16 */
	KUNIT_ASSERT_EQ(test, 0, eval_blob(&blob, 0x2020, &test_x86_64_arch, &row));
	KUNIT_EXPECT_EQ(test, row.cfa_rule, DWARF_CFI_CFA_FP);
	KUNIT_EXPECT_EQ(test, row.cfa_off, 16);
	KUNIT_EXPECT_EQ(test, row.fp_rule, DWARF_CFI_RULE_OFFSET);
	KUNIT_EXPECT_EQ(test, row.fp_off, -16);
}

static void test_cfi_drap_realigned_frame(struct kunit *test)
{
	/*
	 * Simulate GCC x86-64 DRAP stack-realigned function (e.g. shrink_lruvec):
	 *   0x2805: def_cfa r10, 0
	 *   0x2810: DW_CFA_expression rbp(6), [DW_OP_breg6(0x76), 0]
	 *   0x281a: DW_CFA_def_cfa_expression [DW_OP_breg6(0x76), -40(0x58), DW_OP_deref(0x06)]
	 *           DW_CFA_expression r12(12), [DW_OP_breg6(0x76), -32(0x60)] (ignored)
	 */
	static const u8 insns[] = {
		0x40 | 5,			/* advance 5 -> 0x2805 */
		0x0c, 10, 0,			/* def_cfa r10(10), 0 */
		0x40 | 11,			/* advance 11 -> 0x2810 */
		0x10, 6, 2, 0x76, 0x00,		/* expression rbp: breg6 + 0 */
		0x40 | 10,			/* advance 10 -> 0x281a */
		0x0f, 3, 0x76, 0x58, 0x06,	/* def_cfa_expr: *(breg6 - 40) */
		0x10, 12, 2, 0x76, 0x60,	/* expression r12: ignored */
	};
	struct test_eh_blob blob;
	struct dwarf_cfi_row row;

	build_test_eh_blob(&blob, "zR", 0x04, 0x2800, 0x40, insns, sizeof(insns));

	/* Transient prologue at 0x2806: DWARF_CFI_CFA_REGISTER (r10) */
	KUNIT_ASSERT_EQ(test, 0, eval_blob(&blob, 0x2806, &test_x86_64_arch, &row));
	KUNIT_EXPECT_EQ(test, row.cfa_rule, DWARF_CFI_CFA_REGISTER);
	KUNIT_EXPECT_EQ(test, row.cfa_reg, 10);

	/* Function body at 0x2820: CFA = *(rbp - 40), FP = *(rbp + 0) */
	KUNIT_ASSERT_EQ(test, 0, eval_blob(&blob, 0x2820, &test_x86_64_arch, &row));
	KUNIT_EXPECT_EQ(test, row.cfa_rule, DWARF_CFI_CFA_FP_INDIRECT);
	KUNIT_EXPECT_EQ(test, row.cfa_off, -40);
	KUNIT_EXPECT_EQ(test, row.cfa_deref_off, 0);
	KUNIT_EXPECT_EQ(test, row.fp_rule, DWARF_CFI_RULE_FP_OFFSET);
	KUNIT_EXPECT_EQ(test, row.fp_off, 0);
}

static void test_cfi_indirect_plus_uconst(struct kunit *test)
{
	/*
	 * Simulate OpenSSL/BoringSSL x86-64 perlasm stack-realigned functions
	 * that save entry %rsp on the stack and compute CFA as
	 * *(RSP/RBP + off) + addend using trailing DW_OP_plus_uconst (0x23):
	 *   0x2902: DW_CFA_def_cfa_register r0 (rax) -> CFA = rax + 8
	 *   0x2906: *(RSP - 8) + 8
	 *   0x290a: remember_state; *(RSP + 272) + 64
	 *   0x290e: restore_state -> back to *(RSP - 8) + 8
	 *   0x2912: *(RBP + 120) + 256 (multi-byte sleb128 + uleb128)
	 *   0x2916: DW_CFA_def_cfa rsi(4), 8 -> resets cfa_deref_off to 0
	 *   0x291a: *(RSP + 0) + 0
	 */
	static const u8 insns[] = {
		0x40 | 2,					/* -> 0x2902 */
		0x0d, 0,					/* def_cfa_reg rax */
		0x40 | 4,					/* -> 0x2906 */
		0x0f, 5, 0x77, 0x78, 0x06, 0x23, 0x08,		/* *(RSP-8) + 8 */
		0x40 | 4,					/* -> 0x290a */
		0x0a,						/* remember_state */
		0x0f, 6, 0x77, 0x90, 0x02, 0x06, 0x23, 0x40,	/* *(RSP+272) + 64 */
		0x40 | 4,					/* -> 0x290e */
		0x0b,						/* restore_state */
		0x40 | 4,					/* -> 0x2912 */
		0x0f, 7, 0x76, 0xf8, 0x00, 0x06, 0x23, 0x80, 0x02, /* *(RBP+120)+256 */
		0x40 | 4,					/* -> 0x2916 */
		0x0c, 4, 8,					/* def_cfa rsi, 8 */
		0x40 | 4,					/* -> 0x291a */
		0x0f, 5, 0x77, 0x00, 0x06, 0x23, 0x00,		/* *(RSP+0) + 0 */
	};
	/* Rejections for malformed / out-of-range DW_OP_plus_uconst forms */
	static const u8 no_deref[] = { 0x0f, 4, 0x77, 0x08, 0x23, 0x08 };
	static const u8 uconst_ovf[] = {
		0x0f, 9, 0x77, 0x00, 0x06, 0x23, 0x80, 0x80, 0x80, 0x80, 0x08
	};
	static const u8 uconst_trunc[] = { 0x0f, 4, 0x77, 0x00, 0x06, 0x23 };
	static const u8 trailing_op[] = {
		0x0f, 6, 0x77, 0x00, 0x06, 0x23, 0x08, 0x06
	};
	static const u8 bad_post_op[] = { 0x0f, 4, 0x77, 0x00, 0x06, 0x38 };
	static const u8 reg_expr_uconst[] = {
		0x10, 6, 4, 0x76, 0x00, 0x23, 0x08
	};
	static const u8 sp_expr_nonzero_deref[] = {
		0x0f, 5, 0x77, 0x18, 0x06, 0x23, 0x08,
		0x10, 7, 2, 0x77, 0x18
	};
	struct test_eh_blob blob;
	struct dwarf_cfi_row row;

	build_test_eh_blob(&blob, "zR", 0x04, 0x2900, 0x40, insns, sizeof(insns));

	/* 0x2902: scratch-register CFA = rax + 8 */
	KUNIT_ASSERT_EQ(test, 0, eval_blob(&blob, 0x2902, &test_x86_64_arch, &row));
	KUNIT_EXPECT_EQ(test, row.cfa_rule, DWARF_CFI_CFA_REGISTER);
	KUNIT_EXPECT_EQ(test, row.cfa_reg, 0);
	KUNIT_EXPECT_EQ(test, row.cfa_off, 8);
	KUNIT_EXPECT_EQ(test, row.cfa_deref_off, 0);

	/* 0x2906: CFA = *(RSP - 8) + 8 */
	KUNIT_ASSERT_EQ(test, 0, eval_blob(&blob, 0x2906, &test_x86_64_arch, &row));
	KUNIT_EXPECT_EQ(test, row.cfa_rule, DWARF_CFI_CFA_SP_INDIRECT);
	KUNIT_EXPECT_EQ(test, row.cfa_off, -8);
	KUNIT_EXPECT_EQ(test, row.cfa_deref_off, 8);

	/* 0x290a: CFA = *(RSP + 272) + 64 */
	KUNIT_ASSERT_EQ(test, 0, eval_blob(&blob, 0x290a, &test_x86_64_arch, &row));
	KUNIT_EXPECT_EQ(test, row.cfa_rule, DWARF_CFI_CFA_SP_INDIRECT);
	KUNIT_EXPECT_EQ(test, row.cfa_off, 272);
	KUNIT_EXPECT_EQ(test, row.cfa_deref_off, 64);

	/* 0x290e: restored via DW_CFA_restore_state to *(RSP - 8) + 8 */
	KUNIT_ASSERT_EQ(test, 0, eval_blob(&blob, 0x290e, &test_x86_64_arch, &row));
	KUNIT_EXPECT_EQ(test, row.cfa_rule, DWARF_CFI_CFA_SP_INDIRECT);
	KUNIT_EXPECT_EQ(test, row.cfa_off, -8);
	KUNIT_EXPECT_EQ(test, row.cfa_deref_off, 8);

	/* 0x2912: CFA = *(RBP + 120) + 256 */
	KUNIT_ASSERT_EQ(test, 0, eval_blob(&blob, 0x2912, &test_x86_64_arch, &row));
	KUNIT_EXPECT_EQ(test, row.cfa_rule, DWARF_CFI_CFA_FP_INDIRECT);
	KUNIT_EXPECT_EQ(test, row.cfa_off, 120);
	KUNIT_EXPECT_EQ(test, row.cfa_deref_off, 256);

	/* 0x2916: DW_CFA_def_cfa resets cfa_deref_off to 0 */
	KUNIT_ASSERT_EQ(test, 0, eval_blob(&blob, 0x2916, &test_x86_64_arch, &row));
	KUNIT_EXPECT_EQ(test, row.cfa_rule, DWARF_CFI_CFA_REGISTER);
	KUNIT_EXPECT_EQ(test, row.cfa_reg, 4);
	KUNIT_EXPECT_EQ(test, row.cfa_off, 8);
	KUNIT_EXPECT_EQ(test, row.cfa_deref_off, 0);

	/* 0x291a: explicit DW_OP_plus_uconst 0 yields cfa_deref_off == 0 */
	KUNIT_ASSERT_EQ(test, 0, eval_blob(&blob, 0x291a, &test_x86_64_arch, &row));
	KUNIT_EXPECT_EQ(test, row.cfa_rule, DWARF_CFI_CFA_SP_INDIRECT);
	KUNIT_EXPECT_EQ(test, row.cfa_off, 0);
	KUNIT_EXPECT_EQ(test, row.cfa_deref_off, 0);

	/* Rejection checks */
	build_test_eh_blob(&blob, "zR", 0x04, 0x2a00, 0x20,
			   no_deref, sizeof(no_deref));
	KUNIT_EXPECT_EQ(test, -EINVAL,
			eval_blob(&blob, 0x2a04, &test_x86_64_arch, &row));

	build_test_eh_blob(&blob, "zR", 0x04, 0x2a00, 0x20,
			   uconst_ovf, sizeof(uconst_ovf));
	KUNIT_EXPECT_EQ(test, -EOVERFLOW,
			eval_blob(&blob, 0x2a04, &test_x86_64_arch, &row));

	build_test_eh_blob(&blob, "zR", 0x04, 0x2a00, 0x20,
			   uconst_trunc, sizeof(uconst_trunc));
	KUNIT_EXPECT_EQ(test, -EINVAL,
			eval_blob(&blob, 0x2a04, &test_x86_64_arch, &row));

	build_test_eh_blob(&blob, "zR", 0x04, 0x2a00, 0x20,
			   trailing_op, sizeof(trailing_op));
	KUNIT_EXPECT_EQ(test, -EINVAL,
			eval_blob(&blob, 0x2a04, &test_x86_64_arch, &row));

	build_test_eh_blob(&blob, "zR", 0x04, 0x2a00, 0x20,
			   bad_post_op, sizeof(bad_post_op));
	KUNIT_EXPECT_EQ(test, -EINVAL,
			eval_blob(&blob, 0x2a04, &test_x86_64_arch, &row));

	build_test_eh_blob(&blob, "zR", 0x04, 0x2a00, 0x20,
			   reg_expr_uconst, sizeof(reg_expr_uconst));
	KUNIT_EXPECT_EQ(test, -EINVAL,
			eval_blob(&blob, 0x2a04, &test_x86_64_arch, &row));

	build_test_eh_blob(&blob, "zR", 0x04, 0x2a00, 0x20,
			   sp_expr_nonzero_deref, sizeof(sp_expr_nonzero_deref));
	KUNIT_EXPECT_EQ(test, -EINVAL,
			eval_blob(&blob, 0x2a04, &test_x86_64_arch, &row));
}

static void test_cfi_sigreturn_frame(struct kunit *test)
{
	/*
	 * Matches glibc x86-64 __restore_rt ("zRS") FDE:
	 *   DW_CFA_def_cfa_expression [DW_OP_breg7 + 160, DW_OP_deref]
	 *   DW_CFA_expression r6 (rbp), [DW_OP_breg7 + 120]
	 *   DW_CFA_expression r7 (rsp), [DW_OP_breg7 + 160]
	 *   DW_CFA_expression r16 (rip), [DW_OP_breg7 + 168]
	 */
	static const u8 sig_insns[] = {
		0x0f, 4, 0x77, 0xa0, 0x01, 0x06,
		0x10, 6, 3, 0x77, 0xf8, 0x00,
		0x10, 7, 3, 0x77, 0xa0, 0x01,
		0x10, 16, 3, 0x77, 0xa8, 0x01,
	};
	/*
	 * Matches 32-bit x86 vdso32 __kernel_rt_sigreturn ("zRS", data_align=-4):
	 *   DW_CFA_def_cfa esp(4), 160 (&sigcontext)
	 *   DW_CFA_offset_extended_sf eip(8), -14 (+56)
	 *   DW_CFA_offset_extended_sf esp(4), -7  (+28)
	 *   DW_CFA_offset_extended_sf ebp(5), -6  (+24)
	 */
	static const u8 vdso32_cie[] = { 0x0c, 4, 4 };
	static const u8 vdso32_sig_insns[] = {
		0x0c, 4, 0xa0, 0x01,
		0x11, 8, 0x72,
		0x11, 4, 0x79,
		0x11, 5, 0x7a,
	};
	struct test_eh_blob blob;
	struct dwarf_cfi_row row;

	build_test_eh_blob(&blob, "zRS", 0x04, 0x2c00, 0x10,
			   sig_insns, sizeof(sig_insns));
	KUNIT_ASSERT_EQ(test, 0, eval_blob(&blob, 0x2c01, &test_x86_64_arch, &row));
	KUNIT_EXPECT_TRUE(test, row.signal);
	KUNIT_EXPECT_EQ(test, row.cfa_rule, DWARF_CFI_CFA_SP_INDIRECT);
	KUNIT_EXPECT_EQ(test, row.cfa_off, 160);
	KUNIT_EXPECT_EQ(test, row.sp_rule, DWARF_CFI_RULE_SP_OFFSET);
	KUNIT_EXPECT_EQ(test, row.sp_off, 160);
	KUNIT_EXPECT_EQ(test, row.fp_rule, DWARF_CFI_RULE_SP_OFFSET);
	KUNIT_EXPECT_EQ(test, row.fp_off, 120);
	KUNIT_EXPECT_EQ(test, row.ra_rule, DWARF_CFI_RULE_SP_OFFSET);
	KUNIT_EXPECT_EQ(test, row.ra_off, 168);

	build_arch_eh_blob(&blob, &test_i386_arch, /*code_align=*/1,
			   /*data_align_sleb=*/0x7c, "zRS", /*fde_enc=*/0x03,
			   vdso32_cie, sizeof(vdso32_cie), /*init_pc=*/0x2d00,
			   /*pc_range=*/0x08, vdso32_sig_insns,
			   sizeof(vdso32_sig_insns));
	KUNIT_ASSERT_EQ(test, 0, eval_blob(&blob, 0x2d00, &test_i386_arch, &row));
	KUNIT_EXPECT_TRUE(test, row.signal);
	KUNIT_EXPECT_EQ(test, row.cfa_rule, DWARF_CFI_CFA_SP);
	KUNIT_EXPECT_EQ(test, row.cfa_off, 160);
	KUNIT_EXPECT_EQ(test, row.sp_rule, DWARF_CFI_RULE_OFFSET);
	KUNIT_EXPECT_EQ(test, row.sp_off, 28);
	KUNIT_EXPECT_EQ(test, row.fp_rule, DWARF_CFI_RULE_OFFSET);
	KUNIT_EXPECT_EQ(test, row.fp_off, 24);
	KUNIT_EXPECT_EQ(test, row.ra_rule, DWARF_CFI_RULE_OFFSET);
	KUNIT_EXPECT_EQ(test, row.ra_off, 56);
}

static void test_cfi_arm64_pac_and_riscv_leaf(struct kunit *test)
{
	/*
	 * AArch64 CIE: code_align=4, data_align=-8 (0x78), ra_reg=30,
	 * initial: DW_CFA_def_cfa sp(31), 0 (RA starts as SAME in x30).
	 * FDE at 0x4000..0x4020:
	 *   +4  (0x4004): paciasp -> DW_CFA_AARCH64_negate_ra_state (0x2d)
	 *   +8  (0x4008): stp x29,x30,[sp,#-32]! -> cfa=sp+32, x29@-32, x30@-24, x19@-16
	 *   +24 (0x4018): ldp x29,x30,[sp],#32   -> restore x19/x29/x30, cfa=sp+0
	 *   +28 (0x401c): autiasp -> DW_CFA_AARCH64_negate_ra_state (0x2d)
	 */
	static const u8 arm64_cie[] = { 0x0c, 31, 0 };
	static const u8 arm64_fde[] = {
		0x41, 0x2d,
		0x41, 0x0e, 32, 0x80 | 29, 4, 0x80 | 30, 3, 0x80 | 19, 2,
		0x44, 0xc0 | 19, 0xc0 | 29, 0xc0 | 30, 0x0e, 0,
		0x41, 0x2d,
	};
	/*
	 * RISC-V CIE: code_align=1, data_align=-4 (0x7c), ra_reg=1,
	 * initial: DW_CFA_def_cfa sp(2), 0 (RA starts as SAME in x1/ra).
	 * FDE at 0x5000..0x501a:
	 *   +2 (0x5002): c.addi16sp -16 -> cfa=sp+16
	 *   +6 (0x5006): sd s0, 0(sp); sd ra, 8(sp) -> s0(8)@-16, ra(1)@-8
	 */
	static const u8 rv_cie[] = { 0x0c, 2, 0 };
	static const u8 rv_fde[] = {
		0x42, 0x0e, 16,
		0x44, 0x80 | 8, 4, 0x80 | 1, 2,
	};
	struct test_eh_blob blob;
	struct dwarf_cfi_row row;

	build_arch_eh_blob(&blob, &test_arm64_arch, /*code_align=*/4,
			   /*data_align_sleb=*/0x78, "zR", /*fde_enc=*/0x04,
			   arm64_cie, sizeof(arm64_cie), /*init_pc=*/0x4000,
			   /*pc_range=*/0x20, arm64_fde, sizeof(arm64_fde));

	/* Entry leaf state at 0x4000: CFA=sp+0, RA=SAME (unsigned) */
	KUNIT_ASSERT_EQ(test, 0, eval_blob(&blob, 0x4000, &test_arm64_arch, &row));
	KUNIT_EXPECT_EQ(test, row.cfa_rule, DWARF_CFI_CFA_SP);
	KUNIT_EXPECT_EQ(test, row.cfa_off, 0);
	KUNIT_EXPECT_EQ(test, row.ra_rule, DWARF_CFI_RULE_SAME);
	KUNIT_EXPECT_FALSE(test, row.ra_signed);

	/* Body at 0x400c: CFA=sp+32, FP@cfa-32, RA@cfa-24 (PAC-signed) */
	KUNIT_ASSERT_EQ(test, 0, eval_blob(&blob, 0x400c, &test_arm64_arch, &row));
	KUNIT_EXPECT_EQ(test, row.cfa_off, 32);
	KUNIT_EXPECT_EQ(test, row.fp_rule, DWARF_CFI_RULE_OFFSET);
	KUNIT_EXPECT_EQ(test, row.fp_off, -32);
	KUNIT_EXPECT_EQ(test, row.ra_rule, DWARF_CFI_RULE_OFFSET);
	KUNIT_EXPECT_EQ(test, row.ra_off, -24);
	KUNIT_EXPECT_TRUE(test, row.ra_signed);

	/* Epilogue after autiasp at 0x401c: CFA=sp+0, RA=SAME (unsigned) */
	KUNIT_ASSERT_EQ(test, 0, eval_blob(&blob, 0x401c, &test_arm64_arch, &row));
	KUNIT_EXPECT_EQ(test, row.cfa_off, 0);
	KUNIT_EXPECT_EQ(test, row.ra_rule, DWARF_CFI_RULE_SAME);
	KUNIT_EXPECT_FALSE(test, row.ra_signed);

	/* DW_CFA_AARCH64_negate_ra_state (0x2d) must be rejected on x86_64 */
	KUNIT_EXPECT_EQ(test, -EINVAL, eval_blob(&blob, 0x400c, &test_x86_64_arch, &row));

	/* RISC-V leaf + non-leaf prologue */
	build_arch_eh_blob(&blob, &test_riscv64_arch, /*code_align=*/1,
			   /*data_align_sleb=*/0x7c, "zR", /*fde_enc=*/0x04,
			   rv_cie, sizeof(rv_cie), /*init_pc=*/0x5000,
			   /*pc_range=*/0x1a, rv_fde, sizeof(rv_fde));
	KUNIT_ASSERT_EQ(test, 0, eval_blob(&blob, 0x5000, &test_riscv64_arch, &row));
	KUNIT_EXPECT_EQ(test, row.cfa_off, 0);
	KUNIT_EXPECT_EQ(test, row.ra_rule, DWARF_CFI_RULE_SAME);

	KUNIT_ASSERT_EQ(test, 0, eval_blob(&blob, 0x5008, &test_riscv64_arch, &row));
	KUNIT_EXPECT_EQ(test, row.cfa_off, 16);
	KUNIT_EXPECT_EQ(test, row.fp_rule, DWARF_CFI_RULE_OFFSET);
	KUNIT_EXPECT_EQ(test, row.fp_off, -16);
	KUNIT_EXPECT_EQ(test, row.ra_rule, DWARF_CFI_RULE_OFFSET);
	KUNIT_EXPECT_EQ(test, row.ra_off, -8);
}

static void test_cfi_val_offset_and_register(struct kunit *test)
{
	/*
	 * Simulate s390 CIE (CFA = r15 + 160, implicit caller SP = CFA - 160)
	 * and leaf function saving RA/FP in registers via DW_CFA_register and
	 * adjusting SP via DW_CFA_val_offset_sf:
	 *   0x6000: CIE defaults -> sp_rule=VAL_OFFSET (-160), ra_rule=SAME
	 *   0x6004: DW_CFA_register r14(14), r1(1); DW_CFA_register r11(11), r0(0)
	 *   0x6008: DW_CFA_val_offset_sf r15(15), 24 (24 * -8 = -192)
	 *   0x600c: DW_CFA_restore r14, r11, r15
	 */
	static const u8 s390_cie[] = { 0x0c, 15, 0xa0, 0x01 };
	static const u8 s390_fde[] = {
		0x40 | 2,		/* advance 2*2=4 -> 0x6004 */
		0x09, 14, 1,		/* DW_CFA_register ra(14), r1 */
		0x09, 11, 0,		/* DW_CFA_register fp(11), r0 */
		0x40 | 2,		/* advance 4 -> 0x6008 */
		0x15, 15, 24,		/* DW_CFA_val_offset_sf sp(15), 24 (-192) */
		0x40 | 2,		/* advance 4 -> 0x600c */
		0xc0 | 14,		/* restore ra */
		0xc0 | 11,		/* restore fp */
		0xc0 | 15,		/* restore sp */
	};
	/* DW_CFA_val_offset on non-SP tracked register (FP=11) must fail */
	static const u8 bad_val_off_fp[] = { 0x14, 11, 2 };
	struct test_eh_blob blob;
	struct dwarf_cfi_row row;

	build_arch_eh_blob(&blob, &test_s390_arch, /*code_align=*/2,
			   /*data_align_sleb=*/0x78, "zR", /*fde_enc=*/0x04,
			   s390_cie, sizeof(s390_cie), /*init_pc=*/0x6000,
			   /*pc_range=*/0x20, s390_fde, sizeof(s390_fde));

	/* Entry at 0x6000: implicit SP = CFA - 160 from arch->sp_off */
	KUNIT_ASSERT_EQ(test, 0, eval_blob(&blob, 0x6000, &test_s390_arch, &row));
	KUNIT_EXPECT_EQ(test, row.cfa_rule, DWARF_CFI_CFA_SP);
	KUNIT_EXPECT_EQ(test, row.cfa_off, 160);
	KUNIT_EXPECT_EQ(test, row.sp_rule, DWARF_CFI_RULE_VAL_OFFSET);
	KUNIT_EXPECT_EQ(test, row.sp_off, -160);
	KUNIT_EXPECT_EQ(test, row.ra_rule, DWARF_CFI_RULE_SAME);

	/* At 0x6004: RA in r1, FP in r0 */
	KUNIT_ASSERT_EQ(test, 0, eval_blob(&blob, 0x6004, &test_s390_arch, &row));
	KUNIT_EXPECT_EQ(test, row.ra_rule, DWARF_CFI_RULE_REGISTER);
	KUNIT_EXPECT_EQ(test, row.ra_reg, 1);
	KUNIT_EXPECT_EQ(test, row.fp_rule, DWARF_CFI_RULE_REGISTER);
	KUNIT_EXPECT_EQ(test, row.fp_reg, 0);

	/* At 0x6008: SP updated via DW_CFA_val_offset_sf to CFA - 192 */
	KUNIT_ASSERT_EQ(test, 0, eval_blob(&blob, 0x6008, &test_s390_arch, &row));
	KUNIT_EXPECT_EQ(test, row.sp_rule, DWARF_CFI_RULE_VAL_OFFSET);
	KUNIT_EXPECT_EQ(test, row.sp_off, -192);

	/* At 0x600c: restored back to CIE defaults */
	KUNIT_ASSERT_EQ(test, 0, eval_blob(&blob, 0x600c, &test_s390_arch, &row));
	KUNIT_EXPECT_EQ(test, row.ra_rule, DWARF_CFI_RULE_SAME);
	KUNIT_EXPECT_EQ(test, row.ra_reg, 0);
	KUNIT_EXPECT_EQ(test, row.fp_rule, DWARF_CFI_RULE_SAME);
	KUNIT_EXPECT_EQ(test, row.fp_reg, 0);
	KUNIT_EXPECT_EQ(test, row.sp_rule, DWARF_CFI_RULE_VAL_OFFSET);
	KUNIT_EXPECT_EQ(test, row.sp_off, -160);

	build_arch_eh_blob(&blob, &test_s390_arch, /*code_align=*/2,
			   /*data_align_sleb=*/0x78, "zR", /*fde_enc=*/0x04,
			   s390_cie, sizeof(s390_cie), /*init_pc=*/0x6100,
			   /*pc_range=*/0x20, bad_val_off_fp,
			   sizeof(bad_val_off_fp));
	KUNIT_EXPECT_EQ(test, -EINVAL, eval_blob(&blob, 0x6100, &test_s390_arch, &row));

	/*
	 * Explicit DW_CFA_same_value on SP must encode REGISTER(sp_reg) so it
	 * is not conflated with the default SP == CFA (DWARF_CFI_RULE_SAME).
	 */
	{
		static const u8 same_sp_fde[] = { 0x08, 15 };

		build_arch_eh_blob(&blob, &test_s390_arch, /*code_align=*/2,
				   /*data_align_sleb=*/0x78, "zR",
				   /*fde_enc=*/0x04, s390_cie, sizeof(s390_cie),
				   /*init_pc=*/0x6200, /*pc_range=*/0x20,
				   same_sp_fde, sizeof(same_sp_fde));
		KUNIT_ASSERT_EQ(test, 0,
				eval_blob(&blob, 0x6200, &test_s390_arch, &row));
		KUNIT_EXPECT_EQ(test, row.sp_rule, DWARF_CFI_RULE_REGISTER);
		KUNIT_EXPECT_EQ(test, row.sp_reg, test_s390_arch.sp_reg);
	}

	/*
	 * Non-default CIE return column (e.g. RISC-V -msave-restore millicode
	 * using t0=x5) must be preserved as REGISTER(5) initially and after
	 * DW_CFA_same_value(5).
	 */
	{
		struct dwarf_cfi_arch rv_t0_cie_arch = test_riscv64_arch;
		static const u8 rv_cie[] = { 0x0c, 2, 0 };
		static const u8 rv_t0_fde[] = {
			0x42, 0x80 | 5, 2,	/* +2: offset t0(5) at cfa-8 */
			0x42, 0x08, 5,		/* +4: DW_CFA_same_value t0(5) */
		};

		rv_t0_cie_arch.ra_reg = 5;
		build_arch_eh_blob(&blob, &rv_t0_cie_arch, /*code_align=*/1,
				   /*data_align_sleb=*/0x7c, "zR",
				   /*fde_enc=*/0x04, rv_cie, sizeof(rv_cie),
				   /*init_pc=*/0x6300, /*pc_range=*/0x20,
				   rv_t0_fde, sizeof(rv_t0_fde));

		KUNIT_ASSERT_EQ(test, 0,
				eval_blob(&blob, 0x6300, &test_riscv64_arch, &row));
		KUNIT_EXPECT_EQ(test, row.ra_rule, DWARF_CFI_RULE_REGISTER);
		KUNIT_EXPECT_EQ(test, row.ra_reg, 5);

		KUNIT_ASSERT_EQ(test, 0,
				eval_blob(&blob, 0x6302, &test_riscv64_arch, &row));
		KUNIT_EXPECT_EQ(test, row.ra_rule, DWARF_CFI_RULE_OFFSET);
		KUNIT_EXPECT_EQ(test, row.ra_off, -8);

		KUNIT_ASSERT_EQ(test, 0,
				eval_blob(&blob, 0x6304, &test_riscv64_arch, &row));
		KUNIT_EXPECT_EQ(test, row.ra_rule, DWARF_CFI_RULE_REGISTER);
		KUNIT_EXPECT_EQ(test, row.ra_reg, 5);
	}
}

static void test_cfi_security_rejections(struct kunit *test)
{
	/* 1. Arbitrary DW_CFA_def_cfa_expression must be rejected */
	static const u8 expr_insns[] = { 0x0f, 0x01, 0x57 };
	/* 2. Arbitrary DW_CFA_expression on RA (rip=16) must be rejected */
	static const u8 ra_expr_insns[] = { 0x10, 16, 2, 0x76, 0x00 };
	/* 3. Excessive remember_state nesting (> 4) must be rejected */
	static const u8 deep_state_insns[] = { 0x0a, 0x0a, 0x0a, 0x0a, 0x0a };
	/* 4. DW_CFA_set_loc must be rejected */
	static const u8 set_loc_insns[] = { 0x01, 0, 0, 0, 0, 0, 0, 0, 0 };
	/* 7. 5-byte SLEB128 outside s32 range (5th byte 0x08 / 0x77) must return -EOVERFLOW */
	static const u8 sleb_pos_ovf[] = { 0x13, 0x80, 0x80, 0x80, 0x80, 0x08 };
	static const u8 sleb_neg_ovf[] = { 0x13, 0x80, 0x80, 0x80, 0x80, 0x77 };
	/* 8. DW_CFA_def_cfa_offset after indirect CFA expression must return -EINVAL */
	static const u8 def_off_after_ind[] = { 0x0f, 3, 0x76, 0x58, 0x06, 0x0e, 16 };
	struct test_eh_blob blob;
	struct dwarf_cfi_row row;

	build_test_eh_blob(&blob, "zR", 0x04, 0x3000, 0x20,
			   expr_insns, sizeof(expr_insns));
	KUNIT_EXPECT_EQ(test, -EINVAL, eval_blob(&blob, 0x3004, &test_x86_64_arch, &row));

	build_test_eh_blob(&blob, "zR", 0x04, 0x3000, 0x20,
			   ra_expr_insns, sizeof(ra_expr_insns));
	KUNIT_EXPECT_EQ(test, -EINVAL, eval_blob(&blob, 0x3004, &test_x86_64_arch, &row));

	build_test_eh_blob(&blob, "zR", 0x04, 0x3000, 0x20,
			   deep_state_insns, sizeof(deep_state_insns));
	KUNIT_EXPECT_EQ(test, -EINVAL, eval_blob(&blob, 0x3004, &test_x86_64_arch, &row));

	build_test_eh_blob(&blob, "zR", 0x04, 0x3000, 0x20,
			   set_loc_insns, sizeof(set_loc_insns));
	KUNIT_EXPECT_EQ(test, -EINVAL, eval_blob(&blob, 0x3004, &test_x86_64_arch, &row));

	/* 5. DW_EH_PE_indirect (0x80) in CIE 'R' encoding must be rejected */
	build_test_eh_blob(&blob, "zR", /*fde_enc=*/0x80 | 0x04,
			   /*init_pc=*/0x3000, /*pc_range=*/0x20,
			   /*fde_insns=*/NULL, /*fde_insns_len=*/0);
	KUNIT_EXPECT_EQ(test, -EINVAL, eval_blob(&blob, 0x3004, &test_x86_64_arch, &row));

	/* 6. Out-of-bounds FDE pointers (fde >= eh_end or fde < eh_start) must not underflow */
	build_test_eh_blob(&blob, "zR", /*fde_enc=*/0x04, /*init_pc=*/0x3000,
			   /*pc_range=*/0x20, /*fde_insns=*/NULL,
			   /*fde_insns_len=*/0);
	memset(&row, 0, sizeof(row));
	KUNIT_EXPECT_EQ(test, -EINVAL,
			dwarf_cfi_eval_fde_kmem(blob.buf + blob.total_len + 64, blob.buf,
						blob.buf + blob.total_len, 0x3004,
						&test_x86_64_arch, &row));
	KUNIT_EXPECT_EQ(test, -EINVAL,
			dwarf_cfi_eval_fde_kmem(blob.buf + blob.total_len, blob.buf,
						blob.buf + blob.total_len, 0x3004,
						&test_x86_64_arch, &row));
	KUNIT_EXPECT_EQ(test, -EINVAL,
			dwarf_cfi_eval_fde_kmem(blob.buf, blob.buf + 8,
						blob.buf + blob.total_len, 0x3004,
						&test_x86_64_arch, &row));

	build_test_eh_blob(&blob, "zR", 0x04, 0x3000, 0x20,
			   sleb_pos_ovf, sizeof(sleb_pos_ovf));
	KUNIT_EXPECT_EQ(test, -EOVERFLOW, eval_blob(&blob, 0x3004, &test_x86_64_arch, &row));

	build_test_eh_blob(&blob, "zR", 0x04, 0x3000, 0x20,
			   sleb_neg_ovf, sizeof(sleb_neg_ovf));
	KUNIT_EXPECT_EQ(test, -EOVERFLOW, eval_blob(&blob, 0x3004, &test_x86_64_arch, &row));

	build_test_eh_blob(&blob, "zR", 0x04, 0x3000, 0x20,
			   def_off_after_ind, sizeof(def_off_after_ind));
	KUNIT_EXPECT_EQ(test, -EINVAL, eval_blob(&blob, 0x3004, &test_x86_64_arch, &row));

	/*
	 * 9. Slow-path DW_EH_PE_sdata4 (0x0b) FDE pc_range with bit 31 set
	 * (0xffffffe0) must be decoded unsigned rather than sign-extending to
	 * 0xffffffffffffffe0 on 64-bit platforms.
	 */
#ifdef CONFIG_64BIT
	build_test_eh_blob(&blob, "zR", /*fde_enc=*/0x0b,
			   /*init_pc=*/0x10, /*pc_range=*/0xffffffe0UL,
			   /*fde_insns=*/NULL, /*fde_insns_len=*/0);
	KUNIT_EXPECT_EQ(test, -ENOENT, eval_blob(&blob, 0x100000000UL, &test_x86_64_arch, &row));
#endif

	/* 10. DW_EH_PE_datarel in CIE 'R' encoding must be rejected */
	build_test_eh_blob(&blob, "zR", /*fde_enc=*/0x3b,
			   /*init_pc=*/0x3000, /*pc_range=*/0x20,
			   /*fde_insns=*/NULL, /*fde_insns_len=*/0);
	KUNIT_EXPECT_EQ(test, -EINVAL, eval_blob(&blob, 0x3004, &test_x86_64_arch, &row));

	/* 11. CIE return column aliasing arch->sp_reg or arch->fp_reg must be rejected */
	{
		struct dwarf_cfi_arch alias_arch = test_x86_64_arch;
		static const u8 cie_insns[] = { 0x0c, 7, 8 };

		alias_arch.ra_reg = test_x86_64_arch.sp_reg;
		build_arch_eh_blob(&blob, &alias_arch, /*code_align=*/1,
				   /*data_align_sleb=*/0x78, "zR",
				   /*fde_enc=*/0x04, cie_insns, sizeof(cie_insns),
				   /*init_pc=*/0x3000, /*pc_range=*/0x20,
				   /*fde_insns=*/NULL, /*fde_insns_len=*/0);
		KUNIT_EXPECT_EQ(test, -EINVAL,
				eval_blob(&blob, 0x3004, &test_x86_64_arch, &row));

		alias_arch.ra_reg = test_x86_64_arch.fp_reg;
		build_arch_eh_blob(&blob, &alias_arch, /*code_align=*/1,
				   /*data_align_sleb=*/0x78, "zR",
				   /*fde_enc=*/0x04, cie_insns, sizeof(cie_insns),
				   /*init_pc=*/0x3000, /*pc_range=*/0x20,
				   /*fde_insns=*/NULL, /*fde_insns_len=*/0);
		KUNIT_EXPECT_EQ(test, -EINVAL,
				eval_blob(&blob, 0x3004, &test_x86_64_arch, &row));
	}

	/* 12. CIE 'P' augmentation with DW_EH_PE_omit (0xff) must skip 0 bytes and succeed */
	{
		u8 *p;
		size_t fde_start;

		memset(&blob, 0, sizeof(blob));
		p = blob.buf;
		/*
		 * CIE: len(4), id=0(4), ver=1, "zPR\0", code=1, data=-8, ra=16,
		 * aug_len=2, P=0xff, R=0x04, def_cfa(7,8), offset(16,1)
		 */
		p += 4;
		put_unaligned((u32)0, (u32 *)p);
		p += 4;
		*p++ = 1;
		memcpy(p, "zPR", 4);
		p += 4;
		*p++ = 1;
		*p++ = 0x78;
		*p++ = 16;
		*p++ = 2;	/* aug_len */
		*p++ = 0xff;	/* 'P': DW_EH_PE_omit */
		*p++ = 0x04;	/* 'R': DW_EH_PE_udata8 */
		*p++ = 0x0c;
		*p++ = 7;
		*p++ = 8;
		*p++ = 0x80 | 16;
		*p++ = 1;
		while ((p - blob.buf) & 3)
			*p++ = 0;
		put_unaligned((u32)((p - blob.buf) - 4), (u32 *)blob.buf);

		/* FDE */
		fde_start = p - blob.buf;
		blob.fde_off = fde_start;
		p += 4;
		put_unaligned((u32)(p - blob.buf), (u32 *)p);
		p += 4;
		put_unaligned((u64)0x3800, (u64 *)p);
		p += 8;
		put_unaligned((u64)0x20, (u64 *)p);
		p += 8;
		*p++ = 0;	/* fde aug_len */
		while ((p - blob.buf) & 3)
			*p++ = 0;
		put_unaligned((u32)((p - blob.buf) - fde_start - 4),
			      (u32 *)(blob.buf + fde_start));
		blob.total_len = p - blob.buf;

		KUNIT_ASSERT_EQ(test, 0,
				eval_blob(&blob, 0x3804, &test_x86_64_arch, &row));
		KUNIT_EXPECT_EQ(test, row.cfa_rule, DWARF_CFI_CFA_SP);
		KUNIT_EXPECT_EQ(test, row.cfa_off, 8);
		KUNIT_EXPECT_EQ(test, row.ra_rule, DWARF_CFI_RULE_OFFSET);
		KUNIT_EXPECT_EQ(test, row.ra_off, -8);
	}

	/* 13. High DW_EH_PE_udata8 value (>= 0xffffffff80000000) overflows ws == 4 */
	{
		static const u8 cie_insns[] = { 0x0c, 4, 4 };

		build_arch_eh_blob(&blob, &test_i386_arch, /*code_align=*/1,
				   /*data_align_sleb=*/0x7c, "zR",
				   /*fde_enc=*/0x04, cie_insns,
				   sizeof(cie_insns), /*init_pc=*/0x3000,
				   /*pc_range=*/0x20, /*fde_insns=*/NULL,
				   /*fde_insns_len=*/0);
		put_unaligned(0xffffffff80000000ULL,
			      (u64 *)(blob.buf + blob.fde_off + 8));
		KUNIT_EXPECT_EQ(test, -EOVERFLOW,
				eval_blob(&blob, 0x80000004UL, &test_i386_arch,
					  &row));
	}

	/* 14. 32-bit FDE range wrapping past U32_MAX is rejected on ws == 4 */
	{
		static const u8 cie_insns[] = { 0x0c, 4, 4 };

		build_arch_eh_blob(&blob, &test_i386_arch, /*code_align=*/1,
				   /*data_align_sleb=*/0x7c, "zR",
				   /*fde_enc=*/0x03, cie_insns,
				   sizeof(cie_insns), /*init_pc=*/0xfffff000UL,
				   /*pc_range=*/0x2000, /*fde_insns=*/NULL,
				   /*fde_insns_len=*/0);
		KUNIT_EXPECT_EQ(test, -EINVAL,
				eval_blob(&blob, 0xfffff004UL, &test_i386_arch,
					  &row));
	}
}

static void test_cfi_eh_frame_hdr_lookup(struct kunit *test)
{
	const struct dwarf_cfi_arch native_arch = {
		.ws	= sizeof(unsigned long),
		.sp_reg	= 7,
		.fp_reg	= 6,
		.ra_reg	= 16,
	};
	static const u8 cie_insns[] = { 0x0c, 7, sizeof(unsigned long) };
	static const u8 fde1_insns[] = { 0x0e, 16 };
	static const u8 fde2_insns[] = { 0x0e, 32 };
	struct eh_hdr_fixture {
		u8 hdr[32];
		u8 eh[512];
	} *fix;
	struct test_eh_blob b1, b2;
	struct dwarf_cfi_row row;
	unsigned long base, hdr_base;
	size_t eh_len, fde2_len;
	u8 *tbl;

	fix = kunit_kzalloc(test, sizeof(*fix), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fix);

	hdr_base = (unsigned long)fix->hdr;
	base = (unsigned long)fix->eh;
	build_arch_eh_blob(&b1, &native_arch, /*code_align=*/1,
			   /*data_align_sleb=*/0x78, "zR", /*fde_enc=*/0x00,
			   cie_insns, sizeof(cie_insns), base + 0x100, 0x20,
			   fde1_insns, sizeof(fde1_insns));
	build_arch_eh_blob(&b2, &native_arch, /*code_align=*/1,
			   /*data_align_sleb=*/0x78, "zR", /*fde_enc=*/0x00,
			   cie_insns, sizeof(cie_insns), base + 0x200, 0x30,
			   fde2_insns, sizeof(fde2_insns));

	memcpy(fix->eh, b1.buf, b1.total_len);
	fde2_len = b2.total_len - b2.fde_off;
	memcpy(fix->eh + b1.total_len, b2.buf + b2.fde_off, fde2_len);
	/* Point second FDE's CIE_pointer back to the shared CIE at offset 0 */
	put_unaligned((u32)(b1.total_len + 4),
		      (u32 *)(fix->eh + b1.total_len + 4));
	eh_len = b1.total_len + fde2_len + 4;

	/* 1. Version-1 .eh_frame_hdr with DW_EH_PE_datarel | DW_EH_PE_sdata4 */
	fix->hdr[0] = 1;
	fix->hdr[1] = 0x1b; /* DW_EH_PE_pcrel | DW_EH_PE_sdata4 */
	fix->hdr[2] = 0x03; /* DW_EH_PE_udata4 */
	fix->hdr[3] = 0x3b; /* DW_EH_PE_datarel | DW_EH_PE_sdata4 */
	put_unaligned((s32)(base - (hdr_base + 4)), (s32 *)(fix->hdr + 4));
	put_unaligned((u32)2, (u32 *)(fix->hdr + 8));
	tbl = fix->hdr + 12;
	put_unaligned((s32)((base + 0x100) - hdr_base), (s32 *)(tbl + 0));
	put_unaligned((s32)((base + b1.fde_off) - hdr_base), (s32 *)(tbl + 4));
	put_unaligned((s32)((base + 0x200) - hdr_base), (s32 *)(tbl + 8));
	put_unaligned((s32)((base + b1.total_len) - hdr_base), (s32 *)(tbl + 12));

	memset(&row, 0, sizeof(row));
	KUNIT_ASSERT_EQ(test, 0,
			dwarf_cfi_unwind_eh_frame_hdr(fix->hdr, 28, fix->eh,
						      fix->eh + eh_len,
						      base + 0x100,
						      &native_arch, &row));
	KUNIT_EXPECT_EQ(test, row.cfa_rule, DWARF_CFI_CFA_SP);
	KUNIT_EXPECT_EQ(test, row.cfa_off, 16);

	memset(&row, 0, sizeof(row));
	KUNIT_ASSERT_EQ(test, 0,
			dwarf_cfi_unwind_eh_frame_hdr(fix->hdr, 28, fix->eh,
						      fix->eh + eh_len,
						      base + 0x210,
						      &native_arch, &row));
	KUNIT_EXPECT_EQ(test, row.cfa_off, 32);

	/* Before first FDE, gap between FDEs, and exclusive end of last FDE */
	KUNIT_EXPECT_EQ(test, -ENOENT,
			dwarf_cfi_unwind_eh_frame_hdr(fix->hdr, 28, fix->eh,
						      fix->eh + eh_len,
						      base + 0x0ff,
						      &native_arch, &row));
	KUNIT_EXPECT_EQ(test, -ENOENT,
			dwarf_cfi_unwind_eh_frame_hdr(fix->hdr, 28, fix->eh,
						      fix->eh + eh_len,
						      base + 0x150,
						      &native_arch, &row));
	KUNIT_EXPECT_EQ(test, -ENOENT,
			dwarf_cfi_unwind_eh_frame_hdr(fix->hdr, 28, fix->eh,
						      fix->eh + eh_len,
						      base + 0x230,
						      &native_arch, &row));

	/* 2. Version-1 .eh_frame_hdr with DW_EH_PE_pcrel | DW_EH_PE_sdata4 */
	fix->hdr[3] = 0x1b;
	put_unaligned((s32)((base + 0x100) - (unsigned long)(tbl + 0)),
		      (s32 *)(tbl + 0));
	put_unaligned((s32)((base + b1.fde_off) - (unsigned long)(tbl + 4)),
		      (s32 *)(tbl + 4));
	put_unaligned((s32)((base + 0x200) - (unsigned long)(tbl + 8)),
		      (s32 *)(tbl + 8));
	put_unaligned((s32)((base + b1.total_len) - (unsigned long)(tbl + 12)),
		      (s32 *)(tbl + 12));

	memset(&row, 0, sizeof(row));
	KUNIT_ASSERT_EQ(test, 0,
			dwarf_cfi_unwind_eh_frame_hdr(fix->hdr, 28, fix->eh,
						      fix->eh + eh_len,
						      base + 0x110,
						      &native_arch, &row));
	KUNIT_EXPECT_EQ(test, row.cfa_off, 16);

	memset(&row, 0, sizeof(row));
	KUNIT_ASSERT_EQ(test, 0,
			dwarf_cfi_unwind_eh_frame_hdr(fix->hdr, 28, fix->eh,
						      fix->eh + eh_len,
						      base + 0x22f,
						      &native_arch, &row));
	KUNIT_EXPECT_EQ(test, row.cfa_off, 32);

	/* 3. Unsupported .eh_frame_hdr version is rejected */
	fix->hdr[0] = 2;
	KUNIT_EXPECT_EQ(test, -EINVAL,
			dwarf_cfi_unwind_eh_frame_hdr(fix->hdr, 28, fix->eh,
						      fix->eh + eh_len,
						      base + 0x100,
						      &native_arch, &row));
}

static struct kunit_case dwarf_cfi_test_cases[] = {
	KUNIT_CASE(test_cfi_sp_and_ignored_gprs),
	KUNIT_CASE(test_cfi_fp_and_remember_restore),
	KUNIT_CASE(test_cfi_drap_realigned_frame),
	KUNIT_CASE(test_cfi_indirect_plus_uconst),
	KUNIT_CASE(test_cfi_sigreturn_frame),
	KUNIT_CASE(test_cfi_arm64_pac_and_riscv_leaf),
	KUNIT_CASE(test_cfi_val_offset_and_register),
	KUNIT_CASE(test_cfi_security_rejections),
	KUNIT_CASE(test_cfi_eh_frame_hdr_lookup),
	{}
};

static struct kunit_suite dwarf_cfi_test_suite = {
	.name = "unwind_dwarf_cfi",
	.test_cases = dwarf_cfi_test_cases,
};

kunit_test_suites(&dwarf_cfi_test_suite);

MODULE_DESCRIPTION("KUnit tests for Minimal DWARF CFI unwinder");
MODULE_LICENSE("GPL");
