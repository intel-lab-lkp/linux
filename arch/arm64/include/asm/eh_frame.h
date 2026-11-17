/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Minimal DWARF .eh_frame CFI parser for arm64.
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

#define AARCH64_DWARF_LR		30

#define DW_CFA_nop			0x00
#define DW_CFA_advance_loc1		0x02
#define DW_CFA_advance_loc2		0x03
#define DW_CFA_advance_loc4		0x04
#define DW_CFA_offset_extended		0x05
#define DW_CFA_restore_extended		0x06
#define DW_CFA_same_value		0x08
#define DW_CFA_remember_state		0x0a
#define DW_CFA_restore_state		0x0b
#define DW_CFA_def_cfa			0x0c
#define DW_CFA_def_cfa_register		0x0d
#define DW_CFA_def_cfa_offset		0x0e
#define DW_CFA_def_cfa_offset_sf	0x13
#define DW_CFA_negate_ra_state		0x2d

#define DW_EH_PE_sdata4			0x0b
#define DW_EH_PE_sdata8			0x0c
#define DW_EH_PE_pcrel			0x10

enum {
	EDYNSCS_INVALID_CIE_HEADER		= 1,
	EDYNSCS_INVALID_CIE_SDATA_SIZE		= 2,
	EDYNSCS_INVALID_FDE_AUGM_DATA_SIZE	= 3,
	EDYNSCS_INVALID_CFA_OPCODE		= 4,
};

struct eh_frame_cfi_state {
	u64	loc;
	bool	ra_negated;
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
	const u8		*start;
	const u8		*p;
	int			size;
	int			code_align;
	bool			use_sdata8;
	const struct eh_frame	*cie;
	const struct eh_frame	*fde;
};

#define EH_FRAME_FDE_ITER_INIT(buf, len) \
	{ .start = (buf), .p = (buf), .size = (len), .code_align = 1 }

/*
 * Skip one uleb128/sleb128 encoded quantity from the opcode stream. All bytes
 * except the last one have bit #7 set.
 */
static __always_inline int skip_xleb128(const u8 **opcode, int *size)
{
	u8 c;

	do {
		if (*size <= 0)
			return EDYNSCS_INVALID_CFA_OPCODE;
		c = *(*opcode)++;
		(*size)--;
	} while (c & BIT(7));

	return 0;
}

static __always_inline int eh_frame_step_opcode(const u8 **opcode, int *size,
						const struct eh_frame_fde_iter *it,
						struct eh_frame_cfi_state *st)
{
	u8 op;

	if (*size <= 0)
		return EDYNSCS_INVALID_CFA_OPCODE;

	op = *(*opcode)++;
	(*size)--;
	st->ra_negated = false;

	switch (op) {
	case DW_CFA_nop:
	case DW_CFA_remember_state:
	case DW_CFA_restore_state:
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

	case DW_CFA_def_cfa:
	case DW_CFA_offset_extended:
		if (skip_xleb128(opcode, size))
			return EDYNSCS_INVALID_CFA_OPCODE;
		fallthrough;
	case DW_CFA_def_cfa_offset:
	case DW_CFA_def_cfa_offset_sf:
	case DW_CFA_def_cfa_register:
	case DW_CFA_same_value:
	case DW_CFA_restore_extended:
	case 0x80 ... 0xbf: /* DW_CFA_offset */
		if (skip_xleb128(opcode, size))
			return EDYNSCS_INVALID_CFA_OPCODE;
		break;

	case DW_CFA_negate_ra_state:
		st->ra_negated = true;
		break;

	case 0x40 ... 0x7f: /* DW_CFA_advance_loc (delta in low 6 bits) */
		st->loc += (op & 0x3f) * it->code_align;
		break;

	case 0xc0 ... 0xff: /* DW_CFA_restore (reg in low 6 bits) */
		break;

	default:
		return EDYNSCS_INVALID_CFA_OPCODE;
	}

	return 0;
}

static __always_inline int eh_frame_parse_cie(const struct eh_frame *frame,
					      struct eh_frame_fde_iter *it)
{
	if (sizeof(frame->size) + frame->size < sizeof(*frame))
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
