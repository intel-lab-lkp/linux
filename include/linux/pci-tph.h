/* SPDX-License-Identifier: GPL-2.0 */
/*
 * TPH (TLP Processing Hints)
 *
 * Copyright (C) 2024 Advanced Micro Devices, Inc.
 *     Eric Van Tassell <Eric.VanTassell@amd.com>
 *     Wei Huang <wei.huang2@amd.com>
 */
#ifndef LINUX_PCI_TPH_H
#define LINUX_PCI_TPH_H

#include <linux/pci.h>

/*
 * According to the ECN for PCI Firmware Spec, Steering Tag can be different
 * depending on the memory type: Volatile Memory or Persistent Memory. When a
 * caller query about a target's Steering Tag, it must provide the target's
 * tph_mem_type. ECN link: https://members.pcisig.com/wg/PCI-SIG/document/15470.
 */
enum tph_mem_type {
	TPH_MEM_TYPE_VM,	/* volatile memory */
	TPH_MEM_TYPE_PM		/* persistent memory */
};

#ifdef CONFIG_PCIE_TPH
/**
 * pcie_std_tph_supported - check standard TPH requester support
 * @pdev: PCI device
 */
static inline bool pcie_std_tph_supported(struct pci_dev *pdev)
{
	return pdev->tph_max_type >= PCI_TPH_REQ_TPH_ONLY;
}

/**
 * pcie_ext_tph_supported - check extended TPH requester support
 * @pdev: PCI device
 */
static inline bool pcie_ext_tph_supported(struct pci_dev *pdev)
{
	return pdev->tph_max_type == PCI_TPH_REQ_EXT_TPH;
}

/**
 * pcie_tph_get_enabled_mode - get the current enabled TPH ST mode
 * @pdev: PCI device
 *
 * Return: the enabled ST mode (e.g., PCI_TPH_ST_NS_MODE or
 * PCI_TPH_ST_IV_MODE) if TPH is enabled, or negative errno if disabled
 */
static inline int pcie_tph_get_enabled_mode(struct pci_dev *pdev)
{
	return pdev->tph_enabled ? pdev->tph_mode : -ENXIO;
}

int pcie_tph_set_st_entry(struct pci_dev *pdev,
			  unsigned int index, u16 tag);
int pcie_tph_set_st_entries(struct pci_dev *pdev, unsigned int start,
			    unsigned int count, const u16 *tags);
int pcie_tph_get_cpu_st_ext(struct pci_dev *dev, enum tph_mem_type mem_type,
			    u8 req_type, unsigned int cpu, u16 *tag);
int pcie_tph_get_cpu_st(struct pci_dev *dev, enum tph_mem_type mem_type,
			unsigned int cpu, u16 *tag);
void pcie_disable_tph(struct pci_dev *pdev);
int pcie_enable_tph_ext(struct pci_dev *pdev, u8 mode, u8 req_type);
int pcie_enable_tph(struct pci_dev *pdev, u8 mode);
u16 pcie_tph_get_st_table_size(struct pci_dev *pdev);
u32 pcie_tph_get_st_table_loc(struct pci_dev *pdev);
bool pcie_tph_dsm_supported(struct pci_dev *pdev);
#else
static inline bool pcie_std_tph_supported(struct pci_dev *pdev)
{ return false; }
static inline bool pcie_ext_tph_supported(struct pci_dev *pdev)
{ return false; }
static inline int pcie_tph_get_enabled_mode(struct pci_dev *pdev)
{ return -ENXIO; }
static inline int pcie_tph_set_st_entry(struct pci_dev *pdev,
					unsigned int index, u16 tag)
{ return -EINVAL; }
static inline int pcie_tph_set_st_entries(struct pci_dev *pdev,
					  unsigned int start,
					  unsigned int count, const u16 *tags)
{ return -EINVAL; }
static inline int pcie_tph_get_cpu_st_ext(struct pci_dev *dev,
					  enum tph_mem_type mem_type,
					  u8 req_type, unsigned int cpu,
					  u16 *tag)
{ return -EINVAL; }
static inline int pcie_tph_get_cpu_st(struct pci_dev *dev,
				      enum tph_mem_type mem_type,
				      unsigned int cpu, u16 *tag)
{ return -EINVAL; }
static inline void pcie_disable_tph(struct pci_dev *pdev) { }
static inline int pcie_enable_tph_ext(struct pci_dev *pdev, u8 mode,
				      u8 req_type)
{ return -EINVAL; }
static inline int pcie_enable_tph(struct pci_dev *pdev, u8 mode)
{ return -EINVAL; }
static inline u16 pcie_tph_get_st_table_size(struct pci_dev *pdev)
{ return 0; }
static inline u32 pcie_tph_get_st_table_loc(struct pci_dev *pdev)
{ return PCI_TPH_LOC_NONE; }
static inline bool pcie_tph_dsm_supported(struct pci_dev *pdev)
{ return false; }
#endif

#endif /* LINUX_PCI_TPH_H */
