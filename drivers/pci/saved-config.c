// SPDX-License-Identifier: GPL-2.0
/*
 * Saved configuration space.
 *
 * pci_save_state() saves a device's configuration space header, and
 * pci_restore_state() writes it back. Code that needs to read or change the
 * saved values in between uses the accessors below, so that it does not
 * depend on how the PCI core stores them.
 */

#include <linux/pci.h>

#include "pci.h"

static bool pci_saved_config_valid_off(unsigned int off)
{
	return !WARN_ON_ONCE(off >= PCI_STD_HEADER_SIZEOF ||
			     !IS_ALIGNED(off, sizeof(u32)));
}

/**
 * pci_saved_config_get_dword - get the saved value of a 32-bit register
 * @dev: the PCI device
 * @off: offset of the register in configuration space
 *
 * Only the configuration space header can be read with this, i.e. @off must
 * be a DWORD-aligned offset below PCI_STD_HEADER_SIZEOF.
 *
 * Return: the value of the register saved by pci_save_state(), or 0 if @off
 * is not valid.
 */
u32 pci_saved_config_get_dword(struct pci_dev *dev, unsigned int off)
{
	if (!pci_saved_config_valid_off(off))
		return 0;

	return dev->saved_config.header[off / sizeof(u32)];
}
EXPORT_SYMBOL_GPL(pci_saved_config_get_dword);

/**
 * pci_saved_config_set_dword - change the saved value of a 32-bit register
 * @dev: the PCI device
 * @off: offset of the register in configuration space
 * @val: value to save
 *
 * Only the configuration space header can be changed with this, i.e. @off
 * must be a DWORD-aligned offset below PCI_STD_HEADER_SIZEOF.
 */
void pci_saved_config_set_dword(struct pci_dev *dev, unsigned int off, u32 val)
{
	if (!pci_saved_config_valid_off(off))
		return;

	dev->saved_config.header[off / sizeof(u32)] = val;
}
