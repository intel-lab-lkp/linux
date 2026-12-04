/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __CROS_EC_LPC_PROTO_H
#define __CROS_EC_LPC_PROTO_H

#include <linux/types.h>

struct cros_ec_device;
struct cros_ec_command;

/**
 * struct cros_ec_lpc_io - byte access to an LPC-style EC interface
 * @read: Read bytes, returning their checksum or a negative error.
 * @write: Write bytes, returning their checksum or a negative error.
 */
struct cros_ec_lpc_io {
	int (*read)(struct cros_ec_device *ec, unsigned int offset,
		    unsigned int length, u8 *dest);
	int (*write)(struct cros_ec_device *ec, unsigned int offset,
		     unsigned int length, const u8 *src);
};

int cros_ec_lpc_pkt_xfer(struct cros_ec_device *ec,
			 const struct cros_ec_lpc_io *io,
			 struct cros_ec_command *msg);
int cros_ec_lpc_cmd_xfer(struct cros_ec_device *ec,
			 const struct cros_ec_lpc_io *io,
			 struct cros_ec_command *msg);
int cros_ec_lpc_readmem(struct cros_ec_device *ec,
			const struct cros_ec_lpc_io *io, unsigned int memmap_base,
			unsigned int offset, unsigned int bytes, void *dest);

#endif /* __CROS_EC_LPC_PROTO_H */
