// SPDX-License-Identifier: BSD-2-Clause
/*
 *
 * Copyright (c) 2025 SiFive Inc.
 *
 * Authors:
 *   Nylon Chen <nylon.chen@sifive.com>
 *   Zong Li <zong.li@sifive.com>
 */

#include <linux/bitfield.h>
#include <linux/errno.h>
#include <linux/log2.h>
#include <linux/sched.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#include <asm/csr.h>
#include <asm/insn.h>
#include <asm/ptrace.h>
#include <asm/vector.h>

/* Fields of the vector load/store instructions */
#define V_VD(insn)		RV_X(insn, 7, 5)
#define V_WIDTH(insn)		RV_X(insn, 12, 3)
#define V_RS1(insn)		RV_X(insn, 15, 5)
#define V_RS2(insn)		RV_X(insn, 20, 5)
#define V_VS2(insn)		RV_X(insn, 20, 5)
#define V_UMOP(insn)		RV_X(insn, 20, 5)
#define V_VM(insn)		RV_X(insn, 25, 1)
#define V_MOP(insn)		RV_X(insn, 26, 2)
#define V_MEW(insn)		RV_X(insn, 28, 1)
#define V_NF(insn)		RV_X(insn, 29, 3)

#define V_MOP_UNIT_STRIDE	0
#define V_MOP_INDEXED_UNORDERED	1
#define V_MOP_STRIDED		2
#define V_MOP_INDEXED_ORDERED	3

/* lumop/sumop, only for V_MOP_UNIT_STRIDE */
#define V_UMOP_NORMAL		0
#define V_UMOP_WHOLE_REG	8
#define V_UMOP_FAULT_ONLY_FIRST	16

/*
 * VLEN_MAX defines the maximum vector length supported by the emulator.
 * The mask array size must be at least VLEN_MAX / 8 bytes to hold v0 mask.
 * Current hardware implementations typically have VLEN of 128-1024 bits.
 * We use 4096 bits (512 bytes) as a reasonable upper bound that covers
 * known implementations while keeping stack usage manageable.
 */
#define VLEN_MAX 4096

struct v_ldst {
	ulong base;		/* rs1 */
	ulong stride;		/* bytes between elements, unless indexed */
	ulong vl;		/* number of elements */
	ulong vlenb;
	ulong vd;		/* first data register */
	ulong vs2;		/* first index register, if indexed */
	ulong len;		/* bytes per data element */
	ulong index_len;	/* bytes per index element, if indexed */
	ulong nf;		/* fields per segment */
	ulong emul;		/* registers per field */
	bool indexed;
	bool fault_only_first;
	bool masked;
	u8 mask[VLEN_MAX / 8];
};

/* The slot of x0 in pt_regs holds epc, so x0 must be special-cased. */
static ulong get_gpr(struct pt_regs *regs, ulong reg)
{
	return reg ? ((ulong *)regs)[reg] : 0;
}

/*
 * save_user_vstate - Move the user's vector state from hardware to memory.
 *
 * The emulators only work on the saved state, which is loaded back to hardware
 * on return to userspace. Do not hold on to the vector context meanwhile, as
 * accessing user memory may sleep.
 */
static void save_user_vstate(struct pt_regs *regs)
{
	get_cpu_vector_context();
	riscv_v_vstate_save(&current->thread.vstate, regs);
	riscv_v_vstate_set_restore(current, regs);
	put_cpu_vector_context();
}

/*
 * vreg_ptr - Locate bytes of a vector register in the saved user context.
 *
 * Registers are accessed in current->thread.vstate.datap, see
 * save_user_vstate().
 *
 * The instruction is read back from user memory after the trap, so it may not
 * be the one the hardware decoded. Never trust it to stay within v0-v31.
 */
static u8 *vreg_ptr(ulong vlenb, ulong which, ulong pos, ulong size)
{
	u8 *vdata = current->thread.vstate.datap;
	ulong offset = which * vlenb + pos;

	if (!vdata || offset + size > 32 * vlenb)
		return NULL;

	return vdata + offset;
}

/* set_vreg - Write bytes into a vector register at a specific position. */
static bool set_vreg(ulong vlenb, ulong which, ulong pos, ulong size,
		     const u8 *bytes)
{
	u8 *reg = vreg_ptr(vlenb, which, pos, size);

	if (!reg)
		return false;

	memcpy(reg, bytes, size);
	return true;
}

/* get_vreg - Read bytes from a vector register at a specific position. */
static bool get_vreg(ulong vlenb, ulong which, ulong pos, ulong size, void *bytes)
{
	const u8 *reg = vreg_ptr(vlenb, which, pos, size);

	if (!reg)
		return false;

	memcpy(bytes, reg, size);
	return true;
}

/*
 * decode_v_ldst - Decode a vector load/store and fetch its operands.
 *
 * Return false if @insn is not a valid vector memory access with major opcode
 * @opcode, or cannot be emulated.
 */
static bool decode_v_ldst(struct pt_regs *regs, ulong insn, ulong opcode,
			  struct v_ldst *op)
{
	struct __riscv_v_ext_state *vstate = &current->thread.vstate;
	ulong vsew = FIELD_GET(VTYPE_VSEW, vstate->vtype);
	ulong vlmul = FIELD_GET(VTYPE_VLMUL, vstate->vtype);
	ulong eew = V_WIDTH(insn) & 3;		/* log2 of the encoded bytes */

	if ((insn & __INSN_OPCODE_MASK) != opcode || V_MEW(insn))
		return false;

	/* Elements are at most 64 bits, the callers size their buffers for that */
	if (vsew > 3)
		return false;

	op->base = get_gpr(regs, V_RS1(insn));
	op->vl = vstate->vl;
	op->vlenb = vstate->vlenb;
	op->vd = V_VD(insn);
	op->vs2 = V_VS2(insn);
	op->len = 1UL << eew;
	op->nf = V_NF(insn) + 1;
	op->masked = !V_VM(insn);
	op->indexed = false;
	op->fault_only_first = false;

	/* EMUL = EEW / SEW * LMUL, a fractional EMUL takes a full register */
	vlmul = (vlmul + eew - vsew) & 7;

	switch (V_MOP(insn)) {
	case V_MOP_UNIT_STRIDE:
		switch (V_UMOP(insn)) {
		case V_UMOP_NORMAL:
			break;
		case V_UMOP_FAULT_ONLY_FIRST:
			if (opcode != RVV_OPCODE_VL)
				return false;
			op->fault_only_first = true;
			break;
		case V_UMOP_WHOLE_REG:
			/* nf is the number of registers, vl is ignored */
			if (op->masked || !is_power_of_2(op->nf))
				return false;
			op->vl = (op->nf * op->vlenb) >> eew;
			op->nf = 1;
			break;
		default:
			return false;
		}
		op->stride = op->nf * op->len;
		break;
	case V_MOP_STRIDED:
		op->stride = get_gpr(regs, V_RS2(insn));
		break;
	case V_MOP_INDEXED_UNORDERED:
	case V_MOP_INDEXED_ORDERED:
		/* The encoded width is that of the index, data uses SEW and LMUL */
		op->indexed = true;
		op->index_len = op->len;
		op->len = 1UL << vsew;
		vlmul = FIELD_GET(VTYPE_VLMUL, vstate->vtype);
		break;
	}

	op->emul = vlmul & 4 ? 1 : 1UL << vlmul;

	/* No instruction operates on more than 8 * vlenb elements. */
	if (op->vlenb > sizeof(op->mask) || op->vl > 8 * op->vlenb)
		return false;

	return !op->masked || get_vreg(op->vlenb, 0, 0, op->vlenb, op->mask);
}

static bool element_is_active(const struct v_ldst *op, ulong i)
{
	return !op->masked || ((op->mask[i / 8] >> (i % 8)) & 1);
}

static bool element_addr(const struct v_ldst *op, ulong i, ulong *addr)
{
	u64 index = 0;

	if (!op->indexed) {
		*addr = op->base + i * op->stride;
		return true;
	}

	if (!get_vreg(op->vlenb, op->vs2, i * op->index_len, op->index_len, &index))
		return false;

	*addr = op->base + index;
	return true;
}

int misaligned_v_ld_emulator(struct pt_regs *regs, unsigned long insn)
{
	struct __riscv_v_ext_state *vstate = &current->thread.vstate;
	u8 bytes[8 * sizeof(u64)];
	struct v_ldst op;
	ulong addr;

	save_user_vstate(regs);

	if (!decode_v_ldst(regs, insn, RVV_OPCODE_VL, &op))
		return -EINVAL;

	for (ulong i = vstate->vstart; i < op.vl; i++) {
		if (!element_is_active(&op, i))
			continue;

		if (!element_addr(&op, i, &addr))
			return -EINVAL;

		vstate->vstart = i;

		if (copy_from_user(bytes, (u8 __user *)addr, op.nf * op.len)) {
			/*
			 * Past element 0, a fault-only-first load trims vl to
			 * the elements loaded so far instead of raising the
			 * fault.
			 */
			if (!op.fault_only_first || i == 0)
				return -EFAULT;
			vstate->vl = i;
			break;
		}

		for (ulong seg = 0; seg < op.nf; seg++) {
			if (!set_vreg(op.vlenb, op.vd + seg * op.emul, i * op.len,
				      op.len, &bytes[seg * op.len]))
				return -EINVAL;
		}
	}

	vstate->vstart = 0;
	regs->epc += INSN_LEN(insn);

	return 0;
}

int misaligned_v_st_emulator(struct pt_regs *regs, unsigned long insn)
{
	struct __riscv_v_ext_state *vstate = &current->thread.vstate;
	u8 bytes[8 * sizeof(u64)];
	struct v_ldst op;
	ulong addr;

	save_user_vstate(regs);

	if (!decode_v_ldst(regs, insn, RVV_OPCODE_VS, &op))
		return -EINVAL;

	for (ulong i = vstate->vstart; i < op.vl; i++) {
		if (!element_is_active(&op, i))
			continue;

		if (!element_addr(&op, i, &addr))
			return -EINVAL;

		for (ulong seg = 0; seg < op.nf; seg++) {
			if (!get_vreg(op.vlenb, op.vd + seg * op.emul, i * op.len,
				      op.len, &bytes[seg * op.len]))
				return -EINVAL;
		}

		vstate->vstart = i;

		if (copy_to_user((u8 __user *)addr, bytes, op.nf * op.len))
			return -EFAULT;
	}

	vstate->vstart = 0;
	regs->epc += INSN_LEN(insn);

	return 0;
}
