// SPDX-License-Identifier: GPL-2.0
/*
 * Generic RISC-V KVM architecture entry points.
 * Dispatches hardware-dependent operations to the active virtualization
 * backend (kvm-riscv-h.ko). Backend-independent facilities
 * (stats, IRQ routing into the shared in-kernel AIA, common capabilities)
 * live here once for all backends.
 */
#include <linux/kvm_host.h>
#include <linux/kvm_types.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/module.h>
#include <asm/kvm_mmu.h>
#include <asm/kvm_riscv_ops.h>

void kvm_arch_disable_virtualization_cpu(void);

static const struct kvm_riscv_ops *riscv_kvm_ops;
static DEFINE_MUTEX(riscv_kvm_backend_lock);

int kvm_riscv_backend_register(const struct kvm_riscv_ops *ops)
{
	int rc = 0;

	mutex_lock(&riscv_kvm_backend_lock);
	if (riscv_kvm_ops) {
		pr_err("kvm: RISC-V backend '%s' already registered\n",
		       riscv_kvm_ops->name);
		rc = -EBUSY;
	} else {
		/* Publish before kvm_init() exposes /dev/kvm to userspace. */
		WRITE_ONCE(riscv_kvm_ops, ops);
	}
	mutex_unlock(&riscv_kvm_backend_lock);
	return rc;
}
EXPORT_SYMBOL_GPL(kvm_riscv_backend_register);

void kvm_riscv_backend_unregister(const struct kvm_riscv_ops *ops)
{
	mutex_lock(&riscv_kvm_backend_lock);
	if (riscv_kvm_ops == ops)
		WRITE_ONCE(riscv_kvm_ops, NULL);
	mutex_unlock(&riscv_kvm_backend_lock);
}
EXPORT_SYMBOL_GPL(kvm_riscv_backend_unregister);

#define KVM_RISCV_OPS() (READ_ONCE(riscv_kvm_ops))

/* ---- Stats (shared layout in struct kvm_vcpu_arch / kvm_arch) ---- */
const struct kvm_stats_desc kvm_vcpu_stats_desc[] = {
	KVM_GENERIC_VCPU_STATS(),
	STATS_DESC_COUNTER(VCPU, ecall_exit_stat),
	STATS_DESC_COUNTER(VCPU, wfi_exit_stat),
	STATS_DESC_COUNTER(VCPU, wrs_exit_stat),
	STATS_DESC_COUNTER(VCPU, mmio_exit_user),
	STATS_DESC_COUNTER(VCPU, mmio_exit_kernel),
	STATS_DESC_COUNTER(VCPU, csr_exit_user),
	STATS_DESC_COUNTER(VCPU, csr_exit_kernel),
	STATS_DESC_COUNTER(VCPU, signal_exits),
	STATS_DESC_COUNTER(VCPU, exits),
	STATS_DESC_COUNTER(VCPU, instr_illegal_exits),
	STATS_DESC_COUNTER(VCPU, load_misaligned_exits),
	STATS_DESC_COUNTER(VCPU, store_misaligned_exits),
	STATS_DESC_COUNTER(VCPU, load_access_exits),
	STATS_DESC_COUNTER(VCPU, store_access_exits),
};

const struct kvm_stats_header kvm_vcpu_stats_header = {
	.name_size = KVM_STATS_NAME_SIZE,
	.num_desc = ARRAY_SIZE(kvm_vcpu_stats_desc),
	.id_offset = sizeof(struct kvm_stats_header),
	.desc_offset = sizeof(struct kvm_stats_header) + KVM_STATS_NAME_SIZE,
	.data_offset = sizeof(struct kvm_stats_header) + KVM_STATS_NAME_SIZE +
		       sizeof(kvm_vcpu_stats_desc),
};

const struct kvm_stats_desc kvm_vm_stats_desc[] = {
	KVM_GENERIC_VM_STATS(),
	STATS_DESC_COUNTER(VM, pvm_shadow_huge_mapped),
	STATS_DESC_COUNTER(VM, pvm_shadow_huge_split),
};
static_assert(ARRAY_SIZE(kvm_vm_stats_desc) ==
		sizeof(struct kvm_vm_stat) / sizeof(u64));

const struct kvm_stats_header kvm_vm_stats_header = {
	.name_size = KVM_STATS_NAME_SIZE,
	.num_desc = ARRAY_SIZE(kvm_vm_stats_desc),
	.id_offset =  sizeof(struct kvm_stats_header),
	.desc_offset = sizeof(struct kvm_stats_header) + KVM_STATS_NAME_SIZE,
	.data_offset = sizeof(struct kvm_stats_header) + KVM_STATS_NAME_SIZE +
		       sizeof(kvm_vm_stats_desc),
};

/* ---- Capabilities & VM/device ioctls ---- */
int kvm_vm_ioctl_check_extension(struct kvm *kvm, long ext)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	switch (ext) {
	case KVM_CAP_IRQCHIP:
		return kvm_riscv_aia_available() ? 1 : 0;
	case KVM_CAP_IOEVENTFD:
	case KVM_CAP_USER_MEMORY:
	case KVM_CAP_DESTROY_MEMORY_REGION_WORKS:
	case KVM_CAP_ONE_REG:
	case KVM_CAP_READONLY_MEM:
	case KVM_CAP_MP_STATE:
	case KVM_CAP_IMMEDIATE_EXIT:
		return 1;
	case KVM_CAP_NR_VCPUS:
		return min_t(unsigned int, num_online_cpus(), KVM_MAX_VCPUS);
	case KVM_CAP_MAX_VCPUS:
		return KVM_MAX_VCPUS;
	case KVM_CAP_NR_MEMSLOTS:
		return KVM_USER_MEM_SLOTS;
	default:
		return (ops && ops->check_extension) ?
			ops->check_extension(kvm, ext) : 0;
	}
}

long kvm_arch_dev_ioctl(struct file *filp, unsigned int ioctl, unsigned long arg)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	return (ops && ops->dev_ioctl) ? ops->dev_ioctl(filp, ioctl, arg) : -EINVAL;
}

int kvm_arch_vm_ioctl(struct file *filp, unsigned int ioctl, unsigned long arg)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	return (ops && ops->vm_ioctl) ? ops->vm_ioctl(filp, ioctl, arg) : -EINVAL;
}

int kvm_arch_enable_virtualization_cpu(void)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	return (ops && ops->enable_virtualization_cpu) ?
		ops->enable_virtualization_cpu() : 0;
}

void kvm_arch_disable_virtualization_cpu(void)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	if (ops && ops->disable_virtualization_cpu)
		ops->disable_virtualization_cpu();
}

int kvm_arch_init_vm(struct kvm *kvm, unsigned long type)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	return (ops && ops->init_vm) ? ops->init_vm(kvm, type) : -ENODEV;
}

void kvm_arch_destroy_vm(struct kvm *kvm)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	if (ops && ops->destroy_vm)
		ops->destroy_vm(kvm);
}

/* ---- vCPU lifecycle & scheduling ---- */
int kvm_arch_vcpu_precreate(struct kvm *kvm, unsigned int id)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	return (ops && ops->vcpu_precreate) ? ops->vcpu_precreate(kvm, id) : -ENODEV;
}

int kvm_arch_vcpu_create(struct kvm_vcpu *vcpu)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	return (ops && ops->vcpu_create) ? ops->vcpu_create(vcpu) : -ENODEV;
}

void kvm_arch_vcpu_postcreate(struct kvm_vcpu *vcpu)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	if (ops && ops->vcpu_postcreate)
		ops->vcpu_postcreate(vcpu);
}

void kvm_arch_vcpu_destroy(struct kvm_vcpu *vcpu)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	if (ops && ops->vcpu_destroy)
		ops->vcpu_destroy(vcpu);
}

void kvm_arch_vcpu_load(struct kvm_vcpu *vcpu, int cpu)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	if (ops && ops->vcpu_load)
		ops->vcpu_load(vcpu, cpu);
}

void kvm_arch_vcpu_put(struct kvm_vcpu *vcpu)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	if (ops && ops->vcpu_put)
		ops->vcpu_put(vcpu);
}

int kvm_arch_vcpu_runnable(struct kvm_vcpu *vcpu)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	return (ops && ops->vcpu_runnable) ? ops->vcpu_runnable(vcpu) : 0;
}

bool kvm_arch_vcpu_in_kernel(struct kvm_vcpu *vcpu)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	return (ops && ops->vcpu_in_kernel) ? ops->vcpu_in_kernel(vcpu) : false;
}

int kvm_arch_vcpu_ioctl_run(struct kvm_vcpu *vcpu)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	return (ops && ops->vcpu_run) ? ops->vcpu_run(vcpu) : -ENODEV;
}

long kvm_arch_vcpu_ioctl(struct file *filp, unsigned int ioctl, unsigned long arg)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	return (ops && ops->vcpu_ioctl) ?
		ops->vcpu_ioctl(filp, ioctl, arg) : -ENOIOCTLCMD;
}

vm_fault_t kvm_arch_vcpu_fault(struct kvm_vcpu *vcpu, struct vm_fault *vmf)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	return (ops && ops->vcpu_fault) ? ops->vcpu_fault(vcpu, vmf) : VM_FAULT_SIGBUS;
}

int kvm_arch_vcpu_ioctl_get_regs(struct kvm_vcpu *vcpu, struct kvm_regs *regs)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	return (ops && ops->vcpu_get_regs) ? ops->vcpu_get_regs(vcpu, regs) : -EINVAL;
}

int kvm_arch_vcpu_ioctl_set_regs(struct kvm_vcpu *vcpu, struct kvm_regs *regs)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	return (ops && ops->vcpu_set_regs) ? ops->vcpu_set_regs(vcpu, regs) : -EINVAL;
}

int kvm_arch_vcpu_ioctl_get_sregs(struct kvm_vcpu *vcpu, struct kvm_sregs *sregs)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	return (ops && ops->vcpu_get_sregs) ? ops->vcpu_get_sregs(vcpu, sregs) : -EINVAL;
}

int kvm_arch_vcpu_ioctl_set_sregs(struct kvm_vcpu *vcpu, struct kvm_sregs *sregs)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	return (ops && ops->vcpu_set_sregs) ? ops->vcpu_set_sregs(vcpu, sregs) : -EINVAL;
}

int kvm_arch_vcpu_ioctl_get_fpu(struct kvm_vcpu *vcpu, struct kvm_fpu *fpu)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	return (ops && ops->vcpu_get_fpu) ? ops->vcpu_get_fpu(vcpu, fpu) : -EINVAL;
}

int kvm_arch_vcpu_ioctl_set_fpu(struct kvm_vcpu *vcpu, struct kvm_fpu *fpu)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	return (ops && ops->vcpu_set_fpu) ? ops->vcpu_set_fpu(vcpu, fpu) : -EINVAL;
}

int kvm_arch_vcpu_ioctl_get_mpstate(struct kvm_vcpu *vcpu, struct kvm_mp_state *mp_state)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	return (ops && ops->vcpu_get_mpstate) ?
		ops->vcpu_get_mpstate(vcpu, mp_state) : -EINVAL;
}

int kvm_arch_vcpu_ioctl_set_mpstate(struct kvm_vcpu *vcpu, struct kvm_mp_state *mp_state)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	return (ops && ops->vcpu_set_mpstate) ?
		ops->vcpu_set_mpstate(vcpu, mp_state) : -EINVAL;
}

int kvm_arch_vcpu_ioctl_set_guest_debug(struct kvm_vcpu *vcpu, struct kvm_guest_debug *dbg)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	return (ops && ops->vcpu_set_guest_debug) ?
		ops->vcpu_set_guest_debug(vcpu, dbg) : -EOPNOTSUPP;
}

int kvm_arch_vcpu_ioctl_translate(struct kvm_vcpu *vcpu, struct kvm_translation *tr)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	return (ops && ops->vcpu_translate) ? ops->vcpu_translate(vcpu, tr) : -EOPNOTSUPP;
}

/* ---- Interrupt pending helpers (used by in-kernel AIA / irqfd) ---- */
int kvm_riscv_vcpu_set_interrupt(struct kvm_vcpu *vcpu, unsigned int irq)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	return (ops && ops->vcpu_set_interrupt) ?
		ops->vcpu_set_interrupt(vcpu, irq) : -ENODEV;
}

int kvm_riscv_vcpu_unset_interrupt(struct kvm_vcpu *vcpu, unsigned int irq)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	return (ops && ops->vcpu_unset_interrupt) ?
		ops->vcpu_unset_interrupt(vcpu, irq) : -ENODEV;
}

bool kvm_riscv_vcpu_has_interrupts(struct kvm_vcpu *vcpu, u64 mask)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	return (ops && ops->vcpu_has_interrupts) ?
		ops->vcpu_has_interrupts(vcpu, mask) : false;
}

int kvm_cpu_has_pending_timer(struct kvm_vcpu *vcpu)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	return (ops && ops->cpu_has_pending_timer) ?
		ops->cpu_has_pending_timer(vcpu) : 0;
}

/* ---- Memory slots & MMU notifier hooks ---- */
int kvm_arch_prepare_memory_region(struct kvm *kvm, const struct kvm_memory_slot *old,
				   struct kvm_memory_slot *new, enum kvm_mr_change change)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	return (ops && ops->prepare_memory_region) ?
		ops->prepare_memory_region(kvm, old, new, change) : 0;
}

void kvm_arch_commit_memory_region(struct kvm *kvm, struct kvm_memory_slot *old,
				   const struct kvm_memory_slot *new_slot,
				   enum kvm_mr_change change)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	if (ops && ops->commit_memory_region)
		ops->commit_memory_region(kvm, old, new_slot, change);
}

void kvm_arch_free_memslot(struct kvm *kvm, struct kvm_memory_slot *slot)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	if (ops && ops->free_memslot)
		ops->free_memslot(kvm, slot);
}

void kvm_arch_memslots_updated(struct kvm *kvm, u64 gen)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	if (ops && ops->memslots_updated)
		ops->memslots_updated(kvm, gen);
}

void kvm_arch_flush_shadow_all(struct kvm *kvm)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	if (ops && ops->flush_shadow_all)
		ops->flush_shadow_all(kvm);
}

void kvm_arch_flush_shadow_memslot(struct kvm *kvm, struct kvm_memory_slot *slot)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	if (ops && ops->flush_shadow_memslot)
		ops->flush_shadow_memslot(kvm, slot);
}

void kvm_arch_sync_dirty_log(struct kvm *kvm, struct kvm_memory_slot *memslot)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	if (ops && ops->sync_dirty_log)
		ops->sync_dirty_log(kvm, memslot);
}

void kvm_arch_mmu_enable_log_dirty_pt_masked(struct kvm *kvm, struct kvm_memory_slot *slot,
					     gfn_t gfn_offset, unsigned long mask)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	if (ops && ops->mmu_enable_log_dirty_pt_masked)
		ops->mmu_enable_log_dirty_pt_masked(kvm, slot, gfn_offset, mask);
}

bool kvm_unmap_gfn_range(struct kvm *kvm, struct kvm_gfn_range *range)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	return (ops && ops->unmap_gfn_range) ? ops->unmap_gfn_range(kvm, range) : false;
}

bool kvm_age_gfn(struct kvm *kvm, struct kvm_gfn_range *range)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	return (ops && ops->age_gfn) ? ops->age_gfn(kvm, range) : false;
}

bool kvm_test_age_gfn(struct kvm *kvm, struct kvm_gfn_range *range)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	return (ops && ops->test_age_gfn) ? ops->test_age_gfn(kvm, range) : false;
}

int kvm_vm_ioctl_enable_cap(struct kvm *kvm, struct kvm_enable_cap *cap)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	return (ops && ops->vm_enable_cap) ? ops->vm_enable_cap(kvm, cap) : -EINVAL;
}

#ifdef CONFIG_GUEST_PERF_EVENTS
unsigned long kvm_arch_vcpu_get_ip(struct kvm_vcpu *vcpu)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	return (ops && ops->vcpu_get_ip) ? ops->vcpu_get_ip(vcpu) : 0;
}
#endif

long kvm_arch_vcpu_unlocked_ioctl(struct file *filp, unsigned int ioctl, unsigned long arg)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	return (ops && ops->vcpu_unlocked_ioctl) ?
		ops->vcpu_unlocked_ioctl(filp, ioctl, arg) : -ENOIOCTLCMD;
}

int kvm_arch_pre_fault_allowed(struct kvm_vcpu *vcpu)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	return (ops && ops->pre_fault_allowed) ? ops->pre_fault_allowed(vcpu) : 0;
}

long kvm_arch_vcpu_pre_fault_memory(struct kvm_vcpu *vcpu,
				    struct kvm_pre_fault_memory *range)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	return (ops && ops->vcpu_pre_fault_memory) ?
		ops->vcpu_pre_fault_memory(vcpu, range) : -EOPNOTSUPP;
}

int kvm_arch_flush_remote_tlbs_range(struct kvm *kvm, gfn_t gfn, u64 nr_pages)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	return (ops && ops->flush_remote_tlbs_range) ?
		ops->flush_remote_tlbs_range(kvm, gfn, nr_pages) : -EOPNOTSUPP;
}

int kvm_riscv_mmu_ioremap(struct kvm *kvm, gpa_t gpa, phys_addr_t hpa,
			  unsigned long size, bool writable, bool in_atomic)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	return (ops && ops->mmu_ioremap) ?
		ops->mmu_ioremap(kvm, gpa, hpa, size, writable, in_atomic) : -EOPNOTSUPP;
}

void kvm_riscv_mmu_iounmap(struct kvm *kvm, gpa_t gpa, unsigned long size)
{
	const struct kvm_riscv_ops *ops = KVM_RISCV_OPS();

	if (ops && ops->mmu_iounmap)
		ops->mmu_iounmap(kvm, gpa, size);
}

/* ---- Shared in-kernel irqchip (AIA) routing ---- */
int kvm_vm_ioctl_irq_line(struct kvm *kvm, struct kvm_irq_level *irql,
			  bool line_status)
{
	if (!irqchip_in_kernel(kvm))
		return -ENXIO;

	return kvm_riscv_aia_inject_irq(kvm, irql->irq, irql->level);
}

int kvm_set_msi(struct kvm_kernel_irq_routing_entry *e,
		struct kvm *kvm, int irq_source_id,
		int level, bool line_status)
{
	struct kvm_msi msi;

	if (!level)
		return -1;

	msi.address_lo = e->msi.address_lo;
	msi.address_hi = e->msi.address_hi;
	msi.data = e->msi.data;
	msi.flags = e->msi.flags;
	msi.devid = e->msi.devid;

	return kvm_riscv_aia_inject_msi(kvm, &msi);
}

static int kvm_riscv_set_irq(struct kvm_kernel_irq_routing_entry *e,
			     struct kvm *kvm, int irq_source_id,
			     int level, bool line_status)
{
	return kvm_riscv_aia_inject_irq(kvm, e->irqchip.pin, level);
}

int kvm_riscv_setup_default_irq_routing(struct kvm *kvm, u32 lines)
{
	struct kvm_irq_routing_entry *ents;
	int i, rc;

	ents = kzalloc_objs(*ents, lines);
	if (!ents)
		return -ENOMEM;

	for (i = 0; i < lines; i++) {
		ents[i].gsi = i;
		ents[i].type = KVM_IRQ_ROUTING_IRQCHIP;
		ents[i].u.irqchip.irqchip = 0;
		ents[i].u.irqchip.pin = i;
	}
	rc = kvm_set_irq_routing(kvm, ents, lines, 0);
	kfree(ents);

	return rc;
}

bool kvm_arch_can_set_irq_routing(struct kvm *kvm)
{
	return irqchip_in_kernel(kvm);
}

int kvm_set_routing_entry(struct kvm *kvm,
			  struct kvm_kernel_irq_routing_entry *e,
			  const struct kvm_irq_routing_entry *ue)
{
	int r = -EINVAL;

	switch (ue->type) {
	case KVM_IRQ_ROUTING_IRQCHIP:
		e->set = kvm_riscv_set_irq;
		e->irqchip.irqchip = ue->u.irqchip.irqchip;
		e->irqchip.pin = ue->u.irqchip.pin;
		if ((e->irqchip.pin >= KVM_IRQCHIP_NUM_PINS) ||
		    (e->irqchip.irqchip >= KVM_NR_IRQCHIPS))
			goto out;
		break;
	case KVM_IRQ_ROUTING_MSI:
		e->set = kvm_set_msi;
		e->msi.address_lo = ue->u.msi.address_lo;
		e->msi.address_hi = ue->u.msi.address_hi;
		e->msi.data = ue->u.msi.data;
		e->msi.flags = ue->flags;
		e->msi.devid = ue->u.msi.devid;
		break;
	default:
		goto out;
	}
	r = 0;
out:
	return r;
}

int kvm_arch_set_irq_inatomic(struct kvm_kernel_irq_routing_entry *e,
			      struct kvm *kvm, int irq_source_id, int level,
			      bool line_status)
{
	if (!level)
		return -EWOULDBLOCK;

	switch (e->type) {
	case KVM_IRQ_ROUTING_MSI:
		return kvm_set_msi(e, kvm, irq_source_id, level, line_status);

	case KVM_IRQ_ROUTING_IRQCHIP:
		return kvm_riscv_set_irq(e, kvm, irq_source_id,
					 level, line_status);
	}

	return -EWOULDBLOCK;
}

bool kvm_arch_irqchip_in_kernel(struct kvm *kvm)
{
	return irqchip_in_kernel(kvm);
}

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("RISC-V KVM core and backend dispatcher");
