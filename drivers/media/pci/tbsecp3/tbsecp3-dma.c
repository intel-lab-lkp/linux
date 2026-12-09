// SPDX-License-Identifier: GPL-2.0-only
/*
 * TBS ECP3 FPGA based PCIe cards driver: DMA
 *
 * Based on the out-of-tree tbsecp3 driver by Luis Alves and Turbosight
 * Technologies, and the TBS6812 driver by otya.
 */

#include <linux/dma-mapping.h>
#include <linux/interrupt.h>

#include "tbsecp3.h"

#define TBSECP3_DMA_RING_SIZE	(TBSECP3_DMA_BUFFERS * TBSECP3_DMA_BUFFER_SIZE)

/*
 * The buffers hold the byte stream output by the demodulator, which is not
 * known to be aligned to the TS packets: the original driver did not use its
 * sync byte search for this card.
 */
static void tbsecp3_dma_feed(struct tbsecp3_adapter *adap, const u8 *data)
{
	/*
	 * The frontend thread updates stream_type when the demodulator locks.
	 * A buffer received while it changes belongs to the previous or to the
	 * new stream, both are acceptable as the stream changes anyway.
	 */
	if (READ_ONCE(adap->fe->dtv_property_cache.stream_type) ==
	    FE_STREAM_TYPE_TLV)
		dvb_dmx_swfilter_raw(&adap->demux, data,
				     TBSECP3_DMA_BUFFER_SIZE);
	else
		dvb_dmx_swfilter(&adap->demux, data, TBSECP3_DMA_BUFFER_SIZE);
}

static void tbsecp3_dma_work(struct work_struct *work)
{
	struct tbsecp3_adapter *adap = from_work(adap, work, bh_work);
	struct tbsecp3_dev *dev = adap->dev;
	u32 read_buffer, next_buffer;

	spin_lock(&adap->lock);

	if (!adap->dma.running)
		goto unlock;

	next_buffer = (tbsecp3_read(dev, adap->dma.base, TBSECP3_DMA_STAT) -
		       TBSECP3_DMA_PRE_BUFFERS + 1) &
		      (TBSECP3_DMA_BUFFERS - 1);

	if (adap->dma.cnt < TBSECP3_DMA_PRE_BUFFERS) {
		adap->dma.cnt++;
	} else {
		read_buffer = adap->dma.next_buffer;

		while (read_buffer != next_buffer) {
			tbsecp3_dma_feed(adap, adap->dma.buf +
					 read_buffer * TBSECP3_DMA_BUFFER_SIZE);
			read_buffer = (read_buffer + 1) &
				      (TBSECP3_DMA_BUFFERS - 1);
		}
	}

	adap->dma.next_buffer = next_buffer;

unlock:
	spin_unlock(&adap->lock);
}

/* Called with adap->lock held */
static void tbsecp3_dma_start_hw(struct tbsecp3_adapter *adap)
{
	struct tbsecp3_dev *dev = adap->dev;

	adap->dma.cnt = 0;
	adap->dma.next_buffer = 0;
	tbsecp3_read(dev, adap->dma.base, TBSECP3_DMA_STAT);
	tbsecp3_write(dev, TBSECP3_INT_BASE, TBSECP3_DMA_IE(adap->nr), 1);
	tbsecp3_write(dev, adap->dma.base, TBSECP3_DMA_EN, 1);
	WRITE_ONCE(adap->dma.running, true);
}

/* Called with adap->lock held */
static void tbsecp3_dma_stop_hw(struct tbsecp3_adapter *adap)
{
	struct tbsecp3_dev *dev = adap->dev;

	WRITE_ONCE(adap->dma.running, false);
	tbsecp3_read(dev, adap->dma.base, TBSECP3_DMA_STAT);
	tbsecp3_write(dev, TBSECP3_INT_BASE, TBSECP3_DMA_IE(adap->nr), 0);
	tbsecp3_write(dev, adap->dma.base, TBSECP3_DMA_EN, 0);
}

/* Wait until the interrupt handler and the BH work are done with the channel */
static void tbsecp3_dma_sync(struct tbsecp3_adapter *adap)
{
	synchronize_irq(adap->dev->irq);
	cancel_work_sync(&adap->bh_work);
}

void tbsecp3_dma_enable(struct tbsecp3_adapter *adap)
{
	spin_lock_irq(&adap->lock);
	adap->dma.wanted = true;
	if (!adap->dma.stopped)
		tbsecp3_dma_start_hw(adap);
	spin_unlock_irq(&adap->lock);
}

void tbsecp3_dma_disable(struct tbsecp3_adapter *adap)
{
	spin_lock_irq(&adap->lock);
	adap->dma.wanted = false;
	tbsecp3_dma_stop_hw(adap);
	spin_unlock_irq(&adap->lock);

	tbsecp3_dma_sync(adap);
}

void tbsecp3_dma_suspend(struct tbsecp3_dev *dev)
{
	struct tbsecp3_adapter *adap;
	unsigned int i;

	for (i = 0; i < TBSECP3_ADAPTERS; i++) {
		adap = &dev->adapter[i];

		spin_lock_irq(&adap->lock);
		tbsecp3_dma_stop_hw(adap);
		spin_unlock_irq(&adap->lock);

		tbsecp3_dma_sync(adap);
	}
}

void tbsecp3_dma_resume(struct tbsecp3_dev *dev)
{
	struct tbsecp3_adapter *adap;
	unsigned int i;

	tbsecp3_dma_reg_init(dev);

	for (i = 0; i < TBSECP3_ADAPTERS; i++) {
		adap = &dev->adapter[i];

		spin_lock_irq(&adap->lock);
		if (adap->dma.wanted && !adap->dma.stopped)
			tbsecp3_dma_start_hw(adap);
		spin_unlock_irq(&adap->lock);
	}
}

/* Stop all the channels for good, before the device goes away */
void tbsecp3_dma_stop(struct tbsecp3_dev *dev)
{
	struct tbsecp3_adapter *adap;
	unsigned int i;

	for (i = 0; i < TBSECP3_ADAPTERS; i++) {
		adap = &dev->adapter[i];

		spin_lock_irq(&adap->lock);
		adap->dma.stopped = true;
		tbsecp3_dma_stop_hw(adap);
		spin_unlock_irq(&adap->lock);

		tbsecp3_dma_sync(adap);
	}
}

void tbsecp3_dma_reg_init(struct tbsecp3_dev *dev)
{
	struct tbsecp3_adapter *adap;
	unsigned int i;

	for (i = 0; i < TBSECP3_ADAPTERS; i++) {
		adap = &dev->adapter[i];

		tbsecp3_write(dev, adap->dma.base, TBSECP3_DMA_EN, 0);
		tbsecp3_write(dev, adap->dma.base, TBSECP3_DMA_TLV_UNK, 0);
		/* The DMA address is 32-bit, see the DMA mask */
		tbsecp3_write(dev, adap->dma.base, TBSECP3_DMA_ADDRH, 0);
		tbsecp3_write(dev, adap->dma.base, TBSECP3_DMA_ADDRL,
			      lower_32_bits(adap->dma.dma_addr));
		tbsecp3_write(dev, adap->dma.base, TBSECP3_DMA_TSIZE,
			      TBSECP3_DMA_RING_SIZE);
		tbsecp3_write(dev, adap->dma.base, TBSECP3_DMA_BSIZE,
			      TBSECP3_DMA_BUFFER_SIZE);
	}
}

int tbsecp3_dma_init(struct tbsecp3_dev *dev)
{
	struct device *pdev = &dev->pci_dev->dev;
	struct tbsecp3_adapter *adap;
	unsigned int i;

	for (i = 0; i < TBSECP3_ADAPTERS; i++) {
		adap = &dev->adapter[i];

		adap->dma.buf = dmam_alloc_coherent(pdev, TBSECP3_DMA_RING_SIZE,
						    &adap->dma.dma_addr,
						    GFP_KERNEL);
		if (!adap->dma.buf)
			return -ENOMEM;

		adap->dma.base = TBSECP3_DMA_BASE(adap->nr);
		spin_lock_init(&adap->lock);
		INIT_WORK(&adap->bh_work, tbsecp3_dma_work);
	}

	tbsecp3_dma_reg_init(dev);

	return 0;
}
