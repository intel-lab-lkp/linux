// SPDX-License-Identifier: GPL-2.0
/*
 * Saved configuration space.
 *
 * The configuration space registers that the PCI core saves and restores
 * across resets and power transitions are kept in struct pci_saved_config,
 * indexed by the offset of each register in the device's configuration
 * space. The layout of the saved state is therefore described by the device
 * rather than by the kernel, and does not change when the PCI core starts or
 * stops saving a given register.
 *
 * The configuration space header is always saved, in an array embedded in
 * struct pci_dev so that saving it cannot fail. Any other register is saved
 * only if it was reserved during device setup. All reservations must be made
 * before the store is finalized, which lets their values be held in a single
 * allocation.
 *
 * Registers are saved a DWORD at a time, since configuration space reads
 * have no side effects. Restoring is done at the width of the register being
 * restored, because neighbouring registers within the same DWORD may not
 * tolerate being written.
 *
 * Saved values are read and written with READ_ONCE() and WRITE_ONCE(), but
 * the store has no lock: callers serialize updates to a given register as
 * they did before.
 */

#include <linux/bitmap.h>
#include <linux/pci.h>
#include <linux/slab.h>

#include "pci.h"

/* Number of bits in pci_saved_config.dword_map, one per DWORD */
static unsigned int pci_saved_config_nbits(struct pci_dev *dev)
{
	return DIV_ROUND_UP(dev->cfg_size, sizeof(u32));
}

/* Bit offset of the register at @off within its containing DWORD */
static unsigned int pci_saved_config_shift(unsigned int off)
{
	return 8 * (off & (sizeof(u32) - 1));
}

/**
 * pci_saved_config_available - test whether the store for registers beyond
 *				the header was allocated
 * @dev: the PCI device
 *
 * Room for the registers that are reserved beyond the configuration space
 * header is allocated during device setup. If that allocation failed, only
 * the header is saved.
 *
 * Return: true if the store has been allocated, false otherwise.
 */
bool pci_saved_config_available(struct pci_dev *dev)
{
	struct pci_saved_config *cfg = &dev->saved_config;

	return cfg->dword_map && cfg->dword_val;
}

/**
 * pci_saved_config_reserved - test whether a register is saved
 * @dev: the PCI device
 * @off: offset of the register in configuration space
 *
 * Return: true if the DWORD containing @off is saved, i.e. it is part of the
 * configuration space header, or it was reserved and the store is available.
 * False otherwise.
 */
bool pci_saved_config_reserved(struct pci_dev *dev, unsigned int off)
{
	struct pci_saved_config *cfg = &dev->saved_config;
	unsigned int dword = off / sizeof(u32);

	if (dword < PCI_STD_HEADER_DWORDS)
		return true;

	if (!pci_saved_config_available(dev) ||
	    dword >= pci_saved_config_nbits(dev))
		return false;

	return test_bit(dword, cfg->dword_map);
}

/*
 * Return a pointer to the saved DWORD that contains the register at off, or
 * NULL if that DWORD is not saved. Header DWORDs are in cfg->header and are
 * found without the bitmap, so that the header is saved and restored even if
 * the store could not be allocated. Other DWORDs are packed into
 * cfg->dword_val in bitmap order.
 */
static u32 *pci_saved_config_ptr(struct pci_dev *dev, unsigned int off)
{
	struct pci_saved_config *cfg = &dev->saved_config;
	unsigned int dword = off / sizeof(u32);

	if (dword < PCI_STD_HEADER_DWORDS)
		return &cfg->header[dword];

	if (!pci_saved_config_reserved(dev, off))
		return NULL;

	return &cfg->dword_val[bitmap_weight(cfg->dword_map, dword) -
			       PCI_STD_HEADER_DWORDS];
}

/*
 * Like pci_saved_config_ptr(), for callers that expect the register at @off
 * to be saved.
 *
 * Reaching a register that was never reserved is a kernel bug, unless a
 * reservation was refused because the device described a register beyond the
 * end of its configuration space; that was reported when it happened.
 *
 * If the store is not available, WARN only if @need_store is set. Saving and
 * restoring are best effort, and run on every device, so they quietly skip
 * registers then. Callers that read or change a saved value check
 * pci_saved_config_available() first.
 */
static u32 *pci_saved_config_lookup(struct pci_dev *dev, unsigned int off,
				    bool need_store)
{
	struct pci_saved_config *cfg = &dev->saved_config;
	u32 *ptr = pci_saved_config_ptr(dev, off);

	if (ptr)
		return ptr;

	if (!pci_saved_config_available(dev))
		WARN_ONCE(need_store,
			  "%s: no saved config store for offset %#x\n",
			  pci_name(dev), off);
	else
		WARN_ONCE(!cfg->incomplete,
			  "%s: config space offset %#x was not reserved\n",
			  pci_name(dev), off);

	return NULL;
}

/**
 * pci_saved_config_reserve - reserve room to save a register
 * @dev: the PCI device
 * @off: offset of the register in configuration space
 * @len: size of the register in bytes
 *
 * Reserve room to save the register at @off, so that
 * pci_saved_config_save_all() saves it in pci_save_state(). Must be called
 * during device setup, after pci_saved_config_init() and before the store
 * is finalized. The configuration space header is always saved, and cannot
 * be reserved.
 *
 * Return: 0 on success, -ENOMEM if the store could not be allocated, or
 * another negative errno if the register cannot be saved.
 */
int pci_saved_config_reserve(struct pci_dev *dev, unsigned int off,
			     unsigned int len)
{
	struct pci_saved_config *cfg = &dev->saved_config;
	unsigned int first, last;

	if (WARN_ON_ONCE(!cfg->initialized))
		return -EINVAL;

	if (WARN_ON(cfg->finalized))
		return -EBUSY;

	if (WARN_ON(!len || off < PCI_STD_HEADER_SIZEOF))
		return -EINVAL;

	/* pci_saved_config_init() reported the failure */
	if (!cfg->dword_map)
		return -ENOMEM;

	/*
	 * Capability sizes and table offsets can come from the device, so a
	 * malformed or unresponsive device can describe a range that runs past
	 * the end of its configuration space. That is not a kernel bug, so
	 * warn about it once per device rather than WARN.
	 */
	if (off + len > dev->cfg_size) {
		if (!cfg->incomplete)
			pci_warn(dev, "not saving %u bytes at config space offset %#x, beyond config space size %#x\n",
				 len, off, dev->cfg_size);
		cfg->incomplete = true;
		return -EINVAL;
	}

	first = off / sizeof(u32);
	last = (off + len - 1) / sizeof(u32);

	bitmap_set(cfg->dword_map, first, last - first + 1);

	return 0;
}

/*
 * A Downstream Port's L1SS Control registers are saved by the device below the
 * port, along with its own, and pcie_config_aspm_link() saves them again
 * through that device when it changes them. The port's own pci_save_state()
 * must skip them to avoid racing with those updates.
 */
static bool pci_saved_config_l1ss_saved_by_child(struct pci_dev *dev,
						 unsigned int dword)
{
	unsigned int off = dword * sizeof(u32);

	if (!dev->saved_config.l1ss_saved_by_child)
		return false;

	return off == dev->l1ss + PCI_L1SS_CTL1 ||
	       off == dev->l1ss + PCI_L1SS_CTL2;
}

/**
 * pci_saved_config_save_all - save every reserved register
 * @dev: the PCI device
 *
 * Read all of the configuration space DWORDs beyond the header that were
 * reserved during device setup into the store. pci_save_state() saves the
 * header itself. Values are stored in ascending offset order, matching the
 * bitmap walk. A Downstream Port's L1SS Control registers are skipped.
 */
void pci_saved_config_save_all(struct pci_dev *dev)
{
	unsigned int nbits = pci_saved_config_nbits(dev);
	struct pci_saved_config *cfg = &dev->saved_config;
	unsigned int dword = PCI_STD_HEADER_DWORDS, i = 0;

	if (!pci_saved_config_available(dev))
		return;

	for_each_set_bit_from(dword, cfg->dword_map, nbits) {
		/* Every reserved DWORD has a slot, even if it is skipped */
		u32 *ptr = &cfg->dword_val[i++];
		u32 val;

		if (pci_saved_config_l1ss_saved_by_child(dev, dword))
			continue;

		pci_read_config_dword(dev, dword * sizeof(u32), &val);
		WRITE_ONCE(*ptr, val);
	}
}

/**
 * pci_saved_config_save_dword - save a 32-bit register
 * @dev: the PCI device
 * @off: offset of the register in configuration space
 */
void pci_saved_config_save_dword(struct pci_dev *dev, unsigned int off)
{
	u32 *ptr = pci_saved_config_lookup(dev, off, false);
	u32 val;

	if (!ptr)
		return;

	pci_read_config_dword(dev, ALIGN_DOWN(off, sizeof(u32)), &val);
	WRITE_ONCE(*ptr, val);
}

/**
 * pci_saved_config_save_word - save a 16-bit register
 * @dev: the PCI device
 * @off: offset of the register in configuration space
 */
void pci_saved_config_save_word(struct pci_dev *dev, unsigned int off)
{
	pci_saved_config_save_dword(dev, ALIGN_DOWN(off, sizeof(u32)));
}

/**
 * pci_saved_config_restore_dword - restore a 32-bit register
 * @dev: the PCI device
 * @off: offset of the register in configuration space
 */
void pci_saved_config_restore_dword(struct pci_dev *dev, unsigned int off)
{
	u32 *ptr = pci_saved_config_lookup(dev, off, false);

	if (ptr)
		pci_write_config_dword(dev, off, READ_ONCE(*ptr));
}

/**
 * pci_saved_config_restore_word - restore a 16-bit register
 * @dev: the PCI device
 * @off: offset of the register in configuration space
 */
void pci_saved_config_restore_word(struct pci_dev *dev, unsigned int off)
{
	u32 *ptr = pci_saved_config_lookup(dev, off, false);
	u32 val;

	if (!ptr)
		return;

	val = READ_ONCE(*ptr);
	pci_write_config_word(dev, off, val >> pci_saved_config_shift(off));
}

/**
 * pci_saved_config_get_dword - get the saved value of a 32-bit register
 * @dev: the PCI device
 * @off: offset of the register in configuration space
 *
 * The configuration space header can always be read. Any other register must
 * have been reserved, and the store must be available.
 *
 * Return: the saved value of the register, or 0 if it is not saved.
 */
u32 pci_saved_config_get_dword(struct pci_dev *dev, unsigned int off)
{
	u32 *ptr;

	if (WARN_ON_ONCE(!IS_ALIGNED(off, sizeof(u32))))
		return 0;

	ptr = pci_saved_config_lookup(dev, off, true);

	return ptr ? READ_ONCE(*ptr) : 0;
}
EXPORT_SYMBOL_GPL(pci_saved_config_get_dword);

/**
 * pci_saved_config_get_word - get the saved value of a 16-bit register
 * @dev: the PCI device
 * @off: offset of the register in configuration space
 *
 * Return: the saved value of the register, or 0 if it is not saved.
 */
u16 pci_saved_config_get_word(struct pci_dev *dev, unsigned int off)
{
	u32 dword;

	dword = pci_saved_config_get_dword(dev, ALIGN_DOWN(off, sizeof(u32)));

	return dword >> pci_saved_config_shift(off);
}

/**
 * pci_saved_config_set_dword - change the saved value of a 32-bit register
 * @dev: the PCI device
 * @off: offset of the register in configuration space
 * @val: value to save
 *
 * The configuration space header can always be changed. Any other register
 * must have been reserved, and the store must be available.
 */
void pci_saved_config_set_dword(struct pci_dev *dev, unsigned int off, u32 val)
{
	u32 *ptr;

	if (WARN_ON_ONCE(!IS_ALIGNED(off, sizeof(u32))))
		return;

	ptr = pci_saved_config_lookup(dev, off, true);
	if (ptr)
		WRITE_ONCE(*ptr, val);
}

/**
 * pci_saved_config_set_word - change the saved value of a 16-bit register
 * @dev: the PCI device
 * @off: offset of the register in configuration space
 * @val: value to save
 */
void pci_saved_config_set_word(struct pci_dev *dev, unsigned int off, u16 val)
{
	unsigned int shift = pci_saved_config_shift(off);
	u32 *ptr = pci_saved_config_lookup(dev, off, true);
	u32 dword;

	if (!ptr)
		return;

	dword = READ_ONCE(*ptr) & ~((u32)U16_MAX << shift);

	/* A single store, so a concurrent reader never sees a partial update */
	WRITE_ONCE(*ptr, dword | ((u32)val << shift));
}

/**
 * pci_saved_config_init - prepare to reserve saved registers
 * @dev: the PCI device
 *
 * Called during device setup, before any capability reserves registers. The
 * size of the device's configuration space is final by then.
 */
void pci_saved_config_init(struct pci_dev *dev)
{
	struct pci_saved_config *cfg = &dev->saved_config;

	cfg->initialized = true;

	cfg->dword_map = bitmap_zalloc(pci_saved_config_nbits(dev), GFP_KERNEL);
	if (!cfg->dword_map) {
		pci_err(dev, "unable to allocate saved config bitmap\n");
		return;
	}

	/* The header is always saved */
	bitmap_set(cfg->dword_map, 0, PCI_STD_HEADER_DWORDS);
}

/**
 * pci_saved_config_finalize - allocate room for a device's saved registers
 * @dev: the PCI device
 *
 * Called once every capability that reserves registers has been initialized.
 * No register may be reserved after this.
 */
void pci_saved_config_finalize(struct pci_dev *dev)
{
	struct pci_saved_config *cfg = &dev->saved_config;

	cfg->finalized = true;

	if (!cfg->dword_map)
		return;

	cfg->nr_dwords = bitmap_weight(cfg->dword_map,
				       pci_saved_config_nbits(dev)) -
			 PCI_STD_HEADER_DWORDS;

	/*
	 * Allocate even if nothing was reserved: the allocation then returns
	 * ZERO_SIZE_PTR, which is enough to mark the store available.
	 */
	cfg->dword_val = kzalloc_objs(*cfg->dword_val, cfg->nr_dwords,
				      GFP_KERNEL);
	if (!cfg->dword_val)
		pci_err(dev, "unable to allocate %u saved config registers\n",
			cfg->nr_dwords);
}

/**
 * pci_saved_config_release - free a device's saved registers
 * @dev: the PCI device
 */
void pci_saved_config_release(struct pci_dev *dev)
{
	struct pci_saved_config *cfg = &dev->saved_config;

	kfree(cfg->dword_val);
	cfg->dword_val = NULL;
	bitmap_free(cfg->dword_map);
	cfg->dword_map = NULL;
}
