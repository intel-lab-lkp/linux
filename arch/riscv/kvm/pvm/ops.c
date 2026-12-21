// SPDX-License-Identifier: GPL-2.0
/*
 * RISC-V PVM backend operations registered with the generic KVM core.
 */
#include <linux/kvm_host.h>
#include <linux/kvm_types.h>
#include <linux/mm.h>
#include <linux/uaccess.h>
#include <asm/kvm_riscv_ops.h>
#include "pvm.h"

static int kvm_pvm_vcpu_run(struct kvm_vcpu *vcpu)
{
	return pvm_vcpu_run(vcpu);
}
/* ---- vCPU lifecycle ---- */
static int kvm_pvm_vcpu_precreate(struct kvm *kvm, unsigned int id)
{
	/* In-kernel AIA allocates per-vCPU IMSIC state at KVM_CREATE_VCPU time */
	if (kvm_riscv_aia_initialized(kvm))
		return -EBUSY;
	return 0;
}

static int kvm_pvm_vcpu_create(struct kvm_vcpu *vcpu)
{
	return pvm_vcpu_init_pvm(vcpu);
}

static void kvm_pvm_vcpu_postcreate(struct kvm_vcpu *vcpu)
{
	struct vcpu_pvm *v = to_pvm(vcpu);

	/* vcpu_idx is valid at postcreate: set boot state and hart ID. */
	v->hart_id = vcpu->vcpu_idx;
	v->mp_state = (vcpu->vcpu_idx == 0) ? KVM_MP_STATE_RUNNABLE :
					     KVM_MP_STATE_UNINITIALIZED;
}

static void kvm_pvm_vcpu_destroy(struct kvm_vcpu *vcpu)
{
	pvm_vcpu_uninit_pvm(vcpu);
}

static int kvm_pvm_vcpu_runnable(struct kvm_vcpu *vcpu)
{
	struct vcpu_pvm *v = to_pvm(vcpu);

	/* Wake blocked vCPUs (idle or stopped) to service shootdowns. */
	if (READ_ONCE(v->tlb_flush_req) || READ_ONCE(v->mmu_sync_req) ||
	    READ_ONCE(v->fence_i_req))
		return 1;
	if (v->mp_state != KVM_MP_STATE_RUNNABLE)
		return 0;
	if (READ_ONCE(v->guest_idle) && !(READ_ONCE(v->v_sip) & READ_ONCE(v->v_sie)))
		return 0;
	return 1;
}

static bool kvm_pvm_vcpu_in_kernel(struct kvm_vcpu *vcpu)
{
	return to_pvm(vcpu)->mode == PVM_MODE_SUPERVISOR;
}

static void kvm_pvm_vcpu_load(struct kvm_vcpu *vcpu, int cpu) {}
static void kvm_pvm_vcpu_put(struct kvm_vcpu *vcpu) {}

static long kvm_pvm_vcpu_ioctl(struct file *filp, unsigned int ioctl, unsigned long arg)
{
	struct kvm_vcpu *vcpu = filp->private_data;
	void __user *argp = (void __user *)arg;
	int r = -ENOIOCTLCMD;

	switch (ioctl) {
	case KVM_SET_ONE_REG:
	case KVM_GET_ONE_REG: {
		struct kvm_one_reg reg;

		if (copy_from_user(&reg, argp, sizeof(reg)))
			return -EFAULT;
		if (ioctl == KVM_SET_ONE_REG)
			return pvm_vcpu_set_reg(vcpu, &reg);
		return pvm_vcpu_get_reg(vcpu, &reg);
	}
	case KVM_GET_REG_LIST: {
		static const int csr_s[] = {
			0x100, 0x104, 0x105, 0x140, 0x141, 0x142, 0x143, 0x144, 0x180, 0x106, 0x10a
		};
		struct kvm_reg_list __user *user_list = argp;
		struct kvm_reg_list reg_list;
		u64 *regs;
		unsigned int i, n = 0, user_n;
		int ret = 0;

		if (copy_from_user(&reg_list, user_list, sizeof(reg_list)))
			return -EFAULT;
		user_n = reg_list.n;
		regs = kcalloc(192, sizeof(u64), GFP_KERNEL);
		if (!regs)
			return -ENOMEM;

#define ADD_REG(sz, grp, idx) \
		(regs[n++] = KVM_REG_RISCV | (sz) | (grp) | (idx))
		ADD_REG(KVM_REG_SIZE_U64, KVM_REG_RISCV_CONFIG, KVM_REG_RISCV_CONFIG_REG(isa));
		ADD_REG(KVM_REG_SIZE_U64, KVM_REG_RISCV_CONFIG,
			KVM_REG_RISCV_CONFIG_REG(satp_mode));
		ADD_REG(KVM_REG_SIZE_U64, KVM_REG_RISCV_CORE, KVM_REG_RISCV_CORE_REG(regs.pc));
		ADD_REG(KVM_REG_SIZE_U64, KVM_REG_RISCV_CORE, KVM_REG_RISCV_CORE_REG(mode));
		for (i = KVM_REG_RISCV_CORE_REG(regs.ra); i <= KVM_REG_RISCV_CORE_REG(regs.t6); i++)
			ADD_REG(KVM_REG_SIZE_U64, KVM_REG_RISCV_CORE, i);
		for (i = 0; i < ARRAY_SIZE(csr_s); i++)
			ADD_REG(KVM_REG_SIZE_U64, KVM_REG_RISCV_CSR | KVM_REG_RISCV_CSR_GENERAL,
				offsetof(struct kvm_riscv_csr, sstatus) /
				sizeof(unsigned long) + i);
		if (to_pvm(vcpu)->ssaia) {
			ADD_REG(KVM_REG_SIZE_U64, KVM_REG_RISCV_CSR | KVM_REG_RISCV_CSR_AIA,
				KVM_REG_RISCV_CSR_AIA_REG(siselect));
			ADD_REG(KVM_REG_SIZE_U64, KVM_REG_RISCV_CSR | KVM_REG_RISCV_CSR_AIA,
				KVM_REG_RISCV_CSR_AIA_REG(iprio1));
			ADD_REG(KVM_REG_SIZE_U64, KVM_REG_RISCV_CSR | KVM_REG_RISCV_CSR_AIA,
				KVM_REG_RISCV_CSR_AIA_REG(iprio2));
		}
		ADD_REG(KVM_REG_SIZE_U64, KVM_REG_RISCV_TIMER, KVM_REG_RISCV_TIMER_REG(frequency));
		ADD_REG(KVM_REG_SIZE_U64, KVM_REG_RISCV_TIMER, KVM_REG_RISCV_TIMER_REG(time));
		ADD_REG(KVM_REG_SIZE_U64, KVM_REG_RISCV_TIMER, KVM_REG_RISCV_TIMER_REG(compare));
		ADD_REG(KVM_REG_SIZE_U64, KVM_REG_RISCV_TIMER, KVM_REG_RISCV_TIMER_REG(state));
#ifdef CONFIG_FPU
		for (i = 0; i < 32; i++) {
			ADD_REG(KVM_REG_SIZE_U32, KVM_REG_RISCV_FP_F, i);
			ADD_REG(KVM_REG_SIZE_U64, KVM_REG_RISCV_FP_D, i);
		}
		ADD_REG(KVM_REG_SIZE_U32, KVM_REG_RISCV_FP_F, 32);
		ADD_REG(KVM_REG_SIZE_U32, KVM_REG_RISCV_FP_D, 32);
#endif
		for (i = 0; i < ARRAY_SIZE(pvm_isa_ext_whitelist); i++)
			ADD_REG(KVM_REG_SIZE_U64, KVM_REG_RISCV_ISA_EXT | KVM_REG_RISCV_ISA_SINGLE,
				pvm_isa_ext_whitelist[i]);
#undef ADD_REG

		reg_list.n = n;
		if (copy_to_user(user_list, &reg_list, sizeof(reg_list)))
			ret = -EFAULT;
		else if (user_n < n)
			ret = -E2BIG;
		else if (copy_to_user(user_list->reg, regs, n * sizeof(u64)))
			ret = -EFAULT;
		kfree(regs);
		return ret;
	}
	default:
		break;
	}
	return r;
}

static int kvm_pvm_vcpu_get_regs(struct kvm_vcpu *vcpu, struct kvm_regs *regs)
{
	return -EINVAL;
}
static int kvm_pvm_vcpu_set_regs(struct kvm_vcpu *vcpu, struct kvm_regs *regs)
{
	return -EINVAL;
}
static int kvm_pvm_vcpu_get_sregs(struct kvm_vcpu *vcpu, struct kvm_sregs *sregs)
{
	return -EINVAL;
}
static int kvm_pvm_vcpu_set_sregs(struct kvm_vcpu *vcpu, struct kvm_sregs *sregs)
{
	return -EINVAL;
}
static int kvm_pvm_vcpu_get_fpu(struct kvm_vcpu *vcpu, struct kvm_fpu *fpu)
{
	return -EINVAL;
}
static int kvm_pvm_vcpu_set_fpu(struct kvm_vcpu *vcpu, struct kvm_fpu *fpu)
{
	return -EINVAL;
}
static int kvm_pvm_vcpu_translate(struct kvm_vcpu *vcpu, struct kvm_translation *tr)
{
	return -EOPNOTSUPP;
}

static int kvm_pvm_vcpu_get_mpstate(struct kvm_vcpu *vcpu, struct kvm_mp_state *mp_state)
{
	mp_state->mp_state = to_pvm(vcpu)->mp_state;
	return 0;
}

static int kvm_pvm_vcpu_set_mpstate(struct kvm_vcpu *vcpu, struct kvm_mp_state *mp_state)
{
	struct vcpu_pvm *v = to_pvm(vcpu);
	unsigned long sl_flags;

	if (mp_state->mp_state != KVM_MP_STATE_RUNNABLE &&
	    mp_state->mp_state != KVM_MP_STATE_STOPPED &&
	    mp_state->mp_state != KVM_MP_STATE_UNINITIALIZED)
		return -EINVAL;
	raw_spin_lock_irqsave(&v->sip_lock, sl_flags);
	if (!v->hsm_starting)
		/* Pair with HSM hart_start acquiring sip_lock before reading mp_state. */
		smp_store_release(&v->mp_state, mp_state->mp_state);
	raw_spin_unlock_irqrestore(&v->sip_lock, sl_flags);
	if (mp_state->mp_state == KVM_MP_STATE_RUNNABLE)
		kvm_vcpu_kick(vcpu);
	return 0;
}

static int kvm_pvm_vcpu_set_guest_debug(struct kvm_vcpu *vcpu, struct kvm_guest_debug *dbg)
{
	return -EOPNOTSUPP;
}

/* ---- VM lifecycle & ioctls ---- */
static int kvm_pvm_init_vm(struct kvm *kvm, unsigned long type)
{
	struct kvm_pvm_arch *kpvm;

	if (type)
		return -EINVAL;
	kpvm = to_kvm_pvm(kvm);
	kvm->arch.pgd_levels = 3;
	spin_lock_init(&kpvm->mmu_lock);
	raw_spin_lock_init(&kpvm->wp_lock);
	hash_init(kpvm->pt_wp_hash);
	xa_init(&kpvm->pt_wp_2m);
	raw_spin_lock_init(&kpvm->pfn_lock);
	xa_init(&kpvm->pfn_refs);
	raw_spin_lock_init(&kpvm->rmap_lock);
	hash_init(kpvm->rmap_hash);
	hash_init(kpvm->huge_hash);
	atomic_set(&kpvm->rmap_wp_gen, 0);
	pvm_reap_init(kvm);
	atomic_set(&kpvm->shadow_young, 1);
	INIT_LIST_HEAD(&kpvm->shadow_pages);
	kvm_riscv_aia_init_vm(kvm);
	return 0;
}

static void kvm_pvm_destroy_vm(struct kvm *kvm)
{
	struct kvm_pvm_arch *kpvm = to_kvm_pvm(kvm);

	cancel_delayed_work_sync(&kpvm->reap_work);
	kvm_destroy_vcpus(kvm);
	pvm_reap_destroy(kvm);
	pvm_pt_wp_free_all(kvm);
	kvm_riscv_aia_destroy_vm(kvm);
}

static int kvm_pvm_check_extension(struct kvm *kvm, long ext)
{
	switch (ext) {
	case KVM_CAP_IOEVENTFD_ANY_LENGTH:
	case KVM_CAP_IOEVENTFD_NO_LENGTH:
	case KVM_CAP_IRQFD:
	case KVM_CAP_MANUAL_DIRTY_LOG_PROTECT2:
	case KVM_CAP_SIGNAL_MSI:
		return 1;
	case KVM_CAP_MAX_VCPU_ID:
		return KVM_MAX_VCPU_IDS;
	case KVM_CAP_VM_GPA_BITS:
		return 41;
	default:
		return 0;
	}
}

static int kvm_pvm_vm_ioctl(struct file *filp, unsigned int ioctl, unsigned long arg)
{
	return -ENOIOCTLCMD;
}

static long kvm_pvm_dev_ioctl(struct file *filp, unsigned int ioctl, unsigned long arg)
{
	return -ENOIOCTLCMD;
}

/* Interrupt pending-bit helpers used by aia_imsic.c in emulated mode */
static int kvm_pvm_vcpu_set_interrupt(struct kvm_vcpu *vcpu, unsigned int irq)
{
	if (irq >= IRQ_LOCAL_MAX)
		return -EINVAL;
	set_bit(irq, vcpu->arch.irqs_pending);
	if (irq == IRQ_VS_EXT) {
		pvm_vcpu_refresh_sip(to_pvm(vcpu));
		/*
		 * IMSIC RMW in the S-mode trap handler runs with
		 * vcpu->mode == IN_GUEST_MODE on the running vCPU itself;
		 * kicking ourselves would leave mode stuck at EXITING_GUEST_MODE.
		 */
		if (kvm_get_running_vcpu() != vcpu)
			kvm_vcpu_kick(vcpu);
	}
	return 0;
}

static int kvm_pvm_vcpu_unset_interrupt(struct kvm_vcpu *vcpu, unsigned int irq)
{
	if (irq >= IRQ_LOCAL_MAX)
		return -EINVAL;
	clear_bit(irq, vcpu->arch.irqs_pending);
	if (irq == IRQ_VS_EXT) {
		pvm_vcpu_refresh_sip(to_pvm(vcpu));
	}
	return 0;
}

static bool kvm_pvm_vcpu_has_interrupts(struct kvm_vcpu *vcpu, u64 mask)
{
	return !!(READ_ONCE(vcpu->arch.irqs_pending[0]) & mask);
}



bool kvm_pvm_aia_initialized(struct kvm *kvm)
{
	return kvm_riscv_aia_initialized(kvm);
}

int kvm_pvm_aia_rmw_imsic(struct kvm_vcpu *vcpu, unsigned long isel,
			  unsigned long *val, unsigned long new_val,
			  unsigned long wr_mask)
{
	if (!kvm_riscv_aia_initialized(vcpu->kvm) ||
	    !vcpu->arch.aia_context.imsic_state)
		return -ENODEV;
	return kvm_riscv_vcpu_aia_imsic_rmw(vcpu, isel, val, new_val, wr_mask);
}

void kvm_pvm_aia_vcpu_init(struct kvm_vcpu *vcpu) { kvm_riscv_vcpu_aia_init(vcpu); }

void kvm_pvm_aia_vcpu_deinit(struct kvm_vcpu *vcpu) { kvm_riscv_vcpu_aia_deinit(vcpu); }

int kvm_pvm_aia_get_csr(struct kvm_vcpu *vcpu, unsigned long reg_num, unsigned long *val)
{
#ifndef CONFIG_32BIT
	if (reg_num == KVM_REG_RISCV_CSR_AIA_REG(sieh) ||
	    reg_num == KVM_REG_RISCV_CSR_AIA_REG(siph) ||
	    reg_num == KVM_REG_RISCV_CSR_AIA_REG(iprio1h) ||
	    reg_num == KVM_REG_RISCV_CSR_AIA_REG(iprio2h))
		return -EINVAL;
#endif
	return kvm_riscv_vcpu_aia_get_csr(vcpu, reg_num, val);
}

int kvm_pvm_aia_set_csr(struct kvm_vcpu *vcpu, unsigned long reg_num, unsigned long val)
{
#ifndef CONFIG_32BIT
	if (reg_num == KVM_REG_RISCV_CSR_AIA_REG(sieh) ||
	    reg_num == KVM_REG_RISCV_CSR_AIA_REG(siph) ||
	    reg_num == KVM_REG_RISCV_CSR_AIA_REG(iprio1h) ||
	    reg_num == KVM_REG_RISCV_CSR_AIA_REG(iprio2h))
		return -EINVAL;
#endif
	return kvm_riscv_vcpu_aia_set_csr(vcpu, reg_num, val);
}

/* ---- Memory slots & stats ---- */
static void kvm_pvm_commit_memory_region(struct kvm *kvm,
				   struct kvm_memory_slot *old,
				   const struct kvm_memory_slot *new_slot,
				   enum kvm_mr_change change)
{
	if (change != KVM_MR_CREATE)
		pvm_flush_shadow(kvm);
}

static int kvm_pvm_prepare_memory_region(struct kvm *kvm, const struct kvm_memory_slot *old,
				   struct kvm_memory_slot *new, enum kvm_mr_change change)
{
	hva_t hva, reg_end, size;
	bool writable;
	int ret = 0;

	if (change != KVM_MR_CREATE && change != KVM_MR_MOVE &&
	    change != KVM_MR_FLAGS_ONLY)
		return 0;
	/* PVM Sv39 guest GPA space is 41 bits (2 TiB). */
	if (new->base_gfn + new->npages > (1ULL << (41 - PAGE_SHIFT)))
		return -EFAULT;

	hva = new->userspace_addr;
	size = new->npages << PAGE_SHIFT;
	reg_end = hva + size;
	writable = !(new->flags & KVM_MEM_READONLY);

	mmap_read_lock(current->mm);
	do {
		struct vm_area_struct *vma = find_vma_intersection(current->mm, hva, reg_end);
		hva_t vm_end;

		if (!vma)
			break;
		if (writable && !(vma->vm_flags & VM_WRITE)) {
			ret = -EPERM;
			break;
		}
		vm_end = min(reg_end, vma->vm_end);
		if ((vma->vm_flags & VM_PFNMAP) &&
		    (new->flags & KVM_MEM_LOG_DIRTY_PAGES)) {
			ret = -EINVAL;
			break;
		}
		hva = vm_end;
	} while (hva < reg_end);
	mmap_read_unlock(current->mm);
	return ret;
}

static void kvm_pvm_free_memslot(struct kvm *kvm, struct kvm_memory_slot *slot) {}
static void kvm_pvm_memslots_updated(struct kvm *kvm, u64 gen) {}
/*
 * Publish mmu_sync_req and wait for running vCPUs to reload satp.
 * Memslot changes additionally rebuild the shadow in commit_memory_region.
 */
static void kvm_pvm_flush_shadow_all(struct kvm *kvm)
{
	pvm_flush_shadow(kvm);
}
static void kvm_pvm_flush_shadow_memslot(struct kvm *kvm, struct kvm_memory_slot *slot)
{
	pvm_flush_shadow(kvm);
}
static void kvm_pvm_sync_dirty_log(struct kvm *kvm, struct kvm_memory_slot *memslot) {}
static void kvm_pvm_mmu_enable_log_dirty_pt_masked(struct kvm *kvm, struct kvm_memory_slot *slot,
					     gfn_t gfn_offset, unsigned long mask)
{
	pvm_shadow_wp_range(kvm, slot, gfn_offset, mask);
}

static int kvm_pvm_flush_remote_tlbs_range(struct kvm *kvm, gfn_t gfn, u64 nr_pages)
{
	pvm_request_tlb_sync(kvm);
	return 0;
}

static bool kvm_pvm_age_gfn(struct kvm *kvm, struct kvm_gfn_range *range)
{
	return pvm_age_gfn(kvm, range);
}
static bool kvm_pvm_test_age_gfn(struct kvm *kvm, struct kvm_gfn_range *range)
{
	return atomic_read(&to_kvm_pvm(kvm)->shadow_young) != 0;
}
static bool kvm_pvm_unmap_gfn_range(struct kvm *kvm, struct kvm_gfn_range *range)
{
	return pvm_unmap_gfn_range(kvm, range);
}
static int kvm_pvm_cpu_has_pending_timer(struct kvm_vcpu *vcpu)
{
	struct vcpu_pvm *v = to_pvm(vcpu);

	if (READ_ONCE(v->mp_state) != KVM_MP_STATE_RUNNABLE)
		return 0;
	return READ_ONCE(v->timer_pending) != 0;
}
static vm_fault_t kvm_pvm_vcpu_fault(struct kvm_vcpu *vcpu, struct vm_fault *vmf)
{
	return VM_FAULT_SIGBUS;
}

int kvm_pvm_io_bus_read(struct kvm_vcpu *vcpu, gpa_t addr, int len, void *val)
{
	return kvm_io_bus_read(vcpu, KVM_MMIO_BUS, addr, len, val);
}

void kvm_pvm_vcpu_block(struct kvm_vcpu *vcpu)
{
	WRITE_ONCE(vcpu->cpu, raw_smp_processor_id());
	/*
	 * Never block with kvm->srcu held: KVM_IOEVENTFD / memslot updates
	 * call synchronize_srcu_expedited(&kvm->srcu) from other threads.
	 */
	kvm_vcpu_srcu_read_unlock(vcpu);
	kvm_vcpu_block(vcpu);
	WRITE_ONCE(vcpu->cpu, -1);
	kvm_vcpu_srcu_read_lock(vcpu);
}

int kvm_pvm_io_bus_write(struct kvm_vcpu *vcpu, gpa_t addr, int len, const void *val)
{
	return kvm_io_bus_write(vcpu, KVM_MMIO_BUS, addr, len, val);
}

static long kvm_pvm_vcpu_unlocked_ioctl(struct file *filp, unsigned int ioctl, unsigned long arg)
{
	struct kvm_vcpu *vcpu = filp->private_data;

	if (ioctl == KVM_INTERRUPT) {
		struct kvm_interrupt irq;

		if (copy_from_user(&irq, (void __user *)arg, sizeof(irq)))
			return -EFAULT;
		if (irq.irq == KVM_INTERRUPT_SET)
			return kvm_pvm_vcpu_set_interrupt(vcpu, IRQ_VS_EXT);
		return kvm_pvm_vcpu_unset_interrupt(vcpu, IRQ_VS_EXT);
	}
	return -ENOIOCTLCMD;
}

static int kvm_pvm_vm_enable_cap(struct kvm *kvm, struct kvm_enable_cap *cap)
{
	return -EINVAL;
}

const struct kvm_riscv_ops kvm_riscv_pvm_ops = {
	.name = "pvm",
	.check_extension = kvm_pvm_check_extension,
	.dev_ioctl = kvm_pvm_dev_ioctl,
	.vm_ioctl = kvm_pvm_vm_ioctl,
	.vm_enable_cap = kvm_pvm_vm_enable_cap,
	.init_vm = kvm_pvm_init_vm,
	.destroy_vm = kvm_pvm_destroy_vm,
	.vcpu_precreate = kvm_pvm_vcpu_precreate,
	.vcpu_create = kvm_pvm_vcpu_create,
	.vcpu_postcreate = kvm_pvm_vcpu_postcreate,
	.vcpu_destroy = kvm_pvm_vcpu_destroy,
	.vcpu_load = kvm_pvm_vcpu_load,
	.vcpu_put = kvm_pvm_vcpu_put,
	.vcpu_runnable = kvm_pvm_vcpu_runnable,
	.vcpu_in_kernel = kvm_pvm_vcpu_in_kernel,
	.vcpu_run = kvm_pvm_vcpu_run,
	.vcpu_ioctl = kvm_pvm_vcpu_ioctl,
	.vcpu_unlocked_ioctl = kvm_pvm_vcpu_unlocked_ioctl,
	.vcpu_fault = kvm_pvm_vcpu_fault,
	.vcpu_get_regs = kvm_pvm_vcpu_get_regs,
	.vcpu_set_regs = kvm_pvm_vcpu_set_regs,
	.vcpu_get_sregs = kvm_pvm_vcpu_get_sregs,
	.vcpu_set_sregs = kvm_pvm_vcpu_set_sregs,
	.vcpu_get_fpu = kvm_pvm_vcpu_get_fpu,
	.vcpu_set_fpu = kvm_pvm_vcpu_set_fpu,
	.vcpu_get_mpstate = kvm_pvm_vcpu_get_mpstate,
	.vcpu_set_mpstate = kvm_pvm_vcpu_set_mpstate,
	.vcpu_set_guest_debug = kvm_pvm_vcpu_set_guest_debug,
	.vcpu_translate = kvm_pvm_vcpu_translate,
	.vcpu_set_interrupt = kvm_pvm_vcpu_set_interrupt,
	.vcpu_unset_interrupt = kvm_pvm_vcpu_unset_interrupt,
	.vcpu_has_interrupts = kvm_pvm_vcpu_has_interrupts,
	.cpu_has_pending_timer = kvm_pvm_cpu_has_pending_timer,
	.prepare_memory_region = kvm_pvm_prepare_memory_region,
	.commit_memory_region = kvm_pvm_commit_memory_region,
	.free_memslot = kvm_pvm_free_memslot,
	.memslots_updated = kvm_pvm_memslots_updated,
	.flush_shadow_all = kvm_pvm_flush_shadow_all,
	.flush_shadow_memslot = kvm_pvm_flush_shadow_memslot,
	.sync_dirty_log = kvm_pvm_sync_dirty_log,
	.mmu_enable_log_dirty_pt_masked = kvm_pvm_mmu_enable_log_dirty_pt_masked,
	.flush_remote_tlbs_range = kvm_pvm_flush_remote_tlbs_range,
	.unmap_gfn_range = kvm_pvm_unmap_gfn_range,
	.age_gfn = kvm_pvm_age_gfn,
	.test_age_gfn = kvm_pvm_test_age_gfn,
};
