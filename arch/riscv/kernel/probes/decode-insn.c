// SPDX-License-Identifier: GPL-2.0+

#include <linux/kernel.h>
#include <linux/kprobes.h>
#include <linux/module.h>
#include <linux/kallsyms.h>
#include <linux/bug.h>
#include <asm/sections.h>

#include "decode-insn.h"
#include "simulate-insn.h"

/*
 * Can insn sit between the lr and the sc of a constrained LR/SC sequence?
 * The ISA allows base integer instructions there, except loads, stores,
 * JALR, FENCE, SYSTEM, backward jumps and taken backward branches, plus
 * their compressed forms. Backward branches are allowed on the exit path.
 */
static bool __kprobes riscv_insn_is_lrsc_body(u32 insn)
{
	u32 funct3;

	if (GET_INSN_LENGTH(insn) == 2) {
		switch (insn & RVC_INSN_OPCODE_MASK) {
		case RVC_OPCODE_C0:
			/* c.addi4spn; the rest of the quadrant is loads and stores */
			/*
			 * 0x0000 is illegal instruction, shouldn't encounter it in the
			 * reachable code but worth to check to be on the safe side
			 */
			return (insn & RVC_INSN_FUNCT3_MASK) == 0 && insn != 0;
		case RVC_OPCODE_C1:
			/* Arithmetic, c.j, c.jal and branches, bit 12 is the offset sign */
			if (riscv_insn_is_c_j(insn) || riscv_insn_is_c_jal(insn))
				return !(insn & BIT(12));
			return true;
		case RVC_OPCODE_C2:
			funct3 = (insn & RVC_INSN_FUNCT3_MASK) >> RVC_INSN_FUNCT3_OPOFF;
			if (funct3 == 0)	/* c.slli */
				return true;
			if (funct3 == 4)	/* c.mv, c.add, but not c.jr, c.jalr, c.ebreak */
				return !riscv_insn_is_c_jr(insn) &&
				       !riscv_insn_is_c_jalr(insn) &&
				       !riscv_insn_is_c_ebreak(insn);
			return false;	/* stack loads and stores */
		}
		return false;
	}

	switch (insn & RV_INSN_OPCODE_MASK) {
	case RVG_OPCODE_OP_IMM:
	case RVG_OPCODE_OP_IMM_32:
	case RVG_OPCODE_LUI:
	case RVG_OPCODE_AUIPC:
	case RVG_OPCODE_BRANCH:
		return true;
	case RVG_OPCODE_OP:
	case RVG_OPCODE_OP_32:
		/* funct7 0 or 0x20 is base I; anything else is M, B or another extension */
		return !((insn & RV_INSN_FUNCT7_MASK) & ~(0x20U << RV_INSN_FUNCT7_OPOFF));
	case RVG_OPCODE_JAL:
		/* forward only, bit 31 is the offset sign */
		return !(insn & BIT(31));
	}
	return false;
}

/* 32-bit Branch Offset (B-Type Format) */
static inline s32 riscv_get_branch_offset(u32 insn)
{
	return RV_EXTRACT_BTYPE_IMM(insn);
}

/* 32-bit Jump and Link Offset (J-Type Format) */
static inline s32 riscv_get_jal_offset(u32 insn)
{
	return RV_EXTRACT_JTYPE_IMM(insn);
}

/* Compressed Branch Offset (CB-Type Format) */
static inline s32 riscv_get_c_branch_offset(u16 insn)
{
	return RVC_EXTRACT_BTYPE_IMM(insn);
}

/* Compressed Jump Offset (CJ-Type Format) */
static inline s32 riscv_get_c_jal_offset(u16 insn)
{
	return RVC_EXTRACT_JTYPE_IMM(insn);
}

/*
 * Does the instruction at the start of buf lie inside a constrained LR/SC
 * sequence? Such a sequence holds at most RISCV_LRSC_MAX_BODY instructions
 * including the lr and the sc, all from the set above, see comment for the
 * riscv_insn_is_lrsc_body. Walk forward from the
 * probed instruction: reaching an sc through permitted instructions only
 * means the probe sits in the body; anything else, including an lr that
 * opens a new sequence, means it does not. The walk stops at the end of
 * buf, so a short buffer only makes the answer more permissive.
 * Backward branch targets ignored - if it is before LR, this branch is legal;
 * if it is not, following SC would be in unconstrained LR/SC loop and this is
 * unsupported.
 * Only reachable instructions read, all these addresses should be accessible
 */
bool __kprobes riscv_probe_in_lrsc_body(const u16 *buf, size_t len)
{
	bool reachable_idx[RISCV_LRSC_SCAN_BYTES / 2] = { false };
	int idx = -1;

	reachable_idx[0] = true; /* instruction at idx 0 is reachable */
	len = min(len, RISCV_LRSC_SCAN_BYTES);

	if (len < 4) /* SC is 32 bit instruction */
		return false;

	for (;;) {
		s32 imm;

		/* find next nearest reachable idx */
		while (++idx < ARRAY_SIZE(reachable_idx) && !reachable_idx[idx])
			;
		if (idx >= ARRAY_SIZE(reachable_idx))
			return false;

		/* fetch full instruction, 16 or 32 bit */
		size_t off = idx * 2; /* buffer offset in bytes */
		u32 insn = buf[idx];
		size_t insn_len = GET_INSN_LENGTH(insn);

		if (insn_len == 4) {
			if (off + 4 > len)
				return false;
			insn |= (u32)buf[idx + 1] << 16;
		}

		/* Validate current instruction */
		/* If we hit an SC, the forward path successfully completes the atomic block */
		if (riscv_insn_is_sc(insn))
			return true;

		if (idx == 0) {
			if (!riscv_insn_is_lr(insn) && !riscv_insn_is_lrsc_body(insn))
				return false;
		} else {
			if (!riscv_insn_is_lrsc_body(insn))
				return false;
		}

		/* Control Flow Graph Tracking: mark next reachable positions */
		if (riscv_insn_is_c_branch(insn) || riscv_insn_is_branch(insn)) {
			if (insn_len == 2)
				imm = riscv_get_c_branch_offset(insn);
			else
				imm = riscv_get_branch_offset(insn);

			size_t target_off = off + imm;

			if (imm > 0 && target_off < len)
				reachable_idx[target_off / 2] = true;
			if (off + insn_len < len)
				reachable_idx[(off + insn_len) / 2] = true;
		} else if (riscv_insn_is_c_jal(insn) || riscv_insn_is_c_j(insn) ||
			   riscv_insn_is_jal(insn)) {
			if (insn_len == 2)
				imm = riscv_get_c_jal_offset(insn);
			else
				imm = riscv_get_jal_offset(insn);

			size_t target_off = off + imm;

			if (imm > 0 && target_off < len)
				reachable_idx[target_off / 2] = true;
		} else {
			if (off + insn_len < len)
				reachable_idx[(off + insn_len) / 2] = true;
		}
	}

	unreachable();
}

/* Return:
 *   INSN_REJECTED     If instruction is one not allowed to kprobe,
 *   INSN_GOOD_NO_SLOT If instruction is supported but doesn't use its slot.
 */
enum probe_insn __kprobes
riscv_probe_decode_insn(probe_opcode_t *addr, struct arch_probe_insn *api)
{
	probe_opcode_t insn = *addr;

	/*
	 * Reject instructions list:
	 */
	RISCV_INSN_REJECTED(system,		insn);
	RISCV_INSN_REJECTED(fence,		insn);

	/*
	 * Simulate instructions list:
	 * TODO: the REJECTED ones below need to be implemented
	 */
#ifdef CONFIG_RISCV_ISA_C
	RISCV_INSN_REJECTED(c_ebreak,		insn);

	RISCV_INSN_SET_SIMULATE(c_j,		insn);
	RISCV_INSN_SET_SIMULATE(c_jr,		insn);
	RISCV_INSN_SET_SIMULATE(c_jalr,		insn);
	RISCV_INSN_SET_SIMULATE(c_jal,		insn);
	RISCV_INSN_SET_SIMULATE(c_beqz,		insn);
	RISCV_INSN_SET_SIMULATE(c_bnez,		insn);
#endif

	RISCV_INSN_SET_SIMULATE(jal,		insn);
	RISCV_INSN_SET_SIMULATE(jalr,		insn);
	RISCV_INSN_SET_SIMULATE(auipc,		insn);
	RISCV_INSN_SET_SIMULATE(branch,		insn);

	return INSN_GOOD;
}
