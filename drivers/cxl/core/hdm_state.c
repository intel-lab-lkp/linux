// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 NVIDIA Corporation & Affiliates */
#include <linux/cleanup.h>
#include <linux/export.h>
#include <linux/io.h>
#include <linux/pci.h>
#include <linux/rwsem.h>
#include <linux/slab.h>

#include <cxl/hdm.h>
#include "cxl.h"
#include "core.h"

/*
 * CXL state that must stay available while no CXL driver is bound: the CXL
 * locks and the per-device HDM cache filled during PCI enumeration.
 */
struct cxl_rwsem cxl_rwsem = {
	.region = __RWSEM_INITIALIZER(cxl_rwsem.region),
	.dpa = __RWSEM_INITIALIZER(cxl_rwsem.dpa),
};
EXPORT_SYMBOL_FOR_MODULES(cxl_rwsem, "cxl_core");

void cxl_hdm_cache_set_dvsec_ctrl(struct pci_dev *pdev, u16 ctrl)
{
	if (!pdev->hdm)
		return;

	pdev->hdm->dvsec_ctrl = ctrl;
	pdev->hdm->dvsec_ctrl_valid = true;
}
EXPORT_SYMBOL_FOR_MODULES(cxl_hdm_cache_set_dvsec_ctrl, "cxl_core");

/**
 * cxl_hdm_cache_set_global_ctrl() - record a global control write in the cache
 * @pdev: endpoint that owns the cache
 * @ctrl: value just written to the HDM decoder global control register
 *
 * Keep the cache in step with writes made outside decoder commit and teardown,
 * such as enabling HDM when the driver binds and disabling it when it unbinds,
 * so a later reset does not restore a stale enable bit.
 */
void cxl_hdm_cache_set_global_ctrl(struct pci_dev *pdev, u32 ctrl)
{
	if (pdev->hdm)
		pdev->hdm->global_ctrl = ctrl;
}
EXPORT_SYMBOL_FOR_MODULES(cxl_hdm_cache_set_global_ctrl, "cxl_core");

/**
 * cxl_hdm_cache_refresh_decoder() - update the PCI HDM cache from a decoder
 * @pdev: PCI device that owns the HDM cache
 * @hdm: mapped HDM decoder register block, for the global control register
 * @cxled: endpoint decoder whose state is recorded
 *
 * Record the decoder's current configuration, or just its id when it is
 * disabled, and refresh the cached global control register unless the read
 * returns all ones. Does nothing if @pdev has no cache or the decoder id is
 * outside the cached count. Takes cxl_rwsem.dpa for write.
 */
void cxl_hdm_cache_refresh_decoder(struct pci_dev *pdev, void __iomem *hdm,
				   struct cxl_endpoint_decoder *cxled)
{
	struct cxl_endpoint_decoder_settings *settings;
	struct cxl_decoder *cxld = &cxled->cxld;
	struct cxl_hdm_info *info;
	u32 global_ctrl;
	int id;

	guard(rwsem_write)(&cxl_rwsem.dpa);
	id = cxld->config.id;
	info = pdev->hdm;
	if (!info)
		return;
	if (id < 0 || id >= info->decoder_count) {
		pci_warn(pdev, "CXL HDM decoder %d exceeds cached count %d\n",
			 id, info->decoder_count);
		return;
	}

	/* Preserve the last good value when the device does not respond. */
	global_ctrl = readl(hdm + CXL_HDM_DECODER_CTRL_OFFSET);
	if (global_ctrl != U32_MAX)
		info->global_ctrl = global_ctrl;
	settings = &info->settings[id];

	/*
	 * A disabled decoder's software object may retain its old range and
	 * skip state. Leave only the decoder id in the cached settings so stale
	 * state is not restored as an enabled decode.
	 */
	*settings = (struct cxl_endpoint_decoder_settings) {
		.config.id = id,
	};
	if (cxld->config.flags & CXL_DECODER_F_ENABLE) {
		settings->config = cxld->config;
		settings->skip = cxled->skip;
	}
}
EXPORT_SYMBOL_FOR_MODULES(cxl_hdm_cache_refresh_decoder, "cxl_core");

/**
 * cxl_hdm_cache_decoder_count_match() - compare a decoder count to the cache
 * @pdev: PCI device that owns the HDM cache
 * @count: decoder count found during CXL enumeration
 *
 * Takes cxl_rwsem.dpa for read. Warns when the counts differ.
 *
 * Return: true if @pdev has no cache or the cached decoder count equals
 * @count, false otherwise.
 */
bool cxl_hdm_cache_decoder_count_match(struct pci_dev *pdev, int count)
{
	guard(rwsem_read)(&cxl_rwsem.dpa);
	if (pdev->hdm && pdev->hdm->decoder_count != count) {
		pci_warn(pdev,
			 "CXL HDM cache decoder count mismatch: cached=%d hdm=%d\n",
			 pdev->hdm->decoder_count, count);
		return false;
	}

	return true;
}
EXPORT_SYMBOL_FOR_MODULES(cxl_hdm_cache_decoder_count_match, "cxl_core");

/**
 * cxl_hdm_cache_release() - free cached HDM state
 * @slot: cache pointer owned by the device
 *
 * Called while the PCI device is being released, so no driver or reset path
 * can still reach the cache and no locking is needed.
 */
void cxl_hdm_cache_release(struct cxl_hdm_info **slot)
{
	kfree(*slot);
	*slot = NULL;
}
