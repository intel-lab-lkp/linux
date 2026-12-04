// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Service driver for PCIe Flit Logging Extended Capability
 *
 * Copyright (c) 2026, Advanced Micro Devices, Inc.
 * All Rights Reserved.
 *
 * Authors:	Avadhut Naik <Avadhut.Naik@amd.com>
 *		Yazen Ghannam <Yazen.Ghannam@amd.com>
 */

#define pr_fmt(fmt) "Flit: " fmt
#define dev_fmt pr_fmt

#include <linux/aer.h>
#include <linux/bitfield.h>
#include <linux/dev_printk.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/slab.h>
#include <linux/spinlock.h>

#include "portdrv.h"
#include "../pci.h"

/* Highest trigger that fires: an event needs the count to exceed it */
#define FLIT_DEFAULT_TRIGGER	0xfe

/* More Entries can be set again mid-drain, so bound the loop */
#define FLIT_MAX_LOG_ENTRIES	0xff

/* An entry with none of these set and Flit Error Log 2 zero is Reserved */
#define FLIT_ERR_LOG1_ERROR	(PCI_FLIT_ERR_LOG1_UNRECOG | \
				 PCI_FLIT_ERR_LOG1_FEC_UNCOR | \
				 PCI_FLIT_ERR_LOG1_SYND_PARITY0 | \
				 PCI_FLIT_ERR_LOG1_SYND_CHECK0)

enum flit_save_slot {
	FLIT_SAVE_CNTR_CTRL,
	FLIT_SAVE_EXT_CNTR_CTRL1,
	FLIT_SAVE_EXT_CNTR_CTRL2,
	FLIT_SAVE_SLOTS
};

struct flit_cntr {
	u16 ctrl;			/* Control register offset */
	u16 sta;			/* Status register offset */
	bool dword;			/* Control and Status are dwords */
	enum flit_save_slot slot;	/* save buffer slot of Control */
	u32 en;				/* Counter Enable */
	u32 intr_en;			/* Interrupt Enable */
	u32 trigger;			/* Trigger Event on Error Count */
	u32 intr_gen;			/* Status: Interrupt Generated */
	u32 err_cor_gen;		/* Status: ERR_COR Generated */
};

static const struct flit_cntr flit_base_cntr = {
	.ctrl		= PCI_FLIT_ERR_CNTR_CTRL,
	.sta		= PCI_FLIT_ERR_CNTR_STA,
	.slot		= FLIT_SAVE_CNTR_CTRL,
	.en		= PCI_FLIT_ERR_CNTR_CTRL_EN,
	.intr_en	= PCI_FLIT_ERR_CNTR_CTRL_INTR_EN,
	.trigger	= PCI_FLIT_ERR_CNTR_CTRL_TRIGGER,
	.intr_gen	= PCI_FLIT_ERR_CNTR_STA_INTR_GEN,
	.err_cor_gen	= PCI_FLIT_ERR_CNTR_STA_ERR_COR,
};

static const struct flit_cntr flit_ext_cntr = {
	.ctrl		= PCI_FLIT_EXT_CNTR_CTRL1,
	.sta		= PCI_FLIT_EXT_CNTR_STA,
	.dword		= true,
	.slot		= FLIT_SAVE_EXT_CNTR_CTRL1,
	.en		= PCI_FLIT_EXT_CNTR_CTRL1_EN,
	.intr_en	= PCI_FLIT_EXT_CNTR_CTRL1_INTR_EN,
	.trigger	= PCI_FLIT_EXT_CNTR_CTRL1_TRIGGER,
	.intr_gen	= PCI_FLIT_EXT_CNTR_STA_INTR_GEN,
	.err_cor_gen	= PCI_FLIT_EXT_CNTR_STA_ERR_COR,
};

struct flit_info {
	spinlock_t lock;	/* serializes Counter Control read-modify-write */
	struct mutex service_lock;	/* serializes flit_service() */
	const struct flit_cntr *cntr;	/* the counter the driver runs */
	u32 cntr_cap;		/* Flit Error Counter Capability, 0 in 1h */
	u32 enable;		/* what flit_cntr_enable() turns on */
	u32 event;		/* Status bit that flags an event to service */
	u16 trigger;		/* Trigger Event on Error Count to program */
	bool err_cor;		/* events are signaled with ERR_COR */
	bool cntr_enabled;	/* Counter Enable as the driver intends it */
};

static bool flit_ext(struct flit_info *info)
{
	return info->cntr == &flit_ext_cntr;
}

/* The port types pcie_portdrv_probe() claims */
static bool flit_is_port(struct pci_dev *pdev)
{
	if (!pci_is_pcie(pdev))
		return false;

	switch (pci_pcie_type(pdev)) {
	case PCI_EXP_TYPE_ROOT_PORT:
	case PCI_EXP_TYPE_UPSTREAM:
	case PCI_EXP_TYPE_DOWNSTREAM:
	case PCI_EXP_TYPE_RC_EC:
		return true;
	default:
		return false;
	}
}

/* No port service binds to an Endpoint, so it can only use ERR_COR */
static bool flit_is_endpoint(struct pci_dev *pdev)
{
	if (!pci_is_pcie(pdev))
		return false;

	switch (pci_pcie_type(pdev)) {
	case PCI_EXP_TYPE_ENDPOINT:
	case PCI_EXP_TYPE_LEG_END:
		return true;
	default:
		return false;
	}
}

/* Flit Logging control is only meaningful alongside AER control */
static bool flit_is_native(struct pci_dev *pdev)
{
	struct pci_host_bridge *host = pci_find_host_bridge(pdev->bus);

	return host->native_flit && host->native_aer;
}

static u32 flit_read_cntr_cap(struct pci_dev *pdev)
{
	u32 hdr, cap;

	pci_read_config_dword(pdev, pdev->flit_cap, &hdr);
	if (PCI_EXT_CAP_VER(hdr) < 2)
		return 0;

	pci_read_config_dword(pdev, pdev->flit_cap + PCI_FLIT_ERR_CNTR_CAP, &cap);

	return cap;
}

static void flit_select_cntr(struct pci_dev *pdev)
{
	struct flit_info *info = pdev->flit_info;

	info->cntr = &flit_base_cntr;
	if (!(info->cntr_cap & PCI_FLIT_ERR_CNTR_CAP_EXT))
		return;

	/* Running both counters, or both interrupts, is undefined */
	pci_clear_and_set_config_word(pdev,
				      pdev->flit_cap + PCI_FLIT_ERR_CNTR_CTRL,
				      PCI_FLIT_ERR_CNTR_CTRL_EN |
				      PCI_FLIT_ERR_CNTR_CTRL_INTR_EN, 0);

	info->cntr = &flit_ext_cntr;
}

/*
 * The Root Port or RCEC needs AER to log the ERR_COR, and system firmware must
 * not claim it through SIG_SFW Enable or RC ECS Handling. The device itself
 * needs no AER Capability.
 */
static bool flit_err_cor_usable(struct pci_dev *pdev)
{
	struct flit_info *info = pdev->flit_info;
	struct pci_dev *root;
	u32 root_cmd, sfw;
	u16 ctrl;

	if (!(info->cntr_cap & PCI_FLIT_ERR_CNTR_CAP_ERR_COR))
		return false;

	if (!pci_aer_available())
		return false;

	pci_read_config_word(pdev, pdev->flit_cap + PCI_FLIT_ERR_CNTR_CTRL,
			     &ctrl);
	if (ctrl & PCI_FLIT_ERR_CNTR_CTRL_SIG_SFW_EN)
		return false;

	if (pci_pcie_type(pdev) == PCI_EXP_TYPE_RC_EC)
		root = pdev;
	else
		root = pcie_find_root_port(pdev);

	if (!root || !root->aer_cap)
		return false;

	if (pdev->devcap & PCI_EXP_DEVCAP_ECS)
		sfw = PCI_ERR_ROOT_CMD_ECS_SIG_OS_SFW;
	else
		sfw = PCI_ERR_ROOT_CMD_ECS_LEGACY_SFW;

	pci_read_config_dword(root, root->aer_cap + PCI_ERR_ROOT_COMMAND,
			      &root_cmd);

	return !(root_cmd & sfw);
}

static u32 flit_cntr_read(struct pci_dev *pdev, u16 reg)
{
	int pos = pdev->flit_cap + reg;
	u16 val16;
	u32 val;

	if (pdev->flit_info->cntr->dword) {
		pci_read_config_dword(pdev, pos, &val);
		return val;
	}

	pci_read_config_word(pdev, pos, &val16);

	/* Keep an error response recognizable to PCI_POSSIBLE_ERROR() */
	return PCI_POSSIBLE_ERROR(val16) ? ~0U : val16;
}

static void flit_cntr_write(struct pci_dev *pdev, u16 reg, u32 val)
{
	int pos = pdev->flit_cap + reg;

	if (pdev->flit_info->cntr->dword)
		pci_write_config_dword(pdev, pos, val);
	else
		pci_write_config_word(pdev, pos, val);
}

static void flit_cntr_enable(struct pci_dev *pdev);

void pci_flit_init(struct pci_dev *pdev)
{
	struct flit_info *info;
	unsigned int slots;
	u16 trigger;
	u32 ctrl;

	if (!(flit_is_port(pdev) || flit_is_endpoint(pdev)) ||
	    !flit_is_native(pdev))
		return;

	pdev->flit_cap = pci_find_ext_capability(pdev, PCI_EXT_CAP_ID_FLIT);
	if (!pdev->flit_cap)
		return;

	info = kzalloc_obj(*info);
	if (!info) {
		pdev->flit_cap = 0;
		return;
	}

	pdev->flit_info = info;

	info->cntr_cap = flit_read_cntr_cap(pdev);
	info->err_cor = flit_err_cor_usable(pdev);

	/* Leave an Endpoint without ERR_COR as found */
	if (!info->err_cor && flit_is_endpoint(pdev)) {
		pci_flit_exit(pdev);
		return;
	}

	spin_lock_init(&info->lock);
	mutex_init(&info->service_lock);

	flit_select_cntr(pdev);

	if (info->err_cor) {
		info->enable = info->cntr->en;
		info->event = info->cntr->err_cor_gen;
	} else {
		info->enable = info->cntr->en | info->cntr->intr_en;
		info->event = info->cntr->intr_gen;
	}

	ctrl = flit_cntr_read(pdev, info->cntr->ctrl);
	trigger = field_get(info->cntr->trigger, ctrl);
	info->trigger = trigger ? trigger : FLIT_DEFAULT_TRIGGER;

	slots = flit_ext(info) ? FLIT_SAVE_SLOTS : FLIT_SAVE_CNTR_CTRL + 1;
	pci_add_ext_cap_save_buffer(pdev, PCI_EXT_CAP_ID_FLIT,
				    slots * sizeof(u32));

	pci_dbg(pdev, "Flit Logging Extended Capability present, using the %s\n",
		flit_ext(info) ? "Extended Flit Error Counter" :
				 "Flit Error Counter");

	/* ERR_COR needs no port service, so start here, after pci_aer_init() */
	if (info->err_cor) {
		pci_dbg(pdev, "Flit Error Counter events signaled with ERR_COR\n");
		flit_cntr_enable(pdev);
	}
}

void pci_flit_exit(struct pci_dev *pdev)
{
	kfree(pdev->flit_info);
	pdev->flit_info = NULL;
	pdev->flit_cap = 0;
}

static u32 *flit_save_slots(struct pci_dev *pdev)
{
	struct pci_cap_saved_state *save_state;

	save_state = pci_find_saved_ext_cap(pdev, PCI_EXT_CAP_ID_FLIT);

	return save_state ? save_state->cap.data : NULL;
}

void pci_save_flit_state(struct pci_dev *pdev)
{
	struct flit_info *info = pdev->flit_info;
	const struct flit_cntr *cntr;
	u16 flit = pdev->flit_cap;
	unsigned long flags;
	u32 *slots, ctrl1;
	u16 ctrl;

	if (!flit)
		return;

	slots = flit_save_slots(pdev);
	if (!slots)
		return;

	cntr = info->cntr;

	spin_lock_irqsave(&info->lock, flags);
	pci_read_config_word(pdev, flit + PCI_FLIT_ERR_CNTR_CTRL, &ctrl);
	slots[FLIT_SAVE_CNTR_CTRL] = ctrl;

	if (flit_ext(info)) {
		pci_read_config_dword(pdev, flit + PCI_FLIT_EXT_CNTR_CTRL1,
				      &ctrl1);
		pci_read_config_dword(pdev, flit + PCI_FLIT_EXT_CNTR_CTRL2,
				      &slots[FLIT_SAVE_EXT_CNTR_CTRL2]);

		/* Reads as zero, but restoring a one would clear the counter */
		ctrl1 &= ~PCI_FLIT_EXT_CNTR_CTRL1_CLEAR;
		slots[FLIT_SAVE_EXT_CNTR_CTRL1] = ctrl1;
	}

	/* Counter Enable is clear in the register while an event is serviced */
	if (info->cntr_enabled)
		slots[cntr->slot] |= cntr->en;
	else
		slots[cntr->slot] &= ~cntr->en;
	spin_unlock_irqrestore(&info->lock, flags);
}

void pci_restore_flit_state(struct pci_dev *pdev)
{
	struct flit_info *info = pdev->flit_info;
	u16 flit = pdev->flit_cap;
	unsigned long flags;
	u32 *slots;

	if (!flit)
		return;

	slots = flit_save_slots(pdev);
	if (!slots)
		return;

	/*
	 * Event servicing can run during a runtime resume or slot reset. Write
	 * Flit Error Counter Control first so the two counters never overlap,
	 * and the decrement rates before the counter they apply to.
	 */
	spin_lock_irqsave(&info->lock, flags);
	pci_write_config_word(pdev, flit + PCI_FLIT_ERR_CNTR_CTRL,
			      slots[FLIT_SAVE_CNTR_CTRL]);

	if (flit_ext(info)) {
		pci_write_config_dword(pdev, flit + PCI_FLIT_EXT_CNTR_CTRL2,
				       slots[FLIT_SAVE_EXT_CNTR_CTRL2]);
		pci_write_config_dword(pdev, flit + PCI_FLIT_EXT_CNTR_CTRL1,
				       slots[FLIT_SAVE_EXT_CNTR_CTRL1]);
	}
	spin_unlock_irqrestore(&info->lock, flags);
}

/* A lost update can leave the trigger at zero, which never fires */
static void __flit_cntr_ctrl_update(struct pci_dev *pdev, u32 clear, u32 set)
{
	const struct flit_cntr *cntr = pdev->flit_info->cntr;
	int pos = pdev->flit_cap + cntr->ctrl;

	lockdep_assert_held(&pdev->flit_info->lock);

	if (cntr->dword)
		pci_clear_and_set_config_dword(pdev, pos, clear, set);
	else
		pci_clear_and_set_config_word(pdev, pos, clear, set);
}

/* pcie_do_recovery() restores the save buffer without saving it first */
static void __flit_save_state_update(struct pci_dev *pdev,
				     enum flit_save_slot slot,
				     u32 clear, u32 set)
{
	u32 *slots;

	lockdep_assert_held(&pdev->flit_info->lock);

	slots = flit_save_slots(pdev);
	if (!slots)
		return;

	slots[slot] &= ~clear;
	slots[slot] |= set;
}

/* The extended counter has no ERR_COR enable, so this one covers both */
static void __flit_err_cor_enable(struct pci_dev *pdev)
{
	u16 ctrl = PCI_FLIT_ERR_CNTR_CTRL_ERR_COR_EN;

	lockdep_assert_held(&pdev->flit_info->lock);

	pci_clear_and_set_config_word(pdev,
				      pdev->flit_cap + PCI_FLIT_ERR_CNTR_CTRL,
				      0, ctrl);
	__flit_save_state_update(pdev, FLIT_SAVE_CNTR_CTRL, 0, ctrl);
}

static void flit_cntr_enable(struct pci_dev *pdev)
{
	struct flit_info *info = pdev->flit_info;
	const struct flit_cntr *cntr = info->cntr;
	u32 ctrl = cntr->en | cntr->intr_en;
	unsigned long flags;

	spin_lock_irqsave(&info->lock, flags);
	info->cntr_enabled = true;

	/* A 0->1 transition of Counter Enable clears stale event status */
	__flit_cntr_ctrl_update(pdev, cntr->en, 0);

	if (info->err_cor)
		__flit_err_cor_enable(pdev);

	__flit_cntr_ctrl_update(pdev, cntr->trigger | ctrl,
				field_prep(cntr->trigger, info->trigger) |
				info->enable);
	__flit_save_state_update(pdev, cntr->slot, ctrl, info->enable);
	spin_unlock_irqrestore(&info->lock, flags);
}

static void flit_cntr_disable(struct pci_dev *pdev)
{
	struct flit_info *info = pdev->flit_info;
	unsigned long flags;

	spin_lock_irqsave(&info->lock, flags);
	info->cntr_enabled = false;
	__flit_cntr_ctrl_update(pdev, info->enable, 0);
	__flit_save_state_update(pdev, info->cntr->slot, info->enable, 0);
	spin_unlock_irqrestore(&info->lock, flags);
}

/* Stop counting until the log is drained */
static void flit_cntr_pause(struct pci_dev *pdev)
{
	struct flit_info *info = pdev->flit_info;
	unsigned long flags;

	spin_lock_irqsave(&info->lock, flags);
	__flit_cntr_ctrl_update(pdev, info->cntr->en, 0);
	spin_unlock_irqrestore(&info->lock, flags);
}

/* Re-arm event generation, unless flit_cntr_disable() ran meanwhile */
static void flit_cntr_resume(struct pci_dev *pdev)
{
	struct flit_info *info = pdev->flit_info;
	unsigned long flags;

	spin_lock_irqsave(&info->lock, flags);
	if (info->cntr_enabled)
		__flit_cntr_ctrl_update(pdev, 0, info->cntr->en);
	spin_unlock_irqrestore(&info->lock, flags);
}

static void flit_report(struct pci_dev *pdev, u32 err_log1, u32 err_log2)
{
	if (!(err_log1 & FLIT_ERR_LOG1_ERROR) && !err_log2)
		return;

	pci_warn(pdev, "ErrLog1: 0x%08x ErrLog2: 0x%08x\n", err_log1, err_log2);
}

static void flit_drain_log(struct pci_dev *pdev)
{
	u16 flit = pdev->flit_cap;
	u32 err_log1, err_log2;
	unsigned int i;

	for (i = 0; i < FLIT_MAX_LOG_ENTRIES; i++) {
		pci_read_config_dword(pdev, flit + PCI_FLIT_ERR_LOG1, &err_log1);

		if (PCI_POSSIBLE_ERROR(err_log1) || !(err_log1 & PCI_FLIT_ERR_LOG1_VALID))
			break;

		pci_read_config_dword(pdev, flit + PCI_FLIT_ERR_LOG2, &err_log2);

		flit_report(pdev, err_log1, err_log2);

		/* Clearing Valid loads the next entry */
		pci_write_config_dword(pdev, flit + PCI_FLIT_ERR_LOG1, err_log1);

		if (!(err_log1 & PCI_FLIT_ERR_LOG1_MORE))
			break;
	}
}

static irqreturn_t flit_ist(int irq, void *context)
{
	struct pcie_device *dev = (struct pcie_device *)context;
	struct pci_dev *pdev = dev->port;

	flit_drain_log(pdev);
	flit_cntr_resume(pdev);

	return IRQ_HANDLED;
}

static irqreturn_t flit_isr(int irq, void *context)
{
	struct pcie_device *dev = (struct pcie_device *)context;
	struct pci_dev *pdev = dev->port;
	const struct flit_cntr *cntr;
	u32 sta;

	cntr = pdev->flit_info->cntr;

	sta = flit_cntr_read(pdev, cntr->sta);
	if (PCI_POSSIBLE_ERROR(sta) || !(sta & cntr->intr_gen))
		return IRQ_NONE;

	/* On INTx the line stays asserted until the status is cleared */
	flit_cntr_pause(pdev);
	flit_cntr_write(pdev, cntr->sta, cntr->intr_gen);
	return IRQ_WAKE_THREAD;
}

/*
 * flit_isr() and flit_ist() in one, for ERR_COR. The AER thread and the
 * rearm walk can both get here, and must not drain one log at once.
 */
static void flit_service(struct pci_dev *pdev)
{
	struct flit_info *info = pdev->flit_info;

	mutex_lock(&info->service_lock);
	flit_cntr_pause(pdev);
	flit_cntr_write(pdev, info->cntr->sta, info->event);
	flit_drain_log(pdev);
	flit_cntr_resume(pdev);
	mutex_unlock(&info->service_lock);
}

bool pci_flit_uses_irq(struct pci_dev *pdev)
{
	return pdev->flit_info && !pdev->flit_info->err_cor;
}

/**
 * pci_flit_err_cor_pending - check for a counter event signaled with ERR_COR
 * @pdev: PCI device that may have sent an ERR_COR
 *
 * Return: true if @pdev has an event awaiting pci_flit_handle_err_cor().
 */
bool pci_flit_err_cor_pending(struct pci_dev *pdev)
{
	struct flit_info *info = pdev->flit_info;
	u32 sta;

	if (!info || !info->err_cor)
		return false;

	sta = flit_cntr_read(pdev, info->cntr->sta);

	return !PCI_POSSIBLE_ERROR(sta) && (sta & info->event);
}

/**
 * pci_flit_handle_err_cor - service a counter event signaled with ERR_COR
 * @pdev: PCI device AER identified as the source of an ERR_COR
 *
 * Called from the AER interrupt thread for every correctable error source.
 */
void pci_flit_handle_err_cor(struct pci_dev *pdev)
{
	if (pci_flit_err_cor_pending(pdev))
		flit_service(pdev);
}

/**
 * pci_flit_rearm - service a counter whose ERR_COR may have been discarded
 * @pdev: PCI device reporting to a Root Port or RCEC AER is enabling
 *
 * An ERR_COR that AER cleared while enabling the Root Port or RCEC would
 * leave the counter silent for good.
 */
void pci_flit_rearm(struct pci_dev *pdev)
{
	struct flit_info *info = pdev->flit_info;

	if (info && info->err_cor)
		flit_service(pdev);
}

static int flit_probe(struct pcie_device *dev)
{
	struct pci_dev *pdev = dev->port;
	int status;

	status = request_threaded_irq(dev->irq, flit_isr, flit_ist,
				      IRQF_SHARED, "pcie-flit", dev);
	if (status) {
		pci_warn(pdev, "request Flit IRQ %d failed: %d\n", dev->irq, status);
		return status;
	}

	flit_cntr_enable(pdev);

	return 0;
}

/* No suspend callbacks: pci_save_state() would save the counter disabled */
static int flit_cntr_restore(struct pcie_device *dev)
{
	flit_cntr_enable(dev->port);
	return 0;
}

/* Disable first, or an event can assert a shared INTx line with no handler */
static void flit_cntr_remove(struct pcie_device *dev)
{
	flit_cntr_disable(dev->port);
	free_irq(dev->irq, dev);
}

static struct pcie_port_service_driver flitdriver = {
	.name		= "flit",
	.port_type	= PCIE_ANY_PORT,
	.service	= PCIE_PORT_SERVICE_FLIT,
	.probe		= flit_probe,
	.resume		= flit_cntr_restore,
	.runtime_resume	= flit_cntr_restore,
	.slot_reset	= flit_cntr_restore,
	.remove		= flit_cntr_remove,
};

int __init pcie_flit_init(void)
{
	return pcie_port_service_register(&flitdriver);
}
