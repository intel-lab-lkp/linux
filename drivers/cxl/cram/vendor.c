// SPDX-License-Identifier: GPL-2.0
/*
 * vendor.c - CRAM vendor interface
 */

#include <linux/module.h>
#include <linux/device.h>
#include <linux/xarray.h>
#include <cxl/mailbox.h>
#include <cxl/cram_vendor.h>
#include "cxl.h"
#include "cxlmem.h"
#include "cram.h"

/* Vendor registry, keyed by (vendor_id << 16) | device_id. */
static DEFINE_XARRAY(cxl_cram_vendors);
static DEFINE_MUTEX(cxl_cram_vendors_lock);

/**
 * cxl_cram_vendor_register() - publish vendor ops for a device
 * @ops: callback table; @probe is required.
 *
 * Registering triggers a driver_attach() so a vendor that registers
 * after the core already probed (and rejected) its auxdev gets the
 * device re-probed.
 */
int cxl_cram_vendor_register(const struct cxl_cram_vendor_ops *ops)
{
	unsigned long key;
	int rc;

	if (!ops || !ops->name || !ops->probe)
		return -EINVAL;

	key = (unsigned long)ops->vendor_id << 16 | ops->device_id;

	mutex_lock(&cxl_cram_vendors_lock);
	rc = xa_insert(&cxl_cram_vendors, key, (void *)ops, GFP_KERNEL);
	mutex_unlock(&cxl_cram_vendors_lock);

	if (!rc)
		cxl_cram_attach_pending();

	return rc;
}
EXPORT_SYMBOL_NS_GPL(cxl_cram_vendor_register, "CXL_CRAM");

/**
 * cxl_cram_vendor_unregister() - remove a vendor ops table
 * @ops: the table passed to cxl_cram_vendor_register()
 */
void cxl_cram_vendor_unregister(const struct cxl_cram_vendor_ops *ops)
{
	unsigned long key;

	if (!ops)
		return;

	key = (unsigned long)ops->vendor_id << 16 | ops->device_id;

	mutex_lock(&cxl_cram_vendors_lock);
	xa_erase(&cxl_cram_vendors, key);
	mutex_unlock(&cxl_cram_vendors_lock);
}
EXPORT_SYMBOL_NS_GPL(cxl_cram_vendor_unregister, "CXL_CRAM");

/* Look up the ops for an endpoint. */
const struct cxl_cram_vendor_ops *
cxl_cram_vendor_lookup(u16 vendor_id, u16 device_id)
{
	unsigned long key = (unsigned long)vendor_id << 16 | device_id;

	return xa_load(&cxl_cram_vendors, key);
}

/**
 * cxl_cram_mbox() - execute one mailbox command on the bound device
 * @ctx: device context
 * @opcode: vendor command opcode
 * @in: input payload (may be NULL)
 * @size_in: size of @in, in bytes (may be 0)
 * @out: output buffer
 * @size_out: size of @out, in bytes; the device may return less
 * @min_out: minimum output size the vendor expects on success
 *
 * Thin wrapper over the CXL mailbox transport for vendor drivers.
 * Return: 0 on success, -errno otherwise.
 */
int cxl_cram_mbox(struct cxl_cram_ctx *ctx, u16 opcode,
		  const void *in, size_t size_in,
		  void *out, size_t size_out, size_t min_out)
{
	struct cxl_mbox_cmd mbox_cmd = {
		.opcode = opcode,
		.payload_in = (void *)in,
		.size_in = size_in,
		.payload_out = out,
		.size_out = size_out,
		.min_out = min_out,
	};

	return cxl_internal_send_cmd(ctx->cxl_mbox, &mbox_cmd);
}
EXPORT_SYMBOL_NS_GPL(cxl_cram_mbox, "CXL_CRAM");
