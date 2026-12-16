// SPDX-License-Identifier: GPL-2.0-only
#include <linux/array_size.h>
#include <linux/bits.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/mailbox_controller.h>
#include <linux/module.h>
#include <linux/platform_device.h>

/* AST2600 A3 SWVIC software interrupt registers. */
#define SWVIC_CA7_PENDING	0x18
#define SWVIC_CA7_CLEAR		0x1c
#define SWVIC_CM3_PENDING	0x28
#define SWVIC_CM3_CLEAR		0x2c
#define SWVIC_NUM_CHANNELS	15

struct aspeed_swvic_chan {
	void __iomem *base;
	u32 mask;
	int irq;
};

struct aspeed_swvic {
	struct mbox_controller controller;
	struct mbox_chan chans[SWVIC_NUM_CHANNELS];
	struct aspeed_swvic_chan lines[SWVIC_NUM_CHANNELS];
};

static void aspeed_swvic_clear(struct aspeed_swvic_chan *line)
{
	writel(line->mask, line->base + SWVIC_CA7_CLEAR);
	writel(line->mask, line->base + SWVIC_CM3_CLEAR);
	/* Complete the clears before changing channel ownership. */
	readl(line->base + SWVIC_CA7_PENDING);
}

static irqreturn_t aspeed_swvic_rx(int irq, void *data)
{
	struct mbox_chan *chan = data;
	struct aspeed_swvic_chan *line = chan->con_priv;

	if (!(readl(line->base + SWVIC_CA7_PENDING) & line->mask))
		return IRQ_NONE;

	/* Clear first so a new doorbell during the callback can retrigger. */
	writel(line->mask, line->base + SWVIC_CA7_CLEAR);
	readl(line->base + SWVIC_CA7_PENDING);
	dev_dbg(chan->mbox->dev, "CA7 doorbell mask=%#x received on IRQ %d\n",
		line->mask, irq);
	mbox_chan_received_data(chan, NULL);

	return IRQ_HANDLED;
}

static int aspeed_swvic_startup(struct mbox_chan *chan)
{
	struct aspeed_swvic_chan *line = chan->con_priv;
	struct device *dev = chan->mbox->dev;
	int ret;

	aspeed_swvic_clear(line);
	ret = request_irq(line->irq, aspeed_swvic_rx, 0, dev_name(dev), chan);
	if (ret) {
		if (ret != -ENOMEM)
			dev_err(dev, "could not request SWVIC IRQ %d for mask %#x: %pe\n",
				line->irq, line->mask, ERR_PTR(ret));
		return ret;
	}

	return 0;
}

static void aspeed_swvic_shutdown(struct mbox_chan *chan)
{
	struct aspeed_swvic_chan *line = chan->con_priv;

	free_irq(line->irq, chan);
	aspeed_swvic_clear(line);
}

static int aspeed_swvic_send_data(struct mbox_chan *chan, void *data)
{
	struct aspeed_swvic_chan *line = chan->con_priv;

	writel(line->mask, line->base + SWVIC_CM3_PENDING);

	return 0;
}

static bool aspeed_swvic_last_tx_done(struct mbox_chan *chan)
{
	struct aspeed_swvic_chan *line = chan->con_priv;

	/* The receiver acknowledges the doorbell by clearing its bit. */
	return !(readl(line->base + SWVIC_CM3_PENDING) & line->mask);
}

static const struct mbox_chan_ops aspeed_swvic_ops = {
	.startup = aspeed_swvic_startup,
	.shutdown = aspeed_swvic_shutdown,
	.send_data = aspeed_swvic_send_data,
	.last_tx_done = aspeed_swvic_last_tx_done,
};

static int aspeed_swvic_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct aspeed_swvic *swvic;
	void __iomem *base;
	unsigned int i;
	int irq, ret;

	swvic = devm_kzalloc(dev, sizeof(*swvic), GFP_KERNEL);
	if (!swvic)
		return -ENOMEM;

	base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(base))
		return PTR_ERR(base);

	for (i = 0; i < ARRAY_SIZE(swvic->chans); i++) {
		struct aspeed_swvic_chan *line = &swvic->lines[i];

		irq = platform_get_irq(pdev, i);
		if (irq < 0)
			return irq;

		line->base = base;
		line->mask = BIT(i);
		line->irq = irq;
		swvic->chans[i].con_priv = line;
	}

	swvic->controller.dev = dev;
	swvic->controller.ops = &aspeed_swvic_ops;
	swvic->controller.chans = swvic->chans;
	swvic->controller.num_chans = ARRAY_SIZE(swvic->chans);
	swvic->controller.txdone_poll = true;
	swvic->controller.txpoll_period = 1;

	ret = devm_mbox_controller_register(dev, &swvic->controller);
	if (ret)
		return dev_err_probe(dev, ret, "could not register SWVIC mailbox controller\n");

	return 0;
}

static const struct of_device_id aspeed_swvic_of_match[] = {
	{ .compatible = "aspeed,ast2600-swvic" },
	{}
};
MODULE_DEVICE_TABLE(of, aspeed_swvic_of_match);

static struct platform_driver aspeed_swvic_driver = {
	.probe = aspeed_swvic_probe,
	.driver = {
		.name = "aspeed-swvic",
		.of_match_table = aspeed_swvic_of_match,
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(aspeed_swvic_driver);

MODULE_AUTHOR("Prasanth Kumar Padarthi <prasanth.padarthi10@gmail.com>");
MODULE_DESCRIPTION("ASPEED AST2600 software interrupt mailbox");
MODULE_LICENSE("GPL");
