// SPDX-License-Identifier: GPL-2.0
/*
 * KVM: RISC-V/PVM: PVCS (PVM VCPU Struct) fast event path & hypercalls.
 *  - Guest supervisor manipulates PVCS.event_flags IF/IP directly (zero traps).
 *  - User-origin events save user return state in PVCS, push a standard Linux
 *    pt_regs frame onto the guest kernel stack (pvcs->kernel_sp), and vector
 *    to event_entry (or syscall_entry for ecall).
 *  - Supervisor-origin events push pt_regs onto the interrupted supervisor
 *    stack and vector to event_entry + 512, leaving PVCS user-return state
 *    untouched (nestable, IF restored from pt_regs->status.SPIE on SRET).
 *  - satp / sfence.vma / IRQ window / eretu / sret use PVM_HC_*.
 */
#include <linux/kvm_host.h>
#include <asm/ptrace.h>
#include <asm/pvm_para.h>

#define PVM_PT_FRAME_SIZE ALIGN(sizeof(struct pt_regs), 16)
#include "pvm.h"



static bool pvm_pvcs_kernel_va_ok(unsigned long va)
{
	unsigned long slot = (va >> 30) & 0x1ff;

	if ((va >> 39) != 0x1ffffffUL)
		return false;
	return slot >= PVM_GUEST_SUP_SLOT_START && slot < PVM_GUEST_SUP_SLOT_END;
}

/* PVCS backing page is pinned at PVM_HC_SET_PVCS until vCPU teardown */
static struct pvm_riscv_vcpu_struct *pvm_pvcs_ptr(struct vcpu_pvm *v)
{
	struct page *pg = READ_ONCE(v->pvcs_page);

	if (!pg)
		return NULL;
	return (struct pvm_riscv_vcpu_struct *)page_address(pg);
}

void pvm_pvcs_sync_if(struct vcpu_pvm *v)
{
	struct pvm_riscv_vcpu_struct *p = pvm_pvcs_ptr(v);
	unsigned long flags;

	if (!p)
		return;
	flags = READ_ONCE(p->event_flags);
	if (flags & PVM_EVENT_FLAGS_IF)
		v->v_sstatus |= SR_SIE;
	else
		v->v_sstatus &= ~SR_SIE;
}

void pvm_pvcs_update_ip(struct vcpu_pvm *v, bool pending_enabled)
{
	struct pvm_riscv_vcpu_struct *p;
	unsigned long sl_flags;
	bool was_pending;

	/* Never called with sip_lock held (pvcs_page is swapped under sip_lock). */
	raw_spin_lock_irqsave(&v->sip_lock, sl_flags);
	p = pvm_pvcs_ptr(v);
	if (!p) {
		raw_spin_unlock_irqrestore(&v->sip_lock, sl_flags);
		return;
	}
	was_pending = !!(READ_ONCE(p->event_flags) & PVM_EVENT_FLAGS_IP);
	if (pending_enabled)
		set_bit(PVM_EVENT_FLAGS_IP_BIT, (unsigned long *)&p->event_flags);
	else
		clear_bit(PVM_EVENT_FLAGS_IP_BIT, (unsigned long *)&p->event_flags);
	raw_spin_unlock_irqrestore(&v->sip_lock, sl_flags);
	if (was_pending != pending_enabled)
		pvm_pvcs_mark_dirty(v);
}

/* Validate and pin all pages spanned by a pt_regs frame BEFORE copying any bytes */
static int pvm_pvcs_copy_frame(struct vcpu_pvm *v, unsigned long va, void *buf,
			       size_t len, bool to_guest)
{
	struct page *pages[2] = { NULL, NULL };
	unsigned long hva[2], pte_arr[2], mmu_seq_arr[2];
	gfn_t gfn_arr[2];
	size_t chunk[2], off = 0;
	int np = 0, i, rc = 0;

	while (off < len && np < 2) {
		unsigned long cur = va + off, pte = 0, gpa, uhva;
		int level = 0;

		if (!pvm_pvcs_kernel_va_ok(cur)) {
			rc = -EFAULT;
			goto out;
		}
		gpa = pvm_guest_walk(v, cur, &pte, &level);
		if (gpa == PVM_INVALID_GPA) {
			if (v->need_gup) {
				rc = -EAGAIN;
				goto out;
			}
			rc = -EFAULT;
			goto out;
		}
		if (to_guest ? !(pte & PVM_PTE_W) : !(pte & PVM_PTE_R)) {
			rc = -EFAULT;
			goto out;
		}
		uhva = gfn_to_hva(v->vcpu.kvm, gpa >> PAGE_SHIFT);
		if (kvm_is_error_hva(uhva) ||
		    (to_guest && pvm_gfn_is_readonly(v, gpa >> PAGE_SHIFT))) {
			rc = -EFAULT;
			goto out;
		}
		mmu_seq_arr[np] = READ_ONCE(v->vcpu.kvm->mmu_invalidate_seq);
		if (get_user_pages_fast_only(uhva, 1, to_guest ? FOLL_WRITE : 0, &pages[np]) != 1) {
			v->fault_gfn = gpa >> PAGE_SHIFT;
			v->need_gup = true;
			rc = -EAGAIN;
			goto out;
		}
		hva[np] = (unsigned long)page_address(pages[np]) + (gpa & (PAGE_SIZE - 1));
		pte_arr[np] = pte;
		gfn_arr[np] = gpa >> PAGE_SHIFT;
		chunk[np] = min_t(size_t, len - off, PAGE_SIZE - (cur & (PAGE_SIZE - 1)));
		off += chunk[np];
		np++;
	}
	if (off < len) {
		rc = -EFAULT;
		goto out;
	}

	/* Ensure supervisor stack pages are mapped in sup_root before copying. */
	if (to_guest) {
		off = 0;
		for (i = 0; i < np; i++) {
			if (!(pte_arr[i] & PVM_PTE_U)) {
				unsigned long fl = (pte_arr[i] & 0x3ff) | PVM_PTE_U;

				if (pvm_pt_wp_check(v->vcpu.kvm, gfn_arr[i]) ||
				    pvm_gfn_needs_dirty_wp(v, gfn_arr[i]))
					fl &= ~PVM_PTE_W;
				rc = pvm_map_leaf_seq(v, v->sup_root_pa, va + off,
						      page_to_phys(pages[i]), fl, 0,
						      mmu_seq_arr[i], gfn_arr[i]);
				if (rc) {
					rc = -EAGAIN;
					goto out;
				}
			}
			off += chunk[i];
		}
	}
	off = 0;
	for (i = 0; i < np; i++) {
		if (to_guest) {
			if (mmu_invalidate_retry_gfn_unsafe(v->vcpu.kvm,
							    mmu_seq_arr[i], gfn_arr[i])) {
				rc = -EAGAIN;
				goto out;
			}
			memcpy((void *)hva[i], (char *)buf + off, chunk[i]);
			mark_page_dirty(v->vcpu.kvm, gfn_arr[i]);
		} else {
			memcpy((char *)buf + off, (void *)hva[i], chunk[i]);
		}
		off += chunk[i];
	}
out:
	for (i = 0; i < np; i++) {
		if (to_guest && pages[i])
			set_page_dirty(pages[i]);
		if (pages[i])
			put_page(pages[i]);
	}
	if (rc == -EAGAIN) {
		v->fault_pte = 0;
		v->exit_to_host = true;
		v->vcpu.run->exit_reason = KVM_EXIT_INTR;
	}
	return rc;
}

static void pvm_tf_to_pt_regs(struct pvm_trap_frame *tf, struct pt_regs *r,
			      unsigned long status, unsigned long cause,
			      unsigned long tval)
{
	r->epc = tf->sepc; r->ra = tf->ra; r->sp = tf->sp; r->gp = tf->gp; r->tp = tf->tp;
	r->t0 = tf->t0; r->t1 = tf->t1; r->t2 = tf->t2;
	r->s0 = tf->s0; r->s1 = tf->s1;
	r->a0 = tf->a0; r->a1 = tf->a1; r->a2 = tf->a2; r->a3 = tf->a3;
	r->a4 = tf->a4; r->a5 = tf->a5; r->a6 = tf->a6; r->a7 = tf->a7;
	r->s2 = tf->s2; r->s3 = tf->s3; r->s4 = tf->s4; r->s5 = tf->s5;
	r->s6 = tf->s6; r->s7 = tf->s7; r->s8 = tf->s8; r->s9 = tf->s9;
	r->s10 = tf->s10; r->s11 = tf->s11;
	r->t3 = tf->t3; r->t4 = tf->t4; r->t5 = tf->t5; r->t6 = tf->t6;
	r->status = status; r->badaddr = tval; r->cause = cause; r->orig_a0 = tf->a0;
}

static void pvm_pt_regs_to_tf(struct pt_regs *r, struct pvm_trap_frame *tf)
{
	tf->sepc = r->epc; tf->ra = r->ra; tf->gp = r->gp; tf->tp = r->tp;
	tf->t0 = r->t0; tf->t1 = r->t1; tf->t2 = r->t2;
	tf->s0 = r->s0; tf->s1 = r->s1;
	tf->a0 = r->a0; tf->a1 = r->a1; tf->a2 = r->a2; tf->a3 = r->a3;
	tf->a4 = r->a4; tf->a5 = r->a5; tf->a6 = r->a6; tf->a7 = r->a7;
	tf->s2 = r->s2; tf->s3 = r->s3; tf->s4 = r->s4; tf->s5 = r->s5;
	tf->s6 = r->s6; tf->s7 = r->s7; tf->s8 = r->s8; tf->s9 = r->s9;
	tf->s10 = r->s10; tf->s11 = r->s11;
	tf->t3 = r->t3; tf->t4 = r->t4; tf->t5 = r->t5; tf->t6 = r->t6;
}

/*
 * Deliver a virtual event via PVCS. Returns 0 on success, negative on failure
 * (caller falls back to stvec injection if PVCS stack is temporarily unmapped).
 */
int pvm_pvcs_deliver_event(struct vcpu_pvm *v, unsigned long cause, unsigned long tval)
{
	struct pvm_riscv_vcpu_struct *p = pvm_pvcs_ptr(v);
	struct pvm_trap_frame *tf = &v->tf;
	unsigned long frame_va, fs = v->v_sstatus & SR_FS;
	bool from_user = (v->mode == PVM_MODE_USER);
	bool if_set;

	if (!p || !v->event_entry)
		return -EINVAL;
	if (from_user && (v->kernel_dirty || v->sup_synced_satp != v->v_satp)) {
		/* Sync supervisor shadow in process context (IRQs enabled), then retry */
		v->kernel_dirty = true;
		v->exit_to_host = true;
		v->vcpu.run->exit_reason = KVM_EXIT_INTR;
		return -EAGAIN;
	}

	pvm_pvcs_sync_if(v);
	if_set = !!(p->event_flags & PVM_EVENT_FLAGS_IF);

	frame_va = ((from_user ? p->kernel_sp : tf->sp) - PVM_PT_FRAME_SIZE) & ~15UL;

	/* Build standard Linux pt_regs on the guest kernel stack in one page walk */
	{
		struct pt_regs regs;

		unsigned long status = (v->v_sstatus & ~(SR_SPP | SR_SIE | SR_SPIE | SR_FS)) |
				       fs | (from_user ? 0 : SR_SPP) | (if_set ? SR_SPIE : 0);
		int rc;

		pvm_tf_to_pt_regs(tf, &regs, status, cause, tval);
		rc = pvm_pvcs_copy_frame(v, frame_va, &regs, sizeof(regs), true);
		if (rc)
			return rc;
	}

	WRITE_ONCE(p->scause, cause);
	WRITE_ONCE(p->stval, tval);
	WRITE_ONCE(p->event_vector, PVM_PVCS_EVENT_VECTOR_STD | (cause & 0xff));
	/* Mask virtual IF on supervisor entry and update v_sstatus SPP/SPIE/SIE. */
	clear_bit(PVM_EVENT_FLAGS_IF_BIT, (unsigned long *)&p->event_flags);
	v->v_sstatus = (v->v_sstatus & ~(SR_SPP | SR_SIE | SR_SPIE)) |
		       (from_user ? 0 : SR_SPP) | (if_set ? SR_SPIE : 0);
	if (!from_user)
		v->v_sscratch = 0;

	if (from_user) {
		/* Save user return state in PVCS */
		p->sepc = tf->sepc;
		p->sstatus = (v->v_sstatus & SR_UXL) | fs | (if_set ? SR_SPIE : 0);
		p->sp = tf->sp; p->tp = tf->tp;
		p->ra = tf->ra; p->gp = tf->gp;
		p->t0 = tf->t0; p->t1 = tf->t1; p->t2 = tf->t2;
		p->t3 = tf->t3; p->t4 = tf->t4; p->t5 = tf->t5; p->t6 = tf->t6;
		p->a0 = tf->a0; p->a1 = tf->a1; p->a2 = tf->a2; p->a3 = tf->a3;
		p->a4 = tf->a4; p->a5 = tf->a5; p->a6 = tf->a6; p->a7 = tf->a7;
		p->s0 = tf->s0; p->s1 = tf->s1; p->s2 = tf->s2; p->s3 = tf->s3;
		p->s4 = tf->s4; p->s5 = tf->s5; p->s6 = tf->s6; p->s7 = tf->s7;
		p->s8 = tf->s8; p->s9 = tf->s9; p->s10 = tf->s10; p->s11 = tf->s11;
		WRITE_ONCE(p->event_origin, PVM_EVENT_ORIGIN_USER);

		v->mode = PVM_MODE_SUPERVISOR;
		tf->tp = p->kernel_tp;
		tf->sepc = (cause == 8 && v->syscall_entry) ?
			   v->syscall_entry : v->event_entry;
	} else {
		WRITE_ONCE(p->event_origin, PVM_EVENT_ORIGIN_SUPERVISOR);
		tf->sepc = v->event_entry + PVM_EVENT_ENTRY_SUP_OFFSET;
	}

	tf->sp = frame_va;
	tf->sstatus = (tf->sstatus & ~(SR_SPP | SR_SIE)) | SR_SPIE;
	v->hctx.loaded_satp = 0;
	pvm_pvcs_mark_dirty(v);
	return 0;
}

/*
 * Returns 1 if hypercall handled and vCPU may resume directly,
 *         2 if hypercall requested exit to host,
 *         0 if not a PVM hypercall.
 */
int pvm_pvcs_hypercall(struct vcpu_pvm *v)
{
	struct pvm_trap_frame *tf = &v->tf;
	unsigned long nr = tf->a7;
	struct pvm_riscv_vcpu_struct *p;
	long ret = 0;

	if (nr < PVM_HC_SPECIAL_BASE || nr >= PVM_HC_SPECIAL_MAX)
		return 0;

	p = pvm_pvcs_ptr(v);

	switch (nr) {
	case PVM_HC_FEATURES:
		tf->a0 = PVM_RISCV_MAGIC;
		tf->a1 = PVM_RISCV_ABI_VERSION;
		tf->sepc += 4;
		return 1;
	case PVM_HC_SET_PVCS: {
		unsigned long va = tf->a0, gpa, pte = 0, uhva;
		struct page *page = NULL;
		int level = 0;

		if ((va & (PAGE_SIZE - 1)) || !pvm_pvcs_kernel_va_ok(va)) {
			ret = -EINVAL;
			break;
		}
		gpa = pvm_guest_walk(v, va, &pte, &level);
		if (gpa == PVM_INVALID_GPA) {
			if (v->need_gup)
				return 2; /* fault in PGD and retry hypercall */
			ret = -EINVAL;
			break;
		}
		if ((pte & (PVM_PTE_V | PVM_PTE_R | PVM_PTE_W)) !=
		    (PVM_PTE_V | PVM_PTE_R | PVM_PTE_W) || (pte & PVM_PTE_U)) {
			ret = -EINVAL;
			break;
		}
		uhva = gfn_to_hva(v->vcpu.kvm, gpa >> PAGE_SHIFT);
		if (kvm_is_error_hva(uhva) || pvm_gfn_is_readonly(v, gpa >> PAGE_SHIFT)) {
			ret = -EINVAL;
			break;
		}
		if (get_user_pages_fast_only(uhva, 1, FOLL_WRITE, &page) != 1) {
			v->fault_gfn = gpa >> PAGE_SHIFT;
			v->need_gup = true;
			v->exit_to_host = true;
			v->vcpu.run->exit_reason = KVM_EXIT_INTR;
			return 2; /* retry hypercall after GUP */
		}
		{
			struct page *old_page;
			unsigned long sl_flags;

			/* Serialize with async pvm_pvcs_update_ip() readers under sip_lock. */
			raw_spin_lock_irqsave(&v->sip_lock, sl_flags);
			old_page = v->pvcs_page;
			v->pvcs_va = va;
			v->pvcs_gpa = gpa & ~(PAGE_SIZE - 1);
			v->pvcs_page = page;
			v->pvcs_registered = true;
			p = (struct pvm_riscv_vcpu_struct *)page_address(page);
			WRITE_ONCE(p->event_flags, (v->v_sstatus & SR_SIE) ? PVM_EVENT_FLAGS_IF : 0);
			raw_spin_unlock_irqrestore(&v->sip_lock, sl_flags);
			if (old_page)
				put_page(old_page);
		}
		pvm_pvcs_mark_dirty(v);
		break;
	}
	case PVM_HC_SET_EVENT_ENTRY:
		if (!pvm_pvcs_kernel_va_ok(tf->a0) ||
		    !pvm_pvcs_kernel_va_ok(tf->a0 + PVM_EVENT_ENTRY_SUP_OFFSET)) {
			ret = -EINVAL;
			break;
		}
		v->event_entry = tf->a0;
		if (v->pvcs_page)
			v->pvcs_enabled = true;
		break;
	case PVM_HC_SET_SYSCALL_ENTRY:
		if (!pvm_pvcs_kernel_va_ok(tf->a0)) {
			ret = -EINVAL;
			break;
		}
		v->syscall_entry = tf->a0;
		break;
	case PVM_HC_LOAD_PGTBL: {
		unsigned long new_satp = tf->a1, old_satp = v->v_satp, pte = 0, gpa;
		unsigned long mode = new_satp >> 60;

		if (tf->a0 & ~PVM_LOAD_PGTBL_FLAGS_TLB) {
			ret = -EINVAL;
			break;
		}
		int level = 0;

		if (mode != 0 && mode != 8) {
			ret = -EINVAL;
			break;
		}
		new_satp &= (SATP_SV39 | ((1UL << 44) - 1));
		if (mode == 8 && v->pvcs_va) {
			/* Validate against candidate PGD before committing */
			v->v_satp = new_satp;
			gpa = pvm_guest_walk(v, v->pvcs_va, &pte, &level);
			if (gpa == PVM_INVALID_GPA ||
			    (gpa & ~(PAGE_SIZE - 1)) != v->pvcs_gpa || !(pte & PVM_PTE_W)) {
				bool gup = v->need_gup;

				v->v_satp = old_satp;
				if (gup) {
					/* Keep a0/a1 intact: sepc is not advanced, so the guest retries. */
					v->exit_to_host = true;
					v->vcpu.run->exit_reason = KVM_EXIT_INTR;
					return 2;
				}
				ret = -EINVAL;
				break;
			}
		}
		v->v_satp = new_satp;
		v->fault_va = 0;
		v->fault_pte = 0;
		v->kernel_dirty = true;
		v->user_dirty = true;
		v->hctx.loaded_satp = 0;
		/*
		 * Rebuild shadow in process context with IRQs enabled, then resume
		 * after the ecall (must advance sepc to avoid re-issuing the HC).
		 */
		tf->sepc += 4;
		v->exit_to_host = true;
		v->vcpu.run->exit_reason = KVM_EXIT_INTR;
		tf->a0 = 0;
		tf->a1 = 0;
		return 2;
	}
	case PVM_HC_TLB_FLUSH:
		/*
		 * Rebuild/drop shadow mappings in process context with IRQs enabled
		 * so page-table subtrees are not torn down with IRQs off.
		 */
		v->kernel_dirty = true;
		v->user_dirty = true;
		v->hctx.loaded_satp = 0;
		tf->a0 = 0;
		tf->a1 = 0;
		tf->sepc += 4;
		v->exit_to_host = true;
		v->vcpu.run->exit_reason = KVM_EXIT_INTR;
		return 2;
	case PVM_HC_TLB_INVLPG:
		pvm_shadow_invlpg_root(v, v->sup_root_pa, tf->a0);
		pvm_shadow_invlpg_root(v, v->user_root_pa, tf->a0);
		v->hctx.loaded_satp = 0;
		break;
	case PVM_HC_IRQ_WIN:
		if (p) {
			clear_bit(PVM_EVENT_FLAGS_IP_BIT, (unsigned long *)&p->event_flags);
			pvm_pvcs_mark_dirty(v);
			pvm_vcpu_refresh_sip(v);
			if ((p->event_flags & PVM_EVENT_FLAGS_IF) && (v->v_sip & v->v_sie)) {
				unsigned long pend = v->v_sip & v->v_sie;
				int bit = (pend & (1UL << 9)) ? 9 : ((pend & (1UL << 1)) ? 1 : 5);

				tf->sepc += 4;
				if (!pvm_pvcs_deliver_event(v, (1UL << 63) | bit, 0)) {
					tf->a0 = 0;
					tf->a1 = 0;
					return v->exit_to_host ? 2 : 1;
				}
				tf->sepc -= 4;
			}
		}
		break;
	case PVM_HC_ERETU:
		if (!p) {
			ret = -EINVAL;
			break;
		}
		tf->sepc = p->sepc;
		tf->sp = p->sp; tf->tp = p->tp;
		tf->ra = p->ra; tf->gp = p->gp;
		tf->t0 = p->t0; tf->t1 = p->t1; tf->t2 = p->t2;
		tf->t3 = p->t3; tf->t4 = p->t4; tf->t5 = p->t5; tf->t6 = p->t6;
		tf->a0 = p->a0; tf->a1 = p->a1; tf->a2 = p->a2; tf->a3 = p->a3;
		tf->a4 = p->a4; tf->a5 = p->a5; tf->a6 = p->a6; tf->a7 = p->a7;
		tf->s0 = p->s0; tf->s1 = p->s1; tf->s2 = p->s2; tf->s3 = p->s3;
		tf->s4 = p->s4; tf->s5 = p->s5; tf->s6 = p->s6; tf->s7 = p->s7;
		tf->s8 = p->s8; tf->s9 = p->s9; tf->s10 = p->s10; tf->s11 = p->s11;
		/* sret to U-mode: SPP=0, SIE=SPIE, SPIE=1. */
		v->v_sstatus = (v->v_sstatus & ~(SR_FS | SR_UXL | SR_SPP | SR_SIE | SR_SPIE)) |
			       (p->sstatus & (SR_FS | SR_UXL)) | SR_SIE | SR_SPIE;
		v->v_sscratch = p->kernel_tp;
		v->mode = PVM_MODE_USER;
		set_bit(PVM_EVENT_FLAGS_IF_BIT, (unsigned long *)&p->event_flags);
		pvm_pvcs_mark_dirty(v);
		pvm_vcpu_refresh_sip(v);
		if (v->v_sip & v->v_sie) {
			unsigned long pend = v->v_sip & v->v_sie;
			int bit = (pend & (1UL << 9)) ? 9 : ((pend & (1UL << 1)) ? 1 : 5);

			pvm_pvcs_deliver_event(v, (1UL << 63) | bit, 0);
		}
		if (v->user_dirty || v->exit_to_host) {
			v->exit_to_host = true;
			v->vcpu.run->exit_reason = KVM_EXIT_INTR;
			return 2;
		}
		return 1;
	case PVM_HC_SRET: {
		unsigned long frame_va = tf->a0, status;
		struct pt_regs regs;
		int rc;

		if (!p) {
			ret = -EINVAL;
			break;
		}
		rc = pvm_pvcs_copy_frame(v, frame_va, &regs, sizeof(regs), false);
		if (rc) {
			if (rc == -EAGAIN)
				return 2;
			ret = -EFAULT;
			break;
		}
		pvm_pt_regs_to_tf(&regs, tf);
		/*
		 * frame_va was aligned down to 16 bytes for the kernel C ABI;
		 * recover the exact interrupted sp from pt_regs. Kernel threads
		 * enter ret_from_exception via ret_from_fork with regs.sp == 0.
		 */
		tf->sp = regs.sp ? regs.sp : (frame_va + PVM_PT_FRAME_SIZE);
		status = regs.status;
		if (status & SR_SPP) {
			v->v_sstatus = (status & ~(SR_SIE | SR_SPIE)) |
				       ((status & SR_SPIE) ? SR_SIE : 0) | SR_SPIE;
			v->v_sscratch = 0;
		} else {
			v->v_sstatus = (status & ~(SR_SPP | SR_SIE | SR_SPIE)) | SR_SPIE;
		}
		status = v->v_sstatus;
		if (status & SR_SIE)
			set_bit(PVM_EVENT_FLAGS_IF_BIT, (unsigned long *)&p->event_flags);
		else
			clear_bit(PVM_EVENT_FLAGS_IF_BIT, (unsigned long *)&p->event_flags);
		pvm_pvcs_mark_dirty(v);
		v->mode = PVM_MODE_SUPERVISOR;
		pvm_vcpu_refresh_sip(v);
		if ((status & SR_SPIE) && (v->v_sip & v->v_sie)) {
			unsigned long pend = v->v_sip & v->v_sie;
			int bit = (pend & (1UL << 9)) ? 9 : ((pend & (1UL << 1)) ? 1 : 5);

			pvm_pvcs_deliver_event(v, (1UL << 63) | bit, 0);
		}
		return 1;
	}
	default:
		ret = -ENOSYS;
		break;
	}

	tf->a0 = (unsigned long)ret;
	tf->a1 = 0;
	tf->sepc += 4;
	return v->exit_to_host ? 2 : 1;
}

void pvm_pvcs_set_if(struct vcpu_pvm *v, bool enable)
{
	struct pvm_riscv_vcpu_struct *p = pvm_pvcs_ptr(v);
	bool was;

	if (!p)
		return;
	was = !!(READ_ONCE(p->event_flags) & PVM_EVENT_FLAGS_IF);
	if (enable)
		set_bit(PVM_EVENT_FLAGS_IF_BIT, (unsigned long *)&p->event_flags);
	else
		clear_bit(PVM_EVENT_FLAGS_IF_BIT, (unsigned long *)&p->event_flags);
	if (was != enable)
		pvm_pvcs_mark_dirty(v);
}

void pvm_pvcs_mark_dirty(struct vcpu_pvm *v)
{
	if (v->pvcs_page)
		set_page_dirty(v->pvcs_page);
	if (!v->pvcs_registered)
		return;
	/*
	 * Async callers (hrtimer, remote SBI IPI, KVM_INTERRUPT ioctl) defer
	 * the dirty-bitmap update to pvm_vcpu_run(), which holds vcpu_load
	 * and kvm->srcu for this vCPU.
	 */
	if (kvm_get_running_vcpu() != &v->vcpu || irqs_disabled()) {
		WRITE_ONCE(v->pvcs_dirty, 1);
		return;
	}
	mark_page_dirty(v->vcpu.kvm, v->pvcs_gpa >> PAGE_SHIFT);
}
