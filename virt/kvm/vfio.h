/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __KVM_VFIO_H
#define __KVM_VFIO_H

#ifdef CONFIG_KVM_VFIO
int kvm_vfio_ops_init(void);
void kvm_vfio_ops_exit(void);
int kvm_vfio_pci_msi_alloc(struct kvm *kvm, u32 devid,
			     unsigned int vector, struct msi_msg *msg);
#else
static inline int kvm_vfio_ops_init(void)
{
	return 0;
}
static inline void kvm_vfio_ops_exit(void)
{
}
static inline int kvm_vfio_pci_msi_alloc(struct kvm *kvm, u32 devid,
					   unsigned int vector,
					   struct msi_msg *msg)
{
	return -ENODEV;
}
#endif

#endif
