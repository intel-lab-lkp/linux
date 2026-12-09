// SPDX-License-Identifier: GPL-2.0
#include <linux/bitops.h>
#include <linux/cfi.h>
#include <linux/uaccess.h>
#include <asm/cfi.h>
#include <asm/inst.h>

/*
 * Returns the target address and the expected type when regs->csr_era points
 * to a compiler-generated CFI trap.
 */
static bool decode_cfi_insn(struct pt_regs *regs, unsigned long *target, u32 *type)
{
	unsigned long jirl_addr = regs->csr_era + LOONGARCH_INSN_SIZE;
	union loongarch_instruction insn;
	s64 offset;
	int i;

	*target = *type = 0;

	/*
	 * The compiler generates the following instruction sequence
	 * for indirect call checks:
	 *
	 *   ld.w    t1, <reg>, -4
	 *   lu12i.w t2, <hi20>
	 *   ori     t2, t2, <lo12>
	 *   bne     t1, t2, .Ltmp1
	 *   jirl    ra, <reg>, 0   ; (or placed after break 0)
	 * .Ltmp1:
	 *   break   0              ; <- regs->csr_era
	 *   jirl    ra, <reg>, 0   ; (or 'b <jirl_addr>' when cold blocks merge)
	 *
	 * We can read the expected type and the target address from the
	 * registers passed to the bne/beq and jirl instructions.
	 */
	if (get_kernel_nofault(insn.word, (void *)jirl_addr))
		return false;

	if (insn.reg0i26_format.opcode == b_op) {
		offset = sign_extend64((insn.reg0i26_format.immediate_h << 16) |
				       insn.reg0i26_format.immediate_l, 25);
		jirl_addr += offset << 2;
		if (get_kernel_nofault(insn.word, (void *)jirl_addr))
			return false;
	}

	if (insn.reg2i16_format.opcode != jirl_op) {
		jirl_addr = regs->csr_era - LOONGARCH_INSN_SIZE;
		if (get_kernel_nofault(insn.word, (void *)jirl_addr))
			return false;
		if (insn.reg2i16_format.opcode != jirl_op)
			return false;
	}

	*target = regs->regs[insn.reg2i16_format.rj];

	/* Search backward up to 4 instructions from jirl_addr for bne/beq */
	for (i = 1; i <= 4; i++) {
		if (get_kernel_nofault(insn.word, (void *)jirl_addr - i * LOONGARCH_INSN_SIZE))
			return false;
		if (insn.reg2i16_format.opcode == bne_op ||
		    insn.reg2i16_format.opcode == beq_op) {
			*type = (u32)regs->regs[insn.reg2i16_format.rd];
			return true;
		}
	}

	return false;
}

/*
 * Checks if the break trap is because of a CFI failure, and handles the trap
 * if needed. Returns a bug_trap_type value similarly to report_bug.
 */
enum bug_trap_type handle_cfi_failure(struct pt_regs *regs)
{
	unsigned long target;
	u32 type;

	if (!decode_cfi_insn(regs, &target, &type))
		return report_cfi_failure_noaddr(regs, regs->csr_era);

	return report_cfi_failure(regs, regs->csr_era, &target, type);
}
