// SPDX-License-Identifier: GPL-2.0+
/*
 * Copyright 2018 NXP
 *  Author: Dong Aisheng <aisheng.dong@nxp.com>
 *
 * Implementation of the SCU IPC functions using MUs (client side).
 *
 */

#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/err.h>
#include <linux/firmware/imx/ipc.h>
#include <linux/firmware/imx/sci.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/kernel.h>
#include <linux/mailbox_client.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/spinlock.h>
#include <linux/string.h>

#define SCU_MU_CHAN_NUM		8
#define SCU_MU_RX_CHAN_NUM	(SCU_MU_CHAN_NUM / 2)
#define MAX_RX_TIMEOUT		(msecs_to_jiffies(3000))

struct imx_sc_chan {
	struct imx_sc_ipc *sc_ipc;

	struct mbox_client cl;
	struct mbox_chan *ch;
	int idx;
	struct completion tx_done;
};

struct imx_sc_ipc {
	/* SCU uses 4 Tx and 4 Rx channels */
	struct imx_sc_chan chans[SCU_MU_CHAN_NUM];
	struct device *dev;
	struct mutex lock;
	/* protects rx_buf, max_rx_size, rx_size, rx_mask, rx_err, and done */
	spinlock_t rx_lock;
	struct completion done;
	bool fast_ipc;

	/* temporarily store the SCU msg */
	u32 rx_buf[IMX_SC_RPC_MAX_MSG];
	u8 max_rx_size;
	u8 rx_size;
	u8 rx_mask;
	int rx_err;
};

/*
 * This type is used to indicate error response for most functions.
 */
enum imx_sc_error_codes {
	IMX_SC_ERR_NONE = 0,	/* Success */
	IMX_SC_ERR_VERSION = 1,	/* Incompatible API version */
	IMX_SC_ERR_CONFIG = 2,	/* Configuration error */
	IMX_SC_ERR_PARM = 3,	/* Bad parameter */
	IMX_SC_ERR_NOACCESS = 4,	/* Permission error (no access) */
	IMX_SC_ERR_LOCKED = 5,	/* Permission error (locked) */
	IMX_SC_ERR_UNAVAILABLE = 6,	/* Unavailable (out of resources) */
	IMX_SC_ERR_NOTFOUND = 7,	/* Not found */
	IMX_SC_ERR_NOPOWER = 8,	/* No power */
	IMX_SC_ERR_IPC = 9,		/* Generic IPC error */
	IMX_SC_ERR_BUSY = 10,	/* Resource is currently busy/active */
	IMX_SC_ERR_FAIL = 11,	/* General I/O failure */
	IMX_SC_ERR_LAST
};

static int imx_sc_linux_errmap[IMX_SC_ERR_LAST] = {
	0,	 /* IMX_SC_ERR_NONE */
	-EINVAL, /* IMX_SC_ERR_VERSION */
	-EINVAL, /* IMX_SC_ERR_CONFIG */
	-EINVAL, /* IMX_SC_ERR_PARM */
	-EACCES, /* IMX_SC_ERR_NOACCESS */
	-EACCES, /* IMX_SC_ERR_LOCKED */
	-ERANGE, /* IMX_SC_ERR_UNAVAILABLE */
	-ENOENT, /* IMX_SC_ERR_NOTFOUND */
	-ENODEV, /* IMX_SC_ERR_NOPOWER */
	-ECOMM,	 /* IMX_SC_ERR_IPC */
	-EBUSY,	 /* IMX_SC_ERR_BUSY */
	-EIO,	 /* IMX_SC_ERR_FAIL */
};

static struct imx_sc_ipc *imx_sc_ipc_handle;

static void imx_scu_free_mbox_chan(void *data)
{
	mbox_free_channel(data);
}

static void imx_scu_clear_handle(void *data)
{
	if (imx_sc_ipc_handle == data)
		imx_sc_ipc_handle = NULL;
}

static inline int imx_sc_to_linux_errno(int errno)
{
	if (errno >= IMX_SC_ERR_NONE && errno < IMX_SC_ERR_LAST)
		return imx_sc_linux_errmap[errno];
	return -EIO;
}

/*
 * Get the default handle used by SCU
 */
int imx_scu_get_handle(struct imx_sc_ipc **ipc)
{
	/* Pairs with the smp_store_release() in imx_scu_probe(). */
	struct imx_sc_ipc *sc_ipc = smp_load_acquire(&imx_sc_ipc_handle);

	if (!sc_ipc)
		return -EPROBE_DEFER;

	*ipc = sc_ipc;
	return 0;
}
EXPORT_SYMBOL(imx_scu_get_handle);

/* Callback called when the word of a message is ack-ed, eg read by SCU */
static void imx_scu_tx_done(struct mbox_client *cl, void *mssg, int r)
{
	struct imx_sc_chan *sc_chan = container_of(cl, struct imx_sc_chan, cl);

	complete(&sc_chan->tx_done);
}

static void imx_scu_rx_callback(struct mbox_client *c, void *msg)
{
	struct imx_sc_chan *sc_chan = container_of(c, struct imx_sc_chan, cl);
	struct imx_sc_ipc *sc_ipc = sc_chan->sc_ipc;
	struct imx_sc_rpc_msg *hdr;
	u32 *data = msg;
	u8 expected;
	int i;

	guard(spinlock_irqsave)(&sc_ipc->rx_lock);

	if (!sc_ipc->max_rx_size) {
		dev_warn(sc_ipc->dev, "unexpected rx idx %d 0x%08x, ignore!\n",
			 sc_chan->idx, *data);
		return;
	}

	if (sc_ipc->fast_ipc) {
		hdr = msg;
		sc_ipc->rx_size = hdr->size;
		if (!sc_ipc->rx_size || sc_ipc->rx_size > sc_ipc->max_rx_size) {
			dev_warn(sc_ipc->dev, "Invalid rx size %u (max %u)\n",
				 sc_ipc->rx_size, sc_ipc->max_rx_size);
			sc_ipc->rx_err = -EPROTO;
			sc_ipc->max_rx_size = 0;
			complete(&sc_ipc->done);
			return;
		}

		for (i = 0; i < sc_ipc->rx_size; i++)
			sc_ipc->rx_buf[i] = data[i];

		sc_ipc->max_rx_size = 0;
		complete(&sc_ipc->done);
		return;
	}

	if (sc_chan->idx < 0 || sc_chan->idx >= SCU_MU_RX_CHAN_NUM)
		return;

	if (sc_ipc->rx_mask & BIT(sc_chan->idx)) {
		dev_warn(sc_ipc->dev, "duplicate rx idx %d 0x%08x\n",
			 sc_chan->idx, *data);
		sc_ipc->rx_err = -EPROTO;
		sc_ipc->max_rx_size = 0;
		complete(&sc_ipc->done);
		return;
	}

	if (sc_chan->idx == 0) {
		hdr = msg;
		dev_dbg(sc_ipc->dev, "msg rx size %u\n", hdr->size);
		if (!hdr->size || hdr->size > sc_ipc->max_rx_size) {
			dev_warn(sc_ipc->dev, "Invalid rx size %u (max %u)\n",
				 hdr->size, sc_ipc->max_rx_size);
			sc_ipc->rx_err = -EPROTO;
			sc_ipc->rx_size = clamp_t(u8, hdr->size, 1,
						  SCU_MU_RX_CHAN_NUM);
		} else {
			sc_ipc->rx_size = hdr->size;
			if (sc_ipc->rx_mask & ~GENMASK(hdr->size - 1, 0))
				dev_warn(sc_ipc->dev,
					 "unexpected rx mask 0x%x for size %u\n",
					 sc_ipc->rx_mask, hdr->size);
		}
	} else if (sc_ipc->rx_size && sc_chan->idx >= sc_ipc->rx_size) {
		dev_warn(sc_ipc->dev, "unexpected rx idx %d 0x%08x, ignore!\n",
			 sc_chan->idx, *data);
		return;
	}

	sc_ipc->rx_buf[sc_chan->idx] = *data;
	sc_ipc->rx_mask |= BIT(sc_chan->idx);

	dev_dbg(sc_ipc->dev, "mu %d mask 0x%x 0x%x\n", sc_chan->idx,
		sc_ipc->rx_mask, *data);

	if (sc_ipc->rx_size) {
		expected = GENMASK(sc_ipc->rx_size - 1, 0);
		if ((sc_ipc->rx_mask & expected) == expected) {
			sc_ipc->max_rx_size = 0;
			complete(&sc_ipc->done);
		}
	}
}

static int imx_scu_ipc_write(struct imx_sc_ipc *sc_ipc, void *msg)
{
	struct imx_sc_rpc_msg hdr = *(struct imx_sc_rpc_msg *)msg;
	struct imx_sc_chan *sc_chan;
	u32 *data = msg;
	int ret;
	int size;
	int i;

	/* Check size */
	if (hdr.size > IMX_SC_RPC_MAX_MSG)
		return -EINVAL;

	dev_dbg(sc_ipc->dev, "RPC SVC %u FUNC %u SIZE %u\n", hdr.svc,
		hdr.func, hdr.size);

	size = sc_ipc->fast_ipc ? 1 : hdr.size;
	for (i = 0; i < size; i++) {
		sc_chan = &sc_ipc->chans[i % 4];

		/*
		 * SCU requires that all messages words are written
		 * sequentially but linux MU driver implements multiple
		 * independent channels for each register so ordering between
		 * different channels must be ensured by SCU API interface.
		 *
		 * Wait for tx_done before every send to ensure that no
		 * queueing happens at the mailbox channel level.
		 */
		if (!sc_ipc->fast_ipc) {
			wait_for_completion(&sc_chan->tx_done);
			reinit_completion(&sc_chan->tx_done);
		}

		ret = mbox_send_message(sc_chan->ch, &data[i]);
		if (ret < 0)
			return ret;
	}

	return 0;
}

/*
 * RPC command/response
 */
int __imx_scu_call_rpc(struct imx_sc_ipc *sc_ipc, void *msg, size_t max_size,
		       bool have_resp)
{
	u8 saved_svc = 0, saved_func = 0;
	struct imx_sc_rpc_msg *hdr;
	u8 max_rx_size = 0;
	u8 rx_size = 0;
	u8 max_words;
	int ret;

	if (WARN_ON(!sc_ipc || !msg))
		return -EINVAL;

	if (max_size < sizeof(struct imx_sc_rpc_msg))
		return -EINVAL;

	hdr = msg;
	max_words = min_t(size_t, max_size / sizeof(u32), IMX_SC_RPC_MAX_MSG);
	if (!hdr->size || hdr->size > max_words)
		return -EINVAL;

	if (have_resp) {
		max_rx_size = min_t(u8, max_words,
				    sc_ipc->fast_ipc ? IMX_SC_RPC_MAX_MSG :
						       SCU_MU_RX_CHAN_NUM);
		saved_svc = hdr->svc;
		saved_func = hdr->func;
	}

	guard(mutex)(&sc_ipc->lock);

	scoped_guard(spinlock_irqsave, &sc_ipc->rx_lock) {
		reinit_completion(&sc_ipc->done);
		sc_ipc->max_rx_size = max_rx_size;
		sc_ipc->rx_size = 0;
		sc_ipc->rx_mask = 0;
		sc_ipc->rx_err = 0;
	}

	ret = imx_scu_ipc_write(sc_ipc, msg);
	if (ret < 0) {
		scoped_guard(spinlock_irqsave, &sc_ipc->rx_lock)
			sc_ipc->max_rx_size = 0;
		dev_err(sc_ipc->dev, "RPC send msg failed: %d\n", ret);
		return imx_sc_to_linux_errno(ret);
	}

	if (have_resp) {
		unsigned long left;

		left = wait_for_completion_timeout(&sc_ipc->done,
						   MAX_RX_TIMEOUT);
		scoped_guard(spinlock_irqsave, &sc_ipc->rx_lock) {
			sc_ipc->max_rx_size = 0;
			if (sc_ipc->rx_err)
				ret = sc_ipc->rx_err;
			else if (!left)
				ret = -ETIMEDOUT;
			else
				rx_size = sc_ipc->rx_size;
		}

		if (ret < 0) {
			if (ret == -ETIMEDOUT)
				dev_err(sc_ipc->dev, "RPC send msg timeout\n");
			return ret;
		}

		memcpy(msg, sc_ipc->rx_buf, rx_size * sizeof(u32));

		/* response status is stored in hdr->func field */
		ret = hdr->func;
		/*
		 * Some special SCU firmware APIs do NOT have return value
		 * in hdr->func, but they do have response data, those special
		 * APIs are defined as void function in SCU firmware, so they
		 * should be treated as return success always.
		 */
		if ((saved_svc == IMX_SC_RPC_SVC_MISC) &&
		    (saved_func == IMX_SC_MISC_FUNC_UNIQUE_ID ||
		     saved_func == IMX_SC_MISC_FUNC_GET_BUTTON_STATUS))
			ret = 0;
	}

	dev_dbg(sc_ipc->dev, "RPC SVC done\n");

	return imx_sc_to_linux_errno(ret);
}
EXPORT_SYMBOL(__imx_scu_call_rpc);

int (imx_scu_call_rpc)(struct imx_sc_ipc *sc_ipc, void *msg, bool have_resp)
{
	return __imx_scu_call_rpc(sc_ipc, msg,
				  IMX_SC_RPC_MAX_MSG * sizeof(u32), have_resp);
}
EXPORT_SYMBOL(imx_scu_call_rpc);

static int imx_scu_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct imx_sc_ipc *sc_ipc;
	struct imx_sc_chan *sc_chan;
	struct mbox_client *cl;
	char *chan_name;
	struct of_phandle_args args;
	int num_channel;
	int ret;
	int i;

	sc_ipc = devm_kzalloc_obj(dev, *sc_ipc);
	if (!sc_ipc)
		return -ENOMEM;

	sc_ipc->dev = dev;
	spin_lock_init(&sc_ipc->rx_lock);
	init_completion(&sc_ipc->done);

	ret = of_parse_phandle_with_args(pdev->dev.of_node, "mboxes",
					 "#mbox-cells", 0, &args);
	if (ret)
		return ret;

	sc_ipc->fast_ipc = of_device_is_compatible(args.np, "fsl,imx8-mu-scu");
	of_node_put(args.np);

	num_channel = sc_ipc->fast_ipc ? 2 : SCU_MU_CHAN_NUM;
	for (i = 0; i < num_channel; i++) {
		if (i < num_channel / 2)
			chan_name = kasprintf(GFP_KERNEL, "tx%d", i);
		else
			chan_name = kasprintf(GFP_KERNEL, "rx%d",
					      i - num_channel / 2);

		if (!chan_name)
			return -ENOMEM;

		sc_chan = &sc_ipc->chans[i];
		cl = &sc_chan->cl;
		cl->dev = dev;
		cl->tx_block = false;
		cl->knows_txdone = true;
		cl->rx_callback = imx_scu_rx_callback;

		if (!sc_ipc->fast_ipc) {
			/* Initial tx_done completion as "done" */
			cl->tx_done = imx_scu_tx_done;
			init_completion(&sc_chan->tx_done);
			complete(&sc_chan->tx_done);
		}

		sc_chan->sc_ipc = sc_ipc;
		sc_chan->idx = i % (num_channel / 2);
		sc_chan->ch = mbox_request_channel_byname(cl, chan_name);
		if (IS_ERR(sc_chan->ch)) {
			ret = PTR_ERR(sc_chan->ch);
			dev_err_probe(dev, ret, "Failed to request mbox chan %s\n",
				      chan_name);
			kfree(chan_name);
			return ret;
		}

		dev_dbg(dev, "request mbox chan %s\n", chan_name);
		/* chan_name is not used anymore by framework */
		kfree(chan_name);

		ret = devm_add_action_or_reset(dev, imx_scu_free_mbox_chan,
					       sc_chan->ch);
		if (ret)
			return ret;
	}

	ret = devm_mutex_init(dev, &sc_ipc->lock);
	if (ret)
		return ret;

	/*
	 * Consumers fetch the handle from their own probe, possibly on
	 * another CPU, and then use the channels, the mutex and the completion
	 * initialised above. Publish it with release semantics.
	 */
	smp_store_release(&imx_sc_ipc_handle, sc_ipc);
	ret = devm_add_action_or_reset(dev, imx_scu_clear_handle, sc_ipc);
	if (ret)
		return ret;

	ret = imx_scu_soc_init(dev);
	if (ret)
		dev_warn(dev, "failed to initialize SoC info: %d\n", ret);

	ret = imx_scu_enable_general_irq_channel(dev);
	if (ret)
		dev_warn(dev,
			"failed to enable general irq channel: %d\n", ret);

	dev_info(dev, "NXP i.MX SCU Initialized\n");

	ret = devm_of_platform_populate(dev);
	if (ret)
		of_platform_depopulate(dev);

	return ret;
}

static const struct of_device_id imx_scu_match[] = {
	{ .compatible = "fsl,imx-scu", },
	{ /* Sentinel */ }
};

static struct platform_driver imx_scu_driver = {
	.driver = {
		.name = "imx-scu",
		.of_match_table = imx_scu_match,
		.suppress_bind_attrs = true,
	},
	.probe = imx_scu_probe,
};

static int __init imx_scu_driver_init(void)
{
	return platform_driver_register(&imx_scu_driver);
}
subsys_initcall_sync(imx_scu_driver_init);

MODULE_AUTHOR("Dong Aisheng <aisheng.dong@nxp.com>");
MODULE_DESCRIPTION("IMX SCU firmware protocol driver");
MODULE_LICENSE("GPL v2");
