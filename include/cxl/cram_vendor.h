/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Registration API for CRAM device vendor drivers.
 *
 * A vendor registers device-specific callbacks by PCI vendor:device ID.
 * The core creates the per-device context and dispatches to the callbacks.
 * Vendor code uses only this header, not the core's private header.
 */

#ifndef _CXL_CRAM_VENDOR_H
#define _CXL_CRAM_VENDOR_H

#include <linux/types.h>
#include <linux/range.h>

struct cxl_cram_ctx;
struct device;
struct module;

/**
 * struct cram_trim_range - one contiguous span to trim, in kernel pfns
 * @start_pfn: first pfn of the span
 * @nr_pages: length of the span in pages
 */
struct cram_trim_range {
	unsigned long	start_pfn;
	unsigned int	nr_pages;
};

/**
 * struct cxl_cram_vendor_ops - vendor callbacks for one device
 * @owner: module owning these ops
 * @name: vendor name
 * @vendor_id: PCI vendor ID of the endpoint
 * @device_id: PCI device ID of the endpoint
 * @probe: bind to the device and return a vendor cookie
 * @remove: optional; free the vendor cookie
 * @trim_batch: optional; submit one trim command for @nr_ranges spans
 * @trim_status: optional; report trim-buffer read/write indices
 * @query_capacity: required; free backing in 4KB pages, 0 if unknown
 * @query_zratio: optional; runtime compression ratio, 0 if unknown
 * @query_zratio_configured: optional; configured compression ratio
 */
struct cxl_cram_vendor_ops {
	struct module *owner;
	const char *name;
	u16 vendor_id;
	u16 device_id;

	int (*probe)(struct cxl_cram_ctx *ctx, void **vendor_data);
	void (*remove)(void *vendor_data);

	int (*trim_batch)(void *vendor_data,
			  const struct cram_trim_range *ranges,
			  unsigned int nr_ranges);
	int (*trim_status)(void *vendor_data, u32 *rd, u32 *wr);

	u64 (*query_capacity)(void *vendor_data);
	u64 (*query_zratio)(void *vendor_data);
	u64 (*query_zratio_configured)(void *vendor_data);
};

int cxl_cram_vendor_register(const struct cxl_cram_vendor_ops *ops);
void cxl_cram_vendor_unregister(const struct cxl_cram_vendor_ops *ops);

/* Execute one mailbox command on the bound device. */
int cxl_cram_mbox(struct cxl_cram_ctx *ctx, u16 opcode,
		  const void *in, size_t size_in,
		  void *out, size_t size_out, size_t min_out);

struct device *cxl_cram_dev(struct cxl_cram_ctx *ctx);
int cxl_cram_nid(struct cxl_cram_ctx *ctx);
struct range cxl_cram_range(struct cxl_cram_ctx *ctx);
void cxl_cram_set_trim_limits(struct cxl_cram_ctx *ctx,
			      unsigned int max_ranges,
			      unsigned int max_pages_per_range);
int cxl_cram_std_trim_batch(struct cxl_cram_ctx *ctx, u16 opcode,
			    const struct cram_trim_range *ranges,
			    unsigned int nr_ranges);

#endif /* _CXL_CRAM_VENDOR_H */
