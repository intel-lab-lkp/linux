// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marvell Message Handling Unit
 *
 * Copyright (c) 2023, 2026 Marvell
 */

#define DRIVER_NAME	"marvell-mhu"

#define pr_fmt(fmt)	DRIVER_NAME ": " fmt

#include <linux/device/devres.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/mailbox_controller.h>
#include <linux/pci.h>

#define SCP_INDEX		0x0
#define DEV_AP0			0x2
#define SCP_TO_AP_INTERRUPT	2
#define INT_VECS		3
#define ARBITRARY_VALUE		0xff

#define XCP_TO_DEV_MBOX_RINT_BASE	0x000D1C00
#define XCP_TO_DEV_XCP_MBOX_RINT_BASE	0x000D1C40
#define DEV_TO_XCP_MBOX_BASE		0x000E1000
#define DEV_TO_XCP_MBOX_LINT_BASE	0x000E1C00

#define XCP_ADDR(offt, xcp_core, device_id) \
	((offt) | ((uint64_t)(xcp_core) << 36) | ((uint64_t)(device_id) << 4))

#define DEV_TO_XCP_MBOX_LINT(xcp_core, device_id)  \
	XCP_ADDR(DEV_TO_XCP_MBOX_LINT_BASE, xcp_core, device_id)

/* The transmit interrupt status register */
#define AP0_TO_SCP_MBOX_LINT    DEV_TO_XCP_MBOX_LINT(SCP_INDEX, DEV_AP0)

/*
 * Doorbell-Register: XCP(0..1)_DEV(0..7)_XCP_MBOX
 * Communication data from devices to XCP. When written, sets
 * XCP(0..1)_DEV(0..7)_XCP_MBOX.
 * PS: it doesn't matter what is written into this register,
 * Attempting to writing 'anything' would cause an interrupt
 * to the target!
 */
#define DEV_TO_XCP_MBOX(xcp_core, device_id) \
	XCP_ADDR(DEV_TO_XCP_MBOX_BASE, xcp_core, device_id)

/* AP0-to-SCP doorbell */
#define AP0_TO_SCP_MBOX         DEV_TO_XCP_MBOX(SCP_INDEX, DEV_AP0)

/*  Register offset: Enable interrupt from SCP to AP */
#define XCP_TO_DEV_XCP_MBOX_RINT_ENA_W1S(xcp_core, device_id) \
	XCP_ADDR(XCP_TO_DEV_XCP_MBOX_RINT_BASE, xcp_core, device_id)

#define SCP_TO_AP0_MBOX_RINT_ENA_W1S XCP_TO_DEV_XCP_MBOX_RINT_ENA_W1S(SCP_INDEX, DEV_AP0)

/* Rx interrupt from SCP to Non-secure AP (linux kernel) */
#define XCP_TO_DEV_MBOX_RINT(xcp_core, device_id) \
	XCP_ADDR(XCP_TO_DEV_MBOX_RINT_BASE, xcp_core, device_id)

/* The receive interrupt status register */
#define SCP_TO_AP0_MBOX_RINT  XCP_TO_DEV_MBOX_RINT(SCP_INDEX, DEV_AP0)

struct mrvl_mhu {
	/* SCP link information */
	void __iomem *base; /* tx_reg, rx_reg */
	int irq;
	struct mbox_controller ctrl;
	struct mbox_chan chan;
};

static irqreturn_t mrvl_mhu_rx_interrupt(int irq, void *p)
{
	struct mrvl_mhu *mhu = p;
	u64 val;

	/* Read interrupt status register */
	val = readq_relaxed(mhu->base + SCP_TO_AP0_MBOX_RINT);
	if (!val)
		return IRQ_NONE;

	/* Poke mbox */
	mbox_chan_received_data(&mhu->chan, (void *)&val);

	/* Clear the interrupt */
	writeq_relaxed(1ul, mhu->base + SCP_TO_AP0_MBOX_RINT);

	return IRQ_HANDLED;
}

static int mrvl_mhu_send_data(struct mbox_chan *chan, void *data)
{
	struct mrvl_mhu *mhu = chan->con_priv;
	const u64 doorbell = ARBITRARY_VALUE;

	/* signal SCP */
	writeq(doorbell, mhu->base + AP0_TO_SCP_MBOX);

	return 0;
}

static bool mrvl_mhu_last_tx_done(struct mbox_chan *chan)
{
	struct mrvl_mhu *mhu = chan->con_priv;
	u64 status;

	status = readq(mhu->base + AP0_TO_SCP_MBOX_LINT);

	return status == 0;
}

static int mrvl_mhu_startup(struct mbox_chan *chan)
{
	struct mrvl_mhu *mhu = chan->con_priv;

	/* Enable interrupts only if there is client for data */
	writeq_relaxed(1ul, mhu->base + SCP_TO_AP0_MBOX_RINT_ENA_W1S);

	enable_irq(mhu->irq);

	return 0;
}

static void mrvl_mhu_shutdown(struct mbox_chan *chan)
{
	struct mrvl_mhu *mhu = chan->con_priv;

	/* Could be using SCP_TO_AP0_MBOX_RINT_DIS_W1S if we knew where it was */
	disable_irq(mhu->irq);
}

static const struct mbox_chan_ops mrvl_mhu_chan_ops = {
	.startup = mrvl_mhu_startup,
	.shutdown = mrvl_mhu_shutdown,
	.send_data = mrvl_mhu_send_data,
	.last_tx_done = mrvl_mhu_last_tx_done,
};

static void mrvl_mhu_free_irq_vector(void *pdev)
{
	pci_free_irq_vectors(pdev);
}

static int mrvl_mhu_setup_irq(struct mrvl_mhu *mhu, struct pci_dev *pdev)
{
	struct device *dev = &pdev->dev;
	int ret, nvec;

	nvec = pci_alloc_irq_vectors(pdev, INT_VECS, INT_VECS, PCI_IRQ_MSIX);
	if (nvec < 0)
		return nvec;

	ret = devm_add_action_or_reset(dev, mrvl_mhu_free_irq_vector, pdev);
	if (ret)
		return ret;

	mhu->irq = pci_irq_vector(pdev, SCP_TO_AP_INTERRUPT);
	if (mhu->irq < 0)
		return mhu->irq;

	return devm_request_irq(dev, mhu->irq, mrvl_mhu_rx_interrupt,
				IRQF_NO_AUTOEN, "mvl-mhu", mhu);
}

static const struct of_device_id mrvl_mhu_dt_ids[] = {
	{ .compatible = "pci177d,a067" },
	{ },
};
MODULE_DEVICE_TABLE(of, mrvl_mhu_dt_ids);

#define PCI_DEVICE_ID_CAVIUM_OCTEON_MHU	0xa067
static const struct pci_device_id mrvl_mhu_ids[] = {
	{ PCI_VDEVICE(CAVIUM, PCI_DEVICE_ID_CAVIUM_OCTEON_MHU) },
	{ 0 },
};
MODULE_DEVICE_TABLE(pci, mrvl_mhu_ids);

static int mrvl_mhu_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct device *dev = &pdev->dev;
	struct mrvl_mhu *mhu;
	int ret;

	/* Only support PCI devices with a corresponding OF node. */
	if (!dev->of_node)
		return -ENODEV;
	if (!of_match_node(mrvl_mhu_dt_ids, dev->of_node))
		return -EINVAL;

	mhu = devm_kzalloc(dev, sizeof(*mhu), GFP_KERNEL);
	if (!mhu)
		return -ENOMEM;

	mhu->chan = (struct mbox_chan) {
		.con_priv = mhu,
	};

	mhu->ctrl = (struct mbox_controller){
		.chans = &mhu->chan,
		.num_chans = 1,
		.txdone_poll = true,
		.txpoll_period = 100,
		.ops = &mrvl_mhu_chan_ops,
		.dev = dev,
	};

	ret = pcim_enable_device(pdev);
	if (ret)
		return ret;

	pci_set_master(pdev);

	mhu->base = pcim_iomap_region(pdev, 0, DRIVER_NAME);
	if (IS_ERR(mhu->base))
		return PTR_ERR(mhu->base);

	/* Configure IRQ from SCP to AP */
	ret = mrvl_mhu_setup_irq(mhu, pdev);
	if (ret)
		return ret;

	return devm_mbox_controller_register(dev, &mhu->ctrl);
}

static struct pci_driver mrvl_mhu_driver = {
	.name = DRIVER_NAME,
	.id_table = mrvl_mhu_ids,
	.probe = mrvl_mhu_probe,
	.driver = {
		.name = DRIVER_NAME,
		.of_match_table = mrvl_mhu_dt_ids,
	},
};
module_pci_driver(mrvl_mhu_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Marvell Message Handling Unit");
MODULE_AUTHOR("Sujeet Baranwal <sbaranwal@marvell.com>");
MODULE_AUTHOR("George Cherian <gcherian@marvell.com>");
