// SPDX-License-Identifier: GPL-2.0
/*
 * PCI Express Downstream Port Containment services driver
 * Author: Keith Busch <keith.busch@intel.com>
 *
 * Copyright (C) 2016 Intel Corp.
 */

#define dev_fmt(fmt) "DPC: " fmt

#include <linux/aer.h>
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/init.h>
#include <linux/pci.h>

#include "portdrv.h"
#include "../pci.h"

#define PCI_EXP_DPC_CTL_EN_MASK	(PCI_EXP_DPC_CTL_EN_FATAL | \
				 PCI_EXP_DPC_CTL_EN_NONFATAL)

static const char * const rp_pio_error_string[] = {
	"Configuration Request received UR Completion",	 /* Bit Position 0  */
	"Configuration Request received CA Completion",	 /* Bit Position 1  */
	"Configuration Request Completion Timeout",	 /* Bit Position 2  */
	NULL,
	NULL,
	NULL,
	NULL,
	NULL,
	"I/O Request received UR Completion",		 /* Bit Position 8  */
	"I/O Request received CA Completion",		 /* Bit Position 9  */
	"I/O Request Completion Timeout",		 /* Bit Position 10 */
	NULL,
	NULL,
	NULL,
	NULL,
	NULL,
	"Memory Request received UR Completion",	 /* Bit Position 16 */
	"Memory Request received CA Completion",	 /* Bit Position 17 */
	"Memory Request Completion Timeout",		 /* Bit Position 18 */
};

void pci_save_dpc_state(struct pci_dev *dev)
{
	struct pci_cap_saved_state *save_state;
	u16 *cap;

	if (!pci_is_pcie(dev))
		return;

	save_state = pci_find_saved_ext_cap(dev, PCI_EXT_CAP_ID_DPC);
	if (!save_state)
		return;

	cap = (u16 *)&save_state->cap.data[0];
	pci_read_config_word(dev, dev->dpc_cap + PCI_EXP_DPC_CTL, cap);
}

void pci_restore_dpc_state(struct pci_dev *dev)
{
	struct pci_cap_saved_state *save_state;
	u16 *cap;

	if (!pci_is_pcie(dev))
		return;

	save_state = pci_find_saved_ext_cap(dev, PCI_EXT_CAP_ID_DPC);
	if (!save_state)
		return;

	cap = (u16 *)&save_state->cap.data[0];
	pci_write_config_word(dev, dev->dpc_cap + PCI_EXP_DPC_CTL, *cap);
}

static DECLARE_WAIT_QUEUE_HEAD(dpc_completed_waitqueue);

#ifdef CONFIG_HOTPLUG_PCI_PCIE
static bool dpc_completed(struct pci_dev *pdev)
{
	u16 status;

	pci_read_config_word(pdev, pdev->dpc_cap + PCI_EXP_DPC_STATUS, &status);
	if ((!PCI_POSSIBLE_ERROR(status)) && (status & PCI_EXP_DPC_STATUS_TRIGGER))
		return false;

	if (test_bit(PCI_DPC_RECOVERING, &pdev->priv_flags))
		return false;

	return true;
}

/**
 * pci_dpc_recovered - whether DPC triggered and has recovered successfully
 * @pdev: PCI device
 *
 * Return true if DPC was triggered for @pdev and has recovered successfully.
 * Wait for recovery if it hasn't completed yet.  Called from the PCIe hotplug
 * driver to recognize and ignore Link Down/Up events caused by DPC.
 */
bool pci_dpc_recovered(struct pci_dev *pdev)
{
	if (!pdev->dpc_cap)
		return false;

	/*
	 * Need a timeout in case DPC never completes due to failure of
	 * dpc_wait_rp_inactive().  The spec doesn't mandate a time limit,
	 * but reports indicate that DPC completes within 4 seconds.
	 */
	wait_event_timeout(dpc_completed_waitqueue, dpc_completed(pdev),
			   msecs_to_jiffies(4000));

	return test_and_clear_bit(PCI_DPC_RECOVERED, &pdev->priv_flags);
}
#endif /* CONFIG_HOTPLUG_PCI_PCIE */

static int dpc_wait_rp_inactive(struct pci_dev *pdev)
{
	unsigned long timeout = jiffies + HZ;
	u16 cap = pdev->dpc_cap, status;

	pci_read_config_word(pdev, cap + PCI_EXP_DPC_STATUS, &status);
	while (!PCI_POSSIBLE_ERROR(status) &&
	       (status & PCI_EXP_DPC_RP_BUSY) &&
	       !time_after(jiffies, timeout)) {
		msleep(10);
		pci_read_config_word(pdev, cap + PCI_EXP_DPC_STATUS, &status);
	}
	if (PCI_POSSIBLE_ERROR(status))
		return -ENODEV;
	if (status & PCI_EXP_DPC_RP_BUSY) {
		pci_warn(pdev, "root port still busy\n");
		return -EBUSY;
	}
	return 0;
}

pci_ers_result_t dpc_reset_link(struct pci_dev *pdev)
{
	pci_ers_result_t ret;
	u16 cap;

	set_bit(PCI_DPC_RECOVERING, &pdev->priv_flags);

	/*
	 * DPC disables the Link automatically in hardware, so it has
	 * already been reset by the time we get here.
	 */
	cap = pdev->dpc_cap;

	/*
	 * Wait until the Link is inactive, then clear DPC Trigger Status
	 * to allow the Port to leave DPC.
	 */
	if (!pcie_wait_for_link(pdev, false))
		pci_info(pdev, "Data Link Layer Link Active not cleared in 1000 msec\n");

	if (pdev->dpc_rp_extensions && dpc_wait_rp_inactive(pdev)) {
		clear_bit(PCI_DPC_RECOVERED, &pdev->priv_flags);
		ret = PCI_ERS_RESULT_DISCONNECT;
		goto out;
	}

	pci_write_config_word(pdev, cap + PCI_EXP_DPC_STATUS,
			      PCI_EXP_DPC_STATUS_TRIGGER);

	if (pci_bridge_wait_for_secondary_bus(pdev, "DPC")) {
		clear_bit(PCI_DPC_RECOVERED, &pdev->priv_flags);
		ret = PCI_ERS_RESULT_DISCONNECT;
	} else {
		set_bit(PCI_DPC_RECOVERED, &pdev->priv_flags);
		ret = PCI_ERS_RESULT_RECOVERED;
	}
out:
	clear_bit(PCI_DPC_RECOVERING, &pdev->priv_flags);
	wake_up_all(&dpc_completed_waitqueue);
	return ret;
}

static void dpc_process_rp_pio_error(struct pci_dev *pdev)
{
	u16 cap = pdev->dpc_cap, dpc_status, first_error;
	u32 status, mask, sev, syserr, exc, log;
	struct pcie_tlp_log tlp_log;
	int i;

	pci_read_config_dword(pdev, cap + PCI_EXP_DPC_RP_PIO_STATUS, &status);
	pci_read_config_dword(pdev, cap + PCI_EXP_DPC_RP_PIO_MASK, &mask);
	pci_err(pdev, "rp_pio_status: %#010x, rp_pio_mask: %#010x\n",
		status, mask);

	pci_read_config_dword(pdev, cap + PCI_EXP_DPC_RP_PIO_SEVERITY, &sev);
	pci_read_config_dword(pdev, cap + PCI_EXP_DPC_RP_PIO_SYSERROR, &syserr);
	pci_read_config_dword(pdev, cap + PCI_EXP_DPC_RP_PIO_EXCEPTION, &exc);
	pci_err(pdev, "RP PIO severity=%#010x, syserror=%#010x, exception=%#010x\n",
		sev, syserr, exc);

	/* Get First Error Pointer */
	pci_read_config_word(pdev, cap + PCI_EXP_DPC_STATUS, &dpc_status);
	first_error = FIELD_GET(PCI_EXP_DPC_RP_PIO_FEP, dpc_status);

	for (i = 0; i < ARRAY_SIZE(rp_pio_error_string); i++) {
		if ((status & ~mask) & (1 << i))
			pci_err(pdev, "[%2d] %s%s\n", i, rp_pio_error_string[i],
				first_error == i ? " (First)" : "");
	}

	if (pdev->dpc_rp_log_size < PCIE_STD_NUM_TLP_HEADERLOG)
		goto clear_status;
	pcie_read_tlp_log(pdev, cap + PCI_EXP_DPC_RP_PIO_HEADER_LOG,
			  cap + PCI_EXP_DPC_RP_PIO_TLPPREFIX_LOG,
			  dpc_tlp_log_len(pdev),
			  pdev->subordinate && pdev->subordinate->flit_mode,
			  &tlp_log);
	pcie_print_tlp_log(pdev, &tlp_log, KERN_ERR, dev_fmt(""));

	if (pdev->dpc_rp_log_size < PCIE_STD_NUM_TLP_HEADERLOG + 1)
		goto clear_status;
	pci_read_config_dword(pdev, cap + PCI_EXP_DPC_RP_PIO_IMPSPEC_LOG, &log);
	pci_err(pdev, "RP PIO ImpSpec Log %#010x\n", log);

 clear_status:
	pci_write_config_dword(pdev, cap + PCI_EXP_DPC_RP_PIO_STATUS, status);
}

static int dpc_get_aer_uncorrect_severity(struct pci_dev *dev,
					  struct aer_err_info *info)
{
	int pos = dev->aer_cap;
	u32 status, mask, sev;
	u16 devsta;

	/*
	 * Infer severity from AER Extended Capability if present, else from
	 * Device Status register.  The latter cannot be used on AER-capable
	 * ports because it also logs masked errors (PCIe r7.1 sec 7.5.3.5).
	 */
	if (pos) {
		pci_read_config_dword(dev, pos + PCI_ERR_UNCOR_STATUS, &status);
		pci_read_config_dword(dev, pos + PCI_ERR_UNCOR_MASK, &mask);
		status &= ~mask;
		if (!status)
			return 0;

		pci_read_config_dword(dev, pos + PCI_ERR_UNCOR_SEVER, &sev);
		status &= sev;
		if (status)
			info->severity = AER_FATAL;
		else
			info->severity = AER_NONFATAL;
	} else {
		pcie_capability_read_word(dev, PCI_EXP_DEVSTA, &devsta);
		if (devsta & PCI_EXP_DEVSTA_FED)
			info->severity = AER_FATAL;
		else if (devsta & PCI_EXP_DEVSTA_NFED)
			info->severity = AER_NONFATAL;
		else
			return 0;
	}

	info->level = KERN_ERR;

	info->dev[0] = dev;
	info->error_dev_num = 1;
	info->ratelimit_print[0] = 1;

	return 1;
}

void dpc_process_error(struct pci_dev *pdev)
{
	u16 cap = pdev->dpc_cap, status, source, reason, ext_reason;
	struct aer_err_info info = {};

	pci_read_config_word(pdev, cap + PCI_EXP_DPC_STATUS, &status);

	reason = status & PCI_EXP_DPC_STATUS_TRIGGER_RSN;

	switch (reason) {
	case PCI_EXP_DPC_STATUS_TRIGGER_RSN_UNCOR:
		pci_warn(pdev, "containment event, status:%#06x: unmasked uncorrectable error detected\n",
			 status);
		if (dpc_get_aer_uncorrect_severity(pdev, &info) &&
		    aer_get_device_error_info(&info, 0)) {
			aer_print_error(&info, 0);
			pci_aer_clear_nonfatal_status(pdev);
			pci_aer_clear_fatal_status(pdev);
		}
		break;
	case PCI_EXP_DPC_STATUS_TRIGGER_RSN_NFE:
	case PCI_EXP_DPC_STATUS_TRIGGER_RSN_FE:
		pci_read_config_word(pdev, cap + PCI_EXP_DPC_SOURCE_ID,
				     &source);
		pci_warn(pdev, "containment event, status:%#06x, %s received from %04x:%02x:%02x.%d\n",
			 status,
			 (reason == PCI_EXP_DPC_STATUS_TRIGGER_RSN_FE) ?
				"ERR_FATAL" : "ERR_NONFATAL",
			 pci_domain_nr(pdev->bus), PCI_BUS_NUM(source),
			 PCI_SLOT(source), PCI_FUNC(source));
		break;
	case PCI_EXP_DPC_STATUS_TRIGGER_RSN_IN_EXT:
		ext_reason = status & PCI_EXP_DPC_STATUS_TRIGGER_RSN_EXT;
		pci_warn(pdev, "containment event, status:%#06x: %s detected\n",
			 status,
			 (ext_reason == PCI_EXP_DPC_STATUS_TRIGGER_RSN_RP_PIO) ?
			 "RP PIO error" :
			 (ext_reason == PCI_EXP_DPC_STATUS_TRIGGER_RSN_SW_TRIGGER) ?
			 "software trigger" :
			 "reserved error");
		/* show RP PIO error detail information */
		if (ext_reason == PCI_EXP_DPC_STATUS_TRIGGER_RSN_RP_PIO &&
		    pdev->dpc_rp_extensions)
			dpc_process_rp_pio_error(pdev);
		break;
	}
}

static void pci_clear_surpdn_errors(struct pci_dev *pdev)
{
	if (pdev->dpc_rp_extensions)
		pci_write_config_dword(pdev, pdev->dpc_cap +
				       PCI_EXP_DPC_RP_PIO_STATUS, ~0);

	/*
	 * In practice, Surprise Down errors have been observed to also set
	 * error bits in the Status Register as well as the Fatal Error
	 * Detected bit in the Device Status Register.
	 */
	pci_write_config_word(pdev, PCI_STATUS, 0xffff);

	pcie_capability_write_word(pdev, PCI_EXP_DEVSTA, PCI_EXP_DEVSTA_FED);
}

static void dpc_handle_surprise_removal(struct pci_dev *pdev)
{
	if (!pcie_wait_for_link(pdev, false)) {
		pci_info(pdev, "Data Link Layer Link Active not cleared in 1000 msec\n");
		goto out;
	}

	if (pdev->dpc_rp_extensions && dpc_wait_rp_inactive(pdev))
		goto out;

	pci_aer_raw_clear_status(pdev);
	pci_clear_surpdn_errors(pdev);

	pci_write_config_word(pdev, pdev->dpc_cap + PCI_EXP_DPC_STATUS,
			      PCI_EXP_DPC_STATUS_TRIGGER);

out:
	clear_bit(PCI_DPC_RECOVERED, &pdev->priv_flags);
	wake_up_all(&dpc_completed_waitqueue);
}

static bool dpc_is_surprise_removal(struct pci_dev *pdev)
{
	u16 status;

	if (!pdev->is_hotplug_bridge)
		return false;

	if (!pdev->aer_cap)
		return false;

	if (pci_read_config_word(pdev, pdev->aer_cap + PCI_ERR_UNCOR_STATUS,
				 &status))
		return false;

	return status & PCI_ERR_UNC_SURPDN;
}

static irqreturn_t dpc_handler(int irq, void *context)
{
	struct pci_dev *pdev = context;

	/*
	 * According to PCIe r6.0 sec 6.7.6, errors are an expected side effect
	 * of async removal and should be ignored by software.
	 */
	if (dpc_is_surprise_removal(pdev)) {
		dpc_handle_surprise_removal(pdev);
		return IRQ_HANDLED;
	}

	pci_dev_get(pdev);
	dpc_process_error(pdev);

	/* We configure DPC so it only triggers on ERR_FATAL */
	pcie_do_recovery(pdev, pci_channel_io_frozen, dpc_reset_link);

	pci_dev_put(pdev);
	return IRQ_HANDLED;
}

static irqreturn_t dpc_irq(int irq, void *context)
{
	struct pci_dev *pdev = context;
	u16 cap = pdev->dpc_cap, status;

	pci_read_config_word(pdev, cap + PCI_EXP_DPC_STATUS, &status);

	if (!(status & PCI_EXP_DPC_STATUS_INTERRUPT) || PCI_POSSIBLE_ERROR(status))
		return IRQ_NONE;

	pci_write_config_word(pdev, cap + PCI_EXP_DPC_STATUS,
			      PCI_EXP_DPC_STATUS_INTERRUPT);
	if (status & PCI_EXP_DPC_STATUS_TRIGGER)
		return IRQ_WAKE_THREAD;
	return IRQ_HANDLED;
}

static bool pci_dpc_is_native(struct pci_dev *pdev)
{
	struct pci_host_bridge *host = pci_find_host_bridge(pdev->bus);
	int type = pci_pcie_type(pdev);

	return (type == PCI_EXP_TYPE_ROOT_PORT ||
		type == PCI_EXP_TYPE_DOWNSTREAM) &&
	       host->native_dpc && !pcie_ports_disabled;
}

/**
 * pci_dpc_pending - whether native DPC will handle a pre-existing trigger
 * @pdev: PCI device
 *
 * Return: true if @pdev is a Downstream Port with OS-owned DPC whose DPC
 * Trigger Status is Set.  Used during enumeration so pcie_failed_link_retrain()
 * skips doomed retraining while DPC holds the Link disabled and pci_aer_init()
 * preserves AER and Device Status registers until pci_dpc_init() logs and
 * clears the containment event.
 */
bool pci_dpc_pending(struct pci_dev *pdev)
{
	u16 dpc = pdev->dpc_cap;
	u16 status;

	if (!pci_dpc_is_native(pdev))
		return false;

	if (!dpc) {
		dpc = pci_find_ext_capability(pdev, PCI_EXT_CAP_ID_DPC);
		if (!dpc)
			return false;
		pdev->dpc_cap = dpc;
	}

	if (pci_read_config_word(pdev, dpc + PCI_EXP_DPC_STATUS, &status) ||
	    PCI_POSSIBLE_ERROR(status))
		return false;

	return status & PCI_EXP_DPC_STATUS_TRIGGER;
}

static bool dpc_wait_for_presence(struct pci_dev *pdev)
{
	unsigned long timeout;
	u16 sltctl, sltsta, lnksta;

	if (pcie_capability_read_word(pdev, PCI_EXP_SLTCTL, &sltctl) ||
	    PCI_POSSIBLE_ERROR(sltctl))
		return false;

	/*
	 * When In-Band PD Disable is Set, Presence Detect State reflects
	 * out-of-band PRSNT# immediately (PCIe r7.0 sec 7.5.3.10, 7.5.3.11).
	 * Return immediately if a card is already detected; otherwise fall
	 * through to poll PDS, Link Training, and DLLLA in case PRSNT# is
	 * unwired or still mating once the LTSSM leaves Disabled.
	 */
	if (sltctl & PCI_EXP_SLTCTL_IBPD_DISABLE) {
		if (pcie_capability_read_word(pdev, PCI_EXP_SLTSTA, &sltsta) ||
		    PCI_POSSIBLE_ERROR(sltsta))
			return false;
		if (sltsta & PCI_EXP_SLTSTA_PDS)
			return true;
	}

	/*
	 * While DPC holds the LTSSM in Disabled, in-band presence detect
	 * reads 1b regardless of slot occupancy, then drops to 0b in Detect
	 * until Receiver Detection moves an occupied slot into Polling
	 * (PCIe r7.0 Table 4-61).  Give the Port time to enter Detect so an
	 * empty slot clears PDS, then poll long enough for Detect.Quiet
	 * (12 ms +50%) and Detect.Active (up to 12 ms +50%) to detect a
	 * present or reinserted device (PCIe r7.0 sec 4.2.7.1, 6.6.1).
	 */
	msleep(20);
	timeout = jiffies + msecs_to_jiffies(100);

	for (;;) {
		if (pcie_capability_read_word(pdev, PCI_EXP_SLTSTA, &sltsta) ||
		    PCI_POSSIBLE_ERROR(sltsta) ||
		    pcie_capability_read_word(pdev, PCI_EXP_LNKSTA, &lnksta) ||
		    PCI_POSSIBLE_ERROR(lnksta))
			return false;

		if ((sltsta & PCI_EXP_SLTSTA_PDS) ||
		    (lnksta & (PCI_EXP_LNKSTA_DLLLA | PCI_EXP_LNKSTA_LT)))
			return true;

		if (time_after(jiffies, timeout))
			return false;

		msleep(20);
	}
}

static void dpc_clear_rp_pio_status(struct pci_dev *pdev)
{
	u16 cap = pdev->dpc_cap;
	u32 status;

	if (pci_read_config_dword(pdev, cap + PCI_EXP_DPC_RP_PIO_STATUS,
				  &status) ||
	    PCI_POSSIBLE_ERROR(status))
		return;

	if (status)
		pci_write_config_dword(pdev, cap + PCI_EXP_DPC_RP_PIO_STATUS,
				       status);
}

static void dpc_clear_pre_existing_containment(struct pci_dev *pdev)
{
	u16 cap = pdev->dpc_cap, status, ctl, lnkctl, sltctl;
	bool surpdn;
	u32 sltcap;

	if (!pci_dpc_is_native(pdev))
		return;

	/*
	 * Disable DPC triggering and interrupts until dpc_probe() binds so
	 * containment cannot trigger while no DPC handler is installed.
	 */
	if (pci_read_config_word(pdev, cap + PCI_EXP_DPC_CTL, &ctl) ||
	    PCI_POSSIBLE_ERROR(ctl))
		return;
	if (ctl & (PCI_EXP_DPC_CTL_EN_MASK | PCI_EXP_DPC_CTL_INT_EN)) {
		ctl &= ~(PCI_EXP_DPC_CTL_EN_MASK | PCI_EXP_DPC_CTL_INT_EN);
		pci_write_config_word(pdev, cap + PCI_EXP_DPC_CTL, ctl);
	}

	if (pci_read_config_word(pdev, cap + PCI_EXP_DPC_STATUS, &status) ||
	    PCI_POSSIBLE_ERROR(status))
		return;

	if (!(status & PCI_EXP_DPC_STATUS_TRIGGER)) {
		if (status & PCI_EXP_DPC_STATUS_INTERRUPT)
			pci_write_config_word(pdev, cap + PCI_EXP_DPC_STATUS,
					      PCI_EXP_DPC_STATUS_INTERRUPT);
		return;
	}

	pci_info(pdev, "port already in DPC, status:%#06x\n", status);

	surpdn = dpc_is_surprise_removal(pdev);
	if (!surpdn)
		dpc_process_error(pdev);

	if (status & PCI_EXP_DPC_STATUS_INTERRUPT)
		pci_write_config_word(pdev, cap + PCI_EXP_DPC_STATUS,
				      PCI_EXP_DPC_STATUS_INTERRUPT);

	/*
	 * PCIe r7.0 sec 6.2.11 requires leaving the port in DPC until
	 * Data Link Layer Link Active and DPC RP Busy read 0b.
	 */
	if (!pcie_wait_for_link(pdev, false)) {
		pci_err(pdev, "Data Link Layer Link Active not cleared in 1000 msec\n");
		goto err_clear_aer;
	}

	if (pdev->dpc_rp_extensions && dpc_wait_rp_inactive(pdev))
		goto err_clear_aer;

	if (surpdn) {
		/*
		 * Clear AER status unconditionally, matching
		 * dpc_handle_surprise_removal(), because
		 * dpc_is_surprise_removal() checks PCI_ERR_UNC_SURPDN
		 * regardless of native AER ownership.
		 */
		pci_aer_raw_clear_status(pdev);
		pci_clear_surpdn_errors(pdev);
		if (pcie_aer_is_native(pdev))
			pcie_clear_device_status(pdev);
	} else {
		if (pdev->dpc_rp_extensions)
			dpc_clear_rp_pio_status(pdev);
		if (pcie_aer_is_native(pdev)) {
			pci_aer_clear_status(pdev);
			pcie_clear_device_status(pdev);
		}
	}

	pci_write_config_word(pdev, cap + PCI_EXP_DPC_STATUS,
			      PCI_EXP_DPC_STATUS_TRIGGER);

	/*
	 * Wait for the Link to retrain and honor PCIe r7.0 sec 6.6.1 and
	 * 7.9.14.4 reset timing before scanning the downstream bus, unless
	 * the Link is disabled, slot power is off, or a hot-plug Surprise
	 * Down left the slot empty.
	 */
	if (pcie_capability_read_word(pdev, PCI_EXP_LNKCTL, &lnkctl) ||
	    PCI_POSSIBLE_ERROR(lnkctl) || (lnkctl & PCI_EXP_LNKCTL_LD))
		return;

	if (pcie_capability_read_dword(pdev, PCI_EXP_SLTCAP, &sltcap) ||
	    PCI_POSSIBLE_ERROR(sltcap))
		return;

	if (sltcap & PCI_EXP_SLTCAP_PCP) {
		if (pcie_capability_read_word(pdev, PCI_EXP_SLTCTL, &sltctl) ||
		    PCI_POSSIBLE_ERROR(sltctl) ||
		    (sltctl & PCI_EXP_SLTCTL_PCC))
			return;
	}

	if (surpdn && !dpc_wait_for_presence(pdev))
		return;

	pcie_wait_for_link(pdev, true);
	return;

err_clear_aer:
	if (pcie_aer_is_native(pdev)) {
		pci_aer_clear_status(pdev);
		pcie_clear_device_status(pdev);
	}
}

static void dpc_init_rp_extensions(struct pci_dev *pdev)
{
	u16 cap, flags;

	if (pci_read_config_word(pdev, pdev->dpc_cap + PCI_EXP_DPC_CAP, &cap) ||
	    PCI_POSSIBLE_ERROR(cap) || !(cap & PCI_EXP_DPC_CAP_RP_EXT))
		return;

	pdev->dpc_rp_extensions = true;

	/* Quirks may set dpc_rp_log_size if device or firmware is buggy */
	if (pdev->dpc_rp_log_size)
		return;

	if (pcie_capability_read_word(pdev, PCI_EXP_FLAGS, &flags) ||
	    PCI_POSSIBLE_ERROR(flags))
		return;

	pdev->dpc_rp_log_size = FIELD_GET(PCI_EXP_DPC_RP_PIO_LOG_SIZE, cap);
	if (FIELD_GET(PCI_EXP_FLAGS_FLIT, flags))
		pdev->dpc_rp_log_size += FIELD_GET(PCI_EXP_DPC_RP_PIO_LOG_SIZE4,
						   cap) << 4;

	if (pdev->dpc_rp_log_size < PCIE_STD_NUM_TLP_HEADERLOG ||
	    pdev->dpc_rp_log_size > PCIE_STD_MAX_TLP_HEADERLOG + 1) {
		pci_err(pdev, "RP PIO log size %u is invalid\n",
			pdev->dpc_rp_log_size);
		pdev->dpc_rp_log_size = 0;
	}
}

void pci_dpc_init(struct pci_dev *pdev)
{
	if (!pdev->dpc_cap)
		pdev->dpc_cap = pci_find_ext_capability(pdev,
							PCI_EXT_CAP_ID_DPC);
	if (!pdev->dpc_cap)
		return;

	dpc_init_rp_extensions(pdev);
	dpc_clear_pre_existing_containment(pdev);
}

static void dpc_enable(struct pcie_device *dev)
{
	struct pci_dev *pdev = dev->port;
	int dpc = pdev->dpc_cap;
	u16 ctl;

	/*
	 * Clear DPC Interrupt Status so we don't get an interrupt for an
	 * old event when setting DPC Interrupt Enable.
	 */
	pci_write_config_word(pdev, dpc + PCI_EXP_DPC_STATUS,
			      PCI_EXP_DPC_STATUS_INTERRUPT);

	pci_read_config_word(pdev, dpc + PCI_EXP_DPC_CTL, &ctl);
	ctl &= ~PCI_EXP_DPC_CTL_EN_MASK;
	ctl |= PCI_EXP_DPC_CTL_EN_FATAL | PCI_EXP_DPC_CTL_INT_EN;
	pci_write_config_word(pdev, dpc + PCI_EXP_DPC_CTL, ctl);
}

static void dpc_disable(struct pcie_device *dev)
{
	struct pci_dev *pdev = dev->port;
	int dpc = pdev->dpc_cap;
	u16 ctl;

	/* Disable DPC triggering and DPC interrupts */
	pci_read_config_word(pdev, dpc + PCI_EXP_DPC_CTL, &ctl);
	ctl &= ~(PCI_EXP_DPC_CTL_EN_FATAL | PCI_EXP_DPC_CTL_INT_EN);
	pci_write_config_word(pdev, dpc + PCI_EXP_DPC_CTL, ctl);
}

#define FLAG(x, y) (((x) & (y)) ? '+' : '-')
static int dpc_probe(struct pcie_device *dev)
{
	struct pci_dev *pdev = dev->port;
	struct device *device = &dev->device;
	int status;
	u16 cap;

	status = devm_request_threaded_irq(device, dev->irq, dpc_irq,
					   dpc_handler, IRQF_SHARED,
					   "pcie-dpc", pdev);
	if (status) {
		pci_warn(pdev, "request IRQ%d failed: %d\n", dev->irq,
			 status);
		return status;
	}

	pci_read_config_word(pdev, pdev->dpc_cap + PCI_EXP_DPC_CAP, &cap);
	dpc_enable(dev);

	pci_info(pdev, "enabled with IRQ %d\n", dev->irq);
	pci_info(pdev, "error containment capabilities: Int Msg #%d, RPExt%c PoisonedTLP%c SwTrigger%c RP PIO Log %d, DL_ActiveErr%c\n",
		 cap & PCI_EXP_DPC_IRQ, FLAG(cap, PCI_EXP_DPC_CAP_RP_EXT),
		 FLAG(cap, PCI_EXP_DPC_CAP_POISONED_TLP),
		 FLAG(cap, PCI_EXP_DPC_CAP_SW_TRIGGER), pdev->dpc_rp_log_size,
		 FLAG(cap, PCI_EXP_DPC_CAP_DL_ACTIVE));

	pci_add_ext_cap_save_buffer(pdev, PCI_EXT_CAP_ID_DPC, sizeof(u16));
	return status;
}

static int dpc_suspend(struct pcie_device *dev)
{
	dpc_disable(dev);
	return 0;
}

static int dpc_resume(struct pcie_device *dev)
{
	dpc_enable(dev);
	return 0;
}

static void dpc_remove(struct pcie_device *dev)
{
	dpc_disable(dev);
}

static struct pcie_port_service_driver dpcdriver = {
	.name		= "dpc",
	.port_type	= PCIE_ANY_PORT,
	.service	= PCIE_PORT_SERVICE_DPC,
	.probe		= dpc_probe,
	.suspend	= dpc_suspend,
	.resume		= dpc_resume,
	.remove		= dpc_remove,
};

int __init pcie_dpc_init(void)
{
	return pcie_port_service_register(&dpcdriver);
}
