// SPDX-License-Identifier: GPL-2.0
/*
 * vendor.c - CRAM vendor interface
 */

#include <linux/module.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/minmax.h>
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

/**
 * cxl_cram_dev() - the endpoint device backing this CRAM context
 * @ctx: device context, valid for the lifetime of a vendor binding
 *
 * Vendors use this for logging and capability probing.
 */
struct device *cxl_cram_dev(struct cxl_cram_ctx *ctx)
{
	return ctx->cxlds->dev;
}
EXPORT_SYMBOL_NS_GPL(cxl_cram_dev, "CXL_CRAM");

/**
 * cxl_cram_nid() - NUMA node the CRAM region is hotplugged on
 * @ctx: device context
 *
 * Vendors use this to correlate device capacity with the node whose
 * memory it backs.
 */
int cxl_cram_nid(struct cxl_cram_ctx *ctx)
{
	return ctx->nid;
}
EXPORT_SYMBOL_NS_GPL(cxl_cram_nid, "CXL_CRAM");

/**
 * cxl_cram_range() - HPA range of the CRAM region
 * @ctx: device context
 *
 * A vendor can derive the region's page count from this without
 * reaching into the core's private context.
 */
struct range cxl_cram_range(struct cxl_cram_ctx *ctx)
{
	return ctx->range;
}
EXPORT_SYMBOL_NS_GPL(cxl_cram_range, "CXL_CRAM");

/*
 * Standard trim wire format: a 16-bit count header followed by
 * {HPA, opcode echo, page count} entries.  Vendors whose devices speak
 * this layout pass their trim opcode to cxl_cram_std_trim_batch() and
 * never build the payload themselves.
 */
struct cxl_cram_trim_entry {
	__le64 page_addr;
	__le32 opcode;
	__le32 num_pages;
} __packed;

struct cxl_cram_trim_in {
	__le16 num_trims;
	struct cxl_cram_trim_entry ranges[];
} __packed;

struct cxl_cram_trim_out {
	__le32 trim_buffer_rd;
	__le32 trim_buffer_wr;
} __packed;

static unsigned int cxl_cram_trim_max_batch(const struct cxl_cram_ctx *ctx)
{
	unsigned int per_payload;

	per_payload = (ctx->cxl_mbox->payload_size -
		       sizeof(struct cxl_cram_trim_in)) /
		      sizeof(struct cxl_cram_trim_entry);

	return max_t(unsigned int, per_payload, 1);
}

/**
 * cxl_cram_set_trim_limits() - install the device's trim limits
 * @ctx: device context
 * @max_ranges: device's maximum entries per trim command (0 = unknown)
 * @max_pages_per_range: device's maximum pages per entry (0 = unknown)
 *
 * Further capped by the mailbox payload size.
 */
void cxl_cram_set_trim_limits(struct cxl_cram_ctx *ctx,
			      unsigned int max_ranges,
			      unsigned int max_pages_per_range)
{
	unsigned int batch = max_ranges ?: 1;

	batch = min(batch, cxl_cram_trim_max_batch(ctx));

	ctx->max_batch_ranges = max(batch, 1);
	ctx->max_trim_pages_per_range = max_pages_per_range;
}
EXPORT_SYMBOL_NS_GPL(cxl_cram_set_trim_limits, "CXL_CRAM");

/**
 * cxl_cram_std_trim_batch() - submit one batch for trim
 * @ctx: device context
 * @opcode: the vendor's trim command opcode
 * @ranges: trim spans
 * @nr_ranges: number of entries; must be within the installed limits
 */
int cxl_cram_std_trim_batch(struct cxl_cram_ctx *ctx, u16 opcode,
			    const struct cram_trim_range *ranges,
			    unsigned int nr_ranges)
{
	struct cxl_cram_trim_in *hdr;
	struct cxl_cram_trim_out out;
	size_t payload_len;
	unsigned int i;
	int rc;

	if (!nr_ranges || nr_ranges > ctx->max_batch_ranges)
		return -EINVAL;

	if (ctx->max_trim_pages_per_range)
		for (i = 0; i < nr_ranges; i++)
			if (ranges[i].nr_pages >
			    ctx->max_trim_pages_per_range)
				return -EINVAL;

	payload_len = sizeof(*hdr) + nr_ranges * sizeof(hdr->ranges[0]);
	hdr = kzalloc(payload_len, GFP_KERNEL);
	if (!hdr)
		return -ENOMEM;

	hdr->num_trims = cpu_to_le16(nr_ranges);
	for (i = 0; i < nr_ranges; i++) {
		hdr->ranges[i].page_addr =
			cpu_to_le64((u64)ranges[i].start_pfn << PAGE_SHIFT);
		hdr->ranges[i].opcode = cpu_to_le32(opcode);
		hdr->ranges[i].num_pages = cpu_to_le32(ranges[i].nr_pages);
	}

	rc = cxl_cram_mbox(ctx, opcode, hdr, payload_len, &out,
			   sizeof(out), sizeof(out));
	kfree(hdr);
	if (!rc) {
		WRITE_ONCE(ctx->last_trim_rd, le32_to_cpu(out.trim_buffer_rd));
		WRITE_ONCE(ctx->last_trim_wr, le32_to_cpu(out.trim_buffer_wr));
	}

	return rc;
}
EXPORT_SYMBOL_NS_GPL(cxl_cram_std_trim_batch, "CXL_CRAM");
