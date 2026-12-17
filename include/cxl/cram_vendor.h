/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Registration API for CRAM device vendor drivers.
 *
 * A vendor registers device-specific callbacks by PCI vendor:device ID.
 */

#ifndef _CXL_CRAM_VENDOR_H
#define _CXL_CRAM_VENDOR_H

#include <linux/types.h>

struct cxl_cram_ctx;
struct module;

/**
 * struct cxl_cram_vendor_ops - vendor callbacks for one device
 * @owner: module owning these ops
 * @name: vendor name
 * @vendor_id: PCI vendor ID of the endpoint
 * @device_id: PCI device ID of the endpoint
 * @probe: bind to the device and return a vendor cookie
 * @remove: optional; free the vendor cookie
 * @query_capacity: required; free backing in 4KB pages, 0 if unknown
 */
struct cxl_cram_vendor_ops {
	struct module *owner;
	const char *name;
	u16 vendor_id;
	u16 device_id;

	int (*probe)(struct cxl_cram_ctx *ctx, void **vendor_data);
	void (*remove)(void *vendor_data);
	u64 (*query_capacity)(void *vendor_data);
};

int cxl_cram_vendor_register(const struct cxl_cram_vendor_ops *ops);
void cxl_cram_vendor_unregister(const struct cxl_cram_vendor_ops *ops);

/* Execute one mailbox command on the bound device. */
int cxl_cram_mbox(struct cxl_cram_ctx *ctx, u16 opcode,
		  const void *in, size_t size_in,
		  void *out, size_t size_out, size_t min_out);

#endif /* _CXL_CRAM_VENDOR_H */
