// SPDX-License-Identifier: GPL-2.0
/*
 * This file implements the error recovery as a core part of PCIe error
 * reporting. When a PCIe error is delivered, an error message will be
 * collected and printed to console, then, an error recovery procedure
 * will be executed by following the PCI error recovery rules.
 *
 * Copyright (C) 2006 Intel Corp.
 *	Tom Long Nguyen (tom.l.nguyen@intel.com)
 *	Zhang Yanmin (yanmin.zhang@intel.com)
 */

#define dev_fmt(fmt) "AER: " fmt

#include <linux/pci.h>
#include <linux/pm_runtime.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/errno.h>
#include <linux/aer.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include "portdrv.h"
#include "../pci.h"

#define PCI_EXP_DEVSTA_UNC_MASK	(PCI_EXP_DEVSTA_NFED | \
				 PCI_EXP_DEVSTA_FED | \
				 PCI_EXP_DEVSTA_URD)

static pci_ers_result_t merge_result(enum pci_ers_result orig,
				  enum pci_ers_result new)
{
	if (new == PCI_ERS_RESULT_NO_AER_DRIVER)
		return PCI_ERS_RESULT_NO_AER_DRIVER;

	if (new == PCI_ERS_RESULT_NONE)
		return orig;

	switch (orig) {
	case PCI_ERS_RESULT_CAN_RECOVER:
	case PCI_ERS_RESULT_RECOVERED:
		orig = new;
		break;
	case PCI_ERS_RESULT_DISCONNECT:
		if (new == PCI_ERS_RESULT_NEED_RESET)
			orig = PCI_ERS_RESULT_NEED_RESET;
		break;
	default:
		break;
	}

	return orig;
}

static bool pci_ers_dev_removed(const struct pci_dev *dev)
{
	return test_bit(PCI_DEV_STOPPED, &dev->priv_flags) ||
	       test_bit(PCI_DEV_REMOVED, &dev->priv_flags);
}

#ifdef CONFIG_PCIE_DPC
static bool pci_ers_dpc_triggered(struct pci_dev *dev)
{
	struct pci_host_bridge *host = pci_find_host_bridge(dev->bus);
	u16 status;

	if (!dev->is_hotplug_bridge || !dev->dpc_cap || !host->native_dpc)
		return false;

	if (pci_read_config_word(dev, dev->dpc_cap + PCI_EXP_DPC_STATUS,
				 &status) || PCI_POSSIBLE_ERROR(status))
		return false;

	return status & PCI_EXP_DPC_STATUS_TRIGGER;
}
#else
static bool pci_ers_dpc_triggered(struct pci_dev *dev)
{
	return false;
}
#endif

static void pci_ers_clear_fatal_status(struct pci_dev *dev)
{
	int aer = dev->aer_cap;
	u32 status, sev;

	if (!aer || !pcie_aer_is_native(dev))
		return;

	/* Clear status bits for ERR_FATAL errors only */
	if (pci_read_config_dword(dev, aer + PCI_ERR_UNCOR_STATUS, &status) ||
	    PCI_POSSIBLE_ERROR(status))
		return;
	if (pci_read_config_dword(dev, aer + PCI_ERR_UNCOR_SEVER, &sev) ||
	    PCI_POSSIBLE_ERROR(sev))
		return;

	status &= sev;

	/*
	 * Preserve PCI_ERR_UNC_SURPDN when a concurrent surprise removal
	 * has triggered DPC, so a queued dpc_handler() still recognizes it
	 * in dpc_is_surprise_removal().  Read UNCOR_STATUS above before
	 * checking DPC trigger so a surprise removal arriving after the
	 * read cannot have its newly latched SURPDN cleared here.
	 */
	if ((status & PCI_ERR_UNC_SURPDN) && pci_ers_dpc_triggered(dev))
		status &= ~PCI_ERR_UNC_SURPDN;

	if (status)
		pci_write_config_dword(dev, aer + PCI_ERR_UNCOR_STATUS, status);
}

#define PCI_ERS_INLINE_DEVS 32

struct pci_ers_detect_data {
	pci_ers_result_t status;
	unsigned int visited;
	struct pci_dev *inline_devs[PCI_ERS_INLINE_DEVS];
	struct pci_dev **devs;
	unsigned int nr_devs;
	unsigned int cap;
	bool oom;
};

static void pci_ers_detect_add(struct pci_ers_detect_data *detect,
			       struct pci_dev *dev)
{
	struct pci_dev **new_devs;
	unsigned int new_cap;

	if (detect->oom)
		return;

	if (detect->nr_devs == detect->cap) {
		if (detect->cap > UINT_MAX / 2) {
			detect->oom = true;
			return;
		}
		new_cap = detect->cap * 2;
		new_devs = kvmalloc_array(new_cap, sizeof(*new_devs), GFP_NOIO);
		if (!new_devs) {
			detect->oom = true;
			return;
		}
		memcpy(new_devs, detect->devs,
		       detect->nr_devs * sizeof(*new_devs));
		if (detect->devs != detect->inline_devs)
			kvfree(detect->devs);
		detect->devs = new_devs;
		detect->cap = new_cap;
	}

	detect->devs[detect->nr_devs++] = pci_dev_get(dev);
}

static int pci_ers_cmp_dev_ptr(const void *a, const void *b)
{
	unsigned long pa = (unsigned long)*(const struct pci_dev * const *)a;
	unsigned long pb = (unsigned long)*(const struct pci_dev * const *)b;

	return cmp_int(pa, pb);
}

static bool pci_ers_detect_contains(const struct pci_ers_detect_data *detect,
				    const struct pci_dev *dev)
{
	unsigned long target = (unsigned long)dev;
	unsigned int lo = 0, hi = detect->nr_devs;

	while (lo < hi) {
		unsigned int mid = lo + (hi - lo) / 2;
		unsigned long cur = (unsigned long)detect->devs[mid];

		if (cur == target)
			return true;
		if (cur < target)
			lo = mid + 1;
		else
			hi = mid;
	}

	return false;
}

static void pci_ers_detect_cleanup(struct pci_ers_detect_data *detect)
{
	unsigned int i;

	for (i = 0; i < detect->nr_devs; i++)
		pci_dev_put(detect->devs[i]);
	if (detect->devs != detect->inline_devs)
		kvfree(detect->devs);
}

static int report_error_detected(struct pci_dev *dev,
				 pci_channel_state_t state,
				 struct pci_ers_detect_data *detect)
{
	struct pci_driver *pdrv;
	pci_ers_result_t vote;
	const struct pci_error_handlers *err_handler;

	device_lock(&dev->dev);
	pdrv = dev->driver;
	if (pci_dev_is_disconnected(dev) || !pci_dev_set_io_state(dev, state)) {
		vote = PCI_ERS_RESULT_DISCONNECT;
	} else {
		pci_ers_detect_add(detect, dev);
		if (!pdrv || !pdrv->err_handler ||
		    !pdrv->err_handler->error_detected) {
			/*
			 * If any device in the subtree does not have an
			 * error_detected callback, PCI_ERS_RESULT_NO_AER_DRIVER
			 * prevents subsequent error callbacks of "any" device
			 * in the subtree, and will exit in the disconnected
			 * error state.
			 */
			if (dev->hdr_type != PCI_HEADER_TYPE_BRIDGE) {
				vote = PCI_ERS_RESULT_NO_AER_DRIVER;
				pci_info(dev, "can't recover (no error_detected callback)\n");
			} else {
				vote = PCI_ERS_RESULT_NONE;
			}
		} else {
			err_handler = pdrv->err_handler;
			vote = err_handler->error_detected(dev, state);
		}
	}
	pci_uevent_ers(dev, vote);
	detect->status = merge_result(detect->status, vote);
	detect->visited++;
	device_unlock(&dev->dev);
	return 0;
}

static int pci_pm_runtime_get_sync(struct pci_dev *pdev, void *data)
{
	pm_runtime_get_sync(&pdev->dev);
	return 0;
}

static int pci_pm_runtime_put(struct pci_dev *pdev, void *data)
{
	pm_runtime_put(&pdev->dev);
	return 0;
}

static int report_frozen_detected(struct pci_dev *dev, void *data)
{
	return report_error_detected(dev, pci_channel_io_frozen, data);
}

static int report_normal_detected(struct pci_dev *dev, void *data)
{
	return report_error_detected(dev, pci_channel_io_normal, data);
}

static int report_perm_failure_detected(struct pci_dev *dev, void *data)
{
	const struct pci_ers_detect_data *detect = data;
	struct pci_driver *pdrv;
	const struct pci_error_handlers *err_handler;

	if (!detect->oom && !pci_ers_detect_contains(detect, dev))
		return 0;

	device_lock(&dev->dev);
	if (pci_ers_dev_removed(dev))
		goto unlock;
	if (detect->oom && pci_dev_is_disconnected(dev) &&
	    !pci_ers_detect_contains(detect, dev))
		goto unlock;
	pdrv = dev->driver;
	if (!pdrv || !pdrv->err_handler || !pdrv->err_handler->error_detected)
		goto out;

	err_handler = pdrv->err_handler;
	err_handler->error_detected(dev, pci_channel_io_perm_failure);
out:
	pci_uevent_ers(dev, PCI_ERS_RESULT_DISCONNECT);
unlock:
	device_unlock(&dev->dev);
	return 0;
}

static int report_mmio_enabled(struct pci_dev *dev, void *data)
{
	struct pci_ers_detect_data *detect = data;
	struct pci_driver *pdrv;
	pci_ers_result_t vote;
	const struct pci_error_handlers *err_handler;

	if (!pci_ers_detect_contains(detect, dev))
		return 0;

	device_lock(&dev->dev);
	pdrv = dev->driver;
	if (!pdrv || !pdrv->err_handler || !pdrv->err_handler->mmio_enabled)
		goto out;

	err_handler = pdrv->err_handler;
	vote = err_handler->mmio_enabled(dev);
	detect->status = merge_result(detect->status, vote);
out:
	device_unlock(&dev->dev);
	return 0;
}

static int report_slot_reset(struct pci_dev *dev, void *data)
{
	struct pci_ers_detect_data *detect = data;
	struct pci_driver *pdrv;
	pci_ers_result_t vote;
	const struct pci_error_handlers *err_handler;

	if (!pci_ers_detect_contains(detect, dev))
		return 0;

	device_lock(&dev->dev);
	pdrv = dev->driver;
	if (!pci_dev_set_io_state(dev, pci_channel_io_normal) ||
	    !pdrv || !pdrv->err_handler || !pdrv->err_handler->slot_reset)
		goto out;

	err_handler = pdrv->err_handler;
	vote = err_handler->slot_reset(dev);
	detect->status = merge_result(detect->status, vote);
out:
	device_unlock(&dev->dev);
	return 0;
}

struct pci_ers_resume_data {
	const struct pci_ers_detect_data *detect;
	unsigned int resumed;
	unsigned int disconnected;
};

static int report_resume(struct pci_dev *dev, void *data)
{
	struct pci_ers_resume_data *resume = data;
	struct pci_driver *pdrv;
	const struct pci_error_handlers *err_handler;

	if (!pci_ers_detect_contains(resume->detect, dev))
		return 0;

	device_lock(&dev->dev);
	pdrv = dev->driver;
	if (pci_ers_dev_removed(dev))
		goto unlock;
	if (!pci_dev_set_io_state(dev, pci_channel_io_normal)) {
		/*
		 * The device has been disconnected, e.g. by a concurrent
		 * surprise removal.  It will not get ->resume(), so tell
		 * its driver instead of leaving it in the frozen state.
		 */
		if (pdrv && pdrv->err_handler &&
		    pdrv->err_handler->error_detected)
			pdrv->err_handler->error_detected(dev,
					pci_channel_io_perm_failure);
		pci_uevent_ers(dev, PCI_ERS_RESULT_DISCONNECT);
		resume->disconnected++;
		goto unlock;
	}

	resume->resumed++;
	if (!pdrv || !pdrv->err_handler || !pdrv->err_handler->resume)
		goto out;

	err_handler = pdrv->err_handler;
	err_handler->resume(dev);
out:
	pci_uevent_ers(dev, PCI_ERS_RESULT_RECOVERED);
unlock:
	device_unlock(&dev->dev);
	return 0;
}

/**
 * pci_walk_bridge - walk bridges potentially AER affected
 * @bridge:	bridge which may be a Port, an RCEC, or an RCiEP
 * @cb:		callback to be called for each device found
 * @userdata:	arbitrary pointer to be passed to callback
 *
 * If the device provided is a bridge, walk the subordinate bus, including
 * any bridged devices on buses under this bus.  Call the provided callback
 * on each device found.
 *
 * If the device provided is not a bridge, e.g., an RCEC or RCiEP, call
 * the callback on the device itself.
 */
static void pci_walk_bridge(struct pci_dev *bridge,
			    int (*cb)(struct pci_dev *, void *),
			    void *userdata)
{
	if (pci_is_bridge(bridge)) {
		if (bridge->subordinate)
			pci_walk_bus(bridge->subordinate, cb, userdata);
	} else {
		cb(bridge, userdata);
	}
}

pci_ers_result_t pcie_do_recovery(struct pci_dev *dev,
		pci_channel_state_t state,
		pci_ers_result_t (*reset_subordinates)(struct pci_dev *pdev))
{
	int type = pci_pcie_type(dev);
	struct pci_dev *bridge;
	pci_ers_result_t status;
	struct pci_host_bridge *host = pci_find_host_bridge(dev->bus);
	struct pci_ers_detect_data detect = {
		.status = PCI_ERS_RESULT_CAN_RECOVER,
	};
	struct pci_ers_resume_data resume = {
		.detect = &detect,
	};
	bool failed;

	detect.devs = detect.inline_devs;
	detect.cap = ARRAY_SIZE(detect.inline_devs);

	/*
	 * If the error was detected by a Root Port, Downstream Port, RCEC,
	 * or RCiEP, recovery runs on the device itself.  For Ports, that
	 * also includes any subordinate devices.
	 *
	 * If it was detected by another device (Endpoint, etc), recovery
	 * runs on the device and anything else under the same Port, i.e.,
	 * everything under "bridge".
	 */
	if (type == PCI_EXP_TYPE_ROOT_PORT ||
	    type == PCI_EXP_TYPE_DOWNSTREAM ||
	    type == PCI_EXP_TYPE_RC_EC ||
	    type == PCI_EXP_TYPE_RC_END)
		bridge = dev;
	else
		bridge = pci_upstream_bridge(dev);

	pci_walk_bridge(bridge, pci_pm_runtime_get_sync, NULL);

	pci_dbg(bridge, "broadcast error_detected message\n");
	if (state == pci_channel_io_frozen)
		pci_walk_bridge(bridge, report_frozen_detected, &detect);
	else
		pci_walk_bridge(bridge, report_normal_detected, &detect);
	if (detect.nr_devs > 1)
		sort(detect.devs, detect.nr_devs, sizeof(*detect.devs),
		     pci_ers_cmp_dev_ptr, NULL);
	status = detect.oom ? PCI_ERS_RESULT_DISCONNECT : detect.status;

	if (status == PCI_ERS_RESULT_CAN_RECOVER) {
		detect.status = PCI_ERS_RESULT_RECOVERED;
		pci_dbg(bridge, "broadcast mmio_enabled message\n");
		pci_walk_bridge(bridge, report_mmio_enabled, &detect);
		status = detect.status;
	}

	if (status == PCI_ERS_RESULT_NEED_RESET ||
	    state == pci_channel_io_frozen) {
		if (reset_subordinates(bridge) != PCI_ERS_RESULT_RECOVERED) {
			pci_warn(bridge, "subordinate device reset failed\n");
			goto failed;
		}
	}

	if (status == PCI_ERS_RESULT_NEED_RESET) {
		detect.status = PCI_ERS_RESULT_RECOVERED;
		pci_dbg(bridge, "broadcast slot_reset message\n");
		pci_walk_bridge(bridge, report_slot_reset, &detect);
		status = detect.status;
	}

	if (status != PCI_ERS_RESULT_RECOVERED)
		goto failed;

	pci_dbg(bridge, "broadcast resume message\n");
	pci_walk_bridge(bridge, report_resume, &resume);

	/*
	 * Recovery failed if the bridge itself is disconnected, stopped, or
	 * removed, or if no devices were resumed even though devices were
	 * present when recovery started (or were disconnected before resume).
	 */
	failed = pci_dev_is_disconnected(bridge) ||
		 pci_ers_dev_removed(bridge) ||
		 (!resume.resumed &&
		  (resume.disconnected || detect.visited || dev != bridge));

	/*
	 * If we have native control of AER, clear error status in the device
	 * that detected the error.  If the platform retained control of AER,
	 * it is responsible for clearing this status.  In that case, the
	 * signaling device may not even be visible to the OS.
	 */
	if (host->native_aer) {
		pcie_capability_write_word(dev, PCI_EXP_DEVSTA,
					   PCI_EXP_DEVSTA_UNC_MASK);
		pci_aer_clear_nonfatal_status(dev);
		if (failed && state == pci_channel_io_frozen)
			pci_ers_clear_fatal_status(dev);
	}

	pci_walk_bridge(bridge, pci_pm_runtime_put, NULL);
	pci_ers_detect_cleanup(&detect);

	if (failed) {
		pci_info(bridge, "device recovery failed\n");
		return PCI_ERS_RESULT_DISCONNECT;
	}

	if (resume.disconnected)
		pci_info(bridge, "device recovery successful (%u disconnected)\n",
			 resume.disconnected);
	else
		pci_info(bridge, "device recovery successful\n");
	return status;

failed:
	if (host->native_aer) {
		pcie_capability_write_word(dev, PCI_EXP_DEVSTA,
					   PCI_EXP_DEVSTA_UNC_MASK);
		pci_aer_clear_nonfatal_status(dev);
		pci_ers_clear_fatal_status(dev);
	}

	pci_walk_bridge(bridge, pci_pm_runtime_put, NULL);

	pci_walk_bridge(bridge, report_perm_failure_detected, &detect);

	pci_ers_detect_cleanup(&detect);

	pci_info(bridge, "device recovery failed\n");

	return status;
}
EXPORT_SYMBOL_GPL(pcie_do_recovery);
