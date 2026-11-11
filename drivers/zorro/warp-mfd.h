/* SPDX-License-Identifier: GPL-2.0 */
/*
 * CS-Lab Warp - board window layout
 *
 * Copyright 2026 Paolo Pisati <p.pisati@gmail.com>
 */

#ifndef _WARP_MFD_H
#define _WARP_MFD_H

/* Offsets from the start of the board's Zorro window. */
#define WARP_OFFSET_DPREG_CR	0x1000	/* dual-port interrupt control reg */
#define WARP_OFFSET_DPRAM	0x2000	/* dual-port RAM */
#define WARP_OFFSET_ATA		0x6000	/* on-board IDE interface */

#define WARP_DPRAM_SIZE		0x2000
#define WARP_ATA_SIZE		0x1800

#endif /* _WARP_MFD_H */
