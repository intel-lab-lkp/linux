// SPDX-License-Identifier: GPL-2.0
/*
 * KVM: RISC-V/PVM: S-mode AIA v1.0 CSR virtualization over the in-kernel
 * AIA device model (APLIC + emulated IMSIC).
 * Guest S-mode uses ratified AIA v1.0 siselect/sireg/stopei/stopi CSRs;
 * kvm-pvm.ko emulates them atomically against the per-vCPU software IMSIC
 * file and mirrors IRQ_VS_EXT into virtual sip.SEIP (cause 9, matching
 * hvictl.IID=9 on H-extension hosts).
 */
#include <linux/kvm_host.h>
#include <linux/irqchip/riscv-imsic.h>
#include <asm/kvm_vcpu_insn.h>
#include "pvm.h"

#define PVM_CSR_SISELECT	0x150
#define PVM_CSR_SIREG		0x151
#define PVM_CSR_STOPEI		0x15c
#define PVM_CSR_STOPI		0xdb0

bool pvm_aia_is_csr(int csr)
{
	return csr == PVM_CSR_SISELECT || csr == PVM_CSR_SIREG ||
	       csr == PVM_CSR_STOPEI || csr == PVM_CSR_STOPI;
}

static int pvm_aia_sireg_rmw(struct vcpu_pvm *v, unsigned long *old,
			     unsigned long new_val, unsigned long wr_mask)
{
	unsigned long isel = v->vcpu.arch.aia_context.guest_csr.vsiselect & ISELECT_MASK;
	int rc;

	/*
	 * Major interrupt priority array iprio0..iprio15: default priorities (read-only 0).
	 * On RV64, odd iprio indices are reserved and must raise #ILL.
	 */
	if (isel >= ISELECT_IPRIO0 && isel <= ISELECT_IPRIO15) {
#ifndef CONFIG_32BIT
		if (isel & 1)
			return -EINVAL;
#endif
		*old = 0;
		return 0;
	}

	/* IMSIC indirect registers: eidelivery(0x70), eithreshold(0x72), eip0..63, eie0..63 */
	if (isel == IMSIC_EIDELIVERY || isel == IMSIC_EITHRESHOLD ||
	    (isel >= IMSIC_EIP0 && isel <= IMSIC_LAST)) {
		rc = kvm_pvm_aia_rmw_imsic(&v->vcpu, isel, old, new_val, wr_mask);
		return (rc == KVM_INSN_CONTINUE_NEXT_SEPC) ? 0 : -EINVAL;
	}

	/* Reserved IMSIC indirect range 0x71 and 0x73..0x7f: read 0, ignore writes */
	if (isel == 0x71 || (isel >= 0x73 && isel <= 0x7f)) {
		*old = 0;
		return 0;
	}
	return -EINVAL;
}

static int pvm_aia_topei_rmw(struct vcpu_pvm *v, unsigned long *old,
			     unsigned long wr_mask)
{
	unsigned long topei = 0;
	int rc;

	/*
	 * Per AIA v1.0, stopei reads/clears the IMSIC top pending-and-enabled IID
	 * independently of eidelivery and sie.SEIE. A write clears the pending bit
	 * of the reported IID (EOI).
	 */
	rc = kvm_pvm_aia_rmw_imsic(&v->vcpu, KVM_RISCV_AIA_IMSIC_TOPEI,
				   &topei, 0, wr_mask ? -1UL : 0);
	if (rc != KVM_INSN_CONTINUE_NEXT_SEPC)
		return -EINVAL;
	*old = topei;
	return 0;
}

/*
 * Single-call atomic read-modify-write for AIA CSRs.
 * wr_mask == 0 means a pure read (e.g. csrrs/csrrc with rs1=x0).
 */
bool pvm_aia_vcsr_rmw(struct vcpu_pvm *v, int csr, unsigned long *old,
		      unsigned long new_val, unsigned long wr_mask)
{
	unsigned long pending;

	if (!v->ssaia || !kvm_pvm_aia_initialized(v->vcpu.kvm))
		return false;

	*old = 0;
	switch (csr) {
	/* PVM guests have no VS-mode; guest_csr.vsiselect stores S-mode siselect. */
	case PVM_CSR_SISELECT:
		*old = v->vcpu.arch.aia_context.guest_csr.vsiselect & ISELECT_MASK;
		if (wr_mask)
			v->vcpu.arch.aia_context.guest_csr.vsiselect =
				((*old & ~wr_mask) | (new_val & wr_mask)) & ISELECT_MASK;
		return true;
	case PVM_CSR_SIREG:
		return pvm_aia_sireg_rmw(v, old, new_val, wr_mask) == 0;
	case PVM_CSR_STOPEI:
		return pvm_aia_topei_rmw(v, old, wr_mask) == 0;
	case PVM_CSR_STOPI:
		if (wr_mask)
			return false; /* read-only CSR */
		pvm_vcpu_refresh_sip(v);
		pending = v->v_sip & v->v_sie;
		/*
		 * AIA default priority order at S-mode: SEI(9) > SSI(1) > STI(5).
		 * With iprio[i]==0, stopi.IPRIO is 0 for SEI and 255 for lower-priority IIDs.
		 */
		if (pending & (1UL << IRQ_S_EXT))
			*old = ((unsigned long)IRQ_S_EXT << TOPEI_ID_SHIFT) | 0UL;
		else if (pending & (1UL << IRQ_S_SOFT))
			*old = ((unsigned long)IRQ_S_SOFT << TOPEI_ID_SHIFT) | 255UL;
		else if (pending & (1UL << IRQ_S_TIMER))
			*old = ((unsigned long)IRQ_S_TIMER << TOPEI_ID_SHIFT) | 255UL;
		else
			*old = 0;
		return true;
	default:
		return false;
	}
}
