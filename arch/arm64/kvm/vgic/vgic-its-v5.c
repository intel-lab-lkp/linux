// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2025 ARM Limited, All Rights Reserved.
 */

#include <linux/kvm_host.h>
#include <linux/slab.h>

#include <asm/kvm_arm.h>
#include <asm/kvm_mmu.h>

#include <kvm/arm_vgic.h>

#include <linux/irqchip/arm-gic-v5.h>

#include "vgic.h"
#include "vgic-mmio.h"

#define VITS_V5_DEVICE_ID_BITS		16
#define VITS_V5_EVENT_ID_BITS		16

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
		its->enabled = FIELD_GET(GICV5_ITS_CR0_ITSEN, val);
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

static void vgic_v5_write_its_dt_reg(struct vgic_v5_its *its, size_t offset,
				     unsigned long val)
{
	switch (offset) {
	case GICV5_ITS_DT_CFGR:
		its->dt_cfgr.device_id_bits =
			FIELD_GET(GICV5_ITS_DT_CFGR_DEVICEID_BITS, val);
		its->dt_cfgr.l2sz =
			FIELD_GET(GICV5_ITS_DT_CFGR_L2SZ, val);
		its->dt_cfgr.structure =
			FIELD_GET(GICV5_ITS_DT_CFGR_STRUCTURE, val);
		return;
	case GICV5_ITS_DT_BASER:
		its->dt_baser.addr =
			FIELD_GET(GICV5_ITS_DT_BASER_ADDR_MASK, val)
			<< GICV5_ITS_DT_BASER_ADDR_SHIFT;
		return;
	}
}

static u64 vgic_v5_read_its_dt_baser(struct vgic_v5_its *its)
{
	return FIELD_PREP(GICV5_ITS_DT_BASER_ADDR_MASK,
			  its->dt_baser.addr >> GICV5_ITS_DT_BASER_ADDR_SHIFT);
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
		return;
	case GICV5_ITS_SYNCR:
	case GICV5_ITS_READ_EVENTR:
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

static const struct vgic_register_region vgic_v5_its_registers[] = {
	REGISTER_ITS_V5_DESC(GICV5_ITS_IDR0, vgic_v5_mmio_read_its_misc,
			     vgic_v5_mmio_write_its_wi, 4, VGIC_ACCESS_32bit),
	REGISTER_ITS_V5_DESC(GICV5_ITS_IDR1, vgic_v5_mmio_read_its_misc,
			     vgic_v5_mmio_write_its_wi, 4, VGIC_ACCESS_32bit),
	REGISTER_ITS_V5_DESC(GICV5_ITS_IDR2, vgic_v5_mmio_read_its_misc,
			     vgic_v5_mmio_write_its_wi, 4, VGIC_ACCESS_32bit),
	REGISTER_ITS_V5_DESC(GICV5_ITS_IIDR, vgic_v5_mmio_read_its_misc,
			     vgic_v5_mmio_write_its_wi, 4, VGIC_ACCESS_32bit),
	REGISTER_ITS_V5_DESC(GICV5_ITS_AIDR, vgic_v5_mmio_read_its_misc,
			     vgic_v5_mmio_write_its_wi, 4, VGIC_ACCESS_32bit),
	REGISTER_ITS_V5_DESC(GICV5_ITS_CR0, vgic_v5_mmio_read_its_misc,
			     vgic_v5_mmio_write_its_misc, 4, VGIC_ACCESS_32bit),
	REGISTER_ITS_V5_DESC(GICV5_ITS_CR1, vgic_v5_mmio_read_its_misc,
			     vgic_v5_mmio_write_its_misc, 4, VGIC_ACCESS_32bit),
	REGISTER_ITS_V5_DESC(GICV5_ITS_DT_BASER,
			     vgic_v5_mmio_read_its_dt_itt,
			     vgic_v5_mmio_write_its_dt_itt, 8,
			     VGIC_ACCESS_64bit | VGIC_ACCESS_32bit),
	REGISTER_ITS_V5_DESC(GICV5_ITS_DT_CFGR,
			     vgic_v5_mmio_read_its_dt_itt,
			     vgic_v5_mmio_write_its_dt_itt, 4,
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
	REGISTER_ITS_V5_DESC(GICV5_ITS_READ_EVENT_DATAR,
			     vgic_v5_mmio_read_its_dt_itt,
			     vgic_v5_mmio_write_its_wi, 8,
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

static int vgic_v5_its_set_attr(struct kvm_device *dev,
				struct kvm_device_attr *attr)
{
	struct vgic_v5_its *its = dev->private;
	u64 __user *uaddr = (u64 __user *)(long)attr->addr;
	unsigned long type = (unsigned long)attr->attr;
	u64 addr;
	int ret;

	if (attr->group != KVM_DEV_ARM_VGIC_GRP_ADDR)
		return -ENXIO;

	if (type != KVM_VGIC_V5_ADDR_TYPE_ITS)
		return -ENODEV;

	if (copy_from_user(&addr, uaddr, sizeof(addr)))
		return -EFAULT;

	ret = vgic_check_iorange(dev->kvm, its->vgic_v5_its_base, addr,
				 SZ_64K, KVM_VGIC_V5_ITS_SIZE);
	if (ret)
		return ret;

	return vgic_v5_register_its_iodev(dev->kvm, its, addr);
}

static int vgic_v5_its_get_attr(struct kvm_device *dev,
				struct kvm_device_attr *attr)
{
	struct vgic_v5_its *its = dev->private;
	u64 __user *uaddr = (u64 __user *)(long)attr->addr;
	unsigned long type = (unsigned long)attr->attr;
	u64 addr = its->vgic_v5_its_base;

	if (attr->group != KVM_DEV_ARM_VGIC_GRP_ADDR)
		return -ENXIO;

	if (type != KVM_VGIC_V5_ADDR_TYPE_ITS)
		return -ENODEV;

	if (copy_to_user(uaddr, &addr, sizeof(addr)))
		return -EFAULT;

	return 0;
}

static int vgic_v5_its_has_attr(struct kvm_device *dev,
				struct kvm_device_attr *attr)
{
	if (attr->group != KVM_DEV_ARM_VGIC_GRP_ADDR)
		return -ENXIO;

	switch (attr->attr) {
	case KVM_VGIC_V5_ADDR_TYPE_ITS:
		return 0;
	default:
		return -ENXIO;
	}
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
