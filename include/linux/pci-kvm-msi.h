/* SPDX-License-Identifier: GPL-2.0-only */
/* SPDX-FileCopyrightText: Copyright Red Hat */

#ifndef _LINUX_PCI_KVM_MSI_H
#define _LINUX_PCI_KVM_MSI_H

#include <linux/pci.h>

int kvm_pci_msi_wait_ready(struct pci_dev *pdev, unsigned long timeout_ms);
int kvm_pci_msi_get_address(struct pci_dev *pdev, u32 *addr_lo, u32 *addr_hi,
			     u32 *data);

#endif /* _LINUX_PCI_KVM_MSI_H */
