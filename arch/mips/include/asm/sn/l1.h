/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Entry points into the SGI L1 system controller driver.
 *
 * Copyright (C) 2026 Imre Kaloz <kaloz@kernel.org>
 */
#ifndef __ASM_SN_L1_H
#define __ASM_SN_L1_H

#include <linux/bits.h>
#include <linux/types.h>

/*
 * Front-panel LEDs of a Fuel or a deskside Tezro. ON and BLINK switch off
 * every LED outside the mask; OFF switches off only the masked ones.
 */
#define L1_LED_RED		BIT(0)
#define L1_LED_WHITE		BIT(1)

#define L1_LED_ON		0
#define L1_LED_OFF		1
#define L1_LED_BLINK		2

#define L1_DISPLAY_WIDTH	16

int l1_exec_command(const char *cmd);
const char * const *l1_read_board_partnums(void);
int l1_read_brick_type(void);
int l1_set_leds(unsigned int mask, unsigned int state);
int l1_set_display(const char *text);

#endif /* __ASM_SN_L1_H */
