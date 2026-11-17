/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Minimal DWARF .eh_frame CFI parser for arm64.
 *
 * Shared between early boot/module dynamic SCS patching
 * (arch/arm64/kernel/pi/patch-scs.c) and build-time .lr_unwind generation
 * (scripts/gen_lr_unwind.c).
 *
 * This minimal DWARF CFI parser is partially based on the code in
 * arch/arc/kernel/unwind.c, and on the document below:
 * https://refspecs.linuxbase.org/LSB_4.0.0/LSB-Core-generic/LSB-Core-generic/ehframechpt.html
 */
#ifndef __ASM_EH_FRAME_H
#define __ASM_EH_FRAME_H

#include <linux/bits.h>
#include <linux/compiler.h>
#include <linux/stddef.h>
#include <linux/string.h>
#include <linux/types.h>

#ifndef U32_MAX
#define U32_MAX				((u32)~0U)
#endif

#define AARCH64_DWARF_FP		29
#define AARCH64_DWARF_LR		30
#define AARCH64_DWARF_SP		31

#define EH_FRAME_STATE_STACK_MAX	8

#define DW_CFA_nop			0x00
#define DW_CFA_advance_loc1		0x02
#define DW_CFA_advance_loc2		0x03
#define DW_CFA_advance_loc4		0x04
#define DW_CFA_offset_extended		0x05
#define DW_CFA_restore_extended		0x06
#define DW_CFA_undefined		0x07
#define DW_CFA_same_value		0x08
#define DW_CFA_register			0x09
#define DW_CFA_remember_state		0x0a
#define DW_CFA_restore_state		0x0b
#define DW_CFA_def_cfa			0x0c
#define DW_CFA_def_cfa_register		0x0d
#define DW_CFA_def_cfa_offset		0x0e
#define DW_CFA_def_cfa_expression	0x0f
#define DW_CFA_expression		0x10
#define DW_CFA_offset_extended_sf	0x11
#define DW_CFA_def_cfa_sf		0x12
#define DW_CFA_def_cfa_offset_sf	0x13
#define DW_CFA_val_expression		0x16
#define DW_CFA_negate_ra_state		0x2d
#define DW_CFA_GNU_args_size		0x2e

#define DW_EH_PE_sdata4			0x0b
#define DW_EH_PE_sdata8			0x0c
#define DW_EH_PE_pcrel			0x10

enum {
	EDYNSCS_INVALID_CIE_HEADER		= 1,
	EDYNSCS_INVALID_CIE_SDATA_SIZE		= 2,
	EDYNSCS_INVALID_FDE_AUGM_DATA_SIZE	= 3,
	EDYNSCS_INVALID_CFA_OPCODE		= 4,
};

enum eh_frame_reg_rule {
	EH_REG_UNMODIFIED	= 0,
	EH_REG_OFFSET		= 1,
	EH_REG_UNSUPPORTED	= 2,
};

struct eh_frame_reg_state {
	s64	cfa_off;
	s64	fp_off;
	s64	lr_off;
	u32	cfa_reg;
	u8	fp_rule;
	u8	lr_rule;
};

struct eh_frame_cfi_state {
	u64				loc;
	struct eh_frame_reg_state	reg;
	struct eh_frame_reg_state	stack[EH_FRAME_STATE_STACK_MAX];
	unsigned int			stack_depth;
	bool				ra_negated;
};

struct eh_frame {
	/*
	 * The size of this frame if 0 < size < U32_MAX, 0 terminates the list.
	 */
	u32	size;

	/*
	 * The first frame is a Common Information Entry (CIE) frame, followed
	 * by one or more Frame Description Entry (FDE) frames. In the former
	 * case, this field is 0, otherwise it is the negated offset relative
	 * to the associated CIE frame.
	 */
	u32	cie_id_or_pointer;

	union {
		struct { /* CIE */
			u8	version;
			char	augmentation_string[3];
			u8	code_alignment_factor;
			u8	data_alignment_factor;
			u8	return_address_register;
			u8	augmentation_data_size;
			u8	fde_pointer_format;
			u8	cie_opcodes[];
		};

		struct { /* FDE (sdata4) */
			s32	initial_loc;
			s32	range;
			u8	opcodes[];
		};

		struct { /* FDE (sdata8) */
			s64	initial_loc64;
			s64	range64;
			u8	opcodes64[];
		};
	};
};

struct eh_frame_fde_iter {
	const u8			*start;
	const u8			*p;
	int				size;
	int				code_align;
	int				data_align;
	bool				use_sdata8;
	struct eh_frame_reg_state	cie_reg;
	const struct eh_frame		*cie;
	const struct eh_frame		*fde;
};

#define EH_FRAME_FDE_ITER_INIT(buf, len) \
	{ .start = (buf), .p = (buf), .size = (len), \
	  .code_align = 1, .data_align = -4, \
	  .cie_reg = { .cfa_reg = AARCH64_DWARF_SP } }

static __always_inline int eh_frame_read_uleb128(const u8 **opcode, int *size,
						 u64 *val)
{
	unsigned int shift = 0;
	u64 res = 0;
	u8 c;

	do {
		if (*size <= 0 || shift >= 64)
			return EDYNSCS_INVALID_CFA_OPCODE;
		c = *(*opcode)++;
		(*size)--;
		if (shift == 63 && c > 1)
			return EDYNSCS_INVALID_CFA_OPCODE;
		res |= (u64)(c & 0x7f) << shift;
		shift += 7;
	} while (c & BIT(7));

	*val = res;
	return 0;
}

static __always_inline int eh_frame_read_sleb128(const u8 **opcode, int *size,
						 s64 *val)
{
	unsigned int shift = 0;
	u64 res = 0;
	u8 c;

	do {
		if (*size <= 0 || shift >= 64)
			return EDYNSCS_INVALID_CFA_OPCODE;
		c = *(*opcode)++;
		(*size)--;
		if (shift == 63 && c != 0x00 && c != 0x7f)
			return EDYNSCS_INVALID_CFA_OPCODE;
		res |= (u64)(c & 0x7f) << shift;
		shift += 7;
	} while (c & BIT(7));

	if (shift < 64 && (c & BIT(6)))
		res |= ~0ULL << shift;

	*val = (s64)res;
	return 0;
}

static __always_inline void eh_frame_set_reg_rule(struct eh_frame_reg_state *r,
						  u64 reg, u8 rule, s64 off)
{
	if (reg == AARCH64_DWARF_FP) {
		r->fp_rule = rule;
		r->fp_off = off;
	} else if (reg == AARCH64_DWARF_LR) {
		r->lr_rule = rule;
		r->lr_off = off;
	}
}

static __always_inline void eh_frame_restore_reg(struct eh_frame_reg_state *r,
						 const struct eh_frame_reg_state *cie,
						 u64 reg)
{
	if (reg == AARCH64_DWARF_FP) {
		r->fp_rule = cie->fp_rule;
		r->fp_off = cie->fp_off;
	} else if (reg == AARCH64_DWARF_LR) {
		r->lr_rule = cie->lr_rule;
		r->lr_off = cie->lr_off;
	}
}

static __always_inline int eh_frame_step_opcode(const u8 **opcode, int *size,
						const struct eh_frame_fde_iter *it,
						struct eh_frame_cfi_state *st)
{
	u64 ureg, uoff;
	s64 soff;
	u8 op;

	if (*size <= 0)
		return EDYNSCS_INVALID_CFA_OPCODE;

	op = *(*opcode)++;
	(*size)--;
	st->ra_negated = false;

	switch (op) {
	case DW_CFA_nop:
		break;

	case DW_CFA_remember_state:
		if (st->stack_depth >= EH_FRAME_STATE_STACK_MAX)
			return EDYNSCS_INVALID_CFA_OPCODE;
		st->stack[st->stack_depth++] = st->reg;
		break;

	case DW_CFA_restore_state:
		if (!st->stack_depth)
			return EDYNSCS_INVALID_CFA_OPCODE;
		st->reg = st->stack[--st->stack_depth];
		break;

	case DW_CFA_advance_loc1:
		if (*size < 1)
			return EDYNSCS_INVALID_CFA_OPCODE;
		st->loc += *(*opcode)++ * it->code_align;
		(*size)--;
		break;

	case DW_CFA_advance_loc2:
		if (*size < 2)
			return EDYNSCS_INVALID_CFA_OPCODE;
		st->loc += ((*opcode)[0] | ((*opcode)[1] << 8)) *
			   it->code_align;
		*opcode += 2;
		*size -= 2;
		break;

	case DW_CFA_advance_loc4:
		if (*size < 4)
			return EDYNSCS_INVALID_CFA_OPCODE;
		st->loc += (u64)((*opcode)[0] | ((*opcode)[1] << 8) |
				 ((*opcode)[2] << 16) |
				 ((u32)(*opcode)[3] << 24)) *
			   it->code_align;
		*opcode += 4;
		*size -= 4;
		break;

	case DW_CFA_offset_extended:
		if (eh_frame_read_uleb128(opcode, size, &ureg) ||
		    eh_frame_read_uleb128(opcode, size, &uoff))
			return EDYNSCS_INVALID_CFA_OPCODE;
		eh_frame_set_reg_rule(&st->reg, ureg, EH_REG_OFFSET,
				      (s64)uoff * it->data_align);
		break;

	case DW_CFA_offset_extended_sf:
		if (eh_frame_read_uleb128(opcode, size, &ureg) ||
		    eh_frame_read_sleb128(opcode, size, &soff))
			return EDYNSCS_INVALID_CFA_OPCODE;
		eh_frame_set_reg_rule(&st->reg, ureg, EH_REG_OFFSET,
				      soff * it->data_align);
		break;

	case DW_CFA_restore_extended:
		if (eh_frame_read_uleb128(opcode, size, &ureg))
			return EDYNSCS_INVALID_CFA_OPCODE;
		eh_frame_restore_reg(&st->reg, &it->cie_reg, ureg);
		break;

	case DW_CFA_same_value:
		if (eh_frame_read_uleb128(opcode, size, &ureg))
			return EDYNSCS_INVALID_CFA_OPCODE;
		eh_frame_set_reg_rule(&st->reg, ureg, EH_REG_UNMODIFIED, 0);
		break;

	case DW_CFA_undefined:
		if (eh_frame_read_uleb128(opcode, size, &ureg))
			return EDYNSCS_INVALID_CFA_OPCODE;
		eh_frame_set_reg_rule(&st->reg, ureg, EH_REG_UNSUPPORTED, 0);
		break;

	case DW_CFA_register:
		if (eh_frame_read_uleb128(opcode, size, &ureg) ||
		    eh_frame_read_uleb128(opcode, size, &uoff))
			return EDYNSCS_INVALID_CFA_OPCODE;
		eh_frame_set_reg_rule(&st->reg, ureg, EH_REG_UNSUPPORTED, 0);
		break;

	case DW_CFA_def_cfa:
		if (eh_frame_read_uleb128(opcode, size, &ureg) ||
		    eh_frame_read_uleb128(opcode, size, &uoff) ||
		    ureg >= U32_MAX)
			return EDYNSCS_INVALID_CFA_OPCODE;
		st->reg.cfa_reg = ureg;
		st->reg.cfa_off = (s64)uoff;
		break;

	case DW_CFA_def_cfa_sf:
		if (eh_frame_read_uleb128(opcode, size, &ureg) ||
		    eh_frame_read_sleb128(opcode, size, &soff) ||
		    ureg >= U32_MAX)
			return EDYNSCS_INVALID_CFA_OPCODE;
		st->reg.cfa_reg = ureg;
		st->reg.cfa_off = soff * it->data_align;
		break;

	case DW_CFA_def_cfa_register:
		if (eh_frame_read_uleb128(opcode, size, &ureg) ||
		    ureg >= U32_MAX)
			return EDYNSCS_INVALID_CFA_OPCODE;
		st->reg.cfa_reg = ureg;
		break;

	case DW_CFA_def_cfa_offset:
		if (eh_frame_read_uleb128(opcode, size, &uoff))
			return EDYNSCS_INVALID_CFA_OPCODE;
		st->reg.cfa_off = (s64)uoff;
		break;

	case DW_CFA_def_cfa_offset_sf:
		if (eh_frame_read_sleb128(opcode, size, &soff))
			return EDYNSCS_INVALID_CFA_OPCODE;
		st->reg.cfa_off = soff * it->data_align;
		break;

	case DW_CFA_def_cfa_expression:
		if (eh_frame_read_uleb128(opcode, size, &uoff) ||
		    uoff > (u64)*size)
			return EDYNSCS_INVALID_CFA_OPCODE;
		*opcode += uoff;
		*size -= uoff;
		st->reg.cfa_reg = U32_MAX;
		break;

	case DW_CFA_expression:
	case DW_CFA_val_expression:
		if (eh_frame_read_uleb128(opcode, size, &ureg) ||
		    eh_frame_read_uleb128(opcode, size, &uoff) ||
		    uoff > (u64)*size)
			return EDYNSCS_INVALID_CFA_OPCODE;
		*opcode += uoff;
		*size -= uoff;
		eh_frame_set_reg_rule(&st->reg, ureg, EH_REG_UNSUPPORTED, 0);
		break;

	case DW_CFA_GNU_args_size:
		if (eh_frame_read_uleb128(opcode, size, &uoff))
			return EDYNSCS_INVALID_CFA_OPCODE;
		break;

	case DW_CFA_negate_ra_state:
		st->ra_negated = true;
		break;

	case 0x40 ... 0x7f: /* DW_CFA_advance_loc (delta in low 6 bits) */
		st->loc += (op & 0x3f) * it->code_align;
		break;

	case 0x80 ... 0xbf: /* DW_CFA_offset (reg in low 6 bits) */
		if (eh_frame_read_uleb128(opcode, size, &uoff))
			return EDYNSCS_INVALID_CFA_OPCODE;
		eh_frame_set_reg_rule(&st->reg, op & 0x3f, EH_REG_OFFSET,
				      (s64)uoff * it->data_align);
		break;

	case 0xc0 ... 0xff: /* DW_CFA_restore (reg in low 6 bits) */
		eh_frame_restore_reg(&st->reg, &it->cie_reg, op & 0x3f);
		break;

	default:
		return EDYNSCS_INVALID_CFA_OPCODE;
	}

	return 0;
}

static __always_inline int eh_frame_parse_cie(const struct eh_frame *frame,
					      struct eh_frame_fde_iter *it)
{
	struct eh_frame_cfi_state cie_st = {
		.reg = { .cfa_reg = AARCH64_DWARF_SP },
	};
	const u8 *opcode;
	int size, ret;

	if (sizeof(frame->size) + frame->size <
	    offsetof(struct eh_frame, cie_opcodes))
		return EDYNSCS_INVALID_CIE_HEADER;

	/*
	 * Require presence of augmentation data (z) with a specifier for the
	 * size of the FDE initial_loc and range fields (R), and nothing else.
	 */
	if (memcmp(frame->augmentation_string, "zR", 3))
		return EDYNSCS_INVALID_CIE_HEADER;

	/*
	 * Require single-byte uleb128/sleb128 alignment factors, LR as the
	 * return address register, and a 1-byte augmentation payload.
	 */
	if ((frame->code_alignment_factor & BIT(7)) ||
	    (frame->data_alignment_factor & BIT(7)) ||
	    frame->return_address_register != AARCH64_DWARF_LR ||
	    frame->augmentation_data_size != 1)
		return EDYNSCS_INVALID_CIE_HEADER;

	it->code_align = frame->code_alignment_factor;
	it->data_align = (frame->data_alignment_factor & BIT(6)) ?
			 (int)frame->data_alignment_factor - 128 :
			 frame->data_alignment_factor;

	switch (frame->fde_pointer_format) {
	case DW_EH_PE_pcrel | DW_EH_PE_sdata4:
		it->use_sdata8 = false;
		break;
	case DW_EH_PE_pcrel | DW_EH_PE_sdata8:
		it->use_sdata8 = true;
		break;
	default:
		return EDYNSCS_INVALID_CIE_SDATA_SIZE;
	}

	it->cie_reg = cie_st.reg;
	opcode = frame->cie_opcodes;
	size = (int)(sizeof(frame->size) + frame->size -
		     offsetof(struct eh_frame, cie_opcodes));

	while (size > 0) {
		ret = eh_frame_step_opcode(&opcode, &size, it, &cie_st);
		if (ret)
			return ret;
	}

	it->cie_reg = cie_st.reg;
	it->cie = frame;
	return 0;
}

static __always_inline int eh_frame_next_fde(struct eh_frame_fde_iter *it)
{
	while (it->size > 4) {
		const struct eh_frame *frame = (const void *)it->p;
		const struct eh_frame *cie;
		const u8 *cie_ptr;
		size_t min_size;
		int step, ret;

		if (frame->size == 0 || frame->size == U32_MAX ||
		    frame->size > (u32)(it->size - sizeof(frame->size)))
			break;

		if (frame->size < sizeof(frame->cie_id_or_pointer))
			return EDYNSCS_INVALID_CIE_HEADER;

		step = sizeof(frame->size) + frame->size;
		it->p += step;
		it->size -= step;

		if (frame->cie_id_or_pointer == 0) {
			ret = eh_frame_parse_cie(frame, it);
			if (ret)
				return ret;
			continue;
		}

		cie_ptr = (const u8 *)&frame->cie_id_or_pointer;
		if (frame->cie_id_or_pointer > (u32)(cie_ptr - it->start))
			return EDYNSCS_INVALID_CIE_HEADER;

		cie = (const void *)(cie_ptr - frame->cie_id_or_pointer);
		if (cie != it->cie) {
			if (cie->cie_id_or_pointer != 0 ||
			    cie->size == 0 || cie->size == U32_MAX ||
			    cie->size > (u32)(cie_ptr - (const u8 *)cie -
					      sizeof(cie->size)))
				return EDYNSCS_INVALID_CIE_HEADER;
			ret = eh_frame_parse_cie(cie, it);
			if (ret)
				return ret;
		}

		min_size = it->use_sdata8 ?
			   offsetof(struct eh_frame, opcodes64) :
			   offsetof(struct eh_frame, opcodes);
		if ((size_t)step < min_size)
			return EDYNSCS_INVALID_FDE_AUGM_DATA_SIZE;

		it->fde = frame;
		return 0;
	}

	it->fde = NULL;
	return 0;
}

static __always_inline int eh_frame_fde_opcodes(const struct eh_frame *frame,
						bool use_sdata8,
						const u8 **opcode_out,
						int *size_out)
{
	size_t hdr_size = use_sdata8 ?
			  offsetof(struct eh_frame, opcodes64) :
			  offsetof(struct eh_frame, opcodes);
	size_t total = sizeof(frame->size) + frame->size;
	const u8 *opcode = use_sdata8 ? frame->opcodes64 : frame->opcodes;
	int size, l;

	if (total < hdr_size + 1 || (*opcode & BIT(7)))
		return EDYNSCS_INVALID_FDE_AUGM_DATA_SIZE;

	size = (int)(total - hdr_size);
	l = *opcode++;
	if (l > size - 1)
		return EDYNSCS_INVALID_FDE_AUGM_DATA_SIZE;

	opcode += l;
	size -= l + 1;

	*opcode_out = opcode;
	*size_out = size;
	return 0;
}

#endif /* __ASM_EH_FRAME_H */
