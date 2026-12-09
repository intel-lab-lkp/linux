/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * TBS ECP3 FPGA based PCIe cards driver: register map
 *
 * Based on the out-of-tree tbsecp3 driver by Luis Alves and Turbosight
 * Technologies, and the TBS6812 driver by otya.
 */

#ifndef _TBSECP3_REGS_H_
#define _TBSECP3_REGS_H_

#include <linux/bits.h>

/* GPIO */
#define TBSECP3_GPIO_BASE	0x0000

/* I2C */
#define TBSECP3_I2C_BASE(_n)	(0x4000 + 0x1000 * (_n))
#define TBSECP3_I2C_STAT	0x0000
#define TBSECP3_I2C_CTRL	0x0000
#define TBSECP3_I2C_DATA	0x0004
#define TBSECP3_I2C_BAUD	0x0008

#define TBSECP3_I2C_CTRL_SIZE	GENMASK(3, 0)
#define TBSECP3_I2C_CTRL_STOP	BIT(6)
#define TBSECP3_I2C_CTRL_START	BIT(7)
#define TBSECP3_I2C_CTRL_READ	BIT(8)
#define TBSECP3_I2C_CTRL_ADDR	GENMASK(15, 9)
#define TBSECP3_I2C_CTRL_DATA0	GENMASK(23, 16)
#define TBSECP3_I2C_CTRL_DATA1	GENMASK(31, 24)

#define TBSECP3_I2C_STAT_NACK	BIT(2)

/* DMA, for the channels 0 to 3 */
#define TBSECP3_DMA_BASE(_n)	(0x8000 + 0x1000 * (_n))
#define TBSECP3_DMA_STAT	0x0000
#define TBSECP3_DMA_EN		0x0000
#define TBSECP3_DMA_TSIZE	0x0004
#define TBSECP3_DMA_ADDRH	0x0008
#define TBSECP3_DMA_ADDRL	0x000c
#define TBSECP3_DMA_BSIZE	0x0010
/* Unknown; cleared by the original driver for the TBS6812 */
#define TBSECP3_DMA_TLV_UNK	0x0014

/* Interrupts */
#define TBSECP3_INT_BASE	0xc000
#define TBSECP3_INT_STAT	0x0000
#define TBSECP3_INT_EN		0x0004
#define TBSECP3_I2C_IE(_n)	(0x0008 + 4 * (_n))
#define TBSECP3_DMA_IE(_n)	(0x0018 + 4 * (_n))
#define TBSECP3_I2C_IF(_n)	(0x0001 << (_n))
#define TBSECP3_DMA_IF(_n)	(0x0010 << (_n))

#endif
