// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marvell Message Handling Unit
 *
 * Copyright (c) 2023, 2026 Marvell
 */

#define DRIVER_NAME	"marvell-mhu"

#define pr_fmt(fmt)	DRIVER_NAME ": " fmt

#include <linux/pci.h>
#include <linux/acpi.h>
#include <linux/mailbox_controller.h>

#define BAR0		0
#define SCP_INDEX	0x0
#define DEV_AP0		0x2
#define SCP_TO_AP_INTERRUPT	2
#define INT_VECS_MIN	0
#define INT_VECS_MAX	3

#define XCPX_DEVY_XCP_MBOX_LINT_OFFSET	0x000E1C00
#define XCP_TO_DEV_XCP_MBOX_LINT(xcp_core, device_id)  \
	(XCPX_DEVY_XCP_MBOX_LINT_OFFSET | \
	((uint64_t)(xcp_core) << 36) | \
	((uint64_t)(device_id) << 4))

#define AP0_TO_SCP_MBOX_LINT    XCP_TO_DEV_XCP_MBOX_LINT(SCP_INDEX, DEV_AP0)

/*
 * Doorbell-Register: XCP(0..1)_DEV(0..7)_XCP_MBOX
 * Communication data from devices to XCP. When written, sets
 * XCP(0..1)_DEV(0..7)_XCP_MBOX.
 * PS: it doesn't matter what is written into this register,
 * Attempting to writing 'anything' would cause an interrupt
 * to the target!
 */

#define XCPX_DEVY_XCP_MBOX_OFFSET	0x000E1000
#define XCP_TO_DEV_XCP_MBOX(xcp_core, device_id) \
	(XCPX_DEVY_XCP_MBOX_OFFSET | \
	((uint64_t)(xcp_core) << 36) | \
	((uint64_t)(device_id) << 4))

/* AP0-to-SCP doorbell */
#define AP0_TO_SCP_MBOX         XCP_TO_DEV_XCP_MBOX(SCP_INDEX, DEV_AP0)

/*  Register offset: Enable interrupt from SCP to AP */
#define XCP0_XCP_DEV0_MBOX_RINT_ENA_W1S	0x000D1C40
#define XCP0_XCP_DEV1_MBOX_RINT_ENA_W1S	0x000D1C50
#define XCP0_XCP_DEV2_MBOX_RINT_ENA_W1S	0x000D1C60
#define XCP0_XCP_DEV3_MBOX_RINT_ENA_W1S	0x000D1C70

/* Rx interrupt from SCP to Non-secure AP (linux kernel) */
#define XCPX_XCP_DEVY_MBOX_RINT_OFFSET 0x000D1C00
#define XCPX_XCP_DEVY_MBOX_RINT(xcp_core, device_id) \
	(XCPX_XCP_DEVY_MBOX_RINT_OFFSET | \
	((uint64_t)(xcp_core) << 36) | \
	((uint64_t)(device_id) << 4))

/* The interrupt status register */
#define SCP_TO_AP0_MBOX_RINT  XCPX_XCP_DEVY_MBOX_RINT(SCP_INDEX, DEV_AP0)

#define XCPX_XCP_DEVY_MBOX_RINT_OFFSET	0x000D1C00
#define XCPX_XCP_DEVY_MBOX_RINT(xcp_core, device_id) \
	(XCPX_XCP_DEVY_MBOX_RINT_OFFSET | \
	((uint64_t)(xcp_core) << 36) | \
	((uint64_t)(device_id) << 4))

#define SCP_TO_AP0_MBOX_RINT  XCPX_XCP_DEVY_MBOX_RINT(SCP_INDEX, DEV_AP0)
#define SCP_TO_DEV0 XCPX_XCP_DEVY_MBOX_RINT(0, 0)
#define SCP_TO_DEV1 XCPX_XCP_DEVY_MBOX_RINT(0, 1)
#define SCP_TO_DEV2 XCPX_XCP_DEVY_MBOX_RINT(0, 2)
#define SCP_TO_DEV3 XCPX_XCP_DEVY_MBOX_RINT(0, 3)

struct mrvl_mhu {
	/* SCP link information */
	void __iomem *base; /* tx_reg, rx_reg */

	struct mbox_controller ctrl;
	struct mbox_chan chan;
};

static irqreturn_t mrvl_mhu_rx_interrupt(int irq, void *p)
{
	struct mrvl_mhu *mhu = p;
	u64 val;

	/* Read interrupt status register */
	val = readq_relaxed(mhu->base + SCP_TO_AP0_MBOX_RINT);
	if (val) {
		/* Clear the interrupt : Write on clear */
		writeq_relaxed(1ul, mhu->base + SCP_TO_AP0_MBOX_RINT);
		/* Poke mbox */
		mbox_chan_received_data(&mhu->chan, (void *)&val);
		return IRQ_HANDLED;
	}

	return IRQ_NONE;
}

static int mrvl_mhu_send_data(struct mbox_chan *chan, void *data)
{
	const u64 doorbell = 0xff;  /* Arbitrary value, SCP requires a value */
	struct mrvl_mhu *mhu = chan->con_priv;

	/* signal SCP */
	iowrite64(doorbell, mhu->base + AP0_TO_SCP_MBOX);

	return 0;
}

static bool mrvl_mhu_last_tx_done(struct mbox_chan *chan)
{
	struct mrvl_mhu *mhu = chan->con_priv;
	u64 status;

	status = ioread64(mhu->base + XCPX_XCP_DEVY_MBOX_RINT(0, 2));

	return status != 0;
}

static int mrvl_mhu_startup(struct mbox_chan *chan)
{
	struct mrvl_mhu *mhu = chan->con_priv;

	/* Enable interrupts only if there is client for data */
	writeq_relaxed(1ul, mhu->base + XCP0_XCP_DEV2_MBOX_RINT_ENA_W1S);

	return 0;
}

/* Define operations related to mbox */
static const struct mbox_chan_ops mrvl_mhu_chan_ops = {
	.startup = mrvl_mhu_startup,
	.send_data = mrvl_mhu_send_data,
	.last_tx_done = mrvl_mhu_last_tx_done,
};

static int mrvl_mhu_setup_irq(struct pci_dev *pdev)
{
	struct device *dev;
	struct mrvl_mhu *mhu;
	int irq, ret, nvec;

	mhu = pci_get_drvdata(pdev);
	dev = &pdev->dev;

	nvec = pci_alloc_irq_vectors(pdev, INT_VECS_MIN, INT_VECS_MAX, PCI_IRQ_MSIX);
	if (nvec < 0)
		return nvec;

	irq = pci_irq_vector(pdev, SCP_TO_AP_INTERRUPT);
	if (irq < 0) {
		ret = irq;
		goto irq_err;
	}

	ret = devm_request_irq(dev, irq, mrvl_mhu_rx_interrupt,
			       0, "mvl-mhu", mhu);
	if (ret)
		goto irq_err;

	return 0;

irq_err:
	pci_free_irq_vectors(pdev);

	return ret;
}

static const struct of_device_id mrvl_mhu_dt_ids[] = {
	{ .compatible = "marvell,octeontx-mhu" },
	{ .compatible = "marvell,octeontx2-mhu" },
	{ .compatible = "marvell,cn10-mhu" },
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

	pci_set_drvdata(pdev, mhu);
	ret = pcim_enable_device(pdev);
	if (ret)
		return ret;

	ret = pcim_request_region(pdev, BAR0, DRIVER_NAME);
	if (ret)
		return ret;

	mhu->base = pcim_iomap(pdev, BAR0, pci_resource_len(pdev, BAR0));
	if (!mhu->base)
		return -EINVAL;

	/* Configure IRQ from SCP to AP */
	ret = mrvl_mhu_setup_irq(pdev);
	if (ret)
		return ret;

	ret = mbox_controller_register(&mhu->ctrl);
	if (ret) {
		pci_free_irq_vectors(pdev);
		return ret;
	}

	return 0;
}

static void mrvl_mhu_remove(struct pci_dev *pdev)
{
	struct mrvl_mhu *mhu = pci_get_drvdata(pdev);

	mbox_controller_unregister(&mhu->ctrl);
	pci_free_irq_vectors(pdev);
}

static struct pci_driver mrvl_mhu_driver = {
	.name = DRIVER_NAME,
	.id_table = mrvl_mhu_ids,
	.probe = mrvl_mhu_probe,
	.remove = mrvl_mhu_remove,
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
