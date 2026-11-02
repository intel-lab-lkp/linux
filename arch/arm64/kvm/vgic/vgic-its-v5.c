// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2025 ARM Limited, All Rights Reserved.
 */

#include <linux/kthread.h>
#include <linux/kvm_host.h>
#include <linux/mm.h>
#include <linux/rcupdate.h>
#include <linux/sched/mm.h>
#include <linux/slab.h>

#include <asm/kvm_arm.h>
#include <asm/kvm_mmu.h>

#include <kvm/arm_vgic.h>

#include <linux/irqchip/arm-gic-v5.h>

#include "vgic.h"
#include "vgic-mmio.h"

#define VITS_V5_DEVICE_ID_BITS		16
#define VITS_V5_EVENT_ID_BITS		16
#define VITS_V5_UNMAPPED		1

struct its_cache_translation_entry {
	struct rcu_head rcu;
	struct vgic_irq *irq;
};

/* Put EventID in the low bits so each device's events form one range. */
static unsigned long its_cache_key(u32 device_id, u16 event_id)
{
	return ((unsigned long)device_id << VITS_V5_EVENT_ID_BITS) | event_id;
}

static void its_cache_drop_translation(struct kvm *kvm,
				       struct its_cache_translation_entry *entry)
{
	struct vgic_irq *irq = entry->irq;
	unsigned long flags;
	bool drop_forwarding_ref = false;

	/*
	 * Multiple translations can share an LPI as we have no way of stopping
	 * the guest from doing so. Only the entry associated with direct injection
	 * may tear down the IRQ's forwarding state, as otherwise we can end up
	 * accidentally tearing something down. Realistically, this only would
	 * result in a performance degradation, but we might as well avoid that
	 * in the first place if we can.
	 *
	 * Keep the lock until the host IRQ is restored, so the producer cannot
	 * free it while we are using its IRQ number.
	 */
	raw_spin_lock_irqsave(&irq->irq_lock, flags);
	if (irq->forwarding_owner == entry) {
		/* The entry is about to be freed, even if unforwarding fails. */
		irq->forwarding_owner = NULL;
		if (irq->hw &&
		    !WARN_ON_ONCE(gicv5_its_disable_direct_injection(irq->host_irq))) {
			irq->hw = false;
			irq->host_irq = 0;
			drop_forwarding_ref = true;
		}
	}
	raw_spin_unlock_irqrestore(&irq->irq_lock, flags);

	if (drop_forwarding_ref)
		vgic_put_irq(kvm, irq);
	vgic_put_irq(kvm, irq);
	/* An interrupt-context lookup may still be using the erased entry. */
	kfree_rcu(entry, rcu);
}

static void its_cache_erase_translation(struct vgic_v5_its *its,
					unsigned long key)
{
	struct its_cache_translation_entry *entry;

	entry = xa_erase(&its->translation_cache, key);
	if (entry)
		its_cache_drop_translation(its->dev->kvm, entry);
}

static void its_cache_erase_range(struct vgic_v5_its *its,
				  unsigned long first, unsigned long last)
{
	struct its_cache_translation_entry *entry;
	unsigned long key;

	xa_for_each_range(&its->translation_cache, key, entry, first, last)
		its_cache_erase_translation(its, key);
}

static void its_cache_erase_span(struct vgic_v5_its *its,
				unsigned long key, unsigned int bits)
{
	unsigned long mask = (1UL << bits) - 1;
	unsigned long first = key & ~mask;

	its_cache_erase_range(its, first, first | mask);
}

static int its_cache_add_translation(struct kvm *kvm, struct vgic_v5_its *its,
				     u32 device_id, u16 event_id,
				     struct vgic_irq *irq,
				     void **owner)
{
	unsigned long key = its_cache_key(device_id, event_id);
	struct its_cache_translation_entry *entry;
	struct its_cache_translation_entry *old;

	entry = kzalloc_obj(*entry, GFP_KERNEL_ACCOUNT);
	if (!entry)
		return -ENOMEM;

	entry->irq = irq;

	old = xa_store(&its->translation_cache, key, entry,
		       GFP_KERNEL_ACCOUNT);
	if (xa_is_err(old)) {
		kfree(entry);
		return xa_err(old);
	}

	if (old)
		its_cache_drop_translation(kvm, old);
	if (owner)
		*owner = entry;

	return 0;
}

static void its_cache_clear_translations(struct vgic_v5_its *its)
{
	struct its_cache_translation_entry *entry;
	unsigned long key;

	xa_for_each(&its->translation_cache, key, entry)
		its_cache_erase_translation(its, key);
}

static int its_cache_look_up_translation(struct vgic_v5_its *its,
					 u32 device_id, u16 event_id,
					 struct vgic_irq **irq,
					 void **owner)
{
	unsigned long key = its_cache_key(device_id, event_id);
	struct its_cache_translation_entry *entry;
	int ret = -ENXIO;

	/* The owner can escape the RCU read section only under its_lock. */
	if (owner)
		lockdep_assert_held(&its->its_lock);

	rcu_read_lock();
	entry = xa_load(&its->translation_cache, key);
	if (entry && vgic_try_get_irq_ref(entry->irq)) {
		*irq = entry->irq;
		if (owner)
			*owner = entry;
		ret = 0;
	}
	rcu_read_unlock();

	return ret;
}

static int its_cache_l2sz_bits(u8 l2sz)
{
	if (l2sz > GICV5_ITS_DT_ITT_CFGR_L2SZ_64k)
		return -EINVAL;

	/* L2SZ 0, 1, and 2 encode 4K, 16K, and 64K tables of 8-byte entries. */
	return 9 + 2 * l2sz;
}

static void its_cache_handle_inv_devicer(struct vgic_v5_its *its)
{
	unsigned int bits = its->inv_devicer.event_id_bits;
	int l2_bits;

	if (its->inv_devicer.l1 && its->dt_cfgr.structure) {
		l2_bits = its_cache_l2sz_bits(its->dt_cfgr.l2sz);
		if (l2_bits < 0)
			return;
		/* An L1 DTE covers the L2 DT's devices and all their EventIDs. */
		bits = l2_bits + VITS_V5_EVENT_ID_BITS;
	} else if (bits > VITS_V5_EVENT_ID_BITS) {
		bits = VITS_V5_EVENT_ID_BITS;
	}

	its_cache_erase_span(its, its_cache_key(its->didr.device_id, 0), bits);
}

static void its_cache_handle_inv_eventr(struct vgic_v5_its *its)
{
	int bits = 0;

	if (its->inv_eventr.l1) {
		/* An L1 ITTE covers the EventIDs in its L2 ITT. */
		bits = its_cache_l2sz_bits(its->inv_eventr.itt_l2sz);
		if (bits < 0)
			return;
	}

	its_cache_erase_span(its, its_cache_key(its->didr.device_id,
						  its->eidr.event_id), bits);
}

static int vgic_v5_its_read_entry(struct kvm *kvm, gpa_t gpa, __le64 *entry)
{
	struct mm_struct *mm = kvm->mm;
	unsigned long hva;
	int srcu_idx, ret;

	if (current->mm == mm)
		return kvm_read_guest_lock(kvm, gpa, entry, sizeof(*entry));

	/* Forwarding setup can run in the IRQ producer's address space. */
	if (!mmget_not_zero(mm))
		return -EFAULT;

	srcu_idx = srcu_read_lock(&kvm->srcu);
	hva = gfn_to_hva_prot(kvm, gpa >> PAGE_SHIFT, NULL);
	if (kvm_is_error_hva(hva)) {
		ret = -EFAULT;
		goto out;
	}

	/* Table entries are 8-byte aligned, so each read fits in one page. */
	ret = access_remote_vm(mm, hva + offset_in_page(gpa), entry,
			       sizeof(*entry), 0);

out:
	srcu_read_unlock(&kvm->srcu, srcu_idx);
	mmput(mm);

	return ret == sizeof(*entry) ? 0 : -EFAULT;
}

static int parse_linear_dt(struct kvm *kvm, gpa_t dt_base, u32 device_id,
			   gpa_t *itt_base, bool *two_level_itt,
			   unsigned int *event_id_bits, unsigned int *itt_l2sz)
{
	__le64 dt_l2_entry;
	gpa_t entry_addr;
	u64 val;
	int ret;

	entry_addr = dt_base + device_id * sizeof(__le64);
	ret = vgic_v5_its_read_entry(kvm, entry_addr, &dt_l2_entry);
	if (ret) {
		kvm_debug("Failed to read guest memory for L2 DT\n");
		return ret;
	}

	val = le64_to_cpu(dt_l2_entry);
	if (!FIELD_GET(GICV5_DTL2E_VALID, val)) {
		kvm_debug("Guest DT entry is invalid\n");
		return -EINVAL;
	}

	*itt_base = FIELD_GET(GICV5_DTL2E_ITT_ADDR_MASK, val) << 3;
	*two_level_itt = FIELD_GET(GICV5_DTL2E_ITT_STRUCTURE, val);
	*event_id_bits = FIELD_GET(GICV5_DTL2E_EVENT_ID_BITS, val);
	*itt_l2sz = FIELD_GET(GICV5_DTL2E_ITT_L2SZ, val);

	return 0;
}

static int parse_two_level_dt(struct kvm *kvm, gpa_t dt_base,
			      unsigned int dt_l2sz, u32 device_id,
			      gpa_t *itt_base, bool *two_level_itt,
			      unsigned int *event_id_bits,
			      unsigned int *itt_l2sz)
{
	unsigned int device_id_l1_shift, l2_device_id;
	__le64 dt_l1_entry;
	gpa_t dt_l2_base;
	gpa_t entry_addr;
	u64 val;
	int ret;

	switch (dt_l2sz) {
	case 0:
		device_id_l1_shift = 9;
		break;
	case 1:
		device_id_l1_shift = 11;
		break;
	case 2:
		device_id_l1_shift = 13;
		break;
	default:
		return -EINVAL;
	}

	entry_addr = dt_base +
		     (device_id >> device_id_l1_shift) * sizeof(__le64);

	ret = vgic_v5_its_read_entry(kvm, entry_addr, &dt_l1_entry);
	if (ret) {
		kvm_debug("Failed to read guest memory for L1 DT\n");
		return ret;
	}

	val = le64_to_cpu(dt_l1_entry);
	if (!FIELD_GET(GICV5_DTL1E_VALID, val)) {
		kvm_debug("Guest DT L1 entry is invalid\n");
		return -EINVAL;
	}

	dt_l2_base = FIELD_GET(GICV5_DTL1E_L2_ADDR_MASK, val) << 3;
	l2_device_id = device_id % (1UL << device_id_l1_shift);
	if (l2_device_id >= (1UL << FIELD_GET(GICV5_DTL1E_SPAN, val))) {
		kvm_debug("DeviceID 0x%x out of range of guest DT\n",
			  device_id);
		return -ENXIO;
	}

	return parse_linear_dt(kvm, dt_l2_base, l2_device_id, itt_base,
			       two_level_itt, event_id_bits, itt_l2sz);
}

static int get_itt(struct kvm *kvm, struct vgic_v5_its *its, u32 device_id,
		   gpa_t *itt_base, bool *two_level_itt,
		   unsigned int *event_id_bits, unsigned int *itt_l2sz)
{
	unsigned int dt_l2sz, device_id_bits;
	bool two_level_dt;
	gpa_t dt_base;

	dt_base = its->dt_baser.addr;
	two_level_dt = its->dt_cfgr.structure;
	dt_l2sz = its->dt_cfgr.l2sz;
	/* An oversized DT_CFGR value reads back as written but acts as IDR1's max. */
	device_id_bits = min(its->dt_cfgr.device_id_bits,
			     its->idr1.device_id_bits);

	if (device_id >= 1UL << device_id_bits) {
		kvm_debug("Device ID out of range\n");
		return -E2BIG;
	}

	if (!two_level_dt)
		return parse_linear_dt(kvm, dt_base, device_id, itt_base,
				       two_level_itt, event_id_bits, itt_l2sz);

	return parse_two_level_dt(kvm, dt_base, dt_l2sz, device_id, itt_base,
				  two_level_itt, event_id_bits, itt_l2sz);
}

static int parse_linear_itt(struct kvm *kvm, u32 event_id, gpa_t itt_base,
			    __le64 *itt_l2_entry)
{
	gpa_t entry_addr = itt_base + event_id * sizeof(*itt_l2_entry);
	int ret;

	ret = vgic_v5_its_read_entry(kvm, entry_addr, itt_l2_entry);
	if (ret)
		kvm_debug("Failed to read guest memory for L2 ITT\n");

	return ret;
}

static int parse_two_level_itt(struct kvm *kvm, u32 event_id, gpa_t itt_base,
			       unsigned int itt_l2sz, __le64 *itt_l2_entry)
{
	unsigned int itt_split_bits, l2_event_id_bits;
	gpa_t itt_l2_base, entry_addr;
	u32 l1_event_id, l2_event_id;
	__le64 itt_l1_entry;
	u64 val;
	int ret;

	switch (itt_l2sz) {
	case 0:
		itt_split_bits = 9;
		break;
	case 1:
		itt_split_bits = 11;
		break;
	case 2:
		itt_split_bits = 13;
		break;
	default:
		return -EINVAL;
	}

	l1_event_id = event_id >> itt_split_bits;
	entry_addr = itt_base + l1_event_id * sizeof(itt_l1_entry);
	ret = vgic_v5_its_read_entry(kvm, entry_addr, &itt_l1_entry);
	if (ret) {
		kvm_debug("Failed to read guest memory for L1 ITT\n");
		return ret;
	}

	val = le64_to_cpu(itt_l1_entry);
	if (!FIELD_GET(GICV5_ITTL1E_VALID, val)) {
		kvm_debug("Guest ITT L1 entry is invalid\n");
		return -EINVAL;
	}

	itt_l2_base = FIELD_GET(GICV5_ITTL1E_L2_ADDR_MASK, val) << 3;
	l2_event_id_bits =
		min(FIELD_GET(GICV5_ITTL1E_SPAN, val), itt_split_bits);
	l2_event_id = event_id % (1UL << l2_event_id_bits);

	if ((itt_split_bits != l2_event_id_bits) &&
	    (event_id & ((1UL << itt_split_bits) - 1)) != l2_event_id) {
		kvm_debug("EventID is out of range of L2 ITT\n");
		return -ENXIO;
	}

	return parse_linear_itt(kvm, l2_event_id, itt_l2_base, itt_l2_entry);
}

static int get_itte(struct kvm *kvm, u32 event_id, gpa_t itt_base,
		    bool two_level_itt, unsigned int itt_l2sz,
		    __le64 *itt_l2_entry)
{
	if (!two_level_itt)
		return parse_linear_itt(kvm, event_id, itt_base, itt_l2_entry);

	return parse_two_level_itt(kvm, event_id, itt_base, itt_l2sz,
				   itt_l2_entry);
}

struct vgic_v5_its *vgic_v5_msi_to_its(struct kvm *kvm, struct kvm_msi *msi)
{
	struct kvm_io_device *kvm_io_dev;
	struct vgic_io_device *iodev;
	u64 address;

	if (!vgic_has_its(kvm))
		return ERR_PTR(-ENODEV);

	if (!(msi->flags & KVM_MSI_VALID_DEVID))
		return ERR_PTR(-EINVAL);

	/*
	 * MSI data is 32 bits, but GICv5 limits EventIDs to 16 bits.
	 * Match that limit in the vITS.
	 */
	if (msi->data >> VITS_V5_EVENT_ID_BITS)
		return ERR_PTR(-EINVAL);

	address = (u64)msi->address_hi << 32 | msi->address_lo;

	guard(srcu)(&kvm->srcu);

	kvm_io_dev = kvm_io_bus_get_dev(kvm, KVM_MMIO_BUS, address);
	if (!kvm_io_dev)
		return ERR_PTR(-EINVAL);

	if (kvm_io_dev->ops != &kvm_io_gic_ops)
		return ERR_PTR(-EINVAL);

	iodev = container_of(kvm_io_dev, struct vgic_io_device, dev);
	if (iodev->iodev_type != IODEV_GICV5_ITS)
		return ERR_PTR(-EINVAL);

	return iodev->v5its;
}

/* A positive return means the guest has no usable translation. */
static int __vgic_v5_its_resolve_lpi(struct kvm *kvm, struct vgic_v5_its *its,
				     u32 device_id, u32 event_id,
				     struct vgic_irq **irq,
				     void **owner)
{
	unsigned int itt_l2sz, event_id_bits;
	__le64 itt_l2_entry;
	bool two_level_itt;
	gpa_t itt_base;
	u32 lpi;
	u64 val;
	int ret;

	lockdep_assert_held(&its->its_lock);
	if (event_id >> VITS_V5_EVENT_ID_BITS)
		return -EINVAL;

	if (!its->enabled) {
		kvm_debug("Cannot look up LPI; vITS is disabled\n");
		return -ENXIO;
	}

	ret = its_cache_look_up_translation(its, device_id, (u16)event_id, irq,
					    owner);
	if (!ret)
		return 0;

	ret = get_itt(kvm, its, device_id, &itt_base, &two_level_itt,
		      &event_id_bits, &itt_l2sz);
	if (ret) {
		kvm_debug("Error parsing guest's DT\n");
		return VITS_V5_UNMAPPED;
	}

	if (event_id >= 1UL << event_id_bits) {
		kvm_debug("Event ID out of range\n");
		return VITS_V5_UNMAPPED;
	}

	ret = get_itte(kvm, event_id, itt_base, two_level_itt, itt_l2sz,
		       &itt_l2_entry);
	if (ret)
		return VITS_V5_UNMAPPED;

	val = le64_to_cpu(itt_l2_entry);
	if (!FIELD_GET(GICV5_ITTL2E_VALID, val)) {
		kvm_debug("ITTE is not valid\n");
		return VITS_V5_UNMAPPED;
	}

	lpi = FIELD_GET(GICV5_ITTL2E_LPI_ID, val);

	*irq = vgic_add_lpi(kvm, vgic_v5_make_lpi(lpi), NULL);
	if (IS_ERR(*irq))
		return PTR_ERR(*irq);

	vgic_get_irq_ref(*irq);
	ret = its_cache_add_translation(kvm, its, device_id, (u16)event_id, *irq,
					owner);
	if (ret) {
		/*
		 * Drop the reference intended for the cache. Software callers
		 * retain theirs, but direct forwarding needs an entry for ownership.
		 */
		vgic_put_irq(kvm, *irq);
		if (!owner)
			return 0;
		vgic_put_irq(kvm, *irq);
		*irq = NULL;
	}

	return ret;
}

int vgic_v5_its_resolve_lpi_locked(struct kvm *kvm,
				   struct vgic_v5_its *its,
				   u32 device_id, u32 event_id,
				   struct vgic_irq **irq,
				   void **owner)
{
	return __vgic_v5_its_resolve_lpi(kvm, its, device_id, event_id, irq,
					 owner);
}

int vgic_v5_its_resolve_lpi(struct kvm *kvm, struct vgic_v5_its *its,
			    u32 device_id, u32 event_id,
			    struct vgic_irq **irq)
{
	guard(mutex)(&its->its_lock);

	return __vgic_v5_its_resolve_lpi(kvm, its, device_id, event_id, irq,
					 NULL);
}

static void vgic_v5_its_inject_lpi(struct kvm *kvm, struct vgic_irq *irq)
{
	kvm_call_hyp(__vgic_v5_vdpend, irq->intid, true,
		     kvm->arch.vgic.gicv5_vm.vm_id);
}

int vgic_v5_its_inject_msi(struct kvm *kvm, struct kvm_msi *msi)
{
	struct vgic_v5_its *its;
	struct vgic_irq *irq;
	bool borrowed_mm = false;
	int ret;

	its = vgic_v5_msi_to_its(kvm, msi);
	if (IS_ERR(its))
		return PTR_ERR(its);

	/* An irqfd cache miss is resolved by a worker outside the VM's mm. */
	if (current->mm != kvm->mm) {
		if (WARN_ON_ONCE(current->mm || !(current->flags & PF_KTHREAD)))
			return -EWOULDBLOCK;

		if (!mmget_not_zero(kvm->mm))
			return -EFAULT;

		kthread_use_mm(kvm->mm);
		borrowed_mm = true;
	}

	ret = vgic_v5_its_resolve_lpi(kvm, its, msi->devid, msi->data, &irq);
	if (borrowed_mm) {
		kthread_unuse_mm(kvm->mm);
		mmput(kvm->mm);
	}

	if (ret < 0)
		return ret;
	/* KVM_SIGNAL_MSI reports guest translation failures as blocked MSIs. */
	if (ret)
		return 0;

	vgic_v5_its_inject_lpi(kvm, irq);
	vgic_put_irq(kvm, irq);

	return 1;
}

int vgic_v5_its_inject_cached_translation(struct kvm *kvm, struct kvm_msi *msi)
{
	struct vgic_v5_its *its;
	struct vgic_irq *irq;
	int ret;

	its = vgic_v5_msi_to_its(kvm, msi);
	if (IS_ERR(its))
		return PTR_ERR(its);

	if (!READ_ONCE(its->enabled))
		return -EWOULDBLOCK;

	ret = its_cache_look_up_translation(its, msi->devid, (u16)msi->data, &irq,
					    NULL);
	if (ret)
		return -EWOULDBLOCK;

	vgic_v5_its_inject_lpi(kvm, irq);
	vgic_put_irq(kvm, irq);

	return 0;
}

static void vgic_v5_its_handle_read_event(struct kvm *kvm,
					  struct vgic_v5_its *its)
{
	struct vgic_irq *irq;
	int ret;

	its->read_event_datar.valid = false;
	its->read_event_datar.lpi_id = 0;
	its->read_event_datar.vm_id = 0;
	its->read_event_datar.virt = false;

	ret = __vgic_v5_its_resolve_lpi(kvm, its, its->didr.device_id,
					its->eidr.event_id, &irq, NULL);
	if (ret)
		return;

	its->read_event_datar.lpi_id = vgic_v5_get_hwirq_id(irq->intid);
	its->read_event_datar.valid = true;
	vgic_put_irq(kvm, irq);
}

static void vgic_v5_its_handle_gen_event(struct kvm *kvm,
					 struct vgic_v5_its *its,
					 unsigned long val)
{
	struct vgic_irq *irq;
	int ret;

	if (!FIELD_GET(GICV5_ITS_GEN_EVENTR_R, val))
		return;

	if (FIELD_GET(GICV5_ITS_GEN_EVENTR_TARGET_DOMAIN, val))
		return;

	ret = __vgic_v5_its_resolve_lpi(kvm, its,
					its->gen_event_didr.device_id,
					its->gen_event_eidr.event_id, &irq, NULL);
	if (ret)
		return;

	vgic_v5_its_inject_lpi(kvm, irq);
	vgic_put_irq(kvm, irq);
}

static unsigned long vgic_v5_mmio_read_its_misc(struct kvm *kvm, void *dev,
						gpa_t addr, unsigned int len)
{
	struct vgic_v5_its *its = dev;
	u64 value = 0;
	size_t offset = addr & (SZ_64K - 1);

	guard(mutex)(&its->its_lock);

	switch (offset) {
	case GICV5_ITS_IDR0:
		value = FIELD_PREP(GICV5_ITS_IDR0_ITSID, its->idr0.its_id);
		value |= FIELD_PREP(GICV5_ITS_IDR0_SWE, its->idr0.swe);
		value |= FIELD_PREP(GICV5_ITS_IDR0_MPAM, its->idr0.mpam);
		value |= FIELD_PREP(GICV5_ITS_IDR0_MEC, its->idr0.mec);
		value |= FIELD_PREP(GICV5_ITS_IDR0_PA_RANGE,
				    its->idr0.pa_range);
		value |= FIELD_PREP(GICV5_ITS_IDR0_DOM, its->idr0.domain);
		break;
	case GICV5_ITS_IDR1:
		value = FIELD_PREP(GICV5_ITS_IDR1_L2SZ, its->idr1.l2sz);
		value |= FIELD_PREP(GICV5_ITS_IDR1_ITT_LEVELS,
				    its->idr1.itt_levels);
		value |= FIELD_PREP(GICV5_ITS_IDR1_DT_LEVELS,
				    its->idr1.dt_levels);
		value |= FIELD_PREP(GICV5_ITS_IDR1_DEVICEID_BITS,
				    its->idr1.device_id_bits);
		break;
	case GICV5_ITS_IDR2:
		value = FIELD_PREP(GICV5_ITS_IDR2_XDMN_EVENTS,
				   its->idr2.xdmn_events);
		value |= FIELD_PREP(GICV5_ITS_IDR2_EVENTID_BITS,
				    its->idr2.event_id_bits);
		break;
	case GICV5_ITS_IIDR:
		value = FIELD_PREP(GICV5_ITS_IIDR_PRODUCT_ID, PRODUCT_ID_KVM);
		value |= FIELD_PREP(GICV5_ITS_IIDR_VARIANT, 0);
		value |= FIELD_PREP(GICV5_ITS_IIDR_REVISION, 0);
		value |= FIELD_PREP(GICV5_ITS_IIDR_IMPLEMENTER,
				    IMPLEMENTER_ARM);
		break;
	case GICV5_ITS_AIDR:
		value = FIELD_PREP(GICV5_ITS_AIDR_COMPONENT,
				   GICV5_AIDR_COMPONENT_ITS);
		value |= FIELD_PREP(GICV5_ITS_AIDR_ARCHMAJORREV,
				    GICV5_AIDR_ARCH_MAJ_REV_V5);
		value |= FIELD_PREP(GICV5_ITS_AIDR_ARCHMINORREV,
				    GICV5_AIDR_ARCH_MIN_REV_V0);
		break;
	case GICV5_ITS_CR0:
		value = GICV5_ITS_CR0_IDLE;
		value |= FIELD_PREP(GICV5_ITS_CR0_ITSEN, its->enabled);
		break;
	case GICV5_ITS_CR1:
		value = FIELD_PREP(GICV5_ITS_CR1_ITT_RA, its->cr1.itt_ra);
		value |= FIELD_PREP(GICV5_ITS_CR1_DT_RA, its->cr1.dt_ra);
		value |= FIELD_PREP(GICV5_ITS_CR1_IC, its->cr1.ic);
		value |= FIELD_PREP(GICV5_ITS_CR1_OC, its->cr1.oc);
		value |= FIELD_PREP(GICV5_ITS_CR1_SH, its->cr1.sh);
		break;
	default:
		return 0;
	}

	return value;
}

static void vgic_v5_mmio_write_its_misc(struct kvm *kvm, void *dev, gpa_t addr,
					unsigned int len, unsigned long val)
{
	struct vgic_v5_its *its = dev;
	size_t offset = addr & (SZ_64K - 1);

	guard(mutex)(&its->its_lock);

	switch (offset) {
	case GICV5_ITS_CR0:
		if (FIELD_GET(GICV5_ITS_CR0_ITSEN, val)) {
			its->enabled = true;
		} else {
			its->enabled = false;
			its_cache_clear_translations(its);
		}
		return;
	case GICV5_ITS_CR1:
		its->cr1.sh = FIELD_GET(GICV5_ITS_CR1_SH, val);
		its->cr1.oc = FIELD_GET(GICV5_ITS_CR1_OC, val);
		its->cr1.ic = FIELD_GET(GICV5_ITS_CR1_IC, val);
		its->cr1.dt_ra = FIELD_GET(GICV5_ITS_CR1_DT_RA, val);
		its->cr1.itt_ra = FIELD_GET(GICV5_ITS_CR1_ITT_RA, val);
		return;
	default:
		return;
	}
}

static int vgic_v5_uaccess_write_its_idr(struct kvm *kvm, void *dev,
					gpa_t addr, unsigned int len,
					unsigned long val)
{
	struct vgic_v5_its *its = dev;
	size_t offset = addr & (SZ_64K - 1);
	u64 mmfr0;

	guard(mutex)(&its->its_lock);

	switch (offset) {
	case GICV5_ITS_IDR0:
		if (FIELD_GET(GICV5_ITS_IDR0_DOM, val) !=
		    GICV5_ITS_IDR0_DOMAIN_NON_SECURE ||
		    (val & ~(GICV5_ITS_IDR0_ITSID |
			     GICV5_ITS_IDR0_PA_RANGE | GICV5_ITS_IDR0_DOM)))
			return -EINVAL;

		mmfr0 = read_sanitised_ftr_reg(SYS_ID_AA64MMFR0_EL1);
		if (FIELD_GET(GICV5_ITS_IDR0_PA_RANGE, val) >
		    cpuid_feature_extract_unsigned_field(mmfr0,
					ID_AA64MMFR0_EL1_PARANGE_SHIFT))
			return -EINVAL;

		its->idr0.pa_range = FIELD_GET(GICV5_ITS_IDR0_PA_RANGE, val);
		its->idr0.its_id = FIELD_GET(GICV5_ITS_IDR0_ITSID, val);
		return 0;
	case GICV5_ITS_IDR1:
		if ((val & ~(GICV5_ITS_IDR1_L2SZ |
			     GICV5_ITS_IDR1_ITT_LEVELS |
			     GICV5_ITS_IDR1_DT_LEVELS |
			     GICV5_ITS_IDR1_DEVICEID_BITS)) ||
		    FIELD_GET(GICV5_ITS_IDR1_DEVICEID_BITS, val) >
		    VITS_V5_DEVICE_ID_BITS)
			return -EINVAL;

		/*
		 * Userspace can change the DeviceID limit after translations have
		 * been cached. Drop them so the old limit cannot remain in effect.
		 */
		if (its->idr1.device_id_bits !=
		    FIELD_GET(GICV5_ITS_IDR1_DEVICEID_BITS, val))
			its_cache_clear_translations(its);

		its->idr1.device_id_bits = FIELD_GET(GICV5_ITS_IDR1_DEVICEID_BITS,
							 val);
		its->idr1.dt_levels = !!(val & GICV5_ITS_IDR1_DT_LEVELS);
		its->idr1.itt_levels = !!(val & GICV5_ITS_IDR1_ITT_LEVELS);
		its->idr1.l2sz = FIELD_GET(GICV5_ITS_IDR1_L2SZ, val);
		return 0;
	case GICV5_ITS_IDR2:
		if ((val & ~GICV5_ITS_IDR2_EVENTID_BITS) ||
		    FIELD_GET(GICV5_ITS_IDR2_EVENTID_BITS, val) >
		    VITS_V5_EVENT_ID_BITS)
			return -EINVAL;

		its->idr2.event_id_bits = FIELD_GET(GICV5_ITS_IDR2_EVENTID_BITS,
							 val);
		return 0;
	default:
		return -EINVAL;
	}
}

static void vgic_v5_write_its_dt_reg(struct vgic_v5_its *its, size_t offset,
				     unsigned long val)
{
	lockdep_assert_held(&its->its_lock);

	switch (offset) {
	case GICV5_ITS_DT_CFGR: {
		u8 device_id_bits = FIELD_GET(GICV5_ITS_DT_CFGR_DEVICEID_BITS, val);
		u8 l2sz = FIELD_GET(GICV5_ITS_DT_CFGR_L2SZ, val);
		bool structure = FIELD_GET(GICV5_ITS_DT_CFGR_STRUCTURE, val);

		if (its->dt_cfgr.device_id_bits == device_id_bits &&
		    its->dt_cfgr.l2sz == l2sz &&
		    its->dt_cfgr.structure == structure)
			return;

		its->dt_cfgr.device_id_bits = device_id_bits;
		its->dt_cfgr.l2sz = l2sz;
		its->dt_cfgr.structure = structure;
		break;
	}
	case GICV5_ITS_DT_BASER: {
		u64 base = FIELD_GET(GICV5_ITS_DT_BASER_ADDR_MASK, val)
			   << GICV5_ITS_DT_BASER_ADDR_SHIFT;

		if (its->dt_baser.addr == base)
			return;

		its->dt_baser.addr = base;
		break;
	}
	default:
		return;
	}

	its_cache_clear_translations(its);
}

static u64 vgic_v5_read_its_dt_baser(struct vgic_v5_its *its)
{
	return FIELD_PREP(GICV5_ITS_DT_BASER_ADDR_MASK,
			  its->dt_baser.addr >> GICV5_ITS_DT_BASER_ADDR_SHIFT);
}

static int vgic_v5_uaccess_write_its_dt_itt(struct kvm *kvm, void *dev,
					    gpa_t addr, unsigned int len,
					    unsigned long val)
{
	struct vgic_v5_its *its = dev;
	size_t offset = addr & (SZ_64K - 1);

	guard(mutex)(&its->its_lock);

	vgic_v5_write_its_dt_reg(its, offset, val);
	return 0;
}

static int vgic_v5_uaccess_write_its_event_datar(struct kvm *kvm, void *dev,
						gpa_t addr, unsigned int len,
						unsigned long val)
{
	struct vgic_v5_its *its = dev;

	guard(mutex)(&its->its_lock);

	its->read_event_datar.valid = !!(val & GICV5_ITS_READ_EVENT_DATAR_VALID);
	its->read_event_datar.lpi_id = FIELD_GET(GICV5_ITS_READ_EVENT_DATAR_LPI_ID,
							 val);
	its->read_event_datar.virt = !!(val & GICV5_ITS_READ_EVENT_DATAR_VIRT);
	its->read_event_datar.vm_id = FIELD_GET(GICV5_ITS_READ_EVENT_DATAR_VM_ID,
							 val);

	return 0;
}

static unsigned long vgic_v5_mmio_read_its_dt_itt(struct kvm *kvm, void *dev,
						  gpa_t addr, unsigned int len)
{
	struct vgic_v5_its *its = dev;
	u64 value = 0;
	size_t offset = addr & (SZ_64K - 1);

	guard(mutex)(&its->its_lock);

	switch (offset) {
	case GICV5_ITS_DT_CFGR:
		value = FIELD_PREP(GICV5_ITS_DT_CFGR_STRUCTURE,
				   its->dt_cfgr.structure);
		value |= FIELD_PREP(GICV5_ITS_DT_CFGR_L2SZ,
				    its->dt_cfgr.l2sz);
		value |= FIELD_PREP(GICV5_ITS_DT_CFGR_DEVICEID_BITS,
				    its->dt_cfgr.device_id_bits);
		break;
	case GICV5_ITS_DT_BASER:
	case GICV5_ITS_DT_BASER + 4:
		value = vgic_v5_read_its_dt_baser(its);
		return extract_bytes(value, offset & 4, len);
	case GICV5_ITS_DIDR:
	case GICV5_ITS_DIDR + 4:
		value = FIELD_PREP(GICV5_ITS_DIDR_DEVICEID,
				   its->didr.device_id);
		return extract_bytes(value, offset & 4, len);
	case GICV5_ITS_EIDR:
		value = FIELD_PREP(GICV5_ITS_EIDR_EVENTID,
				   its->eidr.event_id);
		break;
	case GICV5_ITS_STATUSR:
		value = GICV5_ITS_STATUSR_IDLE;
		break;
	case GICV5_ITS_SYNC_STATUSR:
		value = GICV5_ITS_SYNC_STATUSR_IDLE;
		break;
	case GICV5_ITS_READ_EVENT_DATAR:
	case GICV5_ITS_READ_EVENT_DATAR + 4:
		value = FIELD_PREP(GICV5_ITS_READ_EVENT_DATAR_VIRT,
				   its->read_event_datar.virt);
		value |= FIELD_PREP(GICV5_ITS_READ_EVENT_DATAR_VM_ID,
				    its->read_event_datar.vm_id);
		value |= FIELD_PREP(GICV5_ITS_READ_EVENT_DATAR_VALID,
				    its->read_event_datar.valid);
		value |= FIELD_PREP(GICV5_ITS_READ_EVENT_DATAR_LPI_ID,
				    its->read_event_datar.lpi_id);
		return extract_bytes(value, offset & 4, len);
	case GICV5_ITS_GEN_EVENT_EIDR:
		value = FIELD_PREP(GICV5_ITS_GEN_EVENT_EIDR_EVENTID,
				   its->gen_event_eidr.event_id);
		break;
	case GICV5_ITS_GEN_EVENT_DIDR:
	case GICV5_ITS_GEN_EVENT_DIDR + 4:
		value = FIELD_PREP(GICV5_ITS_GEN_EVENT_DIDR_DEVICEID,
				   its->gen_event_didr.device_id);
		return extract_bytes(value, offset & 4, len);
	case GICV5_ITS_GEN_EVENT_STATUSR:
		value = GICV5_ITS_GEN_EVENT_STATUSR_IDLE;
		break;
	default:
		return 0;
	}

	return value;
}

static void vgic_v5_mmio_write_its_dt_itt(struct kvm *kvm, void *dev,
					  gpa_t addr, unsigned int len,
					  unsigned long val)
{
	struct vgic_v5_its *its = dev;
	size_t offset = addr & (SZ_64K - 1);

	guard(mutex)(&its->its_lock);

	switch (offset) {
	case GICV5_ITS_DT_CFGR:
		if (!its->enabled)
			vgic_v5_write_its_dt_reg(its, offset, val);
		return;
	case GICV5_ITS_DT_BASER:
	case GICV5_ITS_DT_BASER + 4:
		if (!its->enabled) {
			u64 baser = vgic_v5_read_its_dt_baser(its);

			baser = update_64bit_reg(baser, offset & 4, len, val);
			vgic_v5_write_its_dt_reg(its, GICV5_ITS_DT_BASER,
						 baser);
		}
		return;
	case GICV5_ITS_INV_DEVICER:
		its->inv_devicer.l1 =
			FIELD_GET(GICV5_ITS_INV_DEVICER_L1, val);
		its->inv_devicer.event_id_bits =
			FIELD_GET(GICV5_ITS_INV_DEVICER_EVENTID_BITS, val);
		its->inv_devicer.i =
			FIELD_GET(GICV5_ITS_INV_DEVICER_I, val);
		if (its->inv_devicer.i)
			its_cache_handle_inv_devicer(its);
		return;
	case GICV5_ITS_DIDR:
	case GICV5_ITS_DIDR + 4:
		if (offset & 4)
			return;
		its->didr.device_id = FIELD_GET(GICV5_ITS_DIDR_DEVICEID, val);
		return;
	case GICV5_ITS_EIDR:
		its->eidr.event_id = FIELD_GET(GICV5_ITS_EIDR_EVENTID, val);
		return;
	case GICV5_ITS_INV_EVENTR:
		its->inv_eventr.l1 =
			FIELD_GET(GICV5_ITS_INV_EVENTR_L1, val);
		its->inv_eventr.itt_l2sz =
			FIELD_GET(GICV5_ITS_INV_EVENTR_ITT_L2SZ, val);
		its->inv_eventr.i = FIELD_GET(GICV5_ITS_INV_EVENTR_I, val);
		if (its->inv_eventr.i)
			its_cache_handle_inv_eventr(its);
		return;
	case GICV5_ITS_SYNCR:
		return;
	case GICV5_ITS_READ_EVENTR:
		if (FIELD_GET(GICV5_ITS_READ_EVENTR_R, val))
			vgic_v5_its_handle_read_event(kvm, its);
		return;
	case GICV5_ITS_GEN_EVENT_EIDR:
		its->gen_event_eidr.event_id =
			FIELD_GET(GICV5_ITS_GEN_EVENT_EIDR_EVENTID, val);
		return;
	case GICV5_ITS_GEN_EVENT_DIDR:
	case GICV5_ITS_GEN_EVENT_DIDR + 4:
		if (offset & 4)
			return;
		its->gen_event_didr.device_id =
			FIELD_GET(GICV5_ITS_GEN_EVENT_DIDR_DEVICEID, val);
		return;
	case GICV5_ITS_GEN_EVENTR:
		vgic_v5_its_handle_gen_event(kvm, its, val);
		return;
	default:
		return;
	}
}

static unsigned long vgic_v5_mmio_read_its_raz(struct kvm *kvm, void *dev,
					       gpa_t addr, unsigned int len)
{
	return 0;
}

static unsigned long vgic_v5_its_coresight_read(struct kvm *kvm, void *dev,
						gpa_t addr, unsigned int len)
{
	u32 offset = addr & (SZ_64K - 1);

	return vgic_v5_handle_guest_coresight_idreg_read(offset);
}

static void vgic_v5_mmio_write_its_wi(struct kvm *kvm, void *dev, gpa_t addr,
				      unsigned int len, unsigned long val)
{
}

#define REGISTER_ITS_V5_DESC(off, rd, wr, length, acc)                 \
	{                                                              \
		.reg_offset = off, .len = length, .access_flags = acc, \
		.its_read = rd, .its_write = wr,                       \
	}

#define REGISTER_ITS_V5_DESC_UACCESS(off, rd, wr, uwr, length, acc)    \
	{                                                              \
		.reg_offset = off, .len = length, .access_flags = acc, \
		.its_read = rd, .its_write = wr,                       \
		.uaccess_its_write = uwr,                              \
	}

static const struct vgic_register_region vgic_v5_its_registers[] = {
	REGISTER_ITS_V5_DESC_UACCESS(GICV5_ITS_IDR0, vgic_v5_mmio_read_its_misc,
				     vgic_v5_mmio_write_its_wi,
				     vgic_v5_uaccess_write_its_idr, 4,
				     VGIC_ACCESS_32bit),
	REGISTER_ITS_V5_DESC_UACCESS(GICV5_ITS_IDR1, vgic_v5_mmio_read_its_misc,
				     vgic_v5_mmio_write_its_wi,
				     vgic_v5_uaccess_write_its_idr, 4,
				     VGIC_ACCESS_32bit),
	REGISTER_ITS_V5_DESC_UACCESS(GICV5_ITS_IDR2, vgic_v5_mmio_read_its_misc,
				     vgic_v5_mmio_write_its_wi,
				     vgic_v5_uaccess_write_its_idr, 4,
				     VGIC_ACCESS_32bit),
	REGISTER_ITS_V5_DESC(GICV5_ITS_IIDR, vgic_v5_mmio_read_its_misc,
			     vgic_v5_mmio_write_its_wi, 4, VGIC_ACCESS_32bit),
	REGISTER_ITS_V5_DESC(GICV5_ITS_AIDR, vgic_v5_mmio_read_its_misc,
			     vgic_v5_mmio_write_its_wi, 4, VGIC_ACCESS_32bit),
	REGISTER_ITS_V5_DESC(GICV5_ITS_CR0, vgic_v5_mmio_read_its_misc,
			     vgic_v5_mmio_write_its_misc, 4, VGIC_ACCESS_32bit),
	REGISTER_ITS_V5_DESC(GICV5_ITS_CR1, vgic_v5_mmio_read_its_misc,
			     vgic_v5_mmio_write_its_misc, 4, VGIC_ACCESS_32bit),
	REGISTER_ITS_V5_DESC_UACCESS(GICV5_ITS_DT_BASER,
				     vgic_v5_mmio_read_its_dt_itt,
				     vgic_v5_mmio_write_its_dt_itt,
				     vgic_v5_uaccess_write_its_dt_itt, 8,
				     VGIC_ACCESS_64bit | VGIC_ACCESS_32bit),
	REGISTER_ITS_V5_DESC_UACCESS(GICV5_ITS_DT_CFGR,
				     vgic_v5_mmio_read_its_dt_itt,
				     vgic_v5_mmio_write_its_dt_itt,
				     vgic_v5_uaccess_write_its_dt_itt, 4,
				     VGIC_ACCESS_32bit),
	REGISTER_ITS_V5_DESC(GICV5_ITS_DIDR, vgic_v5_mmio_read_its_dt_itt,
			     vgic_v5_mmio_write_its_dt_itt, 8,
			     VGIC_ACCESS_64bit | VGIC_ACCESS_32bit),
	REGISTER_ITS_V5_DESC(GICV5_ITS_EIDR, vgic_v5_mmio_read_its_dt_itt,
			     vgic_v5_mmio_write_its_dt_itt, 4,
			     VGIC_ACCESS_32bit),
	REGISTER_ITS_V5_DESC(GICV5_ITS_INV_EVENTR, vgic_v5_mmio_read_its_raz,
			     vgic_v5_mmio_write_its_dt_itt, 4,
			     VGIC_ACCESS_32bit),
	REGISTER_ITS_V5_DESC(GICV5_ITS_INV_DEVICER, vgic_v5_mmio_read_its_raz,
			     vgic_v5_mmio_write_its_dt_itt, 4,
			     VGIC_ACCESS_32bit),
	REGISTER_ITS_V5_DESC(GICV5_ITS_READ_EVENTR, vgic_v5_mmio_read_its_raz,
			     vgic_v5_mmio_write_its_dt_itt, 4,
			     VGIC_ACCESS_32bit),
	REGISTER_ITS_V5_DESC_UACCESS(GICV5_ITS_READ_EVENT_DATAR,
			     vgic_v5_mmio_read_its_dt_itt,
			     vgic_v5_mmio_write_its_wi,
			     vgic_v5_uaccess_write_its_event_datar, 8,
			     VGIC_ACCESS_64bit | VGIC_ACCESS_32bit),
	REGISTER_ITS_V5_DESC(GICV5_ITS_STATUSR, vgic_v5_mmio_read_its_dt_itt,
			     vgic_v5_mmio_write_its_wi, 4, VGIC_ACCESS_32bit),
	REGISTER_ITS_V5_DESC(GICV5_ITS_SYNCR, vgic_v5_mmio_read_its_raz,
			     vgic_v5_mmio_write_its_dt_itt, 4,
			     VGIC_ACCESS_32bit),
	REGISTER_ITS_V5_DESC(GICV5_ITS_SYNC_STATUSR,
			     vgic_v5_mmio_read_its_dt_itt,
			     vgic_v5_mmio_write_its_wi, 4, VGIC_ACCESS_32bit),
	REGISTER_ITS_V5_DESC(GICV5_ITS_GEN_EVENT_DIDR,
			     vgic_v5_mmio_read_its_dt_itt,
			     vgic_v5_mmio_write_its_dt_itt, 8,
			     VGIC_ACCESS_64bit | VGIC_ACCESS_32bit),
	REGISTER_ITS_V5_DESC(GICV5_ITS_GEN_EVENT_EIDR,
			     vgic_v5_mmio_read_its_dt_itt,
			     vgic_v5_mmio_write_its_dt_itt, 4,
			     VGIC_ACCESS_32bit),
	REGISTER_ITS_V5_DESC(GICV5_ITS_GEN_EVENTR, vgic_v5_mmio_read_its_raz,
			     vgic_v5_mmio_write_its_dt_itt, 4,
			     VGIC_ACCESS_32bit),
	REGISTER_ITS_V5_DESC(GICV5_ITS_GEN_EVENT_STATUSR,
			     vgic_v5_mmio_read_its_dt_itt,
			     vgic_v5_mmio_write_its_wi, 4, VGIC_ACCESS_32bit),
	REGISTER_ITS_V5_DESC(GICV5_ITS_MEC_IDR, vgic_v5_mmio_read_its_raz,
			     vgic_v5_mmio_write_its_wi, 4, VGIC_ACCESS_32bit),
	REGISTER_ITS_V5_DESC(GICV5_ITS_MEC_MECID_R, vgic_v5_mmio_read_its_raz,
			     vgic_v5_mmio_write_its_wi, 4, VGIC_ACCESS_32bit),
	REGISTER_ITS_V5_DESC(GICV5_ITS_MPAM_IDR, vgic_v5_mmio_read_its_raz,
			     vgic_v5_mmio_write_its_wi, 4, VGIC_ACCESS_32bit),
	REGISTER_ITS_V5_DESC(GICV5_ITS_MPAM_PARTID_R,
			     vgic_v5_mmio_read_its_raz,
			     vgic_v5_mmio_write_its_wi, 4, VGIC_ACCESS_32bit),
	REGISTER_ITS_V5_DESC(GICV5_ITS_SWERR_STATUSR, vgic_v5_mmio_read_its_raz,
			     vgic_v5_mmio_write_its_wi, 8, VGIC_ACCESS_64bit),
	REGISTER_ITS_V5_DESC(GICV5_ITS_SWERR_SYNDROMER0,
			     vgic_v5_mmio_read_its_raz,
			     vgic_v5_mmio_write_its_wi, 8, VGIC_ACCESS_64bit),
	REGISTER_ITS_V5_DESC(GICV5_ITS_SWERR_SYNDROMER1,
			     vgic_v5_mmio_read_its_raz,
			     vgic_v5_mmio_write_its_wi, 8,
			     VGIC_ACCESS_64bit),
	REGISTER_ITS_V5_DESC(GICV5_ITS_MPAM_PMGR, vgic_v5_mmio_read_its_raz,
			     vgic_v5_mmio_write_its_wi, 8, VGIC_ACCESS_64bit),
	/* Split the ranges so KVM_HAS_DEVICE_ATTR only reports actual registers. */
	REGISTER_ITS_V5_DESC(GICV5_CORESIGHT_DEVARCH,
			     vgic_v5_its_coresight_read,
			     vgic_v5_mmio_write_its_wi, 4,
			     VGIC_ACCESS_32bit),
	REGISTER_ITS_V5_DESC(GICV5_CORESIGHT_PIDR4,
			     vgic_v5_its_coresight_read,
			     vgic_v5_mmio_write_its_wi,
			     GICV5_CORESIGHT_PIDR_CIDR_SIZE,
			     VGIC_ACCESS_32bit),
};

static void vgic_v5_its_reset(struct vgic_v5_its *its)
{
	u64 mmfr0;

	its->enabled = false;

	mmfr0 = read_sanitised_ftr_reg(SYS_ID_AA64MMFR0_EL1);
	its->idr0.pa_range = cpuid_feature_extract_unsigned_field(
		mmfr0, ID_AA64MMFR0_EL1_PARANGE_SHIFT);
	its->idr0.domain = GICV5_ITS_IDR0_DOMAIN_NON_SECURE;
	its->idr0.mec = 0;
	its->idr0.mpam = 0;
	its->idr0.swe = 0;
	its->idr0.its_id = 0;

	its->idr1.dt_levels = 1;
	its->idr1.itt_levels = 1;
	its->idr1.l2sz = 0;
	its->idr2.xdmn_events = 0;

	its->cr1.sh = 0;
	its->cr1.oc = 0;
	its->cr1.ic = 0;
	its->cr1.dt_ra = false;
	its->cr1.itt_ra = false;

	its->idr1.device_id_bits = VITS_V5_DEVICE_ID_BITS;
	its->idr2.event_id_bits = VITS_V5_EVENT_ID_BITS;

	its->dt_cfgr.device_id_bits = 0;
	its->dt_cfgr.l2sz = 0;
	its->dt_cfgr.structure = false;
	its->dt_baser.addr = 0;

	its->inv_devicer.l1 = false;
	its->inv_devicer.event_id_bits = 0;
	its->inv_devicer.i = false;
	its->didr.device_id = 0;
	its->eidr.event_id = 0;
	its->inv_eventr.l1 = false;
	its->inv_eventr.itt_l2sz = 0;
	its->inv_eventr.i = false;

	its->read_event_datar.lpi_id = 0;
	its->read_event_datar.valid = false;
	its->read_event_datar.vm_id = 0;
	its->read_event_datar.virt = false;
	its->gen_event_eidr.event_id = 0;
	its->gen_event_didr.device_id = 0;

	its_cache_clear_translations(its);
}

static int vgic_v5_its_create(struct kvm_device *dev, u32 type)
{
	struct vgic_v5_its *its;

	if (type != KVM_DEV_TYPE_ARM_VGIC_V5_ITS)
		return -ENODEV;

	its = kzalloc_obj(*its, GFP_KERNEL_ACCOUNT);
	if (!its)
		return -ENOMEM;

	mutex_init(&its->its_lock);

	guard(mutex)(&dev->kvm->arch.config_lock);
	if ((irqchip_in_kernel(dev->kvm) && !vgic_is_v5(dev->kvm)) ||
	    (dev->kvm->arch.vgic.its_model &&
	     dev->kvm->arch.vgic.its_model != KVM_DEV_TYPE_ARM_VGIC_V5)) {
		kfree(its);
		return -ENODEV;
	}

	xa_init(&its->translation_cache);

	its->vgic_v5_its_base = VGIC_ADDR_UNDEF;
	its->dev = dev;

	vgic_v5_its_reset(its);

	dev->kvm->arch.vgic.msis_require_devid = true;
	dev->kvm->arch.vgic.its_model = KVM_DEV_TYPE_ARM_VGIC_V5;
	dev->private = its;

	return 0;
}

static void vgic_v5_its_destroy(struct kvm_device *kvm_dev)
{
	struct vgic_v5_its *its = kvm_dev->private;

	its_cache_clear_translations(its);
	xa_destroy(&its->translation_cache);
	kfree(its);
	kfree(kvm_dev);
}

static int vgic_v5_register_its_iodev(struct kvm *kvm, struct vgic_v5_its *its,
				      u64 addr)
{
	struct vgic_io_device *iodev = &its->iodev;
	int ret;

	mutex_lock(&kvm->slots_lock);
	if (!IS_VGIC_ADDR_UNDEF(its->vgic_v5_its_base)) {
		ret = -EBUSY;
		goto out;
	}

	if (!IS_ALIGNED(addr, SZ_64K)) {
		kvm_err("ITS Base address is not aligned to 64k\n");
		ret = -EINVAL;
		goto out;
	}

	its->vgic_v5_its_base = addr;
	iodev->base_addr = addr;
	iodev->regions = vgic_v5_its_registers;
	iodev->nr_regions = ARRAY_SIZE(vgic_v5_its_registers);
	iodev->iodev_type = IODEV_GICV5_ITS;
	iodev->redist_vcpu = NULL;
	iodev->v5its = its;
	kvm_iodevice_init(&iodev->dev, &kvm_io_gic_ops);

	ret = kvm_io_bus_register_dev(kvm, KVM_MMIO_BUS, iodev->base_addr,
				      KVM_VGIC_V5_ITS_SIZE, &iodev->dev);
out:
	mutex_unlock(&kvm->slots_lock);

	return ret;
}

static int vgic_v5_its_has_attr_regs(struct kvm_device *dev,
				     struct kvm_device_attr *attr)
{
	const struct vgic_register_region *region;
	gpa_t offset = attr->attr;
	int align;

	region = vgic_find_mmio_region(vgic_v5_its_registers,
				       ARRAY_SIZE(vgic_v5_its_registers),
				       offset);
	if (!region)
		return -ENXIO;

	align = region->access_flags & VGIC_ACCESS_64bit ? 0x7 : 0x3;
	if (offset & align)
		return -EINVAL;

	return 0;
}

static int vgic_v5_its_attr_regs_access(struct kvm_device *dev,
					struct kvm_device_attr *attr,
					u64 *reg, bool is_write)
{
	const struct vgic_register_region *region;
	struct vgic_v5_its *its = dev->private;
	gpa_t offset = attr->attr;
	unsigned int len;
	gpa_t addr;
	int align;
	int ret = 0;

	mutex_lock(&dev->kvm->lock);

	if (kvm_trylock_all_vcpus(dev->kvm)) {
		mutex_unlock(&dev->kvm->lock);
		return -EBUSY;
	}

	mutex_lock(&dev->kvm->arch.config_lock);

	if (IS_VGIC_ADDR_UNDEF(its->vgic_v5_its_base)) {
		ret = -ENXIO;
		goto out;
	}

	region = vgic_find_mmio_region(vgic_v5_its_registers,
				       ARRAY_SIZE(vgic_v5_its_registers),
				       offset);
	if (!region) {
		ret = -ENXIO;
		goto out;
	}

	/*
	 * Although the spec supports upper/lower 32-bit accesses to
	 * 64-bit ITS registers, the userspace ABI requires 64-bit
	 * accesses to all 64-bit wide registers.
	 */
	align = region->access_flags & VGIC_ACCESS_64bit ? 0x7 : 0x3;
	len = region->access_flags & VGIC_ACCESS_64bit ? 8 : 4;

	if (offset & align) {
		ret = -EINVAL;
		goto out;
	}

	addr = its->vgic_v5_its_base + offset;

	if (is_write) {
		if (region->uaccess_its_write)
			ret = region->uaccess_its_write(dev->kvm, its, addr,
							len, *reg);
		else
			region->its_write(dev->kvm, its, addr, len, *reg);
	} else {
		*reg = region->its_read(dev->kvm, its, addr, len);
	}
out:
	mutex_unlock(&dev->kvm->arch.config_lock);
	kvm_unlock_all_vcpus(dev->kvm);
	mutex_unlock(&dev->kvm->lock);

	return ret;
}

static int vgic_v5_its_ctrl(struct kvm *kvm, struct vgic_v5_its *its, u64 attr)
{
	int ret = 0;

	if (attr == KVM_DEV_ARM_VGIC_CTRL_INIT)
		return 0;

	mutex_lock(&kvm->lock);

	if (kvm_trylock_all_vcpus(kvm)) {
		mutex_unlock(&kvm->lock);
		return -EBUSY;
	}

	mutex_lock(&kvm->arch.config_lock);
	mutex_lock(&its->its_lock);

	switch (attr) {
	case KVM_DEV_ARM_ITS_CTRL_RESET:
		vgic_v5_its_reset(its);
		break;
	default:
		ret = -ENXIO;
		break;
	}

	mutex_unlock(&its->its_lock);
	mutex_unlock(&kvm->arch.config_lock);
	kvm_unlock_all_vcpus(kvm);
	mutex_unlock(&kvm->lock);

	return ret;
}

static int vgic_v5_its_set_attr(struct kvm_device *dev,
				struct kvm_device_attr *attr)
{
	struct vgic_v5_its *its = dev->private;
	int ret;

	switch (attr->group) {
	case KVM_DEV_ARM_VGIC_GRP_ADDR: {
		u64 __user *uaddr = (u64 __user *)(long)attr->addr;
		unsigned long type = (unsigned long)attr->attr;
		u64 addr;

		if (type != KVM_VGIC_V5_ADDR_TYPE_ITS)
			return -ENODEV;

		if (copy_from_user(&addr, uaddr, sizeof(addr)))
			return -EFAULT;

		ret = vgic_check_iorange(dev->kvm, its->vgic_v5_its_base,
					 addr, SZ_64K, KVM_VGIC_V5_ITS_SIZE);
		if (ret)
			return ret;

		return vgic_v5_register_its_iodev(dev->kvm, its, addr);
	}
	case KVM_DEV_ARM_VGIC_GRP_CTRL:
		return vgic_v5_its_ctrl(dev->kvm, its, attr->attr);
	case KVM_DEV_ARM_VGIC_GRP_ITS_REGS: {
		u64 __user *uaddr = (u64 __user *)(long)attr->addr;
		u64 reg;

		if (get_user(reg, uaddr))
			return -EFAULT;

		return vgic_v5_its_attr_regs_access(dev, attr, &reg, true);
	}
	}

	return -ENXIO;
}

static int vgic_v5_its_get_attr(struct kvm_device *dev,
				struct kvm_device_attr *attr)
{
	switch (attr->group) {
	case KVM_DEV_ARM_VGIC_GRP_ADDR: {
		struct vgic_v5_its *its = dev->private;
		u64 __user *uaddr = (u64 __user *)(long)attr->addr;
		unsigned long type = (unsigned long)attr->attr;
		u64 addr = its->vgic_v5_its_base;

		if (type != KVM_VGIC_V5_ADDR_TYPE_ITS)
			return -ENODEV;

		if (copy_to_user(uaddr, &addr, sizeof(addr)))
			return -EFAULT;

		return 0;
	}
	case KVM_DEV_ARM_VGIC_GRP_ITS_REGS: {
		u64 __user *uaddr = (u64 __user *)(long)attr->addr;
		u64 reg;
		int ret;

		ret = vgic_v5_its_attr_regs_access(dev, attr, &reg, false);
		if (ret)
			return ret;

		if (put_user(reg, uaddr))
			return -EFAULT;

		return 0;
	}
	}

	return -ENXIO;
}

static int vgic_v5_its_has_attr(struct kvm_device *dev,
				struct kvm_device_attr *attr)
{
	switch (attr->group) {
	case KVM_DEV_ARM_VGIC_GRP_ADDR:
		switch (attr->attr) {
		case KVM_VGIC_V5_ADDR_TYPE_ITS:
			return 0;
		}
		break;
	case KVM_DEV_ARM_VGIC_GRP_CTRL:
		switch (attr->attr) {
		case KVM_DEV_ARM_VGIC_CTRL_INIT:
		case KVM_DEV_ARM_ITS_CTRL_RESET:
			return 0;
		}
		break;
	case KVM_DEV_ARM_VGIC_GRP_ITS_REGS:
		return vgic_v5_its_has_attr_regs(dev, attr);
	}

	return -ENXIO;
}

static struct kvm_device_ops kvm_arm_vgic_v5_its_ops = {
	.name = "kvm-arm-vgic-v5-its",
	.create = vgic_v5_its_create,
	.destroy = vgic_v5_its_destroy,
	.set_attr = vgic_v5_its_set_attr,
	.get_attr = vgic_v5_its_get_attr,
	.has_attr = vgic_v5_its_has_attr,
};

int kvm_vgic_v5_register_its_device(void)
{
	return kvm_register_device_ops(&kvm_arm_vgic_v5_its_ops,
				       KVM_DEV_TYPE_ARM_VGIC_V5_ITS);
}
