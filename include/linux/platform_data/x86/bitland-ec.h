/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Bitland embedded controller RAM access, shared by the bitland-ec platform
 * driver and its hwmon auxiliary driver.
 *
 * The EC's ports 0x62/0x66 command handler implements two vendor commands
 * that reach its internal RAM outside the ACPI EC address space:
 *
 *   0x92 hi lo       -> returns the EC RAM byte at hi:lo
 *   0x93 hi lo data  -> writes data to EC RAM hi:lo
 *
 * Each access is a single ec_transaction(), which the ACPI EC driver
 * serializes; multi-step sequences need their own locking.
 */

#ifndef __PLATFORM_DATA_X86_BITLAND_EC_H
#define __PLATFORM_DATA_X86_BITLAND_EC_H

#include <linux/acpi.h>
#include <linux/compiler_attributes.h>
#include <linux/types.h>

#include <asm/byteorder.h>

#define BITLAND_EC_CMD_RAM_READ		0x92
#define BITLAND_EC_CMD_RAM_WRITE	0x93

/* Auxiliary device created by bitland-ec for its fans: "bitland_ec.fan" */
#define BITLAND_EC_AUX_FAN		"fan"

struct bitland_ec_ram_write {
	__be16 addr;
	u8 val;
} __packed;

static inline int bitland_ec_read(u16 addr, u8 *val)
{
	const __be16 wdata = cpu_to_be16(addr);

	return ec_transaction(BITLAND_EC_CMD_RAM_READ, (const u8 *)&wdata,
			      sizeof(wdata), val, sizeof(*val));
}

static inline int bitland_ec_write(u16 addr, u8 val)
{
	const struct bitland_ec_ram_write wdata = {
		.addr = cpu_to_be16(addr),
		.val = val,
	};

	return ec_transaction(BITLAND_EC_CMD_RAM_WRITE, (const u8 *)&wdata,
			      sizeof(wdata), NULL, 0);
}

#endif /* __PLATFORM_DATA_X86_BITLAND_EC_H */
