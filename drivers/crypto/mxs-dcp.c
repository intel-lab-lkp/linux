// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Freescale i.MX23/i.MX28 Data Co-Processor driver
 *
 * Copyright (C) 2013 Marek Vasut <marex@denx.de>
 */

#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/kernel.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/stmp_device.h>
#include <linux/clk.h>
#include <linux/timer.h>
#include <linux/workqueue.h>
#include <soc/fsl/dcp.h>

#include <crypto/aes.h>
#include <crypto/sha1.h>
#include <crypto/sha2.h>
#include <crypto/internal/hash.h>
#include <crypto/internal/skcipher.h>
#include <crypto/scatterwalk.h>

#define DCP_MAX_CHANS	4
#define DCP_BUF_SZ	PAGE_SIZE
#define DCP_SHA_PAY_SZ  64

/* Number of transfers prepared in advance for each channel. */
#define DCP_NR_SLOTS	2

#define DCP_TIMEOUT_MS	1000

/*
 * Null hashes to align with hw behavior on imx6sl and ull
 * these are flipped for consistency with hw output
 */
static const uint8_t sha1_null_hash[] =
	"\x09\x07\xd8\xaf\x90\x18\x60\x95\xef\xbf"
	"\x55\x32\x0d\x4b\x6b\x5e\xee\xa3\x39\xda";

static const uint8_t sha256_null_hash[] =
	"\x55\xb8\x52\x78\x1b\x99\x95\xa4"
	"\x4c\x93\x9b\x64\xe4\x41\xae\x27"
	"\x24\xb9\x6f\x99\xc8\xf4\xfb\x9a"
	"\x14\x1c\xfc\x98\x42\xc4\xb0\xe3";

/* DCP DMA descriptor. */
struct dcp_dma_desc {
	uint32_t	next_cmd_addr;
	uint32_t	control0;
	uint32_t	control1;
	uint32_t	source;
	uint32_t	destination;
	uint32_t	size;
	uint32_t	payload;
	uint32_t	status;
};

/* Descriptor and payload of a transfer. */
struct dcp_hw_slot {
	struct dcp_dma_desc	desc;
	uint8_t			payload[DCP_SHA_PAY_SZ];
};

/* Coherent aligned block for bounce buffering. */
struct dcp_coherent_block {
	uint8_t			aes_in_buf[DCP_NR_SLOTS][DCP_BUF_SZ];
	uint8_t			sha_in_buf[DCP_BUF_SZ];
	uint8_t			sha_out_buf[DCP_SHA_PAY_SZ];

	struct dcp_dma_desc	desc[DCP_MAX_CHANS];

	struct dcp_hw_slot	hw[DCP_MAX_CHANS][DCP_NR_SLOTS];
};

/* Transfer of a chunk of a request. */
struct dcp_slot {
	struct dcp_hw_slot		*hw;
	uint8_t				*in_buf;
	uint8_t				*out_buf;
	dma_addr_t			out_phys;
	struct crypto_async_request	*req;
	unsigned int			len;
	bool				init;
	bool				last;
};

struct dcp;

struct dcp_chan_ops {
	/* Prepare the next chunk of the request in the slot. */
	void (*prepare)(struct dcp *sdcp, struct dcp_slot *slot);
	/* Process the result, return the result of the request if last. */
	int (*finish)(struct dcp *sdcp, struct dcp_slot *slot);
};

struct dcp_channel {
	const struct dcp_chan_ops	*ops;
	struct crypto_queue		queue;
	/* Request with chunks that have not been prepared yet. */
	struct crypto_async_request	*req;
	/* Prepared slots, the first one is processed by the hardware if busy. */
	struct dcp_slot			slot[DCP_NR_SLOTS];
	unsigned int			first;
	unsigned int			count;
	bool				busy;
	unsigned long			started;
	struct timer_list		timer;
};

struct dcp {
	struct device			*dev;
	void __iomem			*base;

	uint32_t			caps;

	struct dcp_coherent_block	*coh;
	dma_addr_t			coh_phys;
	uint8_t				*aes_out_buf;
	dma_addr_t			aes_out_phys;

	/* Protects the channels and the hardware. */
	spinlock_t			lock;
	struct dcp_channel		chan[DCP_MAX_CHANS];
	/* Set when the device is going away, no requests are accepted. */
	bool				dead;

	/* Protects the status of the interrupts, taken inside the lock. */
	spinlock_t			irq_lock;
	uint32_t			irq_stat;
	int				irq[2];
	struct work_struct		done_work;

	struct completion		completion[DCP_MAX_CHANS];
	struct task_struct		*thread[DCP_MAX_CHANS];
	struct crypto_queue		queue[DCP_MAX_CHANS];
	struct clk			*dcp_clk;
};

enum dcp_chan {
	DCP_CHAN_HASH_SHA	= 0,
	DCP_CHAN_CRYPTO		= 2,
};

struct dcp_async_ctx {
	/* Common context */
	enum dcp_chan	chan;
	uint32_t	fill;

	/* SHA Hash-specific context */
	struct mutex			mutex;
	uint32_t			alg;
	unsigned int			hot:1;

	/* Crypto-specific context */
	struct crypto_skcipher		*fallback;
	unsigned int			key_len;
	uint8_t				key[AES_KEYSIZE_128];
	bool				key_referenced;
};

struct dcp_aes_req_ctx {
	unsigned int	enc:1;
	unsigned int	ecb:1;
	unsigned int		prepared;
	struct scatter_walk	src_walk;
	struct scatter_walk	dst_walk;
	struct skcipher_request fallback_req;	// keep at the end
};

struct dcp_sha_req_ctx {
	unsigned int	init:1;
	unsigned int	fini:1;
};

struct dcp_export_state {
	struct dcp_sha_req_ctx req_ctx;
	struct dcp_async_ctx async_ctx;
};

/* Requests to complete after the lock has been released. */
#define DCP_MAX_DONE	(DCP_MAX_CHANS * (2 * DCP_NR_SLOTS + 1))

struct dcp_done {
	unsigned int			n;
	struct {
		struct crypto_async_request	*req;
		int				err;
	} r[DCP_MAX_DONE];
};

/*
 * There can even be only one instance of the MXS DCP due to the
 * design of Linux Crypto API.
 */
static struct dcp *global_sdcp;

/* DCP register layout. */
#define MXS_DCP_CTRL				0x00
#define MXS_DCP_CTRL_GATHER_RESIDUAL_WRITES	(1 << 23)
#define MXS_DCP_CTRL_ENABLE_CONTEXT_CACHING	(1 << 22)

#define MXS_DCP_STAT				0x10
#define MXS_DCP_STAT_CLR			0x18
#define MXS_DCP_STAT_IRQ_MASK			0xf
#define MXS_DCP_STAT_CUR_CHANNEL_MASK		(0xf << 24)

#define MXS_DCP_CHANNELCTRL			0x20
#define MXS_DCP_CHANNELCTRL_ENABLE_CHANNEL_MASK	0xff

#define MXS_DCP_CAPABILITY1			0x40
#define MXS_DCP_CAPABILITY1_SHA256		(4 << 16)
#define MXS_DCP_CAPABILITY1_SHA1		(1 << 16)
#define MXS_DCP_CAPABILITY1_AES128		(1 << 0)

#define MXS_DCP_CONTEXT				0x50

#define MXS_DCP_CH_N_CMDPTR(n)			(0x100 + ((n) * 0x40))

#define MXS_DCP_CH_N_SEMA(n)			(0x110 + ((n) * 0x40))

#define MXS_DCP_CH_N_STAT(n)			(0x120 + ((n) * 0x40))
#define MXS_DCP_CH_N_STAT_CLR(n)		(0x128 + ((n) * 0x40))

/* DMA descriptor bits. */
#define MXS_DCP_CONTROL0_HASH_TERM		(1 << 13)
#define MXS_DCP_CONTROL0_HASH_INIT		(1 << 12)
#define MXS_DCP_CONTROL0_PAYLOAD_KEY		(1 << 11)
#define MXS_DCP_CONTROL0_OTP_KEY		(1 << 10)
#define MXS_DCP_CONTROL0_CIPHER_ENCRYPT		(1 << 8)
#define MXS_DCP_CONTROL0_CIPHER_INIT		(1 << 9)
#define MXS_DCP_CONTROL0_ENABLE_HASH		(1 << 6)
#define MXS_DCP_CONTROL0_ENABLE_CIPHER		(1 << 5)
#define MXS_DCP_CONTROL0_DECR_SEMAPHORE		(1 << 1)
#define MXS_DCP_CONTROL0_INTERRUPT		(1 << 0)

#define MXS_DCP_CONTROL1_HASH_SELECT_SHA256	(2 << 16)
#define MXS_DCP_CONTROL1_HASH_SELECT_SHA1	(0 << 16)
#define MXS_DCP_CONTROL1_CIPHER_MODE_CBC	(1 << 4)
#define MXS_DCP_CONTROL1_CIPHER_MODE_ECB	(0 << 4)
#define MXS_DCP_CONTROL1_CIPHER_SELECT_AES128	(0 << 0)

#define MXS_DCP_CONTROL1_KEY_SELECT_SHIFT	8

static void dcp_done_add(struct dcp_done *done,
			 struct crypto_async_request *req, int err)
{
	if (WARN_ON_ONCE(done->n == DCP_MAX_DONE))
		return;

	done->r[done->n].req = req;
	done->r[done->n].err = err;
	done->n++;
}

static void dcp_done_complete(struct dcp_done *done)
{
	unsigned int i;

	for (i = 0; i < done->n; i++)
		crypto_request_complete(done->r[i].req, done->r[i].err);
}

/* DMA address of a member of the coherent block. */
static dma_addr_t dcp_phys(struct dcp *sdcp, void *p)
{
	return sdcp->coh_phys + ((uint8_t *)p - (uint8_t *)sdcp->coh);
}

static int mxs_dcp_start_dma(struct dcp_async_ctx *actx)
{
	struct dcp *sdcp = global_sdcp;
	const int chan = actx->chan;
	uint32_t stat;
	unsigned long ret;
	struct dcp_dma_desc *desc = &sdcp->coh->desc[actx->chan];

	reinit_completion(&sdcp->completion[chan]);

	/* Clear status register. */
	writel(0xffffffff, sdcp->base + MXS_DCP_CH_N_STAT_CLR(chan));

	/* Load the DMA descriptor. */
	writel(dcp_phys(sdcp, desc), sdcp->base + MXS_DCP_CH_N_CMDPTR(chan));

	/* Increment the semaphore to start the DMA transfer. */
	writel(1, sdcp->base + MXS_DCP_CH_N_SEMA(chan));

	ret = wait_for_completion_timeout(&sdcp->completion[chan],
					  msecs_to_jiffies(1000));
	if (!ret) {
		dev_err(sdcp->dev, "Channel %i timeout (DCP_STAT=0x%08x)\n",
			chan, readl(sdcp->base + MXS_DCP_STAT));
		return -ETIMEDOUT;
	}

	stat = readl(sdcp->base + MXS_DCP_CH_N_STAT(chan));
	if (stat & 0xff) {
		dev_err(sdcp->dev, "Channel %i error (CH_STAT=0x%08x)\n",
			chan, stat);
		return -EINVAL;
	}

	return 0;
}

/* Start the first prepared slot, called with the lock held. */
static void dcp_chan_start(struct dcp *sdcp, int chan)
{
	struct dcp_channel *ch = &sdcp->chan[chan];
	struct dcp_slot *slot = &ch->slot[ch->first];

	/* Load the DMA descriptor. */
	writel(dcp_phys(sdcp, &slot->hw->desc),
	       sdcp->base + MXS_DCP_CH_N_CMDPTR(chan));

	/* Increment the semaphore to start the DMA transfer. */
	writel(1, sdcp->base + MXS_DCP_CH_N_SEMA(chan));

	ch->busy = true;
	ch->started = jiffies;

	/* The timer is rearmed by the BH work while the channel is busy. */
	if (!timer_pending(&ch->timer))
		mod_timer(&ch->timer, ch->started +
			  msecs_to_jiffies(DCP_TIMEOUT_MS));
}

/*
 * Prepare the chunks of the current request and of the queued requests in the
 * free slots and start the hardware if it is idle. Called with the lock held.
 * Without @done, no requests are taken from the queue.
 */
static void dcp_chan_fill(struct dcp *sdcp, int chan, struct dcp_done *done)
{
	struct dcp_channel *ch = &sdcp->chan[chan];
	struct crypto_async_request *backlog;
	struct dcp_slot *slot;

	while (ch->count < DCP_NR_SLOTS) {
		if (!ch->req) {
			if (!done)
				break;

			backlog = crypto_get_backlog(&ch->queue);
			ch->req = crypto_dequeue_request(&ch->queue);
			if (backlog)
				dcp_done_add(done, backlog, -EINPROGRESS);
			if (!ch->req)
				break;
		}

		slot = &ch->slot[(ch->first + ch->count) % DCP_NR_SLOTS];
		slot->req = ch->req;
		ch->ops->prepare(sdcp, slot);
		ch->count++;

		if (slot->last)
			ch->req = NULL;

		/* Let the hardware work while the next slot is prepared. */
		if (!ch->busy)
			dcp_chan_start(sdcp, chan);
	}
}

/*
 * Check the transfer of the first slot of a busy channel, called with the
 * lock held. Returns -EINPROGRESS if the hardware has not finished it yet.
 */
static int dcp_chan_check(struct dcp *sdcp, int chan, uint32_t irq_stat)
{
	struct dcp_channel *ch = &sdcp->chan[chan];
	uint32_t stat;

	if (!(irq_stat & BIT(chan))) {
		if (time_before(jiffies, ch->started +
				msecs_to_jiffies(DCP_TIMEOUT_MS)))
			return -EINPROGRESS;

		dev_err(sdcp->dev, "Channel %i timeout (DCP_STAT=0x%08x)\n",
			chan, readl(sdcp->base + MXS_DCP_STAT));
		return -ETIMEDOUT;
	}

	stat = readl(sdcp->base + MXS_DCP_CH_N_STAT(chan));
	if (stat & 0xff) {
		dev_err(sdcp->dev, "Channel %i error (CH_STAT=0x%08x)\n",
			chan, stat);
		return -EIO;
	}

	return 0;
}

/* The hardware finished the first slot, called with the lock held. */
static void dcp_chan_done(struct dcp *sdcp, int chan, struct dcp_done *done)
{
	struct dcp_channel *ch = &sdcp->chan[chan];
	struct dcp_slot *slot = &ch->slot[ch->first];
	int ret;

	ch->busy = false;
	ch->first = (ch->first + 1) % DCP_NR_SLOTS;
	ch->count--;

	/* Keep the hardware busy while the result is processed. */
	if (ch->count)
		dcp_chan_start(sdcp, chan);

	ret = ch->ops->finish(sdcp, slot);
	if (slot->last)
		dcp_done_add(done, slot->req, ret);
}

/* Fail the requests of the channel, called with the lock held. */
static void dcp_chan_fail(struct dcp *sdcp, int chan, int err,
			  struct dcp_done *done)
{
	struct dcp_channel *ch = &sdcp->chan[chan];
	struct dcp_slot *slot;
	unsigned int i;

	for (i = 0; i < ch->count; i++) {
		slot = &ch->slot[(ch->first + i) % DCP_NR_SLOTS];
		if (slot->last)
			dcp_done_add(done, slot->req, err);
	}
	if (ch->req)
		dcp_done_add(done, ch->req, err);

	ch->req = NULL;
	ch->count = 0;
	ch->busy = false;
}

/*
 * Let the hardware finish the transfer in progress before a reset of the
 * block, which could lock up the bus otherwise.
 */
static void dcp_wait_idle(struct dcp *sdcp)
{
	uint32_t stat;

	/* Do not let the hardware start the transfers that are waiting. */
	writel(MXS_DCP_CHANNELCTRL_ENABLE_CHANNEL_MASK,
	       sdcp->base + MXS_DCP_CHANNELCTRL + STMP_OFFSET_REG_CLR);

	/* A transfer that does not finish in time is reset anyway. */
	if (readl_poll_timeout_atomic(sdcp->base + MXS_DCP_STAT, stat,
				      !(stat & MXS_DCP_STAT_CUR_CHANNEL_MASK),
				      1, 1000))
		dev_warn(sdcp->dev, "Reset during a transfer (DCP_STAT=0x%08x)\n",
			 stat);
}

static void mxs_dcp_done_work(struct work_struct *work)
{
	struct dcp *sdcp = container_of(work, struct dcp, done_work);
	struct dcp_done done = { };
	struct dcp_channel *ch;
	uint32_t stat;
	int chan, ret;

	spin_lock(&sdcp->lock);

	spin_lock_irq(&sdcp->irq_lock);
	stat = sdcp->irq_stat;
	sdcp->irq_stat = 0;
	spin_unlock_irq(&sdcp->irq_lock);

	for (chan = 0; chan < DCP_MAX_CHANS; chan++) {
		ch = &sdcp->chan[chan];
		if (!ch->busy)
			continue;

		ret = dcp_chan_check(sdcp, chan, stat);
		if (!ret)
			dcp_chan_done(sdcp, chan, &done);
		else if (ret != -EINPROGRESS)
			dcp_chan_fail(sdcp, chan, ret, &done);
	}

	for (chan = 0; chan < DCP_MAX_CHANS; chan++) {
		ch = &sdcp->chan[chan];
		if (!ch->ops)
			continue;

		dcp_chan_fill(sdcp, chan, &done);

		if (ch->busy && !timer_pending(&ch->timer))
			mod_timer(&ch->timer, ch->started +
				  msecs_to_jiffies(DCP_TIMEOUT_MS));
	}

	spin_unlock(&sdcp->lock);

	dcp_done_complete(&done);
}

static void mxs_dcp_timeout(struct timer_list *t)
{
	queue_work(system_bh_wq, &global_sdcp->done_work);
}

static int dcp_enqueue(struct dcp *sdcp, int chan,
		       struct crypto_async_request *req)
{
	struct dcp_channel *ch = &sdcp->chan[chan];
	int ret = -EINPROGRESS;

	spin_lock_bh(&sdcp->lock);

	if (unlikely(sdcp->dead)) {
		ret = -ENODEV;
	} else if (ch->req || ch->queue.qlen || ch->count == DCP_NR_SLOTS) {
		ret = crypto_enqueue_request(&ch->queue, req);
		if (!ch->req && ch->count < DCP_NR_SLOTS)
			queue_work(system_bh_wq, &sdcp->done_work);
	} else {
		/* Start the request directly from the context of the caller. */
		ch->req = req;
		dcp_chan_fill(sdcp, chan, NULL);
	}

	spin_unlock_bh(&sdcp->lock);

	return ret;
}

/*
 * Encryption (AES128)
 */
static void mxs_dcp_aes_prepare(struct dcp *sdcp, struct dcp_slot *slot)
{
	struct skcipher_request *req = skcipher_request_cast(slot->req);
	struct dcp_async_ctx *actx = crypto_tfm_ctx(req->base.tfm);
	struct dcp_aes_req_ctx *rctx = skcipher_request_ctx(req);
	struct dcp_dma_desc *desc = &slot->hw->desc;
	uint8_t *iv = slot->hw->payload;
	unsigned int len;

	slot->init = !rctx->prepared;
	if (slot->init) {
		scatterwalk_start(&rctx->src_walk, req->src);
		scatterwalk_start(&rctx->dst_walk, req->dst);
	}

	len = min_t(unsigned int, req->cryptlen - rctx->prepared, DCP_BUF_SZ);
	memcpy_from_scatterwalk(slot->in_buf, &rctx->src_walk, len);
	dma_sync_single_for_device(sdcp->dev, slot->out_phys, len,
				   DMA_FROM_DEVICE);

	slot->len = len;
	rctx->prepared += len;
	slot->last = rctx->prepared == req->cryptlen;

	/* Fill in the DMA descriptor. */
	desc->control0 = MXS_DCP_CONTROL0_DECR_SEMAPHORE |
		    MXS_DCP_CONTROL0_INTERRUPT |
		    MXS_DCP_CONTROL0_ENABLE_CIPHER;

	if (!actx->key_referenced)
		/* Payload contains the key. */
		desc->control0 |= MXS_DCP_CONTROL0_PAYLOAD_KEY;
	else if (actx->key[0] == DCP_PAES_KEY_OTP)
		/* Set OTP key bit to select the key via KEY_SELECT. */
		desc->control0 |= MXS_DCP_CONTROL0_OTP_KEY;

	if (rctx->enc)
		desc->control0 |= MXS_DCP_CONTROL0_CIPHER_ENCRYPT;

	desc->control1 = MXS_DCP_CONTROL1_CIPHER_SELECT_AES128;

	if (rctx->ecb)
		desc->control1 |= MXS_DCP_CONTROL1_CIPHER_MODE_ECB;
	else
		desc->control1 |= MXS_DCP_CONTROL1_CIPHER_MODE_CBC;

	if (actx->key_referenced) {
		/* Payload contains only the IV. */
		desc->control1 |= actx->key[0] <<
				  MXS_DCP_CONTROL1_KEY_SELECT_SHIFT;
	} else {
		/* Payload contains the key followed by the IV. */
		memcpy(iv, actx->key, AES_KEYSIZE_128);
		iv += AES_KEYSIZE_128;
	}

	/*
	 * The IV is passed with the first chunk only, the hardware continues
	 * with the IV saved in the context for the following chunks.
	 */
	if (slot->init && !rctx->ecb) {
		desc->control0 |= MXS_DCP_CONTROL0_CIPHER_INIT;
		memcpy(iv, req->iv, AES_BLOCK_SIZE);
	} else {
		memset(iv, 0, AES_BLOCK_SIZE);
	}

	desc->next_cmd_addr = 0;
	desc->source = dcp_phys(sdcp, slot->in_buf);
	desc->destination = slot->out_phys;
	desc->size = len;
	desc->payload = dcp_phys(sdcp, slot->hw->payload);
	desc->status = 0;
}

static int mxs_dcp_aes_finish(struct dcp *sdcp, struct dcp_slot *slot)
{
	struct skcipher_request *req = skcipher_request_cast(slot->req);
	struct dcp_aes_req_ctx *rctx = skcipher_request_ctx(req);

	dma_sync_single_for_cpu(sdcp->dev, slot->out_phys, slot->len,
				DMA_FROM_DEVICE);
	memcpy_to_scatterwalk(&rctx->dst_walk, slot->out_buf, slot->len);

	/* Copy the IV for CBC for chaining */
	if (slot->last && !rctx->ecb) {
		if (rctx->enc)
			memcpy(req->iv,
			       slot->out_buf + slot->len - AES_BLOCK_SIZE,
			       AES_BLOCK_SIZE);
		else
			memcpy(req->iv,
			       slot->in_buf + slot->len - AES_BLOCK_SIZE,
			       AES_BLOCK_SIZE);
	}

	return 0;
}

static const struct dcp_chan_ops mxs_dcp_aes_ops = {
	.prepare	= mxs_dcp_aes_prepare,
	.finish		= mxs_dcp_aes_finish,
};

static int mxs_dcp_block_fallback(struct skcipher_request *req, int enc)
{
	struct crypto_skcipher *tfm = crypto_skcipher_reqtfm(req);
	struct dcp_aes_req_ctx *rctx = skcipher_request_ctx(req);
	struct dcp_async_ctx *ctx = crypto_skcipher_ctx(tfm);
	int ret;

	skcipher_request_set_tfm(&rctx->fallback_req, ctx->fallback);
	skcipher_request_set_callback(&rctx->fallback_req, req->base.flags,
				      req->base.complete, req->base.data);
	skcipher_request_set_crypt(&rctx->fallback_req, req->src, req->dst,
				   req->cryptlen, req->iv);

	if (enc)
		ret = crypto_skcipher_encrypt(&rctx->fallback_req);
	else
		ret = crypto_skcipher_decrypt(&rctx->fallback_req);

	return ret;
}

static int mxs_dcp_aes_enqueue(struct skcipher_request *req, int enc, int ecb)
{
	struct dcp *sdcp = global_sdcp;
	struct crypto_async_request *arq = &req->base;
	struct dcp_async_ctx *actx = crypto_tfm_ctx(arq->tfm);
	struct dcp_aes_req_ctx *rctx = skcipher_request_ctx(req);

	if (!req->cryptlen)
		return 0;

	if (unlikely(actx->key_len != AES_KEYSIZE_128 && !actx->key_referenced))
		return mxs_dcp_block_fallback(req, enc);

	if (req->cryptlen % AES_BLOCK_SIZE)
		return -EINVAL;

	rctx->enc = enc;
	rctx->ecb = ecb;
	rctx->prepared = 0;

	return dcp_enqueue(sdcp, DCP_CHAN_CRYPTO, arq);
}

static int mxs_dcp_aes_ecb_decrypt(struct skcipher_request *req)
{
	return mxs_dcp_aes_enqueue(req, 0, 1);
}

static int mxs_dcp_aes_ecb_encrypt(struct skcipher_request *req)
{
	return mxs_dcp_aes_enqueue(req, 1, 1);
}

static int mxs_dcp_aes_cbc_decrypt(struct skcipher_request *req)
{
	return mxs_dcp_aes_enqueue(req, 0, 0);
}

static int mxs_dcp_aes_cbc_encrypt(struct skcipher_request *req)
{
	return mxs_dcp_aes_enqueue(req, 1, 0);
}

static int mxs_dcp_aes_setkey(struct crypto_skcipher *tfm, const u8 *key,
			      unsigned int len)
{
	struct dcp_async_ctx *actx = crypto_skcipher_ctx(tfm);

	/*
	 * AES 128 is supposed by the hardware, store key into temporary
	 * buffer and exit. We must use the temporary buffer here, since
	 * there can still be an operation in progress.
	 */
	actx->key_len = len;
	actx->key_referenced = false;
	if (len == AES_KEYSIZE_128) {
		memcpy(actx->key, key, len);
		return 0;
	}

	/*
	 * If the requested AES key size is not supported by the hardware,
	 * but is supported by in-kernel software implementation, we use
	 * software fallback.
	 */
	crypto_skcipher_clear_flags(actx->fallback, CRYPTO_TFM_REQ_MASK);
	crypto_skcipher_set_flags(actx->fallback,
				  tfm->base.crt_flags & CRYPTO_TFM_REQ_MASK);
	return crypto_skcipher_setkey(actx->fallback, key, len);
}

static int mxs_dcp_aes_setrefkey(struct crypto_skcipher *tfm, const u8 *key,
				 unsigned int len)
{
	struct dcp_async_ctx *actx = crypto_skcipher_ctx(tfm);

	if (len != DCP_PAES_KEYSIZE)
		return -EINVAL;

	switch (key[0]) {
	case DCP_PAES_KEY_SLOT0:
	case DCP_PAES_KEY_SLOT1:
	case DCP_PAES_KEY_SLOT2:
	case DCP_PAES_KEY_SLOT3:
	case DCP_PAES_KEY_UNIQUE:
	case DCP_PAES_KEY_OTP:
		memcpy(actx->key, key, len);
		actx->key_len = len;
		actx->key_referenced = true;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static int mxs_dcp_aes_fallback_init_tfm(struct crypto_skcipher *tfm)
{
	const char *name = crypto_tfm_alg_name(crypto_skcipher_tfm(tfm));
	struct dcp_async_ctx *actx = crypto_skcipher_ctx(tfm);
	struct crypto_skcipher *blk;

	blk = crypto_alloc_skcipher(name, 0, CRYPTO_ALG_NEED_FALLBACK);
	if (IS_ERR(blk))
		return PTR_ERR(blk);

	actx->fallback = blk;
	crypto_skcipher_set_reqsize(tfm, sizeof(struct dcp_aes_req_ctx) +
					 crypto_skcipher_reqsize(blk));
	return 0;
}

static void mxs_dcp_aes_fallback_exit_tfm(struct crypto_skcipher *tfm)
{
	struct dcp_async_ctx *actx = crypto_skcipher_ctx(tfm);

	crypto_free_skcipher(actx->fallback);
}

static int mxs_dcp_paes_init_tfm(struct crypto_skcipher *tfm)
{
	crypto_skcipher_set_reqsize(tfm, sizeof(struct dcp_aes_req_ctx));

	return 0;
}

/*
 * Hashing (SHA1/SHA256)
 */
static int mxs_dcp_run_sha(struct ahash_request *req)
{
	struct dcp *sdcp = global_sdcp;

	struct crypto_ahash *tfm = crypto_ahash_reqtfm(req);
	struct dcp_async_ctx *actx = crypto_ahash_ctx(tfm);
	struct dcp_sha_req_ctx *rctx = ahash_request_ctx(req);
	struct dcp_dma_desc *desc = &sdcp->coh->desc[actx->chan];

	/* Fill in the DMA descriptor. */
	desc->control0 = MXS_DCP_CONTROL0_DECR_SEMAPHORE |
		    MXS_DCP_CONTROL0_INTERRUPT |
		    MXS_DCP_CONTROL0_ENABLE_HASH;
	if (rctx->init)
		desc->control0 |= MXS_DCP_CONTROL0_HASH_INIT;

	desc->control1 = actx->alg;
	desc->next_cmd_addr = 0;
	desc->source = dcp_phys(sdcp, sdcp->coh->sha_in_buf);
	desc->destination = 0;
	desc->size = actx->fill;
	desc->payload = 0;
	desc->status = 0;

	/*
	 * Align driver with hw behavior when generating null hashes
	 */
	if (rctx->init && rctx->fini && desc->size == 0) {
		struct hash_alg_common *halg = crypto_hash_alg_common(tfm);
		const uint8_t *sha_buf =
			(actx->alg == MXS_DCP_CONTROL1_HASH_SELECT_SHA1) ?
			sha1_null_hash : sha256_null_hash;
		memcpy(sdcp->coh->sha_out_buf, sha_buf, halg->digestsize);
		return 0;
	}

	/* Set HASH_TERM bit for last transfer block. */
	if (rctx->fini) {
		desc->control0 |= MXS_DCP_CONTROL0_HASH_TERM;
		desc->payload = dcp_phys(sdcp, sdcp->coh->sha_out_buf);
	}

	return mxs_dcp_start_dma(actx);
}

static int dcp_sha_req_to_buf(struct crypto_async_request *arq)
{
	struct dcp *sdcp = global_sdcp;

	struct ahash_request *req = ahash_request_cast(arq);
	struct crypto_ahash *tfm = crypto_ahash_reqtfm(req);
	struct dcp_async_ctx *actx = crypto_ahash_ctx(tfm);
	struct dcp_sha_req_ctx *rctx = ahash_request_ctx(req);
	struct hash_alg_common *halg = crypto_hash_alg_common(tfm);

	uint8_t *in_buf = sdcp->coh->sha_in_buf;
	uint8_t digest[SHA256_DIGEST_SIZE];

	struct scatterlist *src;

	unsigned int i, len, clen, oft = 0;
	int ret;

	int fin = rctx->fini;
	if (fin)
		rctx->fini = 0;

	src = req->src;
	len = req->nbytes;

	while (len) {
		if (actx->fill + len > DCP_BUF_SZ)
			clen = DCP_BUF_SZ - actx->fill;
		else
			clen = len;

		scatterwalk_map_and_copy(in_buf + actx->fill, src, oft, clen,
					 0);

		len -= clen;
		oft += clen;
		actx->fill += clen;

		/*
		 * If we filled the buffer and still have some
		 * more data, submit the buffer.
		 */
		if (len && actx->fill == DCP_BUF_SZ) {
			ret = mxs_dcp_run_sha(req);
			if (ret)
				return ret;
			actx->fill = 0;
			rctx->init = 0;
		}
	}

	if (fin) {
		rctx->fini = 1;

		/* Submit whatever is left. */
		if (!req->result)
			return -EINVAL;

		ret = mxs_dcp_run_sha(req);
		if (ret)
			return ret;

		actx->fill = 0;

		/* For some reason the result is flipped */
		memcpy(digest, sdcp->coh->sha_out_buf, halg->digestsize);
		for (i = 0; i < halg->digestsize; i++)
			req->result[i] = digest[halg->digestsize - i - 1];
	}

	return 0;
}

static int dcp_chan_thread_sha(void *data)
{
	struct dcp *sdcp = global_sdcp;
	const int chan = DCP_CHAN_HASH_SHA;

	struct crypto_async_request *backlog;
	struct crypto_async_request *arq;
	int ret;

	while (!kthread_should_stop()) {
		set_current_state(TASK_INTERRUPTIBLE);

		spin_lock_bh(&sdcp->lock);
		backlog = crypto_get_backlog(&sdcp->queue[chan]);
		arq = crypto_dequeue_request(&sdcp->queue[chan]);
		spin_unlock_bh(&sdcp->lock);

		if (!backlog && !arq) {
			schedule();
			continue;
		}

		set_current_state(TASK_RUNNING);

		if (backlog) {
			local_bh_disable();
			crypto_request_complete(backlog, -EINPROGRESS);
			local_bh_enable();
		}

		if (arq) {
			ret = dcp_sha_req_to_buf(arq);
			local_bh_disable();
			crypto_request_complete(arq, ret);
			local_bh_enable();
		}
	}

	return 0;
}

static int dcp_sha_init(struct ahash_request *req)
{
	struct crypto_ahash *tfm = crypto_ahash_reqtfm(req);
	struct dcp_async_ctx *actx = crypto_ahash_ctx(tfm);

	struct hash_alg_common *halg = crypto_hash_alg_common(tfm);

	/*
	 * Start hashing session. The code below only inits the
	 * hashing session context, nothing more.
	 */
	memset(actx, 0, sizeof(*actx));

	if (strcmp(halg->base.cra_name, "sha1") == 0)
		actx->alg = MXS_DCP_CONTROL1_HASH_SELECT_SHA1;
	else
		actx->alg = MXS_DCP_CONTROL1_HASH_SELECT_SHA256;

	actx->fill = 0;
	actx->hot = 0;
	actx->chan = DCP_CHAN_HASH_SHA;

	mutex_init(&actx->mutex);

	return 0;
}

static int dcp_sha_update_fx(struct ahash_request *req, int fini)
{
	struct dcp *sdcp = global_sdcp;

	struct dcp_sha_req_ctx *rctx = ahash_request_ctx(req);
	struct crypto_ahash *tfm = crypto_ahash_reqtfm(req);
	struct dcp_async_ctx *actx = crypto_ahash_ctx(tfm);

	int ret;

	/*
	 * Ignore requests that have no data in them and are not
	 * the trailing requests in the stream of requests.
	 */
	if (!req->nbytes && !fini)
		return 0;

	mutex_lock(&actx->mutex);

	rctx->fini = fini;

	if (!actx->hot) {
		actx->hot = 1;
		rctx->init = 1;
	}

	spin_lock_bh(&sdcp->lock);
	ret = crypto_enqueue_request(&sdcp->queue[actx->chan], &req->base);
	spin_unlock_bh(&sdcp->lock);

	wake_up_process(sdcp->thread[actx->chan]);
	mutex_unlock(&actx->mutex);

	return ret;
}

static int dcp_sha_update(struct ahash_request *req)
{
	return dcp_sha_update_fx(req, 0);
}

static int dcp_sha_final(struct ahash_request *req)
{
	ahash_request_set_crypt(req, NULL, req->result, 0);
	req->nbytes = 0;
	return dcp_sha_update_fx(req, 1);
}

static int dcp_sha_finup(struct ahash_request *req)
{
	return dcp_sha_update_fx(req, 1);
}

static int dcp_sha_digest(struct ahash_request *req)
{
	int ret;

	ret = dcp_sha_init(req);
	if (ret)
		return ret;

	return dcp_sha_finup(req);
}

static int dcp_sha_import(struct ahash_request *req, const void *in)
{
	struct dcp_sha_req_ctx *rctx = ahash_request_ctx(req);
	struct crypto_ahash *tfm = crypto_ahash_reqtfm(req);
	struct dcp_async_ctx *actx = crypto_ahash_ctx(tfm);
	const struct dcp_export_state *export = in;

	memset(rctx, 0, sizeof(struct dcp_sha_req_ctx));
	memset(actx, 0, sizeof(struct dcp_async_ctx));
	memcpy(rctx, &export->req_ctx, sizeof(struct dcp_sha_req_ctx));
	memcpy(actx, &export->async_ctx, sizeof(struct dcp_async_ctx));

	return 0;
}

static int dcp_sha_export(struct ahash_request *req, void *out)
{
	struct dcp_sha_req_ctx *rctx_state = ahash_request_ctx(req);
	struct crypto_ahash *tfm = crypto_ahash_reqtfm(req);
	struct dcp_async_ctx *actx_state = crypto_ahash_ctx(tfm);
	struct dcp_export_state *export = out;

	memcpy(&export->req_ctx, rctx_state, sizeof(struct dcp_sha_req_ctx));
	memcpy(&export->async_ctx, actx_state, sizeof(struct dcp_async_ctx));

	return 0;
}

static int dcp_sha_cra_init(struct crypto_tfm *tfm)
{
	crypto_ahash_set_reqsize(__crypto_ahash_cast(tfm),
				 sizeof(struct dcp_sha_req_ctx));
	return 0;
}

static void dcp_sha_cra_exit(struct crypto_tfm *tfm)
{
}

/* AES 128 ECB and AES 128 CBC */
static struct skcipher_alg dcp_aes_algs[] = {
	{
		.base.cra_name		= "ecb(aes)",
		.base.cra_driver_name	= "ecb-aes-dcp",
		.base.cra_priority	= 400,
		.base.cra_alignmask	= 15,
		.base.cra_flags		= CRYPTO_ALG_ASYNC |
					  CRYPTO_ALG_NEED_FALLBACK,
		.base.cra_blocksize	= AES_BLOCK_SIZE,
		.base.cra_ctxsize	= sizeof(struct dcp_async_ctx),
		.base.cra_module	= THIS_MODULE,

		.min_keysize		= AES_MIN_KEY_SIZE,
		.max_keysize		= AES_MAX_KEY_SIZE,
		.setkey			= mxs_dcp_aes_setkey,
		.encrypt		= mxs_dcp_aes_ecb_encrypt,
		.decrypt		= mxs_dcp_aes_ecb_decrypt,
		.init			= mxs_dcp_aes_fallback_init_tfm,
		.exit			= mxs_dcp_aes_fallback_exit_tfm,
	}, {
		.base.cra_name		= "cbc(aes)",
		.base.cra_driver_name	= "cbc-aes-dcp",
		.base.cra_priority	= 400,
		.base.cra_alignmask	= 15,
		.base.cra_flags		= CRYPTO_ALG_ASYNC |
					  CRYPTO_ALG_NEED_FALLBACK,
		.base.cra_blocksize	= AES_BLOCK_SIZE,
		.base.cra_ctxsize	= sizeof(struct dcp_async_ctx),
		.base.cra_module	= THIS_MODULE,

		.min_keysize		= AES_MIN_KEY_SIZE,
		.max_keysize		= AES_MAX_KEY_SIZE,
		.setkey			= mxs_dcp_aes_setkey,
		.encrypt		= mxs_dcp_aes_cbc_encrypt,
		.decrypt		= mxs_dcp_aes_cbc_decrypt,
		.ivsize			= AES_BLOCK_SIZE,
		.init			= mxs_dcp_aes_fallback_init_tfm,
		.exit			= mxs_dcp_aes_fallback_exit_tfm,
	}, {
		.base.cra_name		= "ecb(paes)",
		.base.cra_driver_name	= "ecb-paes-dcp",
		.base.cra_priority	= 401,
		.base.cra_alignmask	= 15,
		.base.cra_flags		= CRYPTO_ALG_ASYNC | CRYPTO_ALG_INTERNAL,
		.base.cra_blocksize	= AES_BLOCK_SIZE,
		.base.cra_ctxsize	= sizeof(struct dcp_async_ctx),
		.base.cra_module	= THIS_MODULE,

		.min_keysize		= DCP_PAES_KEYSIZE,
		.max_keysize		= DCP_PAES_KEYSIZE,
		.setkey			= mxs_dcp_aes_setrefkey,
		.encrypt		= mxs_dcp_aes_ecb_encrypt,
		.decrypt		= mxs_dcp_aes_ecb_decrypt,
		.init			= mxs_dcp_paes_init_tfm,
	}, {
		.base.cra_name		= "cbc(paes)",
		.base.cra_driver_name	= "cbc-paes-dcp",
		.base.cra_priority	= 401,
		.base.cra_alignmask	= 15,
		.base.cra_flags		= CRYPTO_ALG_ASYNC | CRYPTO_ALG_INTERNAL,
		.base.cra_blocksize	= AES_BLOCK_SIZE,
		.base.cra_ctxsize	= sizeof(struct dcp_async_ctx),
		.base.cra_module	= THIS_MODULE,

		.min_keysize		= DCP_PAES_KEYSIZE,
		.max_keysize		= DCP_PAES_KEYSIZE,
		.setkey			= mxs_dcp_aes_setrefkey,
		.encrypt		= mxs_dcp_aes_cbc_encrypt,
		.decrypt		= mxs_dcp_aes_cbc_decrypt,
		.ivsize			= AES_BLOCK_SIZE,
		.init			= mxs_dcp_paes_init_tfm,
	},
};

/* SHA1 */
static struct ahash_alg dcp_sha1_alg = {
	.init	= dcp_sha_init,
	.update	= dcp_sha_update,
	.final	= dcp_sha_final,
	.finup	= dcp_sha_finup,
	.digest	= dcp_sha_digest,
	.import = dcp_sha_import,
	.export = dcp_sha_export,
	.halg	= {
		.digestsize	= SHA1_DIGEST_SIZE,
		.statesize	= sizeof(struct dcp_export_state),
		.base		= {
			.cra_name		= "sha1",
			.cra_driver_name	= "sha1-dcp",
			.cra_priority		= 400,
			.cra_flags		= CRYPTO_ALG_ASYNC,
			.cra_blocksize		= SHA1_BLOCK_SIZE,
			.cra_ctxsize		= sizeof(struct dcp_async_ctx),
			.cra_module		= THIS_MODULE,
			.cra_init		= dcp_sha_cra_init,
			.cra_exit		= dcp_sha_cra_exit,
		},
	},
};

/* SHA256 */
static struct ahash_alg dcp_sha256_alg = {
	.init	= dcp_sha_init,
	.update	= dcp_sha_update,
	.final	= dcp_sha_final,
	.finup	= dcp_sha_finup,
	.digest	= dcp_sha_digest,
	.import = dcp_sha_import,
	.export = dcp_sha_export,
	.halg	= {
		.digestsize	= SHA256_DIGEST_SIZE,
		.statesize	= sizeof(struct dcp_export_state),
		.base		= {
			.cra_name		= "sha256",
			.cra_driver_name	= "sha256-dcp",
			.cra_priority		= 400,
			.cra_flags		= CRYPTO_ALG_ASYNC,
			.cra_blocksize		= SHA256_BLOCK_SIZE,
			.cra_ctxsize		= sizeof(struct dcp_async_ctx),
			.cra_module		= THIS_MODULE,
			.cra_init		= dcp_sha_cra_init,
			.cra_exit		= dcp_sha_cra_exit,
		},
	},
};

static irqreturn_t mxs_dcp_irq(int irq, void *context)
{
	struct dcp *sdcp = context;
	unsigned long flags;
	uint32_t stat;
	int i;

	/*
	 * The status is shared by both interrupt lines, a finished transfer
	 * must be reported to the BH work exactly once.
	 */
	spin_lock_irqsave(&sdcp->irq_lock, flags);

	stat = readl(sdcp->base + MXS_DCP_STAT);
	stat &= MXS_DCP_STAT_IRQ_MASK;

	/* Clear the interrupts. */
	if (stat)
		writel(stat, sdcp->base + MXS_DCP_STAT_CLR);

	sdcp->irq_stat |= stat;

	spin_unlock_irqrestore(&sdcp->irq_lock, flags);

	if (!stat)
		return IRQ_NONE;

	/* Complete the DMA requests that finished. */
	for (i = 0; i < DCP_MAX_CHANS; i++)
		if (stat & (1 << i))
			complete(&sdcp->completion[i]);

	/* Let the BH work process the finished transfers. */
	queue_work(system_bh_wq, &sdcp->done_work);

	return IRQ_HANDLED;
}

/* Fail the requests in the queue of the channel. */
static void dcp_chan_drain(struct dcp_channel *ch, int err)
{
	struct crypto_async_request *backlog, *req;

	for (;;) {
		backlog = crypto_get_backlog(&ch->queue);
		req = crypto_dequeue_request(&ch->queue);
		if (!req)
			break;

		if (backlog)
			crypto_request_complete(backlog, -EINPROGRESS);
		crypto_request_complete(req, err);
	}
}

/*
 * Stop the deferred processing of the transfers and the hardware and fail
 * the requests that have not been finished.
 */
static void mxs_dcp_quiesce(struct dcp *sdcp)
{
	struct dcp_done done = { };
	int chan;

	/* Do not accept new requests. */
	spin_lock_bh(&sdcp->lock);
	sdcp->dead = true;
	spin_unlock_bh(&sdcp->lock);

	/* Nothing else uses the channels and the hardware after this. */
	disable_irq(sdcp->irq[0]);
	disable_irq(sdcp->irq[1]);
	for (chan = 0; chan < DCP_MAX_CHANS; chan++) {
		if (sdcp->chan[chan].ops)
			timer_shutdown_sync(&sdcp->chan[chan].timer);
	}
	cancel_work_sync(&sdcp->done_work);

	spin_lock_bh(&sdcp->lock);

	dcp_wait_idle(sdcp);
	stmp_reset_block(sdcp->base);

	for (chan = 0; chan < DCP_MAX_CHANS; chan++) {
		if (sdcp->chan[chan].ops)
			dcp_chan_fail(sdcp, chan, -ENODEV, &done);
	}

	spin_unlock_bh(&sdcp->lock);

	local_bh_disable();
	dcp_done_complete(&done);
	for (chan = 0; chan < DCP_MAX_CHANS; chan++) {
		if (sdcp->chan[chan].ops)
			dcp_chan_drain(&sdcp->chan[chan], -ENODEV);
	}
	local_bh_enable();
}

static void mxs_dcp_free_out_buf(void *data)
{
	struct dcp *sdcp = data;

	dma_free_noncoherent(sdcp->dev, DCP_NR_SLOTS * DCP_BUF_SZ,
			     sdcp->aes_out_buf, sdcp->aes_out_phys,
			     DMA_FROM_DEVICE);
}

static void mxs_dcp_init_chan(struct dcp *sdcp, int chan,
			      const struct dcp_chan_ops *ops)
{
	struct dcp_channel *ch = &sdcp->chan[chan];
	struct dcp_slot *slot;
	int i;

	ch->ops = ops;
	crypto_init_queue(&ch->queue, 50);
	timer_setup(&ch->timer, mxs_dcp_timeout, 0);

	for (i = 0; i < DCP_NR_SLOTS; i++) {
		slot = &ch->slot[i];
		slot->hw = &sdcp->coh->hw[chan][i];
		slot->in_buf = sdcp->coh->aes_in_buf[i];
		slot->out_buf = sdcp->aes_out_buf + i * DCP_BUF_SZ;
		slot->out_phys = sdcp->aes_out_phys + i * DCP_BUF_SZ;
	}
}

static int mxs_dcp_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct dcp *sdcp = NULL;
	int i, ret;
	int dcp_vmi_irq, dcp_irq;

	if (global_sdcp) {
		dev_err(dev, "Only one DCP instance allowed!\n");
		return -ENODEV;
	}

	dcp_vmi_irq = platform_get_irq(pdev, 0);
	if (dcp_vmi_irq < 0)
		return dcp_vmi_irq;

	dcp_irq = platform_get_irq(pdev, 1);
	if (dcp_irq < 0)
		return dcp_irq;

	sdcp = devm_kzalloc(dev, sizeof(*sdcp), GFP_KERNEL);
	if (!sdcp)
		return -ENOMEM;

	sdcp->dev = dev;
	sdcp->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(sdcp->base))
		return PTR_ERR(sdcp->base);

	spin_lock_init(&sdcp->lock);
	spin_lock_init(&sdcp->irq_lock);
	INIT_WORK(&sdcp->done_work, mxs_dcp_done_work);
	sdcp->irq[0] = dcp_vmi_irq;
	sdcp->irq[1] = dcp_irq;

	for (i = 0; i < DCP_MAX_CHANS; i++) {
		init_completion(&sdcp->completion[i]);
		crypto_init_queue(&sdcp->queue[i], 50);
	}

	/* Allocate coherent helper block. */
	sdcp->coh = dmam_alloc_coherent(dev, sizeof(*sdcp->coh),
					&sdcp->coh_phys, GFP_KERNEL);
	if (!sdcp->coh)
		return -ENOMEM;

	/* The output buffer is synchronized for each transfer. */
	sdcp->aes_out_buf = dma_alloc_noncoherent(dev, DCP_NR_SLOTS * DCP_BUF_SZ,
						  &sdcp->aes_out_phys,
						  DMA_FROM_DEVICE, GFP_KERNEL);
	if (!sdcp->aes_out_buf)
		return -ENOMEM;

	ret = devm_add_action_or_reset(dev, mxs_dcp_free_out_buf, sdcp);
	if (ret)
		return ret;

	mxs_dcp_init_chan(sdcp, DCP_CHAN_CRYPTO, &mxs_dcp_aes_ops);

	/* DCP clock is optional, only used on some SOCs */
	sdcp->dcp_clk = devm_clk_get_optional_enabled(dev, "dcp");
	if (IS_ERR(sdcp->dcp_clk))
		return PTR_ERR(sdcp->dcp_clk);

	/* Restart the DCP block. */
	ret = stmp_reset_block(sdcp->base);
	if (ret) {
		dev_err(dev, "Failed reset\n");
		return ret;
	}

	/* Initialize control register. */
	writel(MXS_DCP_CTRL_GATHER_RESIDUAL_WRITES |
	       MXS_DCP_CTRL_ENABLE_CONTEXT_CACHING | 0xf,
	       sdcp->base + MXS_DCP_CTRL);

	/* Enable all DCP DMA channels. */
	writel(MXS_DCP_CHANNELCTRL_ENABLE_CHANNEL_MASK,
	       sdcp->base + MXS_DCP_CHANNELCTRL);

	/*
	 * We do not enable context switching. Give the context buffer a
	 * pointer to an illegal address so if context switching is
	 * inadvertantly enabled, the DCP will return an error instead of
	 * trashing good memory. The DCP DMA cannot access ROM, so any ROM
	 * address will do.
	 */
	writel(0xffff0000, sdcp->base + MXS_DCP_CONTEXT);
	for (i = 0; i < DCP_MAX_CHANS; i++)
		writel(0xffffffff, sdcp->base + MXS_DCP_CH_N_STAT_CLR(i));
	writel(0xffffffff, sdcp->base + MXS_DCP_STAT_CLR);

	/* No interrupt can be pending after the reset of the block. */
	ret = devm_request_irq(dev, dcp_vmi_irq, mxs_dcp_irq, 0,
			       "dcp-vmi-irq", sdcp);
	if (ret)
		return ret;

	ret = devm_request_irq(dev, dcp_irq, mxs_dcp_irq, 0,
			       "dcp-irq", sdcp);
	if (ret)
		return ret;

	global_sdcp = sdcp;

	platform_set_drvdata(pdev, sdcp);

	/* Create the SHA handler thread. */
	sdcp->thread[DCP_CHAN_HASH_SHA] = kthread_run(dcp_chan_thread_sha,
						      NULL, "mxs_dcp_chan/sha");
	if (IS_ERR(sdcp->thread[DCP_CHAN_HASH_SHA])) {
		dev_err(dev, "Error starting SHA thread!\n");
		ret = PTR_ERR(sdcp->thread[DCP_CHAN_HASH_SHA]);
		goto err_clear_global;
	}

	/* Register the various crypto algorithms. */
	sdcp->caps = readl(sdcp->base + MXS_DCP_CAPABILITY1);

	/* The core needs a software fallback for each hash. */
	if (!IS_ENABLED(CONFIG_CRYPTO_SHA1))
		sdcp->caps &= ~MXS_DCP_CAPABILITY1_SHA1;
	if (!IS_ENABLED(CONFIG_CRYPTO_SHA256))
		sdcp->caps &= ~MXS_DCP_CAPABILITY1_SHA256;

	if (sdcp->caps & MXS_DCP_CAPABILITY1_AES128) {
		ret = crypto_register_skciphers(dcp_aes_algs,
						ARRAY_SIZE(dcp_aes_algs));
		if (ret) {
			/* Failed to register algorithm. */
			dev_err(dev, "Failed to register AES crypto!\n");
			goto err_destroy_sha_thread;
		}
	}

	if (sdcp->caps & MXS_DCP_CAPABILITY1_SHA1) {
		ret = crypto_register_ahash(&dcp_sha1_alg);
		if (ret) {
			dev_err(dev, "Failed to register %s hash!\n",
				dcp_sha1_alg.halg.base.cra_name);
			goto err_unregister_aes;
		}
	}

	if (sdcp->caps & MXS_DCP_CAPABILITY1_SHA256) {
		ret = crypto_register_ahash(&dcp_sha256_alg);
		if (ret) {
			dev_err(dev, "Failed to register %s hash!\n",
				dcp_sha256_alg.halg.base.cra_name);
			goto err_unregister_sha1;
		}
	}

	return 0;

err_unregister_sha1:
	if (sdcp->caps & MXS_DCP_CAPABILITY1_SHA1)
		crypto_unregister_ahash(&dcp_sha1_alg);

err_unregister_aes:
	if (sdcp->caps & MXS_DCP_CAPABILITY1_AES128)
		crypto_unregister_skciphers(dcp_aes_algs, ARRAY_SIZE(dcp_aes_algs));

err_destroy_sha_thread:
	kthread_stop(sdcp->thread[DCP_CHAN_HASH_SHA]);

err_clear_global:
	mxs_dcp_quiesce(sdcp);
	global_sdcp = NULL;

	return ret;
}

static void mxs_dcp_remove(struct platform_device *pdev)
{
	struct dcp *sdcp = platform_get_drvdata(pdev);

	if (sdcp->caps & MXS_DCP_CAPABILITY1_SHA256)
		crypto_unregister_ahash(&dcp_sha256_alg);

	if (sdcp->caps & MXS_DCP_CAPABILITY1_SHA1)
		crypto_unregister_ahash(&dcp_sha1_alg);

	if (sdcp->caps & MXS_DCP_CAPABILITY1_AES128)
		crypto_unregister_skciphers(dcp_aes_algs, ARRAY_SIZE(dcp_aes_algs));

	kthread_stop(sdcp->thread[DCP_CHAN_HASH_SHA]);

	mxs_dcp_quiesce(sdcp);

	platform_set_drvdata(pdev, NULL);

	global_sdcp = NULL;
}

static const struct of_device_id mxs_dcp_dt_ids[] = {
	{ .compatible = "fsl,imx23-dcp", .data = NULL, },
	{ .compatible = "fsl,imx28-dcp", .data = NULL, },
	{ /* sentinel */ }
};

MODULE_DEVICE_TABLE(of, mxs_dcp_dt_ids);

static struct platform_driver mxs_dcp_driver = {
	.probe	= mxs_dcp_probe,
	.remove = mxs_dcp_remove,
	.driver	= {
		.name		= "mxs-dcp",
		.of_match_table	= mxs_dcp_dt_ids,
		.suppress_bind_attrs = true,
	},
};

module_platform_driver(mxs_dcp_driver);

MODULE_AUTHOR("Marek Vasut <marex@denx.de>");
MODULE_DESCRIPTION("Freescale MXS DCP Driver");
MODULE_LICENSE("GPL");
MODULE_ALIAS("platform:mxs-dcp");
