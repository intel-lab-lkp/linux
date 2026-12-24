// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2024, Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <linux/bitops.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/mailbox_controller.h>
#include <linux/module.h>
#include <linux/platform_device.h>

#include <dt-bindings/mailbox/qcom-cpucp.h>

#define APSS_CPUCP_MBOX_CMD_OFF			0x4

/* Tx Registers */
#define APSS_CPUCP_TX_MBOX_CMD(i)		(0x100 + ((i) * 8))

/* Rx Registers */
#define APSS_CPUCP_RX_MBOX_CMD(i)		(0x100 + ((i) * 8))
#define APSS_CPUCP_RX_MBOX_MAP			0x4000
#define APSS_CPUCP_RX_MBOX_STAT			0x4400
#define APSS_CPUCP_RX_MBOX_CLEAR		0x4800
#define APSS_CPUCP_RX_MBOX_EN			0x4c00
#define APSS_CPUCP_RX_MBOX_CMD_MASK		GENMASK_ULL(63, 0)

#define MAX_SUPPORTED_CHANNELS 64

/**
 * struct qcom_cpucp_mbox_data - Per-hardware mailbox configuration data
 * @num_chans:			Number of IPC channels supported by this hardware
 */
struct qcom_cpucp_mbox_data {
	int num_chans;
};

struct qcom_cpucp_mbox;

/**
 * struct qcom_cpucp_mbox_controller - Per controller data
 * @parent: Parent mailbox driver
 * @chans: Mailbox channels
 * @mbox: Mailbox controller
 * @chan_mask: Mask of active channels
 * @tx_base: CPUCP TX register base
 * @rx_base: Shared CPUCP RX register base
 */
struct qcom_cpucp_mbox_controller {
	struct qcom_cpucp_mbox *parent;
	struct mbox_chan *chans;
	struct mbox_controller mbox;
	u64 chan_mask;
	void __iomem *tx_base;
	void __iomem *rx_base;
};

/**
 * struct qcom_cpucp_mbox - Main mailbox driver
 * @num_controllers: Number of TX-region controllers
 * @controllers: Per-TX-region controller data
 * @chan_users: Users of each shared RX channel
 * @rx_base: Shared CPUCP RX register base
 * @lock: Protects shared RX channel state
 */
struct qcom_cpucp_mbox {
	u64 num_controllers;
	struct qcom_cpucp_mbox_controller *controllers;
	u64 chan_users[MAX_SUPPORTED_CHANNELS];
	void __iomem *rx_base;
	// lock for shared RX
	spinlock_t lock;
};

static irqreturn_t qcom_cpucp_mbox_irq_fn(int irq, void *data)
{
	struct qcom_cpucp_mbox *cpucp = data;
	u64 status;
	u64 val;
	int i, j;
	bool is_owning = false, is_handled = false, is_channel_handled = false;
	struct qcom_cpucp_mbox_controller *controller;
	struct mbox_chan *chan;

	status = readq(cpucp->rx_base + APSS_CPUCP_RX_MBOX_STAT);

	for_each_set_bit(i, (unsigned long *)&status, MAX_SUPPORTED_CHANNELS) {
		is_channel_handled = false;
		for (j = 0; j < cpucp->num_controllers; j++) {
			unsigned long flags;
			struct mbox_client *cl;

			controller = &cpucp->controllers[j];
			spin_lock_irqsave(&cpucp->lock, flags);
			is_owning = controller->chan_mask & BIT_ULL(i);
			spin_unlock_irqrestore(&cpucp->lock, flags);
			if (!is_owning)
				continue;

			if (!is_channel_handled) {
				val = readq(cpucp->rx_base + APSS_CPUCP_RX_MBOX_CMD(i));
				writeq(BIT_ULL(i),
				       cpucp->rx_base + APSS_CPUCP_RX_MBOX_CLEAR);
				is_channel_handled = true;
				is_handled = true;
			}

			chan = &controller->chans[i];

			spin_lock_irqsave(&chan->lock, flags);
			cl = chan->cl;
			spin_unlock_irqrestore(&chan->lock, flags);

			if (cl)
				mbox_chan_received_data(chan, &val);
		}
	}
	return is_handled ? IRQ_HANDLED : IRQ_NONE;
}

static inline int channel_number(struct mbox_chan *chan)
{
	return chan - chan->mbox->chans;
}

static int qcom_cpucp_mbox_startup(struct mbox_chan *chan)
{
	struct qcom_cpucp_mbox_controller *controller =
		container_of(chan->mbox, struct qcom_cpucp_mbox_controller, mbox);
	u64 val, chan_num;
	unsigned long flags;

	chan_num = channel_number(chan);
	spin_lock_irqsave(&controller->parent->lock, flags);
	val = readq(controller->rx_base + APSS_CPUCP_RX_MBOX_EN);
	val |= BIT_ULL(chan_num);
	writeq(val, controller->rx_base + APSS_CPUCP_RX_MBOX_EN);
	controller->parent->chan_users[chan_num]++;
	controller->chan_mask |= BIT_ULL(chan_num);
	spin_unlock_irqrestore(&controller->parent->lock, flags);

	return 0;
}

static int qcom_cpucp_mbox_send_data(struct mbox_chan *chan, void *data)
{
	struct qcom_cpucp_mbox_controller *controller =
		container_of(chan->mbox, struct qcom_cpucp_mbox_controller, mbox);
	u64 chan_num;
	u32 *val;

	chan_num = channel_number(chan);
	val = data;
	/*
	 * mailbox_clear_channel() calls mbox_send_message() with NULL data to
	 * signal the remote side that the channel has been cleared.  Nothing
	 * needs to be written to the TX register in that case, so just return.
	 */
	if (!val)
		return 0;

	writel(*val,
	       controller->tx_base + APSS_CPUCP_TX_MBOX_CMD(chan_num) +
	       APSS_CPUCP_MBOX_CMD_OFF);

	return 0;
}

static void qcom_cpucp_mbox_shutdown(struct mbox_chan *chan)
{
	struct qcom_cpucp_mbox_controller *controller =
		container_of(chan->mbox, struct qcom_cpucp_mbox_controller, mbox);
	u64 val, chan_num;
	unsigned long flags;

	chan_num = channel_number(chan);
	spin_lock_irqsave(&controller->parent->lock, flags);
	val = readq(controller->rx_base + APSS_CPUCP_RX_MBOX_EN);
	if (WARN_ON_ONCE(!controller->parent->chan_users[chan_num])) {
		spin_unlock_irqrestore(&controller->parent->lock, flags);
		return;
	}
	controller->parent->chan_users[chan_num]--;
	controller->chan_mask &= ~BIT_ULL(chan_num);
	if (val & BIT_ULL(chan_num) &&
	    controller->parent->chan_users[chan_num] == 0) {
		val &= ~BIT_ULL(chan_num);
		writeq(val, controller->rx_base + APSS_CPUCP_RX_MBOX_EN);
	}
	spin_unlock_irqrestore(&controller->parent->lock, flags);
}

static struct mbox_chan *
qcom_cpucp_mbox_of_xlate(struct mbox_controller *mbox,
			 const struct of_phandle_args *sp)
{
	struct qcom_cpucp_mbox_controller *controller =
		container_of(mbox, struct qcom_cpucp_mbox_controller, mbox);
	u32 region_num, chan_num;

	if (sp->args_count != 1)
		return ERR_PTR(-EINVAL);

	region_num = sp->args[0] >> QCOM_CPUCP_MBOX_REGION_SHIFT;
	chan_num = sp->args[0] & QCOM_CPUCP_MBOX_CHAN_MASK;
	if (region_num >= controller->parent->num_controllers ||
	    region_num != controller - controller->parent->controllers ||
	    chan_num >= mbox->num_chans)
		return ERR_PTR(-EINVAL);

	return &controller->chans[chan_num];
}

static const struct mbox_chan_ops qcom_cpucp_mbox_chan_ops = {
	.startup = qcom_cpucp_mbox_startup,
	.send_data = qcom_cpucp_mbox_send_data,
	.shutdown = qcom_cpucp_mbox_shutdown
};

static int qcom_cpucp_mbox_probe(struct platform_device *pdev)
{
	const struct qcom_cpucp_mbox_data *data;
	struct device *dev = &pdev->dev;
	struct qcom_cpucp_mbox *cpucp;
	struct resource *res;
	struct qcom_cpucp_mbox_controller *controller;
	int irq, ret;

	data = of_device_get_match_data(dev);
	if (!data)
		return dev_err_probe(dev, -EINVAL, "No match data found\n");

	cpucp = devm_kzalloc(dev, sizeof(*cpucp), GFP_KERNEL);
	if (!cpucp)
		return -ENOMEM;
	spin_lock_init(&cpucp->lock);

	if (pdev->num_resources < 2)
		return dev_err_probe(dev, -EINVAL,
				     "need at least 2 regs, %u given",
				     pdev->num_resources);

	cpucp->num_controllers = pdev->num_resources - 1;

	cpucp->controllers =
		devm_kcalloc(dev, cpucp->num_controllers,
			     sizeof(struct qcom_cpucp_mbox_controller),
			     GFP_KERNEL);

	if (!cpucp->controllers)
		return -ENOMEM;

	for (u64 i = 0; i < pdev->num_resources; i++) {
		res = platform_get_resource(pdev, IORESOURCE_MEM, i);
		if (!res)
			return -EINVAL;
		if (i == 0) {
			cpucp->rx_base = devm_ioremap_resource(dev, res);
			if (IS_ERR(cpucp->rx_base))
				return PTR_ERR(cpucp->rx_base);
		} else {
			cpucp->controllers[i - 1].tx_base = devm_ioremap_resource(dev, res);
			if (IS_ERR(cpucp->controllers[i - 1].tx_base))
				return PTR_ERR(cpucp->controllers[i - 1].tx_base);
		}
	}

	writeq(0, cpucp->rx_base + APSS_CPUCP_RX_MBOX_EN);
	writeq(0, cpucp->rx_base + APSS_CPUCP_RX_MBOX_CLEAR);
	writeq(0, cpucp->rx_base + APSS_CPUCP_RX_MBOX_MAP);

	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;

	ret = devm_request_irq(dev, irq, qcom_cpucp_mbox_irq_fn,
			       IRQF_TRIGGER_HIGH | IRQF_NO_SUSPEND,
			       "apss_cpucp_mbox", cpucp);
	if (ret < 0)
		return dev_err_probe(dev, ret, "Failed to register irq: %d\n",
				     irq);

	writeq(APSS_CPUCP_RX_MBOX_CMD_MASK,
	       cpucp->rx_base + APSS_CPUCP_RX_MBOX_MAP);

	for (u64 i = 0; i < cpucp->num_controllers; i++) {
		controller = &cpucp->controllers[i];
		controller->parent = cpucp;
		controller->chans = devm_kcalloc(dev, data->num_chans,
						 sizeof(*controller->chans),
						 GFP_KERNEL);
		if (!controller->chans)
			return -ENOMEM;
		controller->rx_base = cpucp->rx_base;
		controller->mbox.dev = dev;
		controller->mbox.num_chans = data->num_chans;
		controller->mbox.chans = controller->chans;
		controller->mbox.ops = &qcom_cpucp_mbox_chan_ops;
		controller->mbox.of_xlate = qcom_cpucp_mbox_of_xlate;

		ret = devm_mbox_controller_register(dev, &controller->mbox);
		if (ret)
			return dev_err_probe(dev, ret,
					     "Failed to create mailbox\n");
	}

	return 0;
}

static const struct qcom_cpucp_mbox_data qcom_x1e80100_mbox_data = {
	.num_chans = 3,
};

static const struct qcom_cpucp_mbox_data qcom_nord_mbox_data = {
	.num_chans = 16,
};

static const struct of_device_id qcom_cpucp_mbox_of_match[] = {
	{ .compatible = "qcom,nord-cpucp-mbox", .data = &qcom_nord_mbox_data },
	{ .compatible = "qcom,x1e80100-cpucp-mbox", .data = &qcom_x1e80100_mbox_data },
	{}
};
MODULE_DEVICE_TABLE(of, qcom_cpucp_mbox_of_match);

static struct platform_driver qcom_cpucp_mbox_driver = {
	.probe = qcom_cpucp_mbox_probe,
	.driver = {
		.name = "qcom_cpucp_mbox",
		.of_match_table = qcom_cpucp_mbox_of_match,
	},
};

static int __init qcom_cpucp_mbox_init(void)
{
	return platform_driver_register(&qcom_cpucp_mbox_driver);
}
core_initcall(qcom_cpucp_mbox_init);

static void __exit qcom_cpucp_mbox_exit(void)
{
	platform_driver_unregister(&qcom_cpucp_mbox_driver);
}
module_exit(qcom_cpucp_mbox_exit);

MODULE_DESCRIPTION("QTI CPUCP MBOX Driver");
MODULE_LICENSE("GPL");
