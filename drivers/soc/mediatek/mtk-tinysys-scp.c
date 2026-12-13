// SPDX-License-Identifier: GPL-2.0-only
/*
 * MediaTek Tinysys SCP driver.
 *
 * On these SoCs the bootloader (LK) loads the SCP firmware into a secure
 * carve-out; the kernel only asks the secure monitor to release the core from
 * reset.  Communication uses the tinysys mailboxes (mtk-vcp-mailbox): every
 * mailbox carries a fixed set of "pins", each with its own interrupt bit and
 * slot range, laid out by a table that must match the firmware.
 */

#include <linux/arm-smccc.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/mailbox_client.h>
#include <linux/mailbox/mtk-vcp-mailbox.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/soc/mediatek/mtk_sip_svc.h>
#include <linux/soc/mediatek/mtk-tinysys-scp.h>
#include <linux/workqueue.h>

#define MTK_SIP_TINYSYS_SCP_CONTROL	MTK_SIP_SMC_CMD(0x528)
#define SCP_KERNEL_OP_RESET_RELEASE	3

#define SCP_MAX_MBOX			5
#define SCP_SLOT_SIZE			4

/* core0 monitor registers (scp_cfgreg_core0) */
#define R_CORE0_STATUS			0x70
#define R_CORE0_MON_PC			0x80

/* infracfg_ao: AP -> SCP awake request */
#define INFRA_IRQ_SET			0xb14
#define INFRA_IRQ_CLEAR			0xb18
#define AP_AWAKE_LOCK			BIT(0)
#define AP_AWAKE_UNLOCK			BIT(1)
#define AP_AWAKE_MAGIC			0xa0

struct scp_pin_desc {
	u8 id;
	u8 mbox;
	u8 size;	/* 32-bit words */
	u8 resp;	/* receive pin is a response to a send pin */
};

struct scp_pin {
	const struct scp_pin_desc *desc;
	u32 index;	/* interrupt bit in the mailbox */
	u32 offset;	/* slot offset in words */
};

struct mtk_tinysys_scp_data {
	const struct scp_pin_desc *send;
	unsigned int num_send;
	const struct scp_pin_desc *recv;
	unsigned int num_recv;
	unsigned int num_mbox;
};

struct scp_ipi_handler {
	mtk_tinysys_scp_ipi_handler_t fn;
	void *priv;
};

struct mtk_tinysys_scp;

struct scp_mbox {
	struct mtk_tinysys_scp *scp;
	unsigned int id;
	struct mbox_client cl;
	struct mbox_chan *chan;
	struct mutex lock;	/* one message in flight per mailbox */
};

struct mtk_tinysys_scp {
	struct device *dev;
	const struct mtk_tinysys_scp_data *data;
	void __iomem *core0;
	struct regmap *infracfg;
	struct scp_mbox mbox[SCP_MAX_MBOX];
	struct scp_pin *send;
	struct scp_pin *recv;
	struct scp_ipi_handler handler[MTK_SCP_IPI_COUNT];
	struct mutex handler_lock;	/* protects handler */
	struct mutex awake_lock;	/* protects awake_count and the AP awake request */
	int awake_count;
	bool ready;
	struct work_struct ready_work;
	struct blocking_notifier_head notifier;
	struct mutex notifier_lock;	/* serializes the ready notification and new notifiers */
};

static const struct scp_pin_desc mt6983_scp_send[] = {
	{ 0, 0, 9 }, { 14, 0, 1 }, { 15, 0, 2 }, { 16, 0, 1 },
	{ 17, 1, 6 }, { 18, 1, 2 },
	{ 4, 2, 1 }, { 5, 2, 2 }, { 6, 2, 1 }, { 33, 2, 16 },
	{ 3, 3, 2 }, { 37, 3, 1 }, { 26, 3, 9 }, { 35, 3, 2 },
	{ 29, 4, 16 }, { 31, 4, 7 },
};

static const struct scp_pin_desc mt6983_scp_recv[] = {
	{ 1, 0, 2 }, { 2, 0, 26 }, { 36, 0, 1 }, { 15, 0, 1, 1 },
	{ 20, 1, 10 }, { 21, 1, 6 }, { 22, 1, 1 },
	{ 5, 2, 1, 1 }, { 8, 2, 10 }, { 34, 2, 16 },
	{ 7, 3, 2 }, { 38, 3, 1 }, { 28, 3, 5 }, { 27, 3, 2 },
	{ 35, 3, 4, 1 }, { 30, 4, 2 }, { 32, 4, 7 },
};

static const struct mtk_tinysys_scp_data mt6983_scp_data = {
	.send = mt6983_scp_send,
	.num_send = ARRAY_SIZE(mt6983_scp_send),
	.recv = mt6983_scp_recv,
	.num_recv = ARRAY_SIZE(mt6983_scp_recv),
	.num_mbox = 5,
};

/*
 * Pins of one mailbox are numbered send pins first, then receive pins.  With
 * 64-bit slots each pin takes DIV_ROUND_UP(size, 2) interrupt bits/slots.
 */
static void scp_setup_pins(struct mtk_tinysys_scp *scp)
{
	const struct mtk_tinysys_scp_data *d = scp->data;
	unsigned int mbox, i, idx;

	for (mbox = 0; mbox < d->num_mbox; mbox++) {
		idx = 0;
		for (i = 0; i < d->num_send; i++) {
			if (d->send[i].mbox != mbox)
				continue;
			scp->send[i].desc = &d->send[i];
			scp->send[i].index = idx;
			scp->send[i].offset = idx * 2;
			idx += DIV_ROUND_UP(d->send[i].size, 2);
		}
		for (i = 0; i < d->num_recv; i++) {
			if (d->recv[i].mbox != mbox)
				continue;
			scp->recv[i].desc = &d->recv[i];
			scp->recv[i].index = idx;
			scp->recv[i].offset = idx * 2;
			idx += DIV_ROUND_UP(d->recv[i].size, 2);
		}
		WARN_ON(idx > 32);
	}
}

static struct scp_pin *scp_find_send(struct mtk_tinysys_scp *scp,
				     unsigned int id)
{
	unsigned int i;

	for (i = 0; i < scp->data->num_send; i++)
		if (scp->send[i].desc->id == id)
			return &scp->send[i];
	return NULL;
}

static struct scp_pin *scp_find_recv(struct mtk_tinysys_scp *scp,
				     unsigned int id)
{
	unsigned int i;

	for (i = 0; i < scp->data->num_recv; i++)
		if (scp->recv[i].desc->id == id && !scp->recv[i].desc->resp)
			return &scp->recv[i];
	return NULL;
}

/* Keep the SCP from entering its sleep state while the AP talks to it. */
static int scp_awake(struct mtk_tinysys_scp *scp, bool lock)
{
	u32 bit = lock ? AP_AWAKE_LOCK : AP_AWAKE_UNLOCK;
	u32 val = 0;
	int ret;

	if (!scp->infracfg)
		return 0;

	guard(mutex)(&scp->awake_lock);
	if (lock && scp->awake_count++ > 0)
		return 0;
	if (!lock && --scp->awake_count > 0)
		return 0;

	/*
	 * The SCP clears the request bit once it has handled it, or the
	 * whole magic if it reset meanwhile, which is a failure too.
	 */
	regmap_write(scp->infracfg, INFRA_IRQ_SET, AP_AWAKE_MAGIC | bit);
	ret = regmap_read_poll_timeout(scp->infracfg, INFRA_IRQ_SET, val,
				       (val & AP_AWAKE_MAGIC) != AP_AWAKE_MAGIC ||
				       !(val & bit), 10, 20 * USEC_PER_MSEC);
	if (!ret && (val & AP_AWAKE_MAGIC) != AP_AWAKE_MAGIC)
		ret = -EIO;
	regmap_write(scp->infracfg, INFRA_IRQ_CLEAR, AP_AWAKE_MAGIC | bit);
	if (ret)
		dev_err_ratelimited(scp->dev, "awake %s failed (%#x): %d\n",
				    lock ? "lock" : "unlock", val, ret);
	return ret;
}

int mtk_tinysys_scp_ipi_send(struct mtk_tinysys_scp *scp, unsigned int id,
			     const void *data, unsigned int len)
{
	struct scp_pin *pin = scp_find_send(scp, id);
	u32 buf[MTK_VCP_MBOX_SLOT_MAX_SIZE / 4] = {};
	struct mtk_ipi_info info;
	struct scp_mbox *mb;
	int ret;

	if (!pin)
		return -ENOENT;
	if (len > pin->desc->size * SCP_SLOT_SIZE)
		return -EMSGSIZE;
	if (!READ_ONCE(scp->ready))
		return -ENODEV;

	memcpy(buf, data, len);
	info.msg = buf;
	/* mtk-vcp-mailbox copies @len 32-bit words */
	info.len = pin->desc->size;
	info.id = id;
	info.index = pin->index;
	info.slot_ofs = pin->offset * SCP_SLOT_SIZE;

	mb = &scp->mbox[pin->desc->mbox];
	mutex_lock(&mb->lock);
	scp_awake(scp, true);
	ret = mbox_send_message(mb->chan, &info);
	scp_awake(scp, false);
	mutex_unlock(&mb->lock);

	return ret < 0 ? ret : 0;
}
EXPORT_SYMBOL_GPL(mtk_tinysys_scp_ipi_send);

unsigned int mtk_tinysys_scp_ipi_size(struct mtk_tinysys_scp *scp,
				      unsigned int id)
{
	struct scp_pin *pin = scp_find_send(scp, id);

	if (!pin)
		pin = scp_find_recv(scp, id);
	return pin ? pin->desc->size * SCP_SLOT_SIZE : 0;
}
EXPORT_SYMBOL_GPL(mtk_tinysys_scp_ipi_size);

int mtk_tinysys_scp_ipi_register(struct mtk_tinysys_scp *scp, unsigned int id,
				 mtk_tinysys_scp_ipi_handler_t fn, void *priv)
{
	if (id >= MTK_SCP_IPI_COUNT || !scp_find_recv(scp, id))
		return -ENOENT;

	mutex_lock(&scp->handler_lock);
	scp->handler[id].fn = fn;
	scp->handler[id].priv = priv;
	mutex_unlock(&scp->handler_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(mtk_tinysys_scp_ipi_register);

void mtk_tinysys_scp_ipi_unregister(struct mtk_tinysys_scp *scp,
				    unsigned int id)
{
	mtk_tinysys_scp_ipi_register(scp, id, NULL, NULL);
}
EXPORT_SYMBOL_GPL(mtk_tinysys_scp_ipi_unregister);

int mtk_tinysys_scp_register_notifier(struct mtk_tinysys_scp *scp,
				      struct notifier_block *nb)
{
	int ret;

	mutex_lock(&scp->notifier_lock);
	ret = blocking_notifier_chain_register(&scp->notifier, nb);
	if (!ret && READ_ONCE(scp->ready))
		nb->notifier_call(nb, MTK_SCP_EVENT_READY, NULL);
	mutex_unlock(&scp->notifier_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(mtk_tinysys_scp_register_notifier);

void mtk_tinysys_scp_unregister_notifier(struct mtk_tinysys_scp *scp,
					 struct notifier_block *nb)
{
	blocking_notifier_chain_unregister(&scp->notifier, nb);
}
EXPORT_SYMBOL_GPL(mtk_tinysys_scp_unregister_notifier);

struct mtk_tinysys_scp *mtk_tinysys_scp_get(struct device *dev)
{
	struct mtk_tinysys_scp *scp = NULL;
	struct platform_device *pdev;
	struct device_node *np;

	np = of_parse_phandle(dev->of_node, "mediatek,scp", 0);
	if (!np)
		np = of_node_get(dev->parent ? dev->parent->of_node : NULL);
	if (!np)
		return ERR_PTR(-ENODEV);

	pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!pdev)
		return ERR_PTR(-EPROBE_DEFER);

	scp = platform_get_drvdata(pdev);
	put_device(&pdev->dev);
	return scp ?: ERR_PTR(-EPROBE_DEFER);
}
EXPORT_SYMBOL_GPL(mtk_tinysys_scp_get);

static void scp_ready_work(struct work_struct *work)
{
	struct mtk_tinysys_scp *scp =
		container_of(work, struct mtk_tinysys_scp, ready_work);

	mutex_lock(&scp->notifier_lock);
	blocking_notifier_call_chain(&scp->notifier, MTK_SCP_EVENT_READY, NULL);
	mutex_unlock(&scp->notifier_lock);
}

static void scp_handle_ready(void *priv, const void *data, unsigned int len)
{
	struct mtk_tinysys_scp *scp = priv;

	dev_dbg(scp->dev, "firmware ready (image size %#x)\n",
		*(const u32 *)data);
	if (!xchg(&scp->ready, true))
		schedule_work(&scp->ready_work);
}

static void scp_handle_error(void *priv, const void *data, unsigned int len)
{
	struct mtk_tinysys_scp *scp = priv;
	const u32 *d = data;

	dev_err(scp->dev, "firmware error info: case %u sensor %u\n",
		d[0], d[1]);
}

static void scp_mbox_rx(struct mbox_client *cl, void *mssg)
{
	struct scp_mbox *mb = container_of(cl, struct scp_mbox, cl);
	struct mtk_tinysys_scp *scp = mb->scp;
	struct mtk_ipi_info *info = mssg;
	unsigned int i;

	for (i = 0; i < scp->data->num_recv; i++) {
		struct scp_pin *pin = &scp->recv[i];
		unsigned int id = pin->desc->id;
		const struct scp_ipi_handler *h = &scp->handler[id];

		if (pin->desc->mbox != mb->id || pin->desc->resp ||
		    !(info->irq_status & BIT(pin->index)))
			continue;

		mutex_lock(&scp->handler_lock);
		if (h->fn)
			h->fn(h->priv, (u8 *)info->msg + pin->offset * SCP_SLOT_SIZE,
			      pin->desc->size * SCP_SLOT_SIZE);
		else
			dev_dbg(scp->dev, "mbox%u: unhandled ipi %u\n",
				mb->id, id);
		mutex_unlock(&scp->handler_lock);
	}
}

static int scp_boot(struct mtk_tinysys_scp *scp)
{
	struct arm_smccc_res res;

	if (readl(scp->core0 + R_CORE0_MON_PC)) {
		/* already released (e.g. driver rebind): assume running */
		dev_dbg(scp->dev, "core already running (pc %#x)\n",
			readl(scp->core0 + R_CORE0_MON_PC));
		if (!xchg(&scp->ready, true))
			schedule_work(&scp->ready_work);
		return 0;
	}

	arm_smccc_smc(MTK_SIP_TINYSYS_SCP_CONTROL, SCP_KERNEL_OP_RESET_RELEASE,
		      0, 0, 0, 0, 0, 0, &res);
	if (res.a0) {
		dev_err(scp->dev, "reset release SMC failed: %#lx\n", res.a0);
		return -EIO;
	}
	return 0;
}

static void scp_release_channels(void *data)
{
	struct mtk_tinysys_scp *scp = data;
	unsigned int i;

	for (i = 0; i < scp->data->num_mbox; i++)
		if (!IS_ERR_OR_NULL(scp->mbox[i].chan))
			mbox_free_channel(scp->mbox[i].chan);
	cancel_work_sync(&scp->ready_work);
}

static int mtk_tinysys_scp_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mtk_tinysys_scp *scp;
	struct clk *clk;
	unsigned int i;
	int ret;

	scp = devm_kzalloc(dev, sizeof(*scp), GFP_KERNEL);
	if (!scp)
		return -ENOMEM;

	scp->dev = dev;
	scp->data = of_device_get_match_data(dev);
	mutex_init(&scp->handler_lock);
	mutex_init(&scp->awake_lock);
	mutex_init(&scp->notifier_lock);
	BLOCKING_INIT_NOTIFIER_HEAD(&scp->notifier);
	INIT_WORK(&scp->ready_work, scp_ready_work);

	clk = devm_clk_get_optional_enabled(dev, NULL);
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk), "SCP clock\n");

	scp->core0 = devm_platform_ioremap_resource_byname(pdev, "core0");
	if (IS_ERR(scp->core0))
		return PTR_ERR(scp->core0);

	scp->infracfg = syscon_regmap_lookup_by_phandle(dev->of_node,
							"mediatek,infracfg");
	if (IS_ERR(scp->infracfg)) {
		dev_warn(dev, "no infracfg, no awake handshake\n");
		scp->infracfg = NULL;
	}

	scp->send = devm_kcalloc(dev, scp->data->num_send, sizeof(*scp->send),
				 GFP_KERNEL);
	scp->recv = devm_kcalloc(dev, scp->data->num_recv, sizeof(*scp->recv),
				 GFP_KERNEL);
	if (!scp->send || !scp->recv)
		return -ENOMEM;
	scp_setup_pins(scp);

	ret = devm_add_action_or_reset(dev, scp_release_channels, scp);
	if (ret)
		return ret;

	mtk_tinysys_scp_ipi_register(scp, MTK_SCP_IPI_IN_SCP_READY_1,
				     scp_handle_ready, scp);
	mtk_tinysys_scp_ipi_register(scp, MTK_SCP_IPI_IN_SCP_ERROR_INFO_1,
				     scp_handle_error, scp);

	for (i = 0; i < scp->data->num_mbox; i++) {
		struct scp_mbox *mb = &scp->mbox[i];

		mb->scp = scp;
		mb->id = i;
		mutex_init(&mb->lock);
		mb->cl.dev = dev;
		mb->cl.rx_callback = scp_mbox_rx;
		mb->cl.tx_block = true;
		mb->cl.tx_tout = 100;
		mb->chan = mbox_request_channel(&mb->cl, i);
		if (IS_ERR(mb->chan))
			return dev_err_probe(dev, PTR_ERR(mb->chan), "mbox%u\n", i);
	}

	platform_set_drvdata(pdev, scp);

	ret = scp_boot(scp);
	if (ret)
		return ret;

	return devm_of_platform_populate(dev);
}

static const struct of_device_id mtk_tinysys_scp_of_match[] = {
	{ .compatible = "mediatek,mt6983-scp", .data = &mt6983_scp_data },
	{ }
};
MODULE_DEVICE_TABLE(of, mtk_tinysys_scp_of_match);

static struct platform_driver mtk_tinysys_scp_driver = {
	.probe = mtk_tinysys_scp_probe,
	.driver = {
		.name = "mtk-tinysys-scp",
		.of_match_table = mtk_tinysys_scp_of_match,
	},
};
module_platform_driver(mtk_tinysys_scp_driver);

MODULE_DESCRIPTION("MediaTek tinysys SCP driver");
MODULE_LICENSE("GPL");
