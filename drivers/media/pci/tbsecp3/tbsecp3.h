/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * TBS ECP3 FPGA based PCIe cards driver
 *
 * Based on the out-of-tree tbsecp3 driver by Luis Alves and Turbosight
 * Technologies, and the TBS6812 driver by otya.
 */

#ifndef _TBSECP3_H_
#define _TBSECP3_H_

#include <linux/completion.h>
#include <linux/i2c.h>
#include <linux/io.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/workqueue.h>

#include <media/dmxdev.h>
#include <media/dvb_demux.h>
#include <media/dvb_frontend.h>
#include <media/dvb_net.h>
#include <media/dvbdev.h>

#include "tbsecp3-regs.h"

#define TBSECP3_NAME		"Turbosight TBS 6812 (Dual ISDB-T/S/S3)"

/*
 * Adapter n uses the DMA channel n and the I2C bus n. The FPGA has four I2C
 * masters, of which the TBS6812 only uses the first two.
 */
#define TBSECP3_ADAPTERS	2
#define TBSECP3_I2C_BUSES	2

/*
 * Each DMA channel writes into a ring of TBSECP3_DMA_BUFFERS buffers of
 * TBSECP3_DMA_BUFFER_SIZE bytes, and raises an interrupt each time it
 * has filled one.
 */
#define TBSECP3_DMA_BUFFERS	16
#define TBSECP3_DMA_PRE_BUFFERS	2
#define TBSECP3_DMA_BUFFER_SIZE	(128 * 188)

struct tbsecp3_dev;

struct tbsecp3_i2c {
	struct tbsecp3_dev *dev;
	unsigned int nr;
	u32 base;

	struct i2c_adapter i2c_adap;
	/* serializes transfers on the bus */
	struct mutex lock;
	struct completion done;
};

struct tbsecp3_dma_channel {
	u32 base;
	dma_addr_t dma_addr;
	u8 *buf;
	u8 cnt;
	u8 next_buffer;
	/* the channel and its interrupt are enabled */
	bool running;
	/* the demux has feeds, so the channel is to be running */
	bool wanted;
	/* the device is going away, the channel must not be started */
	bool stopped;
};

struct tbsecp3_adapter {
	unsigned int nr;
	struct tbsecp3_dev *dev;
	struct tbsecp3_i2c *i2c;

	struct dvb_adapter dvb_adapter;
	struct dvb_frontend *fe;
	struct dvb_demux demux;
	struct dmxdev dmxdev;
	struct dvb_net dvbnet;
	struct dmx_frontend fe_hw;
	struct dmx_frontend fe_mem;
	int feeds;

	/* protects the DMA channel state */
	spinlock_t lock;
	struct work_struct bh_work;
	struct tbsecp3_dma_channel dma;
};

struct tbsecp3_dev {
	struct pci_dev *pci_dev;
	void __iomem *lmmio;
	int irq;
	/* the interrupt is being disabled: the handler must not enable it */
	bool irq_stopping;

	struct tbsecp3_adapter adapter[TBSECP3_ADAPTERS];
	struct tbsecp3_i2c i2c_bus[TBSECP3_I2C_BUSES];
};

static inline u32 tbsecp3_read(struct tbsecp3_dev *dev, u32 base, u32 reg)
{
	return readl(dev->lmmio + base + reg);
}

static inline void tbsecp3_write(struct tbsecp3_dev *dev, u32 base, u32 reg,
				 u32 val)
{
	writel(val, dev->lmmio + base + reg);
}

/* tbsecp3-i2c.c */
void tbsecp3_i2c_init(struct tbsecp3_dev *dev);
void tbsecp3_i2c_reg_init(struct tbsecp3_dev *dev);
int tbsecp3_i2c_register(struct tbsecp3_dev *dev);

/* tbsecp3-dma.c */
int tbsecp3_dma_init(struct tbsecp3_dev *dev);
void tbsecp3_dma_reg_init(struct tbsecp3_dev *dev);
void tbsecp3_dma_enable(struct tbsecp3_adapter *adap);
void tbsecp3_dma_disable(struct tbsecp3_adapter *adap);
void tbsecp3_dma_suspend(struct tbsecp3_dev *dev);
void tbsecp3_dma_resume(struct tbsecp3_dev *dev);
void tbsecp3_dma_stop(struct tbsecp3_dev *dev);

/* tbsecp3-dvb.c */
void tbsecp3_reset_demod(struct tbsecp3_adapter *adap);
int tbsecp3_dvb_init(struct tbsecp3_adapter *adap);
void tbsecp3_dvb_exit(struct tbsecp3_adapter *adap);

#endif
