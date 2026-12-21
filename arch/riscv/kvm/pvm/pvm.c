// SPDX-License-Identifier: GPL-2.0
/*
 * KVM: RISC-V/PVM: vCPU execution engine (no H-extension).
 */
#include <linux/module.h>
#include <linux/kvm_host.h>
#include <asm/delay.h>
#include <asm/kvm_aia.h>
#include <linux/sched/signal.h>
#include <linux/hrtimer.h>
#include <linux/timekeeping.h>
#include <linux/uaccess.h>
#include <linux/percpu.h>
#include <asm/sbi.h>
#include <asm/kvm_vcpu_timer.h>
#include <asm/kvm_riscv_ops.h>
#include "pvm.h"

DEFINE_PER_CPU(struct vcpu_pvm *, pvm_active_vcpu);

static bool pvm_isa_ext_capable(unsigned long idx);
static int pvm_set_isa_ext_single(struct vcpu_pvm *v, unsigned long idx, unsigned long val);

/* Caller must hold v->sip_lock */
static void __pvm_vcpu_refresh_sip(struct vcpu_pvm *v)
{
	unsigned long sip = v->sw_ssip;

	if (v->timer_pending)
		sip |= (1UL << 5);
	if (test_bit(IRQ_VS_EXT, v->vcpu.arch.irqs_pending))
		sip |= (1UL << 9);
	v->v_sip = sip;
}

void pvm_vcpu_refresh_sip(struct vcpu_pvm *v)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&v->sip_lock, flags);
	__pvm_vcpu_refresh_sip(v);
	raw_spin_unlock_irqrestore(&v->sip_lock, flags);
	if (v->pvcs_enabled)
		pvm_pvcs_update_ip(v, (v->v_sip & v->v_sie) != 0);
}

static void pvm_vcpu_set_timer_pending(struct vcpu_pvm *v, bool pending)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&v->sip_lock, flags);
	v->timer_pending = pending;
	__pvm_vcpu_refresh_sip(v);
	raw_spin_unlock_irqrestore(&v->sip_lock, flags);
	pvm_pvcs_update_ip(v, (READ_ONCE(v->v_sip) & READ_ONCE(v->v_sie)) != 0);
}

static void pvm_vcpu_set_sw_ssip(struct vcpu_pvm *v, unsigned long val)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&v->sip_lock, flags);
	v->sw_ssip = val & 0x2UL;
	__pvm_vcpu_refresh_sip(v);
	raw_spin_unlock_irqrestore(&v->sip_lock, flags);
	pvm_pvcs_update_ip(v, (READ_ONCE(v->v_sip) & READ_ONCE(v->v_sie)) != 0);
}

static inline unsigned long tf_get(struct pvm_trap_frame *tf, int idx)
{
	if (idx == 0)
		return 0;
	if (idx == 2)
		return tf->sp;
	return ((unsigned long *)tf)[idx == 1 ? 0 : idx - 2];
}

static inline void tf_set(struct pvm_trap_frame *tf, int idx, unsigned long val)
{
	if (idx == 0)
		return;
	if (idx == 2) {
		tf->sp = val;
		return;
	}
	((unsigned long *)tf)[idx == 1 ? 0 : idx - 2] = val;
}

void pvm_tf_to_regs(struct vcpu_pvm *v)
{
	struct pvm_trap_frame *tf = &v->tf;
	struct user_regs_struct *r = &v->regs;

	r->pc = tf->sepc;
	r->ra = tf->ra; r->sp = tf->sp; r->gp = tf->gp; r->tp = tf->tp;
	r->t0 = tf->t0; r->t1 = tf->t1; r->t2 = tf->t2;
	r->s0 = tf->s0; r->s1 = tf->s1;
	r->a0 = tf->a0; r->a1 = tf->a1; r->a2 = tf->a2; r->a3 = tf->a3;
	r->a4 = tf->a4; r->a5 = tf->a5; r->a6 = tf->a6; r->a7 = tf->a7;
	r->s2 = tf->s2; r->s3 = tf->s3; r->s4 = tf->s4; r->s5 = tf->s5;
	r->s6 = tf->s6; r->s7 = tf->s7; r->s8 = tf->s8; r->s9 = tf->s9;
	r->s10 = tf->s10; r->s11 = tf->s11;
	r->t3 = tf->t3; r->t4 = tf->t4; r->t5 = tf->t5; r->t6 = tf->t6;
}

static void pvm_regs_to_tf(struct vcpu_pvm *v)
{
	struct pvm_trap_frame *tf = &v->tf;
	struct user_regs_struct *r = &v->regs;

	tf->sepc = r->pc;
	tf->ra = r->ra; tf->sp = r->sp; tf->gp = r->gp; tf->tp = r->tp;
	tf->t0 = r->t0; tf->t1 = r->t1; tf->t2 = r->t2;
	tf->s0 = r->s0; tf->s1 = r->s1;
	tf->a0 = r->a0; tf->a1 = r->a1; tf->a2 = r->a2; tf->a3 = r->a3;
	tf->a4 = r->a4; tf->a5 = r->a5; tf->a6 = r->a6; tf->a7 = r->a7;
	tf->s2 = r->s2; tf->s3 = r->s3; tf->s4 = r->s4; tf->s5 = r->s5;
	tf->s6 = r->s6; tf->s7 = r->s7; tf->s8 = r->s8; tf->s9 = r->s9;
	tf->s10 = r->s10; tf->s11 = r->s11;
	tf->t3 = r->t3; tf->t4 = r->t4; tf->t5 = r->t5; tf->t6 = r->t6;
	/* Enter U-mode (SPP=0); SPIE=1 so sret enables physical IRQs in U-mode */
	tf->sstatus = (tf->sstatus & ~(SR_SPP | SR_SIE | SR_FS)) |
		      SR_SPIE | (v->v_sstatus & SR_FS);
}

static inline void pvm_sync_host_sie(struct vcpu_pvm *v)
{
	/*
	 * Always keep host timer (STIE) and external (SEIE) interrupts enabled in
	 * U-mode so the host scheduler and PVM hrtimer can preempt the vCPU.
	 * Guest interrupt masking is enforced in software by pvm_maybe_inject_irq().
	 */
	csr_write(CSR_IE, v->hctx.host_sie | (1UL << 5) | (1UL << 9));
}

/* ---------------- Virtual timer via host hrtimer ---------------- */
static enum hrtimer_restart pvm_timer_fn(struct hrtimer *t)
{
	struct vcpu_pvm *v = container_of(t, struct vcpu_pvm, timer);

	v->timer_armed = false;
	pvm_vcpu_set_timer_pending(v, true);
	kvm_vcpu_kick(&v->vcpu);
	return HRTIMER_NORESTART;
}

static void pvm_program_timer(struct vcpu_pvm *v, u64 stime)
{
	u64 now, delta_ticks, freq = v->timer_freq ? v->timer_freq : riscv_timebase;
	u64 ns;

	if (freq < 1000)
		freq = riscv_timebase ? riscv_timebase : 10000000ULL;
	hrtimer_cancel(&v->timer);
	v->v_stimecmp = stime;
	v->timer_armed = false;
	/* stimecmp == -1ULL (or wrapped far-future value) disables the timer. */
	if (stime == -1ULL) {
		pvm_vcpu_set_timer_pending(v, false);
		return;
	}
	__asm__ volatile("rdtime %0" : "=r"(now));
	if (stime <= now) {
		pvm_vcpu_set_timer_pending(v, true);
		return;
	}
	pvm_vcpu_set_timer_pending(v, false);
	delta_ticks = stime - now;
	ns = mul_u64_u64_div_u64(delta_ticks, NSEC_PER_SEC, freq);
	if (!ns)
		ns = 1;
	if (ns > KTIME_MAX)
		ns = KTIME_MAX;
	v->timer_armed = true;
	hrtimer_start(&v->timer, ns_to_ktime(ns), HRTIMER_MODE_REL);
}

/* ---------------- Virtual trap & IRQ injection ---------------- */
static void pvm_deliver_trap(struct vcpu_pvm *v, unsigned long cause, unsigned long tval)
{
	struct pvm_trap_frame *tf = &v->tf;
	unsigned long spp = (v->mode == PVM_MODE_SUPERVISOR) ? SR_SPP : 0;
	unsigned long sie = v->v_sstatus & SR_SIE;
	unsigned long fs = v->v_sstatus & SR_FS;

	v->v_sepc = tf->sepc;
	v->v_scause = cause;
	v->v_stval = tval;
	v->v_sstatus = (v->v_sstatus & ~(SR_SPP | SR_SIE | SR_SPIE | SR_FS)) |
		       spp | (sie ? SR_SPIE : 0) | fs;
	pvm_pvcs_set_if(v, false);

	if (v->mode == PVM_MODE_USER) {
		v->mode = PVM_MODE_SUPERVISOR;
		if (v->kernel_dirty || v->sup_synced_satp != v->v_satp)
			v->kernel_dirty = true;
	}
	tf->sepc = ((v->v_stvec & 3UL) == 1 && (cause & (1UL << 63))) ?
		   ((v->v_stvec & ~3UL) + 4 * (cause & 0xff)) : (v->v_stvec & ~3UL);
	tf->sstatus = (tf->sstatus & ~(SR_SPP | SR_SIE)) | SR_SPIE;
}

static int pvm_maybe_inject_irq(struct vcpu_pvm *v)
{
	unsigned long pending = v->v_sip & v->v_sie;
	int bit = -1;

	if (v->pvcs_enabled) {
		pvm_pvcs_sync_if(v);
		pvm_pvcs_update_ip(v, pending != 0);
	}
	if (!pending)
		return 0;
	if (v->mode == PVM_MODE_SUPERVISOR && !(v->v_sstatus & SR_SIE))
		return 0;

	if (pending & (1UL << 9))
		bit = 9;
	else if (pending & (1UL << 1))
		bit = 1;
	else if (pending & (1UL << 5))
		bit = 5;
	if (bit < 0)
		return 0;

	pvm_vcpu_refresh_sip(v);
	if (v->pvcs_enabled) {
		int rc = pvm_pvcs_deliver_event(v, (1UL << 63) | (unsigned long)bit, 0);

		if (rc == -EAGAIN)
			return -EAGAIN;
		if (!rc)
			return 1;
	}
	pvm_deliver_trap(v, (1UL << 63) | (unsigned long)bit, 0);
	return 1;
}

/* ---------------- Virtual CSRs & privileged instructions ---------------- */
static unsigned long pvm_vcsr_read(struct vcpu_pvm *v, int csr, int *ok)
{
	unsigned long val = 0;

	*ok = 1;
	switch (csr) {
	case 0x100:
		if (v->pvcs_enabled)
			pvm_pvcs_sync_if(v);
		val = (v->v_sstatus & ~SR_SD) |
		      (((v->v_sstatus & SR_FS) == SR_FS) ? SR_SD : 0);
		break;
	case 0x104:
		val = v->v_sie;
		break;
	case 0x105:
		val = v->v_stvec;
		break;
	case 0x106:
		val = v->v_scounteren;
		break;
	case 0x10a:
		val = v->v_senvcfg;
		break;
	case 0x140:
		val = v->v_sscratch;
		break;
	case 0x141:
		val = v->v_sepc;
		break;
	case 0x142:
		val = v->v_scause;
		break;
	case 0x143:
		val = v->v_stval;
		break;
	case 0x144:
		pvm_vcpu_refresh_sip(v);
		val = v->v_sip;
		break;
	case 0x14d:
		if (!test_bit(KVM_RISCV_ISA_EXT_SSTC, v->isa_ext))
			*ok = 0;
		else
			val = v->v_stimecmp;
		break;
	case 0x180:
		val = v->v_satp;
		break;
	case 0xc00:
		if (!test_bit(KVM_RISCV_ISA_EXT_ZICNTR, v->isa_ext))
			*ok = 0;
		else
			__asm__ volatile("rdcycle %0" : "=r"(val));
		break;
	case 0xc01:
		if (!test_bit(KVM_RISCV_ISA_EXT_ZICNTR, v->isa_ext))
			*ok = 0;
		else
			__asm__ volatile("rdtime %0" : "=r"(val));
		break;
	case 0xc02:
		if (!test_bit(KVM_RISCV_ISA_EXT_ZICNTR, v->isa_ext))
			*ok = 0;
		else
			__asm__ volatile("rdinstret %0" : "=r"(val));
		break;
	case 0xf11:
	case 0xf12:
	case 0xf13:
	case 0xf14:
		val = 0;
		break;
	default:
		*ok = 0;
		break;
	}
	return val;
}

static void pvm_vcsr_write(struct vcpu_pvm *v, int csr, unsigned long val, int *ok)
{
	*ok = 1;
	switch (csr) {
	case 0x100:
		val &= SR_SIE | SR_SPIE | SR_SPP | SR_FS | SR_XS | SR_SUM | (1UL << 19);
		if ((v->v_sstatus & SR_SUM) && !(val & SR_SUM) && v->sup_root_pa) {
			/* SMAP: drop user-half mappings from the supervisor shadow root. */
			pvm_shadow_clear_guest_range(v, v->sup_root_pa, 256);
			v->hctx.loaded_satp = 0;
		}
		v->v_sstatus = (v->v_sstatus & SR_UXL) | val;
		if (v->pvcs_enabled)
			pvm_pvcs_set_if(v, val & SR_SIE);
		break;
	case 0x104:
		v->v_sie = val & 0x222;
		if (v->pvcs_enabled)
			pvm_pvcs_update_ip(v, (v->v_sip & v->v_sie) != 0);
		break;
	case 0x105:
		v->v_stvec = val & ~2UL;
		break;
	case 0x106:
		v->v_scounteren = val;
		break;
	case 0x10a:
		v->v_senvcfg = val;
		break;
	case 0x140:
		v->v_sscratch = val;
		break;
	case 0x141:
		v->v_sepc = val & ~1UL;
		break;
	case 0x142:
		v->v_scause = val & ((1UL << 63) | 0xffUL);
		break;
	case 0x143:
		v->v_stval = val;
		break;
	case 0x144:
		pvm_vcpu_set_sw_ssip(v, val);
		break;
	case 0x14d:
		if (!test_bit(KVM_RISCV_ISA_EXT_SSTC, v->isa_ext))
			*ok = 0;
		else
			pvm_program_timer(v, val);
		break;
	case 0x180: {
		unsigned long mode = val >> 60;

		if (mode != 0 && mode != 8) {
			/* Unsupported satp mode is WARL: keep the current value */
			break;
		}
		val &= SATP_SV39 | (0xffffUL << 44) | ((1UL << 44) - 1);
		if ((v->v_satp ^ val) & (SATP_SV39 | ((1UL << 44) - 1))) {
			v->kernel_dirty = true;
			v->user_dirty = true;
		}
		v->v_satp = val;
		break;
	}
	default:
		*ok = 0;
		break;
	}
}

static bool pvm_emulate_priv_insn(struct vcpu_pvm *v, u32 insn)
{
	struct pvm_trap_frame *tf = &v->tf;
	u32 funct3;
	int rd, rs1;

	if ((insn & 0x7f) != 0x73)
		return false;
	funct3 = (insn >> 12) & 7;
	if (funct3 == 4)
		return false;
	if (v->mode == PVM_MODE_USER) {
		u32 csr = (insn >> 20) & 0xfff;
		u32 priv = (csr >> 8) & 0x3;

		if (funct3 == 0) {
			/*
			 * Only plain U-mode ecall (0x00000073) is allowed from PVM user mode;
			 * sret / wfi / sfence.vma are virtual illegal instructions here.
			 */
			if (insn != 0x00000073)
				return false;
		} else if (priv != 0) {
			/* S-mode or higher CSR access from guest user mode -> virtual #ILL */
			return false;
		} else if (csr >= 0xc00 && csr <= 0xc02) {
			u32 bit = 1U << (csr - 0xc00);

			if (!test_bit(KVM_RISCV_ISA_EXT_ZICNTR, v->isa_ext) ||
			    !(v->v_scounteren & bit))
				return false;
		}
	}
	rd = (insn >> 7) & 0x1f;
	rs1 = (insn >> 15) & 0x1f;

	if (funct3 == 0) {
		if (insn == 0x10200073) { /* sret */
			unsigned long old = v->v_sstatus;
			bool to_user = !(old & SR_SPP);
			unsigned long new_sie = (old & SR_SPIE) ? SR_SIE : 0;

			v->v_sstatus = (old & ~(SR_SPP | SR_SIE | SR_SPIE)) | SR_SPIE | new_sie;
			pvm_pvcs_set_if(v, new_sie);
			tf->sepc = v->v_sepc;
			if (to_user) {
				v->mode = PVM_MODE_USER;
				if (v->user_dirty) {
					v->exit_to_host = true;
					v->vcpu.run->exit_reason = KVM_EXIT_INTR;
				}
			}
			tf->sstatus = (tf->sstatus & ~(SR_SPP | SR_SIE)) | SR_SPIE | new_sie;
			tf->sstatus &= ~SR_SIE;
			return true;
		}
		if (insn == 0x10500073) { /* wfi */
			tf->sepc += 4;
			if (!(v->v_sip & v->v_sie)) {
				pvm_tf_to_regs(v);
				v->guest_idle = true;
				v->exit_to_host = true;
				v->vcpu.run->exit_reason = KVM_EXIT_INTR;
			}
			return true;
		}
		if ((insn >> 25) == 0x09) { /* sfence.vma */
			tf->sepc += 4;
			v->user_dirty = true;
			v->kernel_dirty = true;
			v->exit_to_host = true;
			v->vcpu.run->exit_reason = KVM_EXIT_INTR;
			return true;
		}
		return false;
	}

	{
		int csr = (insn >> 20) & 0xfff, ok = 0;
		unsigned long old, src, new_val;
		bool write = true;

		src = (funct3 & 4) ? (unsigned long)rs1 : tf_get(tf, rs1);
		if (pvm_aia_is_csr(csr)) {
			unsigned long wr_mask;
			/* Single atomic RMW against the software IMSIC state */
			switch (funct3 & 3) {
			case 1:
				wr_mask = -1UL;
				new_val = src;
				break;
			case 2:
				wr_mask = (rs1 == 0) ? 0 : src;
				new_val = -1UL;
				break;
			default:
				wr_mask = (rs1 == 0) ? 0 : src;
				new_val = 0;
				break;
			}
			if (!pvm_aia_vcsr_rmw(v, csr, &old, new_val, wr_mask))
				return false;
			tf_set(tf, rd, old);
			tf->sepc += 4;
			return true;
		}

		old = pvm_vcsr_read(v, csr, &ok);
		if (!ok)
			return false;
		switch (funct3 & 3) {
		case 1:
			new_val = src;
			break;
		case 2:
			new_val = old | src;
			if (rs1 == 0)
				write = false;
			break;
		default:
			new_val = old & ~src;
			if (rs1 == 0)
				write = false;
			break;
		}
		if (write) {
			pvm_vcsr_write(v, csr, new_val, &ok);
			if (!ok)
				return false;
			if (csr == 0x180) {
				v->user_dirty = true;
				v->kernel_dirty = true;
				v->exit_to_host = true;
				v->vcpu.run->exit_reason = KVM_EXIT_INTR;
			}
		}
		tf_set(tf, rd, old);
		tf->sepc += 4;
		return true;
	}
}

/* ---------------- Guest SBI virtualization ---------------- */
static void pvm_handle_sbi(struct vcpu_pvm *v)
{
	struct pvm_trap_frame *tf = &v->tf;
	unsigned long eid = tf->a7, fid = tf->a6;
	long err = 0, val = 0;

	tf->sepc += 4;
	switch (eid) {
	case 0x00:
		pvm_program_timer(v, tf->a0);
		break;
	case 0x54494D45: /* TIME */
		if (fid != 0) {
			err = -2;
			break;
		}
		pvm_program_timer(v, tf->a0);
		break;
	case 0x03: /* legacy clear_ipi */
		pvm_vcpu_set_sw_ssip(v, 0);
		break;
	/* Legacy console_putchar: forward to VMM debug exit, never raw UART. */
	case 0x01:
	case 0x02: /* legacy console_getchar: never steal host M-mode UART RX */
		err = -2;
		break;
	case 0x04:
		/* Legacy v0.1 send_ipi takes a guest pointer; only v0.2+ sPI is supported. */
		err = -2;
		break;
	case 0x735049: { /* SBI sPI: set virtual SSIP on all harts in mask */
		unsigned long mask = tf->a0, base = tf->a1;
		struct kvm_vcpu *tvcpu;
		unsigned long idx;

		if (fid != 0) {
			err = -2;
			break;
		}
		if (base != -1UL && base > -BITS_PER_LONG) {
			err = -3; /* SBI_ERR_INVALID_PARAM */
			break;
		}
		kvm_for_each_vcpu(idx, tvcpu, v->vcpu.kvm) {
			struct vcpu_pvm *tv = to_pvm(tvcpu);
			unsigned long hid = tv->hart_id;

			if (base != -1UL &&
			    (hid < base || hid >= base + BITS_PER_LONG || !(mask & BIT(hid - base))))
				continue;
			pvm_vcpu_set_sw_ssip(tv, 0x2UL);
			if (tv != v)
				kvm_vcpu_kick(tvcpu);
		}
		break;
	}
	/* SBI RFENCE: local + synchronous remote shootdown */
	case 0x05:
	case 0x06:
	case 0x52464E43: {
		unsigned long mask = tf->a0, base = (eid == 0x52464E43) ? tf->a1 : 0;
		unsigned long fid = (eid == 0x52464E43) ? tf->a6 : (eid == 0x05 ? 0 : 2);
		bool need_fenci = (fid == 0);
		struct kvm_vcpu *tvcpu;
		unsigned long idx;

		if (eid == 0x52464E43 && fid > 6) {
			tf->a0 = -2;
			tf->a1 = 0;
			return;
		}
		v->user_dirty = true;
		v->kernel_dirty = true;
		bitmap_zero(v->rfence_wait_map, KVM_MAX_VCPUS);
		kvm_for_each_vcpu(idx, tvcpu, v->vcpu.kvm) {
			struct vcpu_pvm *tv = to_pvm(tvcpu);
			unsigned long hid = tv->hart_id;
			int seq;

			if (tv == v)
				continue;
			if (base != -1UL &&
			    (hid < base || hid >= base + BITS_PER_LONG ||
			     !(mask & BIT(hid - base))))
				continue;
			if (!READ_ONCE(tvcpu->arch.ran_atleast_once)) {
				/* Never ran: no live U-mode TLB entries or shadow mappings. */
				tv->kernel_dirty = true;
				tv->user_dirty = true;
				continue;
			}
			if (need_fenci)
				WRITE_ONCE(tv->fence_i_req, true);
			WRITE_ONCE(tv->tlb_flush_req, true);
			smp_wmb(); /* Pair with smp_rmb() in pvm_service_tlb_flush(). */
			seq = atomic_inc_return(&tv->tlb_flush_seq);
			smp_mb(); /* Order request publication before observing state. */
			/*
			 * Targets outside KVM_RUN flush their TLB on exit and
			 * service tlb_flush_req before their next U-mode entry.
			 */
			if (!READ_ONCE(tvcpu->wants_to_run))
				continue;
			v->rfence_wait_seq[idx] = seq;
			__set_bit(idx, v->rfence_wait_map);
			kvm_vcpu_kick(tvcpu);
		}
		tf->a0 = 0;
		tf->a1 = 0;
		/*
		 * Wait for acknowledgments in process context (IRQs enabled).
		 * rfence_wait_map is preserved across -EINTR so the shootdown
		 * always completes before the guest resumes.
		 */
		v->rfence_pending = !bitmap_empty(v->rfence_wait_map, KVM_MAX_VCPUS);
		v->exit_to_host = true;
		v->vcpu.run->exit_reason = KVM_EXIT_INTR;
		return;
	}
	case 0x48534D: { /* SBI HSM: hart_start / hart_stop / hart_get_status */
		struct kvm_vcpu *tvcpu, *target = NULL;
		unsigned long idx, hid = tf->a0;

		kvm_for_each_vcpu(idx, tvcpu, v->vcpu.kvm) {
			if (to_pvm(tvcpu)->hart_id == hid) {
				target = tvcpu;
				break;
			}
		}
		if (fid == 0) { /* hart_start */
			struct vcpu_pvm *tv;
			unsigned long saddr = tf->a1, priv = tf->a2;

			if (!target || target == &v->vcpu) {
				err = -3; /* SBI_ERR_INVALID_PARAM */
				break;
			}
			tv = to_pvm(target);
			{
				unsigned long sl_flags;

				raw_spin_lock_irqsave(&tv->sip_lock, sl_flags);
				if (tv->mp_state == KVM_MP_STATE_RUNNABLE || tv->hsm_starting) {
					raw_spin_unlock_irqrestore(&tv->sip_lock, sl_flags);
					err = -6; /* SBI_ERR_ALREADY_AVAILABLE */
					break;
				}
				tv->hsm_starting = true;
				raw_spin_unlock_irqrestore(&tv->sip_lock, sl_flags);
			}
			if (kvm_is_error_hva(gfn_to_hva(v->vcpu.kvm, saddr >> PAGE_SHIFT))) {
				unsigned long sl_flags;

				raw_spin_lock_irqsave(&tv->sip_lock, sl_flags);
				tv->hsm_starting = false;
				raw_spin_unlock_irqrestore(&tv->sip_lock, sl_flags);
				err = -4; /* SBI_ERR_INVALID_ADDRESS */
				break;
			}
			/*
			 * Target is stopped (not in trap context), so cancelling its
			 * hrtimer cannot deadlock with sip_lock in trap handlers.
			 */
			hrtimer_cancel(&tv->timer);
			{
				unsigned long sl_flags;

				raw_spin_lock_irqsave(&tv->sip_lock, sl_flags);
				tv->pvcs_enabled = false;
				tv->guest_idle = false;
				tv->mmio_pending = false;
				tv->need_gup = false;
				tv->rfence_pending = false;
				memset(&tv->regs, 0, sizeof(tv->regs));
				memset(&tv->fpu, 0, sizeof(tv->fpu));
				kvm_riscv_vcpu_aia_reset(target);
				tv->regs.pc = saddr;
				tv->regs.a0 = hid;
				tv->regs.a1 = priv;
				tv->v_satp = 0;
				tv->v_sie = 0;
				tv->v_sstatus = SR_SPP;
				tv->sw_ssip = 0;
				tv->timer_pending = false;
				tv->timer_armed = false;
				tv->mode = PVM_MODE_SUPERVISOR;
				tv->bare_dropped = false;
				tv->kernel_dirty = true;
				tv->user_dirty = true;
				__pvm_vcpu_refresh_sip(tv); /* sip_lock already held */
				smp_store_release(&tv->mp_state, KVM_MP_STATE_RUNNABLE);
				tv->hsm_starting = false;
				raw_spin_unlock_irqrestore(&tv->sip_lock, sl_flags);
					pvm_pvcs_update_ip(tv, false);
			}
			kvm_vcpu_kick(target);
		} else if (fid == 1) { /* hart_stop */
			/*
			 * Publish UNINITIALIZED only after pvm_vcpu_run has saved all
			 * registers to v->regs, so a concurrent hart_start cannot have
			 * its new PC/args overwritten by the trap-frame writeback.
			 */
			tf->a0 = 0;
			tf->a1 = 0;
			v->hsm_stop_req = true;
			v->exit_to_host = true;
			v->vcpu.run->exit_reason = KVM_EXIT_INTR;
			return;
		} else if (fid == 2) { /* hart_get_status */
			if (!target)
				err = -3;
			else
				val = (READ_ONCE(to_pvm(target)->mp_state) ==
				       KVM_MP_STATE_RUNNABLE) ? 0 : 1;
		} else {
			err = -2;
		}
		break;
	}
	case 0x08: /* legacy shutdown */
		pvm_tf_to_regs(v);
		v->exit_to_host = true;
		v->vcpu.run->exit_reason = KVM_EXIT_SYSTEM_EVENT;
		v->vcpu.run->system_event.type = KVM_SYSTEM_EVENT_SHUTDOWN;
		v->vcpu.run->system_event.ndata = 0;
		memset(v->vcpu.run->system_event.data, 0,
		       sizeof(v->vcpu.run->system_event.data));
		return;
	case 0x53525354: /* SRST */
		if (fid != 0) {
			err = -2;
			break;
		}
		pvm_tf_to_regs(v);
		v->exit_to_host = true;
		v->vcpu.run->exit_reason = KVM_EXIT_SYSTEM_EVENT;
		v->vcpu.run->system_event.type = (tf->a0 == 0) ?
			KVM_SYSTEM_EVENT_SHUTDOWN : KVM_SYSTEM_EVENT_RESET;
		v->vcpu.run->system_event.ndata = 0;
		memset(v->vcpu.run->system_event.data, 0,
		       sizeof(v->vcpu.run->system_event.data));
		return;
	case 0x10: /* BASE */
		if (fid == 0)
			val = 2; /* SBI spec version 0.2: (0 << 24) | 2 */
		else if (fid == 1)
			val = 1;
		else if (fid == 2)
			val = 1;
		else if (fid == 3)
			val = (tf->a0 == 0x10 || tf->a0 == 0x54494D45 ||
			       tf->a0 == 0x735049 || tf->a0 == 0x52464E43 ||
			       tf->a0 == 0x53525354 || tf->a0 == 0x48534D);
		break;
	default:
		err = -2;
		break;
	}
	tf->a0 = (unsigned long)err;
	tf->a1 = (unsigned long)val;
}

/* ---------------- MMIO decode & KVM_EXIT_MMIO ---------------- */
static int pvm_exit_mmio(struct vcpu_pvm *v, unsigned long gpa, bool is_write)
{
	struct pvm_trap_frame *tf = &v->tf;
	unsigned long insn_pa, insn_hva;
	u32 insn = 0;
	u16 h0;
	int len = 0, reg = -1, insn_len = 4;
	bool sign_ext = false;
	u64 data = 0;

	insn_pa = pvm_guest_walk(v, tf->sepc, NULL, NULL);
	if (insn_pa == PVM_INVALID_GPA)
		return -EFAULT;
	if (pvm_gpa_to_hva(v, insn_pa, &insn_hva, false))
		return -EFAULT;

	h0 = *(u16 *)insn_hva;
	if ((h0 & 3) != 3) {
		insn = h0;
		insn_len = 2;
		/* Compressed loads/stores (register set x8..x15) */
		switch (h0 & 0xe003) {
		case 0x4000:
			len = 4;
			reg = 8 + ((h0 >> 2) & 7);
			sign_ext = true;
			break;
			/* c.lw rd'[4:2] */
		case 0x6000:
			len = 8;
			reg = 8 + ((h0 >> 2) & 7);
			break;
			/* c.ld rd'[4:2] */
		case 0xc000:
			len = 4;
			reg = 8 + ((h0 >> 2) & 7);
			is_write = true;
			break;
			/* c.sw rs2'[4:2] */
		case 0xe000:
			len = 8;
			reg = 8 + ((h0 >> 2) & 7);
			is_write = true;
			break;
			/* c.sd rs2'[4:2] */
		case 0x4002:
			len = 4;
			reg = (h0 >> 7) & 0x1f;
			if (!reg)
				return -EOPNOTSUPP;
			sign_ext = true;
			break;
			/* c.lwsp */
		case 0x6002:
			len = 8;
			reg = (h0 >> 7) & 0x1f;
			if (!reg)
				return -EOPNOTSUPP;
			break;
			/* c.ldsp */
		case 0xc002:
			len = 4;
			reg = (h0 >> 2) & 0x1f;
			is_write = true;
			break;
			/* c.swsp */
		case 0xe002:
			len = 8;
			reg = (h0 >> 2) & 0x1f;
			is_write = true;
			break;
			/* c.sdsp */
		default:
			return -EOPNOTSUPP;
		}
	} else {
		unsigned long hva_hi;
		u16 h1;

		if (pvm_gpa_to_hva(v, insn_pa + 2, &hva_hi, false))
			return -EFAULT;
		h1 = *(u16 *)hva_hi;
		insn = (u32)h0 | ((u32)h1 << 16);
		if ((insn & 0x7f) == 0x03) { /* LOAD */
			reg = (insn >> 7) & 0x1f;
			switch ((insn >> 12) & 7) {
			case 0:
				len = 1;
				sign_ext = true;
				break;
			case 1:
				len = 2;
				sign_ext = true;
				break;
			case 2:
				len = 4;
				sign_ext = true;
				break;
			case 3:
				len = 8;
				break;
			case 4:
				len = 1;
				break;
			case 5:
				len = 2;
				break;
			case 6:
				len = 4;
				break;
			default:
				return -EOPNOTSUPP;
			}
		} else if ((insn & 0x7f) == 0x23) { /* STORE */
			is_write = true;
			reg = (insn >> 20) & 0x1f;
			switch ((insn >> 12) & 7) {
			case 0:
				len = 1;
				break;
			case 1:
				len = 2;
				break;
			case 2:
				len = 4;
				break;
			case 3:
				len = 8;
				break;
			default:
				return -EOPNOTSUPP;
			}
		} else {
			return -EOPNOTSUPP;
		}
	}

	if (is_write) {
		u64 wdata = tf_get(tf, reg);

		if (kvm_pvm_io_bus_write(&v->vcpu, gpa, len, &wdata) == 0) {
			tf->sepc += insn_len;
			return 0;
		}
	} else {
		u64 rdata = 0;

		if (kvm_pvm_io_bus_read(&v->vcpu, gpa, len, &rdata) == 0) {
			if (sign_ext) {
				if (len == 1)
					rdata = (s64)(s8)rdata;
				else if (len == 2)
					rdata = (s64)(s16)rdata;
				else if (len == 4)
					rdata = (s64)(s32)rdata;
			}
			tf_set(tf, reg, rdata);
			tf->sepc += insn_len;
			return 0;
		}
	}

	pvm_tf_to_regs(v);
	v->vcpu.run->exit_reason = KVM_EXIT_MMIO;
	v->vcpu.run->mmio.phys_addr = gpa;
	v->vcpu.run->mmio.len = len;
	v->vcpu.run->mmio.is_write = is_write ? 1 : 0;

	if (is_write) {
		data = tf_get(tf, reg);
		memcpy(v->vcpu.run->mmio.data, &data, len);
		v->mmio_pending = false;
		tf->sepc += insn_len;
		pvm_tf_to_regs(v);
	} else {
		v->mmio_pending = true;
		v->mmio_rd = reg;
		v->mmio_len = len;
		v->mmio_sign_ext = sign_ext;
		v->mmio_pc_next = tf->sepc + insn_len;
	}
	v->exit_to_host = true;
	return 0;
}

struct pvm_fault_map_req {
	unsigned long va, gpa, hpa, pte, mmu_seq, scause;
	bool is_user_page;
	int level;
};

static int pvm_install_fault_mapping(struct vcpu_pvm *v, const struct pvm_fault_map_req *r);

/* ---------------- Shadow fault resolution ---------------- */
static int pvm_resolve_fault(struct vcpu_pvm *v)
{
	struct pvm_trap_frame *tf = &v->tf;
	unsigned long va = tf->stval, pte = 0, gpa, page_gpa, hpa = 0;
	int level = 0;
	bool is_user_page;

	kvm_pfn_t pfn;

	v->fault_write = (tf->scause == 15);
	gpa = pvm_guest_walk(v, va, &pte, &level);
	if (gpa == PVM_INVALID_GPA) {
		/* Guest page-table page itself may need process-context fault-in */
		if (v->need_gup) {
			v->fault_pte = 0;
			return 1;
		}
		return 0; /* genuine guest fault */
	}
	if (tf->scause == 15 && !(pte & PVM_PTE_W))
		return 0;
	if (tf->scause == 13 && !(pte & PVM_PTE_R) &&
	    !((pte & PVM_PTE_X) && (v->v_sstatus & (1UL << 19))))
		return 0;
	if (tf->scause == 12 && !(pte & PVM_PTE_X))
		return 0;
	/*
	 * Read and instruction-fetch faults pin the host page without
	 * FOLL_WRITE. Install the shadow PTE read-only so the first guest
	 * store faults back here and pins with FOLL_WRITE, resolving host
	 * COW or KSM sharing before the guest can write to the page.
	 */
	if (tf->scause != 15)
		pte &= ~PVM_PTE_W;

	is_user_page = !!(pte & PVM_PTE_U);
	/* Guest U-mode cannot access supervisor (PTE_U=0) pages. */
	if (v->mode == PVM_MODE_USER && !is_user_page)
		return 0;
	/*
	 * SMEP: guest supervisor must never execute a PTE_U page. Data loads
	 * and stores to PTE_U pages from S-mode require sstatus.SUM because
	 * sup_root maps both halves with physical PTE_U=1.
	 */
	if (v->mode == PVM_MODE_SUPERVISOR && is_user_page) {
		if (tf->scause == 12)
			return 0;
		if ((tf->scause == 13 || tf->scause == 15) && !(v->v_sstatus & SR_SUM))
			return 0;
	}
	if (!pvm_guest_va_ok(va, is_user_page))
		return 0;

	page_gpa = gpa & ~(PAGE_SIZE - 1);
	if (tf->scause == 15 && (pte & PVM_PTE_W)) {
		gfn_t gfn = page_gpa >> PAGE_SHIFT;

		/*
		 * Guest is modifying a write-protected guest page-table page:
		 * temporarily unprotect it; the subsequent sfence.vma
		 * (INVLPG/TLB_FLUSH) invalidates any stale shadow entries.
		 */
		if (pvm_pt_wp_check(v->vcpu.kvm, gfn))
			pvm_pt_wp_unmark(v->vcpu.kvm, gfn);
		if (pvm_gfn_needs_dirty_wp(v, gfn))
			mark_page_dirty(v->vcpu.kvm, gfn);
	}
	if (pvm_pt_wp_check(v->vcpu.kvm, page_gpa >> PAGE_SHIFT) ||
	    pvm_gfn_needs_dirty_wp(v, page_gpa >> PAGE_SHIFT))
		pte &= ~PVM_PTE_W;
	if (pvm_gfn_is_readonly(v, page_gpa >> PAGE_SHIFT)) {
		pte &= ~PVM_PTE_W;
		/* Guest store to a read-only memslot: emulate as MMIO write */
		if (tf->scause == 15) {
			if (pvm_exit_mmio(v, gpa, true) == 0)
				return 1;
			return v->exit_to_host ? 1 : 0;
		}
	}
	{
		unsigned long mmu_seq = READ_ONCE(v->vcpu.kvm->mmu_invalidate_seq);
		int r = pvm_gfn_to_pfn_atomic(v, page_gpa >> PAGE_SHIFT, tf->scause == 15, &pfn);

		if (r == -EAGAIN)
			return 1; /* will fault in process context and retry */
		if (r) {
			/* MMIO GPA: exit to userspace VMM */
			if (pvm_exit_mmio(v, gpa, tf->scause == 15) == 0)
				return 1;
			return v->exit_to_host ? 1 : 0;
		}
		hpa = pfn << PAGE_SHIFT;
		v->fault_mmu_seq = mmu_seq;
	}

	{
		struct pvm_fault_map_req r = {
			.va = va, .gpa = gpa, .hpa = hpa, .pte = pte,
			.mmu_seq = v->fault_mmu_seq, .scause = tf->scause,
			.is_user_page = is_user_page, .level = level,
		};

		if (pvm_install_fault_mapping(v, &r) != -EBUSY)
			return 1;
	}
	/*
	 * kvm->mmu_lock is contended by an mmu_notifier / dirty-log caller that
	 * may be waiting for this CPU's IPI acknowledgement: defer to process
	 * context so IRQs are re-enabled before blocking on kvm->mmu_lock.
	 */
	v->pending_map = true;
	v->pm_is_user_page = is_user_page;
	v->pm_scause = tf->scause;
	v->pm_va = va;
	v->pm_gpa = gpa;
	v->pm_hpa = hpa;
	v->pm_pte = pte;
	v->pm_mmu_seq = v->fault_mmu_seq;
	v->pm_level = level;
	pvm_tf_to_regs(v);
	v->exit_to_host = true;
	v->vcpu.run->exit_reason = KVM_EXIT_INTR;
	return 1;
}

/*
 * Install shadow PTE(s) for a resolved guest fault. Acquires kvm->mmu_lock
 * via spin_trylock when called from IRQ-off trap context (returning
 * -EBUSY on contention so the caller defers to process context).
 */
static int pvm_install_fault_mapping(struct vcpu_pvm *v, const struct pvm_fault_map_req *r)
{
	unsigned long va = r->va, gpa = r->gpa, hpa = r->hpa, pte = r->pte;
	unsigned long page_gpa = gpa & ~(PAGE_SIZE - 1);
	unsigned long tf_scause = r->scause;
	bool is_user_page = r->is_user_page;
	int level = r->level;
	int rc1 = 0, rc2 = 0;

	v->fault_mmu_seq = r->mmu_seq;
	/*
	 * Never install a read-only 2M leaf for a store fault if other pages in
	 * the 2M block still require WP (guest PT pages or clean dirty-log
	 * pages); the same store would fault again right away.
	 */
	if (level >= 1 &&
	    !(tf_scause == 15 && (pvm_gfn_is_readonly(v, page_gpa >> PAGE_SHIFT) ||
				  pvm_huge_range_needs_wp(v, gpa >> PAGE_SHIFT)))) {
		int hrc = pvm_try_map_huge_roots(v, va, gpa, pte, is_user_page, r->mmu_seq);

		if (hrc == -EBUSY)
			return -EBUSY;
		if (hrc == 0 || hrc == 1) {
			v->hctx.loaded_satp = 0;
			if (hrc == 0)
				return 0;
		}
	}

	if (v->mode == PVM_MODE_USER) {
		if (!is_user_page)
			return 0;
		rc1 = pvm_map_leaf_seq(v, v->user_root_pa, va, hpa, pte & 0x3ff, 0,
				       r->mmu_seq, page_gpa >> PAGE_SHIFT);
		if (rc1 != -EBUSY)
			rc2 = pvm_map_leaf_seq(v, v->sup_root_pa, va, hpa,
					       ((pte & 0x3ff) & ~PVM_PTE_X) | PVM_PTE_U, 0,
					       r->mmu_seq, page_gpa >> PAGE_SHIFT);
	} else if (!is_user_page) {
		rc1 = pvm_map_leaf_seq(v, v->sup_root_pa, va, hpa, (pte & 0x3ff) | PVM_PTE_U, 0,
				       r->mmu_seq, page_gpa >> PAGE_SHIFT);
	} else if (is_user_page && va < (1UL << 38)) {
		/* Only cache user mappings in sup_root while SUM=1; SUM=0 clears them. */
		if (v->v_sstatus & SR_SUM)
			rc1 = pvm_map_leaf_seq(v, v->sup_root_pa, va, hpa,
					       ((pte & 0x3ff) & ~PVM_PTE_X) | PVM_PTE_U, 0,
					       r->mmu_seq, page_gpa >> PAGE_SHIFT);
	} else {
		return 0;
	}
	v->hctx.loaded_satp = 0;
	if (rc1 == -EBUSY || rc2 == -EBUSY)
		return -EBUSY;
	if (rc1 == -EAGAIN || rc2 == -EAGAIN)
		return 0; /* split / concurrent mmu_notifier: retry fault in U-mode */
	if (rc1 || rc2) {
		v->exit_to_host = true;
		v->vcpu.run->exit_reason = KVM_EXIT_INTERNAL_ERROR;
	}
	return 0;
}

static int pvm_finish_fault_map(struct vcpu_pvm *v)
{
	struct pvm_fault_map_req r = {
		.va = v->pm_va,
		.gpa = v->pm_gpa,
		.hpa = v->pm_hpa,
		.pte = v->pm_pte,
		.mmu_seq = v->pm_mmu_seq,
		.scause = v->pm_scause,
		.is_user_page = v->pm_is_user_page,
		.level = v->pm_level,
	};

	if (READ_ONCE(v->tlb_flush_req) || READ_ONCE(v->mmu_sync_req))
		return 1;
	pvm_install_fault_mapping(v, &r);
	if (v->exit_to_host && v->vcpu.run->exit_reason != KVM_EXIT_INTR)
		return 0;
	return 1;
}

/* Called from switcher.S on every guest trap (preemption disabled, host IRQs disabled) */
unsigned long pvm_vcpu_trap_handler(struct vcpu_pvm *v, struct pvm_trap_frame *tf)
{
	unsigned long cause = tf->scause;
	int srcu_idx = srcu_read_lock(&v->vcpu.kvm->srcu);
	unsigned long ret_satp;

	/* Capture lazy FPU state transitions made while running in U-mode. */
	v->v_sstatus = (v->v_sstatus & ~SR_FS) | (tf->sstatus & SR_FS);
	v->traps++;
	/*
	 * Bound IRQ-off time in the trap loop: periodically return to
	 * pvm_vcpu_run so host IRQs, RCU, and remote shootdowns make progress.
	 */
	if (++v->trap_budget >= 256 || READ_ONCE(v->tlb_flush_req)) {
		pvm_tf_to_regs(v);
		v->exit_to_host = true;
		v->vcpu.run->exit_reason = KVM_EXIT_INTR;
		srcu_read_unlock(&v->vcpu.kvm->srcu, srcu_idx);
		return 0;
	}
		if (cause & (1UL << 63)) {
		/*
		 * Return to pvm_vcpu_run on the real host task stack so host Linux
		 * services its timer/IPI/IRQ and hrtimer callbacks normally.
		 */
		pvm_tf_to_regs(v);
		v->exit_to_host = true;
		v->vcpu.run->exit_reason = KVM_EXIT_INTR;
		srcu_read_unlock(&v->vcpu.kvm->srcu, srcu_idx);
		return 0;
	}

	if (cause == 8) {
		if (v->mode == PVM_MODE_SUPERVISOR) {
			int hc = pvm_pvcs_hypercall(v);

			if (hc == 2)
				goto out_host;
			if (hc == 1)
				goto resume_guest;
			pvm_handle_sbi(v);
		} else {
			if (v->pvcs_enabled) {
				int rc = pvm_pvcs_deliver_event(v, 8, 0);

				if (rc == -EAGAIN)
					goto out_host;
				if (!rc)
					goto resume_guest;
			}
			pvm_deliver_trap(v, 8, 0);
			goto resume_guest;
		}
	} else if (cause == 2) {
		u32 insn = (u32)tf->stval;

		if (insn == 0 || insn == 1) {
			unsigned long pa = pvm_guest_walk(v, tf->sepc, NULL, NULL);
			unsigned long hva;

			if (v->need_gup)
				goto out_host;
			if (pa != PVM_INVALID_GPA && !pvm_gpa_to_hva(v, pa, &hva, false) &&
			    !((tf->sepc & (PAGE_SIZE - 1)) == PAGE_SIZE - 2))
				insn = *(u32 *)hva;
		}
		if (!pvm_emulate_priv_insn(v, insn)) {
			if (v->pvcs_enabled) {
				int rc = pvm_pvcs_deliver_event(v, 2, insn);

				if (rc == -EAGAIN)
					goto out_host;
				if (!rc)
					goto resume_guest;
			}
			pvm_deliver_trap(v, 2, insn);
			goto resume_guest;
		}
	} else if (cause == 12 || cause == 13 || cause == 15) {
		if (!pvm_resolve_fault(v)) {
			if (v->pvcs_enabled) {
				int rc = pvm_pvcs_deliver_event(v, cause, tf->stval);

				if (rc == -EAGAIN)
					goto out_host;
				if (!rc)
					goto resume_guest;
			}
			pvm_deliver_trap(v, cause, tf->stval);
			goto resume_guest;
		}
	} else {
		if (v->pvcs_enabled) {
			int rc = pvm_pvcs_deliver_event(v, cause, tf->stval);

			if (rc == -EAGAIN)
				goto out_host;
			if (!rc)
				goto resume_guest;
		}
		pvm_deliver_trap(v, cause, tf->stval);
		goto resume_guest;
	}

out_host:
	if (v->exit_to_host) {
		local_irq_disable();
		srcu_read_unlock(&v->vcpu.kvm->srcu, srcu_idx);
		return 0;
	}

resume_guest:
	if (v->pvcs_enabled)
		pvm_pvcs_sync_if(v);
	/*
	 * Reflect emulated sstatus writes (FS, SUM, MXR) on U-mode re-entry.
	 * Hardware SIE must stay 0 in the switcher and SPIE=1 on sret; guest
	 * interrupt masking is virtualized in v_sstatus.SR_SIE / PVCS IF.
	 */
	tf->sstatus = (tf->sstatus & ~(SR_SPP | SR_SIE | SR_FS | SR_SUM | (1UL << 19))) |
		      SR_SPIE | (v->v_sstatus & (SR_FS | SR_SUM | (1UL << 19)));

	if ((v->mode == PVM_MODE_SUPERVISOR &&
	     (v->kernel_dirty || v->sup_synced_satp != v->v_satp)) &&
	    v->exit_to_host == false) {
		v->exit_to_host = true;
		v->vcpu.run->exit_reason = KVM_EXIT_INTR;
	}
	if (v->exit_to_host || READ_ONCE(v->tlb_flush_req)) {
		if (!v->exit_to_host) {
			pvm_tf_to_regs(v);
			v->vcpu.run->exit_reason = KVM_EXIT_INTR;
		}
		v->exit_to_host = true;
		local_irq_disable();
		srcu_read_unlock(&v->vcpu.kvm->srcu, srcu_idx);
		return 0;
	}

	if (v->mode == PVM_MODE_USER) {
		if (v->user_dirty) {
			pvm_tf_to_regs(v);
			v->exit_to_host = true;
			v->vcpu.run->exit_reason = KVM_EXIT_INTR;
			local_irq_disable();
			srcu_read_unlock(&v->vcpu.kvm->srcu, srcu_idx);
			return 0;
		}
		if (pvm_maybe_inject_irq(v) == -EAGAIN) {
			pvm_tf_to_regs(v);
			v->exit_to_host = true;
			v->vcpu.run->exit_reason = KVM_EXIT_INTR;
			local_irq_disable();
			srcu_read_unlock(&v->vcpu.kvm->srcu, srcu_idx);
			return 0;
		}
	} else if ((v->v_sstatus & SR_SIE) && (v->v_sip & v->v_sie) &&
		   tf->sepc != (v->v_stvec & ~3UL)) {
		pvm_maybe_inject_irq(v);
	}
	pvm_sync_host_sie(v);
	local_irq_disable();
	ret_satp = pvm_active_satp(v);
	srcu_read_unlock(&v->vcpu.kvm->srcu, srcu_idx);
	return ret_satp;
}

#ifdef CONFIG_FPU
void pvm_fpu_save(struct __riscv_d_ext_state *s)
{
	unsigned long sstatus;

	if (!riscv_has_extension_likely(RISCV_ISA_EXT_D))
		return;
	sstatus = csr_read(CSR_STATUS);
	csr_set(CSR_STATUS, SR_FS);
	__asm__ volatile(
		".option arch, +d\n\t"
		"fsd f0, 0(%0)\n\tfsd f1, 8(%0)\n\tfsd f2, 16(%0)\n\tfsd f3, 24(%0)\n\t"
		"fsd f4, 32(%0)\n\tfsd f5, 40(%0)\n\tfsd f6, 48(%0)\n\tfsd f7, 56(%0)\n\t"
		"fsd f8, 64(%0)\n\tfsd f9, 72(%0)\n\tfsd f10, 80(%0)\n\tfsd f11, 88(%0)\n\t"
		"fsd f12, 96(%0)\n\tfsd f13, 104(%0)\n\tfsd f14, 112(%0)\n\tfsd f15, 120(%0)\n\t"
		"fsd f16, 128(%0)\n\tfsd f17, 136(%0)\n\tfsd f18, 144(%0)\n\tfsd f19, 152(%0)\n\t"
		"fsd f20, 160(%0)\n\tfsd f21, 168(%0)\n\tfsd f22, 176(%0)\n\tfsd f23, 184(%0)\n\t"
		"fsd f24, 192(%0)\n\tfsd f25, 200(%0)\n\tfsd f26, 208(%0)\n\tfsd f27, 216(%0)\n\t"
		"fsd f28, 224(%0)\n\tfsd f29, 232(%0)\n\tfsd f30, 240(%0)\n\tfsd f31, 248(%0)\n\t"
		"frcsr t0\n\tsw t0, 256(%0)\n\t"
		: : "r"(s) : "t0", "memory");
	csr_write(CSR_STATUS, sstatus);
}

void pvm_fpu_restore(struct __riscv_d_ext_state *s)
{
	unsigned long sstatus;

	if (!riscv_has_extension_likely(RISCV_ISA_EXT_D))
		return;
	sstatus = csr_read(CSR_STATUS);
	csr_set(CSR_STATUS, SR_FS);
	__asm__ volatile(
		".option arch, +d\n\t"
		"fld f0, 0(%0)\n\tfld f1, 8(%0)\n\tfld f2, 16(%0)\n\tfld f3, 24(%0)\n\t"
		"fld f4, 32(%0)\n\tfld f5, 40(%0)\n\tfld f6, 48(%0)\n\tfld f7, 56(%0)\n\t"
		"fld f8, 64(%0)\n\tfld f9, 72(%0)\n\tfld f10, 80(%0)\n\tfld f11, 88(%0)\n\t"
		"fld f12, 96(%0)\n\tfld f13, 104(%0)\n\tfld f14, 112(%0)\n\tfld f15, 120(%0)\n\t"
		"fld f16, 128(%0)\n\tfld f17, 136(%0)\n\tfld f18, 144(%0)\n\tfld f19, 152(%0)\n\t"
		"fld f20, 160(%0)\n\tfld f21, 168(%0)\n\tfld f22, 176(%0)\n\tfld f23, 184(%0)\n\t"
		"fld f24, 192(%0)\n\tfld f25, 200(%0)\n\tfld f26, 208(%0)\n\tfld f27, 216(%0)\n\t"
		"fld f28, 224(%0)\n\tfld f29, 232(%0)\n\tfld f30, 240(%0)\n\tfld f31, 248(%0)\n\t"
		"lw t0, 256(%0)\n\tfscsr t0\n\t"
		: : "r"(s) : "t0", "memory");
	/* Mark host FS clean so the next host switch_to does not redundantly save it. */
	csr_write(CSR_STATUS, (sstatus & ~SR_FS) | SR_FS_CLEAN);
}
#endif


/* ---------------- KVM_RUN loop ---------------- */
int pvm_vcpu_run(struct kvm_vcpu *vcpu)
{
	struct vcpu_pvm *v = to_pvm(vcpu);
	int ret = 0;

	vcpu->run->exit_reason = KVM_EXIT_UNKNOWN;

	if (!vcpu->wants_to_run)
		return -EINTR;

	kvm_vcpu_srcu_read_lock(vcpu);
	vcpu_load(vcpu);
	kvm_sigset_activate(vcpu);

	for (;;) {
		if (!vcpu->wants_to_run) {
			ret = -EINTR;
			break;
		}
		pvm_service_tlb_flush(v);
		if (xchg(&v->pvcs_dirty, 0))
			pvm_pvcs_mark_dirty(v);
		if (READ_ONCE(v->mp_state) != KVM_MP_STATE_RUNNABLE) {
			kvm_pvm_vcpu_block(vcpu);
			if (need_resched())
				cond_resched();
			if (signal_pending(current)) {
				ret = -EINTR;
				vcpu->run->exit_reason = KVM_EXIT_INTR;
				break;
			}
			continue;
		}
		if (v->rfence_pending) {
			unsigned long idx;

			for_each_set_bit(idx, v->rfence_wait_map, KVM_MAX_VCPUS) {
				struct kvm_vcpu *tvcpu = kvm_get_vcpu(vcpu->kvm, idx);
				struct vcpu_pvm *tv;
				int seq;

				if (!tvcpu) {
					__clear_bit(idx, v->rfence_wait_map);
					continue;
				}
				tv = to_pvm(tvcpu);
				seq = v->rfence_wait_seq[idx];
				/*
				 * Wrap-safe monotonic comparison: coalesced flushes
				 * advancing ack past seq also cover this request.
				 */
				while ((int)(atomic_read(&tv->tlb_flush_ack) - seq) < 0) {
					/*
					 * If the target left KVM_RUN (e.g. SRST/MMIO exit to
					 * VMM), it is OUTSIDE_GUEST_MODE and will rebuild its
					 * shadow on next entry (kernel_dirty/user_dirty set).
					 */
					if (!READ_ONCE(tvcpu->wants_to_run))
						break;
					/*
					 * Service local pending shootdowns while waiting for
					 * remote acks so concurrent all-CPU SBI RFENCE callers
					 * cannot deadlock waiting on each other.
					 */
					pvm_service_tlb_flush(v);
					if (signal_pending(current))
						goto out_signal;
					if (need_resched())
						cond_resched();
					else
						cpu_relax();
				}
				__clear_bit(idx, v->rfence_wait_map);
			}
			v->rfence_pending = false;
		}
out_signal:;
		if (signal_pending(current)) {
			ret = -EINTR;
			vcpu->run->exit_reason = KVM_EXIT_INTR;
			break;
		}
		if (need_resched())
			cond_resched();
		if (v->need_gup) {
			/*
			 * Batch fault-in up to 256 contiguous GFNs (1 MiB) in process context
			 * to amortize nested page-fault + GUP overhead. In bare mode also
			 * populate the supervisor shadow directly.
			 */
			gfn_t start = v->fault_gfn & ~255UL;
			gfn_t end = start + 256;
			struct kvm_memory_slot *slot = gfn_to_memslot(vcpu->kvm, v->fault_gfn);
			bool bare = ((v->v_satp >> 60) == 0) && !v->bare_dropped;
			gfn_t gfn;

			if (!slot) {
				v->need_gup = false;
				v->exit_to_host = true;
				vcpu->run->exit_reason = KVM_EXIT_INTERNAL_ERROR;
				break;
			}
			if (start < slot->base_gfn)
				start = slot->base_gfn;
			if (end > slot->base_gfn + slot->npages)
				end = slot->base_gfn + slot->npages;
			for (gfn = start; gfn < end; gfn++) {
				unsigned long hva = gfn_to_hva(vcpu->kvm, gfn);
				struct page *page = NULL;

				kvm_pfn_t pfn;
				bool writable = false;

				unsigned long mmu_seq = READ_ONCE(vcpu->kvm->mmu_invalidate_seq);

				if (kvm_is_error_hva(hva)) {
					if (gfn == v->fault_gfn) {
						v->need_gup = false;
						v->exit_to_host = true;
						vcpu->run->exit_reason = KVM_EXIT_INTERNAL_ERROR;
					}
					continue;
				}
				/*
				 * Resolve COW with FOLL_WRITE before installing
				 * writable shadow PTEs. Mark only the faulting
				 * GFN dirty when it was written.
				 */
				unsigned int gup_flags =
					(v->fault_write && !pvm_gfn_is_readonly(v, gfn)) ? FOLL_WRITE : 0;

				if (get_user_pages_unlocked(hva, 1, &page, gup_flags) == 1) {
					pfn = page_to_pfn(page);
					writable = (gup_flags & FOLL_WRITE) != 0;
					if (writable && gfn == v->fault_gfn && v->fault_write) {
						set_page_dirty(page);
						mark_page_dirty(vcpu->kvm, gfn);
					}
				} else {
					if (gfn == v->fault_gfn) {
						v->need_gup = false;
						v->exit_to_host = true;
						vcpu->run->exit_reason = KVM_EXIT_INTERNAL_ERROR;
					}
					continue;
				}
				if (bare && v->mode == PVM_MODE_SUPERVISOR) {
					unsigned long fl = PVM_PTE_R | PVM_PTE_X | PVM_PTE_U;

					if (writable && !pvm_gfn_is_readonly(v, gfn) &&
					    !pvm_pt_wp_check(vcpu->kvm, gfn) &&
					    !pvm_gfn_needs_dirty_wp(v, gfn))
						fl |= PVM_PTE_W;
					pvm_map_leaf_seq(v, v->sup_root_pa, gfn << PAGE_SHIFT,
							 pfn << PAGE_SHIFT, fl, 0, mmu_seq, gfn);
				}
				if (page)
					put_page(page);
			}
			v->need_gup = false;
			v->hctx.loaded_satp = 0;
		}

		/* Complete pending MMIO read from userspace VMM */
		if (v->mmio_pending) {
			u64 val = 0;

			memcpy(&val, vcpu->run->mmio.data, v->mmio_len);
			if (v->mmio_sign_ext) {
				if (v->mmio_len == 1)
					val = (s64)(s8)val;
				else if (v->mmio_len == 2)
					val = (s64)(s16)val;
				else if (v->mmio_len == 4)
					val = (s64)(s32)val;
			}
			pvm_regs_to_tf(v);
			tf_set(&v->tf, v->mmio_rd, val);
			v->tf.sepc = v->mmio_pc_next;
			pvm_tf_to_regs(v);
			v->mmio_pending = false;
		} else {
			pvm_regs_to_tf(v);
		}

		if (v->kernel_dirty || v->sup_synced_satp != v->v_satp)
			pvm_sync_kernel_shadow(v);
		if (v->mode == PVM_MODE_USER && v->user_dirty)
			pvm_sync_user_shadow(v);
		pvm_sync_host_slots(v);
		v->hctx.loaded_satp = 0;
		v->trap_budget = 0;

		/*
		 * Keep kvm->srcu read lock held across U-mode execution and trap
		 * handling: trap handlers access memslots and dirty_bitmap.
		 */
		preempt_disable();
		local_irq_disable();
		/*
		 * Re-check invalidation/dirty requests after disabling IRQs so a
		 * concurrent dirty-log clear or RFENCE cannot slip in right before
		 * entering U-mode with stale writable shadow PTEs.
		 */
		if (READ_ONCE(v->tlb_flush_req) || READ_ONCE(v->mmu_sync_req) ||
		    READ_ONCE(v->fence_i_req) ||
		    v->kernel_dirty ||
		    (v->mode == PVM_MODE_USER && v->user_dirty)) {
			local_irq_enable();
			preempt_enable();
			continue;
		}
		pvm_vcpu_refresh_sip(v);
		if (pvm_maybe_inject_irq(v) == -EAGAIN) {
			local_irq_enable();
			preempt_enable();
			continue;
		}
		vcpu->arch.ran_atleast_once = true;
		atomic_set(&to_kvm_pvm(vcpu->kvm)->shadow_young, 1);
		v->exit_to_host = false;
		/*
		 * Publish IN_GUEST_MODE and vcpu->cpu so generic kvm_vcpu_kick()
		 * from RFENCE / SBI IPI / timer / AIA sends smp_send_reschedule().
		 */
		WRITE_ONCE(vcpu->cpu, raw_smp_processor_id());
		/* Pair with kvm_vcpu_kick() reading mode/cpu after requesting kicks. */
		smp_store_mb(vcpu->mode, IN_GUEST_MODE);
		/*
		 * Pair with remote shooters reading vcpu->mode/cpu in
		 * kvm_vcpu_kick() after publishing flush requests: either
		 * this check observes the request, or the shooter observes
		 * IN_GUEST_MODE and sends a reschedule IPI.
		 */
		smp_mb(); /* Order request publication before observing state. */
		if (READ_ONCE(v->tlb_flush_req) || READ_ONCE(v->mmu_sync_req) ||
		    READ_ONCE(v->fence_i_req) ||
		    v->kernel_dirty ||
		    (v->mode == PVM_MODE_USER && v->user_dirty)) {
			/* Mark exit before clearing cpu for remote kickers. */
			smp_store_mb(vcpu->mode, EXITING_GUEST_MODE);
			WRITE_ONCE(vcpu->cpu, -1);
			/* Publish that this vCPU left U-mode to pending reapers. */
			smp_store_release(&vcpu->mode, OUTSIDE_GUEST_MODE);
			local_irq_enable();
			preempt_enable();
			continue;
		}
#ifdef CONFIG_FPU
		pvm_fpu_save(&v->host_fpu);
		pvm_fpu_restore(&v->fpu);
#endif
		kvm_vcpu_srcu_read_unlock(vcpu);
		smp_mb__after_srcu_read_unlock();
		pvm_switcher_enter(v, pvm_active_satp(v));
		kvm_vcpu_srcu_read_lock(vcpu);
		/* Returns here via longjmp when v->exit_to_host is set */
		smp_store_mb(vcpu->mode, EXITING_GUEST_MODE);
		WRITE_ONCE(vcpu->cpu, -1);
		smp_store_release(&vcpu->mode, OUTSIDE_GUEST_MODE);
#ifdef CONFIG_FPU
		pvm_fpu_save(&v->fpu);
		pvm_fpu_restore(&v->host_fpu);
#endif
		local_irq_enable();
		preempt_enable();

		pvm_tf_to_regs(v);
		if (v->pending_map) {
			v->pending_map = false;
			if (pvm_finish_fault_map(v))
				continue;
		}
		if (v->hsm_stop_req) {
			unsigned long sl_flags;

			raw_spin_lock_irqsave(&v->sip_lock, sl_flags);
			v->hsm_stop_req = false;
			if (!v->hsm_starting)
				/* Publish stop after saving registers for a later restart. */
				smp_store_release(&v->mp_state, KVM_MP_STATE_UNINITIALIZED);
			raw_spin_unlock_irqrestore(&v->sip_lock, sl_flags);
			/* Do not touch v->regs again once UNINITIALIZED is visible. */
			continue;
		}
		if (v->need_gup)
			continue;
		if (vcpu->run->exit_reason == KVM_EXIT_INTR) {
			/*
			 * Host IRQs are enabled here on the host task stack; hrtimer/IRQ
			 * callbacks have run. Inject any pending guest virtual IRQ before
			 * re-entering the guest.
			 */
			pvm_vcpu_refresh_sip(v);
			if (v->pvcs_enabled) {
				pvm_pvcs_sync_if(v);
				pvm_pvcs_update_ip(v, (v->v_sip & v->v_sie) != 0);
			}
			if ((v->v_sip & v->v_sie) &&
			    (v->mode == PVM_MODE_USER || (v->v_sstatus & SR_SIE))) {
				v->guest_idle = false;
				pvm_regs_to_tf(v);
				if (pvm_maybe_inject_irq(v) == -EAGAIN)
					continue;
				pvm_tf_to_regs(v);
			} else if (v->guest_idle) {
				/*
				 * Guest executed wfi with no virtual IRQ pending:
				 * sleep until timer or IRQ.
				 * Keep guest_idle set so kvm_arch_vcpu_runnable() reports false.
				 */
				pvm_vcpu_refresh_sip(v);
				if (!(v->v_sip & v->v_sie))
					kvm_pvm_vcpu_block(vcpu);
				v->guest_idle = false;
			}
			if (signal_pending(current)) {
				ret = -EINTR;
				break;
			}
			continue;
		}
		if (vcpu->run->exit_reason == KVM_EXIT_MMIO ||
		    vcpu->run->exit_reason == KVM_EXIT_SYSTEM_EVENT ||
		    vcpu->run->exit_reason == KVM_EXIT_INTERNAL_ERROR) {
			ret = 0;
			break;
		}
		if (signal_pending(current)) {
			ret = -EINTR;
			vcpu->run->exit_reason = KVM_EXIT_INTR;
			break;
		}
	}

	kvm_sigset_deactivate(vcpu);
	vcpu_put(vcpu);
	kvm_vcpu_srcu_read_unlock(vcpu);
	return ret;
}

/* ---------------- KVM ONE_REG interface ---------------- */
int pvm_vcpu_set_reg(struct kvm_vcpu *vcpu, const struct kvm_one_reg *reg)
{
	struct vcpu_pvm *v = to_pvm(vcpu);
	unsigned long __user *uaddr = (unsigned long __user *)(unsigned long)reg->addr;
	unsigned long reg_num = reg->id & ~(KVM_REG_ARCH_MASK | KVM_REG_SIZE_MASK);
	unsigned long val, type = reg->id & KVM_REG_RISCV_TYPE_MASK;

#ifdef CONFIG_FPU
	if (KVM_REG_SIZE(reg->id) == 4 &&
	    (type == KVM_REG_RISCV_FP_F || type == KVM_REG_RISCV_FP_D)) {
		u32 idx = reg_num & ~(type | KVM_REG_RISCV_SUBTYPE_MASK);
		u32 lo;

		if (idx > 32)
			return -ENOENT;
		if (copy_from_user(&lo, uaddr, 4))
			return -EFAULT;
		if (idx == 32)
			v->fpu.fcsr = lo;
		else
			v->fpu.f[idx] = 0xffffffff00000000ULL | lo;
		return 0;
	}
#endif
	if (KVM_REG_SIZE(reg->id) != sizeof(unsigned long))
		return -EINVAL;
	if (copy_from_user(&val, uaddr, sizeof(val)))
		return -EFAULT;

	switch (type) {
	case KVM_REG_RISCV_CONFIG:
		reg_num &= ~KVM_REG_RISCV_CONFIG;
		if (vcpu->arch.ran_atleast_once)
			return -EBUSY;
		if (reg_num == KVM_REG_RISCV_CONFIG_REG(isa)) {
			v->isa = val & 0x14112dUL; /* imafdc + s + u */
			return 0;
		}
		if (reg_num == KVM_REG_RISCV_CONFIG_REG(satp_mode))
			return (val == (SATP_SV39 >> SATP_MODE_SHIFT)) ? 0 : -EINVAL;
		if (reg_num == KVM_REG_RISCV_CONFIG_REG(mvendorid) ||
		    reg_num == KVM_REG_RISCV_CONFIG_REG(marchid) ||
		    reg_num == KVM_REG_RISCV_CONFIG_REG(mimpid))
			return 0;
		return -ENOENT;
	case KVM_REG_RISCV_CORE:
		reg_num &= ~KVM_REG_RISCV_CORE;
		if (reg_num < sizeof(struct user_regs_struct) / sizeof(unsigned long)) {
			((unsigned long *)&v->regs)[reg_num] = val;
			return 0;
		}
		if (reg_num == KVM_REG_RISCV_CORE_REG(mode)) {
			if (val != KVM_RISCV_MODE_U && val != KVM_RISCV_MODE_S)
				return -EINVAL;
			v->mode = (val == KVM_RISCV_MODE_U) ? PVM_MODE_USER : PVM_MODE_SUPERVISOR;
			if (v->mode == PVM_MODE_SUPERVISOR)
				v->v_sstatus |= SR_SPP;
			else
				v->v_sstatus &= ~SR_SPP;
			return 0;
		}
		break;
	case KVM_REG_RISCV_CSR: {
		static const int csr_map[] = {
			0x100, 0x104, 0x105, 0x140, 0x141, 0x142, 0x143, 0x144, 0x180, 0x106, 0x10a
		};
		unsigned long subtype = reg_num & KVM_REG_RISCV_SUBTYPE_MASK;
		int ok;

		reg_num &= ~(KVM_REG_RISCV_CSR | KVM_REG_RISCV_SUBTYPE_MASK);
		if (subtype == KVM_REG_RISCV_CSR_GENERAL && reg_num < ARRAY_SIZE(csr_map)) {
			pvm_vcsr_write(v, csr_map[reg_num], val, &ok);
			return ok ? 0 : -EINVAL;
		}
		if (subtype == KVM_REG_RISCV_CSR_AIA)
			return kvm_pvm_aia_set_csr(vcpu, reg_num, val);
		break;
	}
	case KVM_REG_RISCV_TIMER:
		reg_num &= ~KVM_REG_RISCV_TIMER;
		if (reg_num == KVM_REG_RISCV_TIMER_REG(frequency)) {
			if (val && val < 1000)
				return -EINVAL;
			v->timer_freq = val ? val : (riscv_timebase ? riscv_timebase : 10000000ULL);
			return 0;
		}
		if (reg_num == KVM_REG_RISCV_TIMER_REG(compare)) {
			pvm_program_timer(v, val);
			return 0;
		}
		if (reg_num == KVM_REG_RISCV_TIMER_REG(state)) {
			if (val & ~1UL)
				return -EINVAL;
			pvm_vcpu_set_timer_pending(v, val & 1);
			return 0;
		}
		break;
#ifdef CONFIG_FPU
	case KVM_REG_RISCV_FP_F:
	case KVM_REG_RISCV_FP_D: {
		u32 reg_size = KVM_REG_SIZE(reg->id);
		u32 idx;

		if (reg_size != 4 && reg_size != 8)
			return -EINVAL;
		idx = reg_num & ~(type | KVM_REG_RISCV_SUBTYPE_MASK);
		if (idx >= 32) {
			if (idx == 32 && reg_size == 4) {
				u32 fcsr;

				if (copy_from_user(&fcsr, uaddr, 4))
					return -EFAULT;
				v->fpu.fcsr = fcsr;
				return 0;
			}
			return -ENOENT;
		}
		if (reg_size == 8) {
			if (copy_from_user(&v->fpu.f[idx], uaddr, 8))
				return -EFAULT;
		} else {
			u32 lo;

			if (copy_from_user(&lo, uaddr, 4))
				return -EFAULT;
			v->fpu.f[idx] = 0xffffffff00000000ULL | lo;
		}
		return 0;
	}
#endif
	case KVM_REG_RISCV_ISA_EXT: {
		unsigned long subtype = reg_num & KVM_REG_RISCV_SUBTYPE_MASK;
		unsigned long idx = reg_num & ~KVM_REG_RISCV_SUBTYPE_MASK & ~KVM_REG_RISCV_ISA_EXT;
		unsigned long i, ext_id;

		if (vcpu->arch.ran_atleast_once)
			return -EBUSY;
		switch (subtype) {
		case KVM_REG_RISCV_ISA_SINGLE:
			return pvm_set_isa_ext_single(v, idx, val);
		case KVM_REG_RISCV_ISA_MULTI_EN:
		case KVM_REG_RISCV_ISA_MULTI_DIS:
			if (idx > KVM_REG_RISCV_ISA_MULTI_REG_LAST)
				return -ENOENT;
			for_each_set_bit(i, &val, BITS_PER_LONG) {
				int rc;

				ext_id = i + idx * BITS_PER_LONG;
				if (ext_id >= KVM_RISCV_ISA_EXT_MAX)
					break;
				rc = pvm_set_isa_ext_single(v, ext_id,
					subtype == KVM_REG_RISCV_ISA_MULTI_EN);
				if (rc)
					return rc;
			}
			return 0;
		default:
			return -ENOENT;
		}
	}
	default:
		break;
	}
	return -ENOENT;
}

int pvm_vcpu_get_reg(struct kvm_vcpu *vcpu, const struct kvm_one_reg *reg)
{
	struct vcpu_pvm *v = to_pvm(vcpu);

#ifdef CONFIG_FPU
	if (KVM_REG_SIZE(reg->id) == 4 &&
	    ((reg->id & KVM_REG_RISCV_TYPE_MASK) == KVM_REG_RISCV_FP_F ||
	     (reg->id & KVM_REG_RISCV_TYPE_MASK) == KVM_REG_RISCV_FP_D)) {
		unsigned long __user *uaddr = (unsigned long __user *)(unsigned long)reg->addr;
		unsigned long reg_num = reg->id & ~(KVM_REG_ARCH_MASK | KVM_REG_SIZE_MASK);
		u32 idx = reg_num & ~(reg->id & KVM_REG_RISCV_TYPE_MASK) &
			  ~KVM_REG_RISCV_SUBTYPE_MASK;
		u32 lo;

		if (idx > 32)
			return -ENOENT;
		lo = (idx == 32) ? v->fpu.fcsr : (u32)v->fpu.f[idx];
		return copy_to_user(uaddr, &lo, 4) ? -EFAULT : 0;
	}
#endif
	unsigned long __user *uaddr = (unsigned long __user *)(unsigned long)reg->addr;
	unsigned long reg_num = reg->id & ~(KVM_REG_ARCH_MASK | KVM_REG_SIZE_MASK);
	unsigned long val = 0, type = reg->id & KVM_REG_RISCV_TYPE_MASK;
	int ok = 1;

	if (KVM_REG_SIZE(reg->id) != sizeof(unsigned long))
		return -EINVAL;

	switch (type) {
	case KVM_REG_RISCV_CONFIG:
		reg_num &= ~KVM_REG_RISCV_CONFIG;
		if (reg_num == KVM_REG_RISCV_CONFIG_REG(isa))
			val = v->isa;
		else if (reg_num == KVM_REG_RISCV_CONFIG_REG(satp_mode))
			val = SATP_SV39 >> SATP_MODE_SHIFT;
		else if (reg_num == KVM_REG_RISCV_CONFIG_REG(mvendorid))
			val = sbi_get_mvendorid();
		else if (reg_num == KVM_REG_RISCV_CONFIG_REG(marchid))
			val = sbi_get_marchid();
		else if (reg_num == KVM_REG_RISCV_CONFIG_REG(mimpid))
			val = sbi_get_mimpid();
		else
			return -ENOENT;
		break;
	case KVM_REG_RISCV_CORE:
		reg_num &= ~KVM_REG_RISCV_CORE;
		if (reg_num < sizeof(struct user_regs_struct) / sizeof(unsigned long))
			val = ((unsigned long *)&v->regs)[reg_num];
		else if (reg_num == KVM_REG_RISCV_CORE_REG(mode))
			val = (v->mode == PVM_MODE_USER) ? KVM_RISCV_MODE_U : KVM_RISCV_MODE_S;
		else
			return -ENOENT;
		break;
	case KVM_REG_RISCV_CSR: {
		static const int csr_map[] = {
			0x100, 0x104, 0x105, 0x140, 0x141, 0x142, 0x143, 0x144, 0x180, 0x106, 0x10a
		};
		unsigned long subtype = reg_num & KVM_REG_RISCV_SUBTYPE_MASK;

		reg_num &= ~(KVM_REG_RISCV_CSR | KVM_REG_RISCV_SUBTYPE_MASK);
		if (subtype == KVM_REG_RISCV_CSR_GENERAL && reg_num < ARRAY_SIZE(csr_map))
			val = pvm_vcsr_read(v, csr_map[reg_num], &ok);
		else if (subtype == KVM_REG_RISCV_CSR_AIA) {
			int rc = kvm_pvm_aia_get_csr(vcpu, reg_num, &val);

			if (rc)
				return rc;
		} else {
			return -ENOENT;
		}
		break;
	}
#ifdef CONFIG_FPU
	case KVM_REG_RISCV_FP_F:
	case KVM_REG_RISCV_FP_D: {
		u32 reg_size = KVM_REG_SIZE(reg->id);
		u32 idx = reg_num & ~(type | KVM_REG_RISCV_SUBTYPE_MASK);

		if (idx == 32 && reg_size == 4) {
			u32 fcsr = v->fpu.fcsr;

			return copy_to_user(uaddr, &fcsr, 4) ? -EFAULT : 0;
		}
		if (idx >= 32)
			return -ENOENT;
		if (reg_size == 8)
			return copy_to_user(uaddr, &v->fpu.f[idx], 8) ? -EFAULT : 0;
		if (reg_size == 4) {
			u32 lo = (u32)v->fpu.f[idx];

			return copy_to_user(uaddr, &lo, 4) ? -EFAULT : 0;
		}
		return -EINVAL;
	}
#endif
	case KVM_REG_RISCV_TIMER:
		reg_num &= ~KVM_REG_RISCV_TIMER;
		if (reg_num == KVM_REG_RISCV_TIMER_REG(frequency))
			val = v->timer_freq;
		else if (reg_num == KVM_REG_RISCV_TIMER_REG(compare))
			val = v->v_stimecmp;
		else if (reg_num == KVM_REG_RISCV_TIMER_REG(time))
			__asm__ volatile("rdtime %0" : "=r"(val));
		else if (reg_num == KVM_REG_RISCV_TIMER_REG(state))
			val = v->timer_pending ? 1 : 0;
		else
			return -ENOENT;
		break;
	case KVM_REG_RISCV_ISA_EXT: {
		unsigned long subtype = reg_num & KVM_REG_RISCV_SUBTYPE_MASK;
		unsigned long idx = reg_num & ~KVM_REG_RISCV_SUBTYPE_MASK & ~KVM_REG_RISCV_ISA_EXT;
		unsigned long i, ext_id;

		switch (subtype) {
		case KVM_REG_RISCV_ISA_SINGLE:
			if (idx >= KVM_RISCV_ISA_EXT_MAX)
				return -ENOENT;
			if (!pvm_isa_ext_capable(idx))
				return -ENOENT;
			val = test_bit(idx, v->isa_ext) ? 1 : 0;
			break;
		case KVM_REG_RISCV_ISA_MULTI_EN:
		case KVM_REG_RISCV_ISA_MULTI_DIS:
			if (idx > KVM_REG_RISCV_ISA_MULTI_REG_LAST)
				return -ENOENT;
			for (i = 0; i < BITS_PER_LONG; i++) {
				ext_id = i + idx * BITS_PER_LONG;
				if (ext_id >= KVM_RISCV_ISA_EXT_MAX)
					break;
				if (pvm_isa_ext_capable(ext_id) && test_bit(ext_id, v->isa_ext))
					val |= KVM_REG_RISCV_ISA_MULTI_MASK(ext_id);
			}
			if (subtype == KVM_REG_RISCV_ISA_MULTI_DIS)
				val = ~val;
			break;
		default:
			return -ENOENT;
		}
		break;
	}
	default:
		return -ENOENT;
	}
	if (copy_to_user(uaddr, &val, sizeof(val)))
		return -EFAULT;
	return 0;
}

static bool pvm_isa_ext_capable(unsigned long idx)
{
	int i;

	if (idx == KVM_RISCV_ISA_EXT_SSAIA && !kvm_riscv_aia_available())
		return false;

	for (i = 0; i < ARRAY_SIZE(pvm_isa_ext_whitelist); i++) {
		if (pvm_isa_ext_whitelist[i] == idx)
			return true;
	}
	return false;
}

static int pvm_set_isa_ext_single(struct vcpu_pvm *v, unsigned long idx, unsigned long val)
{
	if (idx >= KVM_RISCV_ISA_EXT_MAX || !pvm_isa_ext_capable(idx))
		return -ENOENT;
	if (!!val == !!test_bit(idx, v->isa_ext))
		return 0;
	if (val) {
		set_bit(idx, v->isa_ext);
	} else {
		/* Base single-letter ISA extensions cannot be disabled */
		switch (idx) {
		case KVM_RISCV_ISA_EXT_A:
		case KVM_RISCV_ISA_EXT_C:
		case KVM_RISCV_ISA_EXT_D:
		case KVM_RISCV_ISA_EXT_F:
		case KVM_RISCV_ISA_EXT_I:
		case KVM_RISCV_ISA_EXT_M:
			return -EINVAL;
		default:
			clear_bit(idx, v->isa_ext);
			break;
		}
	}
	if (idx == KVM_RISCV_ISA_EXT_SSAIA) {
		v->ssaia = !!val;
		if (v->ssaia)
			__set_bit(RISCV_ISA_EXT_SSAIA, v->vcpu.arch.isa);
		else
			__clear_bit(RISCV_ISA_EXT_SSAIA, v->vcpu.arch.isa);
	}
	return 0;
}

/* ---------------- Module init/exit ---------------- */
int pvm_vcpu_init_pvm(struct kvm_vcpu *vcpu)
{
	struct vcpu_pvm *v = to_pvm(vcpu);

	v->switcher_stack = (void *)__get_free_pages(GFP_KERNEL, 3);
	if (!v->switcher_stack)
		return -ENOMEM;
	v->tf_ptr = &v->tf;
	v->hctx_ptr = &v->hctx;
	/*
	 * Reserve top 16 bytes of the per-vCPU switcher stack: [top+8] holds v
	 * so U-mode trap entry can locate this vCPU without any global state.
	 */
	v->hctx.stack_top = (unsigned long)v->switcher_stack + (8 * PAGE_SIZE) - 16;
	*(struct vcpu_pvm **)((unsigned long)v->switcher_stack + (8 * PAGE_SIZE) - 8) = v;
	v->mode = PVM_MODE_SUPERVISOR;
	v->hart_id = vcpu->vcpu_idx;
	v->mp_state = (vcpu->vcpu_idx == 0) ? KVM_MP_STATE_RUNNABLE : KVM_MP_STATE_UNINITIALIZED;
	raw_spin_lock_init(&v->sip_lock);
	raw_spin_lock_init(&v->mmu_lock);
	atomic_set(&v->tlb_flush_seq, 0);
	atomic_set(&v->tlb_flush_ack, 0);
	/* Base ISA bitmap: a(0), c(2), i(8), m(12), s(18), u(20), plus f/d if host has D */
	v->isa = (1UL << 0) | (1UL << 2) | (1UL << 8) | (1UL << 12) |
		 (1UL << 18) | (1UL << 20);
	if (riscv_has_extension_likely(RISCV_ISA_EXT_D))
		v->isa |= (1UL << 3) | (1UL << 5);
	v->ssaia = kvm_riscv_aia_available();
	if (v->ssaia)
		__set_bit(RISCV_ISA_EXT_SSAIA, vcpu->arch.isa);
	{
		int i;

		for (i = 0; i < ARRAY_SIZE(pvm_isa_ext_whitelist); i++)
			set_bit(pvm_isa_ext_whitelist[i], v->isa_ext);
	}
	v->timer_freq = riscv_timebase ? riscv_timebase : 10000000ULL;
	hrtimer_setup(&v->timer, pvm_timer_fn, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	kvm_pvm_aia_vcpu_init(vcpu);
	if (pvm_mmu_init_vcpu(v)) {
		kvm_pvm_aia_vcpu_deinit(vcpu);
		free_pages((unsigned long)v->switcher_stack, 3);
		v->switcher_stack = NULL;
		return -ENOMEM;
	}
	v->huge_gup_pages = kcalloc(512, sizeof(struct page *), GFP_KERNEL);
	if (!v->huge_gup_pages) {
		pvm_mmu_destroy_vcpu(v);
		kvm_pvm_aia_vcpu_deinit(vcpu);
		free_pages((unsigned long)v->switcher_stack, 3);
		v->switcher_stack = NULL;
		return -ENOMEM;
	}
	return 0;
}

void pvm_vcpu_uninit_pvm(struct kvm_vcpu *vcpu)
{
	struct vcpu_pvm *v = to_pvm(vcpu);

	kfree(v->huge_gup_pages);
	v->huge_gup_pages = NULL;

	hrtimer_cancel(&v->timer);
	{
		struct page *old_page;
		unsigned long sl_flags;

		raw_spin_lock_irqsave(&v->sip_lock, sl_flags);
		old_page = v->pvcs_page;
		v->pvcs_page = NULL;
		v->pvcs_enabled = false;
		v->pvcs_registered = false;
		raw_spin_unlock_irqrestore(&v->sip_lock, sl_flags);
		if (old_page)
			put_page(old_page);
	}
	kvm_pvm_aia_vcpu_deinit(vcpu);
	pvm_mmu_destroy_vcpu(v);
	if (v->switcher_stack) {
		free_pages((unsigned long)v->switcher_stack, 3);
		v->switcher_stack = NULL;
	}
}

static int __init pvm_init(void)
{
	int r;

	if (IS_ENABLED(CONFIG_PVM_GUEST))
		return -ENODEV;
	if ((csr_read(CSR_SATP) >> 60) != 8) {
		pr_err("kvm-pvm: host kernel must run with Sv39 paging\n");
		return -ENODEV;
	}

	/* Claim backend exclusivity BEFORE mutating any shared AIA state. */
	r = kvm_riscv_backend_register(&kvm_riscv_pvm_ops);
	if (r)
		return r;
	r = kvm_riscv_aia_pvm_register();
	if (r)
		goto err_unregister;
	r = kvm_init(sizeof(struct vcpu_pvm), __alignof__(struct vcpu_pvm), THIS_MODULE);
	if (r)
		goto err_aia_unreg;
	pr_info("kvm-pvm: in-kernel AIA (APLIC + IMSIC EMUL) registered\n");
	pr_info("kvm-pvm: RISC-V PVM backend registered\n");
	return 0;
err_aia_unreg:
	kvm_riscv_aia_pvm_unregister();
err_unregister:
	kvm_riscv_backend_unregister(&kvm_riscv_pvm_ops);
	return r;
}
module_init(pvm_init);

static void __exit pvm_exit(void)
{
	kvm_exit();
	kvm_riscv_aia_pvm_unregister();
	kvm_riscv_backend_unregister(&kvm_riscv_pvm_ops);
}
module_exit(pvm_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("RISC-V Pagetable-based Virtual Machine (PVM) KVM backend");
