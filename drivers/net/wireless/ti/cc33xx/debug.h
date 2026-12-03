/* SPDX-License-Identifier: GPL-2.0-only
 *
 * Copyright (C) 2022-2026 Texas Instruments Incorporated - https://www.ti.com/
 */

#ifndef __DEBUG_H__
#define __DEBUG_H__

#define DRIVER_NAME "cc33xx"
#define DRIVER_PREFIX DRIVER_NAME ": "

enum {
	DEBUG_NONE		= 0,
	DEBUG_IRQ		= BIT(0),
	DEBUG_SPI		= BIT(1),
	DEBUG_BOOT		= BIT(2),
	DEBUG_CORE_STATUS	= BIT(3),
	DEBUG_TESTMODE		= BIT(4),
	DEBUG_EVENT		= BIT(5),
	DEBUG_TX		= BIT(6),
	DEBUG_RX		= BIT(7),
	DEBUG_SCAN		= BIT(8),
	DEBUG_CRYPT		= BIT(9),
	DEBUG_PSM		= BIT(10),
	DEBUG_MAC80211		= BIT(11),
	DEBUG_CMD		= BIT(12),
	DEBUG_ACX		= BIT(13),
	DEBUG_SDIO		= BIT(14),
	DEBUG_FILTERS		= BIT(15),
	DEBUG_ADHOC		= BIT(16),
	DEBUG_AP		= BIT(17),
	DEBUG_PROBE		= BIT(18),
	DEBUG_IO		= BIT(19),
	DEBUG_MASTER		= DEBUG_AP,
	DEBUG_CC33XX		= BIT(20),
	DEBUG_ALL		= GENMASK(31, 0),
	DEBUG_NO_DATAPATH = (DEBUG_ALL & ~DEBUG_IRQ & ~DEBUG_TX & ~DEBUG_RX & ~DEBUG_CORE_STATUS),
};

extern u32 cc33xx_debug_level;

#define DEBUG_DUMP_LIMIT 1024

#define cc33xx_debug(dev, level, fmt, arg...) \
	do { \
		if (unlikely((level) & cc33xx_debug_level)) \
			dev_dbg(dev, fmt, ##arg); \
	} while (0)

#define cc33xx_dump(level, prefix, buf, len)					\
	do {									\
		if ((level) & cc33xx_debug_level)				\
			print_hex_dump_debug(DRIVER_PREFIX prefix,		\
					DUMP_PREFIX_OFFSET, 16, 1,		\
					buf,					\
					min_t(size_t, len, DEBUG_DUMP_LIMIT),	\
					0);					\
	} while (0)

#define cc33xx_dump_ascii(level, prefix, buf, len)				\
	do {									\
		if ((level) & cc33xx_debug_level)				\
			print_hex_dump_debug(DRIVER_PREFIX prefix,		\
					DUMP_PREFIX_OFFSET, 16, 1,		\
					buf,					\
					min_t(size_t, len, DEBUG_DUMP_LIMIT),	\
					true);					\
	} while (0)

#endif /* __DEBUG_H__ */
