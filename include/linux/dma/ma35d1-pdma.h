/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Header file for the MA35D1 PDMA Controller driver
 *
 * Copyright (C) 2026 Nuvoton Technology Corp.
 */
#ifndef _MA35D1_PDMA_H
#define _MA35D1_PDMA_H

/**
 * struct ma35d1_peripheral - PDMA peripheral configuration
 * @prescaler: timeout prescaler value
 * @counter: timeout counter value
 *
 * Slave device drivers fill in this structure and pass it via
 * dma_slave_config.peripheral_config/peripheral_size to configure
 * the MA35D1 PDMA engine's per-channel timeout detection block.
 */
struct ma35d1_peripheral {
	unsigned int prescaler;
	unsigned int counter;
};

#endif /* _MA35D1_PDMA_H */
