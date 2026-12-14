// SPDX-License-Identifier: GPL-2.0-only
/*
 * Realtek RTL8XXXU SDIO transport register access
 */

#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/mmc/sdio_func.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include "rtl8xxxu.h"
#include "regs.h"

/*
 * The Realtek WLAN I/O register window is SDIO device ID 8.  The device
 * ID is encoded in bits 16:13 and the register offset in bits 12:0.
 * This follows the address conversion in the RTL8188F vendor driver.
 */
#define RTL8XXXU_SDIO_IOREG_DEVICE_ID	8
#define RTL8XXXU_SDIO_IOREG_MASK	0x7fff

/* SDIO local register and RX FIFO address space. */
#define RTL8XXXU_SDIO_RX_DEVICE_ID	7
#define RTL8XXXU_SDIO_RX_FIFO_MASK	0x0003
#define RTL8XXXU_SDIO_REG_HIMR		0x0014
#define RTL8XXXU_SDIO_REG_HISR		0x0018
#define RTL8XXXU_SDIO_REG_RX0_REQ_LEN	0x001c
#define RTL8XXXU_SDIO_HISR_RX_REQUEST	BIT(0)
#define RTL8XXXU_SDIO_RX_DMA_SIZE	0x3f80
#define RTL8XXXU_SDIO_REG_FREE_TXPG	0x0020
#define RTL8XXXU_SDIO_REG_AC_OQT_FREEPG	0x002a
#define RTL8XXXU_SDIO_PUB_QUEUE_IDX	3
#define RTL8XXXU_SDIO_TX_HIQ_DEVICE_ID	4
#define RTL8XXXU_SDIO_TX_MIQ_DEVICE_ID	5
#define RTL8XXXU_SDIO_TX_LOQ_DEVICE_ID	6
#define RTL8XXXU_SDIO_TX_PAGE_SIZE	128
#define RTL8XXXU_SDIO_TX_QUEUE_HIGH_WATER	32
#define RTL8XXXU_SDIO_TX_QUEUE_LOW_WATER	16
#define RTL8XXXU_SDIO_TX_POLL_INTERVAL	msecs_to_jiffies(2)
#define RTL8XXXU_SDIO_TX_FIFO_MASK	0x1fff

#define RTL8XXXU_SDIO_REG_HSUS_CTRL	0x0086
#define RTL8XXXU_SDIO_HCI_RESUME_PWR_RDY	BIT(1)
#define RTL8XXXU_SDIO_HCI_SUS_CTRL		BIT(0)
#define RTL8XXXU_SDIO_HCI_RESUME_TIMEOUT	msecs_to_jiffies(200)

/*
 * The RTL8188F vendor driver resumes the SDIO HCI before accessing WLAN
 * registers below 0x100.  HSUS_CTRL is in the SDIO-local register space
 * (device ID 0), so these accesses use CMD52.
 *
 * The caller must hold the SDIO host claim.  suspend is set when this
 * helper had to leave the suspended state, allowing the caller to restore
 * it after the WLAN register transaction.
 */
static int rtl8xxxu_sdio_hci_resume(struct rtl8xxxu_priv *priv,
				    bool *suspend)
{
	unsigned long timeout = jiffies + RTL8XXXU_SDIO_HCI_RESUME_TIMEOUT;
	u8 val;
	int err;

	*suspend = false;

	/* The power-on sequence leaves the HCI active, like vendor HCI_SUS_LEAVE. */
	if (READ_ONCE(priv->sdio_hci_awake))
		return 0;

	val = sdio_readb(priv->sdio_func, RTL8XXXU_SDIO_REG_HSUS_CTRL, &err);
	if (err)
		return err;

	if ((val & RTL8XXXU_SDIO_HCI_RESUME_PWR_RDY) &&
	    !(val & RTL8XXXU_SDIO_HCI_SUS_CTRL))
		return 0;

	if (val & RTL8XXXU_SDIO_HCI_SUS_CTRL) {
		val &= ~RTL8XXXU_SDIO_HCI_SUS_CTRL;
		sdio_writeb(priv->sdio_func, val, RTL8XXXU_SDIO_REG_HSUS_CTRL, &err);
		if (err)
			return err;
	}

	*suspend = true;

	do {
		val = sdio_readb(priv->sdio_func, RTL8XXXU_SDIO_REG_HSUS_CTRL, &err);
		if (!err &&
		    (val & RTL8XXXU_SDIO_HCI_RESUME_PWR_RDY) &&
		    !(val & RTL8XXXU_SDIO_HCI_SUS_CTRL))
			return 0;

		usleep_range(1000, 2000);
	} while (time_before(jiffies, timeout));

	return err ? err : -ETIMEDOUT;
}

/* Restore HCI suspend only when the matching resume changed its state. */
static int rtl8xxxu_sdio_hci_suspend(struct rtl8xxxu_priv *priv,
				     bool suspend)
{
	u8 val;
	int err;

	if (!suspend || READ_ONCE(priv->sdio_hci_awake))
		return 0;

	val = sdio_readb(priv->sdio_func, RTL8XXXU_SDIO_REG_HSUS_CTRL, &err);
	if (err)
		return err;

	if (!(val & RTL8XXXU_SDIO_HCI_RESUME_PWR_RDY))
		return 0;

	val |= RTL8XXXU_SDIO_HCI_SUS_CTRL;
	sdio_writeb(priv->sdio_func, val, RTL8XXXU_SDIO_REG_HSUS_CTRL, &err);

	return err;
}

static unsigned int rtl8xxxu_sdio_reg_addr(u16 addr)
{
	return (RTL8XXXU_SDIO_IOREG_DEVICE_ID << 13) |
	       (addr & RTL8XXXU_SDIO_IOREG_MASK);
}

/*
 * The RTL8188F vendor SDIO driver uses CMD52 for multi-byte accesses to
 * the low WLAN register window.  Use byte accesses here as well: CMD53
 * reads in this range time out on some hosts during early chip detection.
 * The caller must hold the SDIO host claim.
 */
static int rtl8xxxu_sdio_read_cmd52(struct sdio_func *func,
				    unsigned int addr, u8 *buf,
				    unsigned int len)
{
	unsigned int i;
	int err;

	for (i = 0; i < len; i++) {
		buf[i] = sdio_readb(func, addr + i, &err);
		if (err)
			return err;
	}

	return 0;
}

/* Write a byte range with CMD52, as the RTL8188F vendor driver does. */
static int rtl8xxxu_sdio_write_cmd52(struct sdio_func *func,
				     unsigned int addr, const u8 *buf,
				     unsigned int len)
{
	unsigned int i;
	int err;

	for (i = 0; i < len; i++) {
		sdio_writeb(func, buf[i], addr + i, &err);
		if (err)
			return err;
	}

	return 0;
}

static u8 rtl8xxxu_sdio_read8(struct rtl8xxxu_priv *priv, u16 addr)
{
	struct sdio_func *func = priv->sdio_func;
	unsigned int sdio_addr = rtl8xxxu_sdio_reg_addr(addr);
	int err;
	u8 val;

	{
		bool suspend = false;

		sdio_claim_host(func);
		if (addr < 0x100)
			err = rtl8xxxu_sdio_hci_resume(priv, &suspend);
		else
			err = 0;
		if (!err)
			val = sdio_readb(func, sdio_addr, &err);
		if (suspend) {
			int suspend_err = rtl8xxxu_sdio_hci_suspend(priv, suspend);

			if (!err)
				err = suspend_err;
		}
		sdio_release_host(func);
	}

	if (err) {
		dev_err_ratelimited(priv->dev,
				    "SDIO read8 failed at %#x: %d\n",
				    addr, err);
		return 0;
	}

	return val;
}

static u16 rtl8xxxu_sdio_read16(struct rtl8xxxu_priv *priv, u16 addr)
{
	struct sdio_func *func = priv->sdio_func;
	unsigned int sdio_addr = rtl8xxxu_sdio_reg_addr(addr);
	u8 data[2];
	u16 val;
	int err;

	/* The vendor driver resumes the HCI around low WLAN registers. */
	{
		bool suspend = false;

		sdio_claim_host(func);
		if (addr < 0x100)
			err = rtl8xxxu_sdio_hci_resume(priv, &suspend);
		else
			err = 0;
		if (!err)
			err = rtl8xxxu_sdio_read_cmd52(func, sdio_addr, data,
						       sizeof(data));
		if (suspend) {
			int suspend_err;

			suspend_err = rtl8xxxu_sdio_hci_suspend(priv, suspend);
			if (!err)
				err = suspend_err;
		}
		sdio_release_host(func);
	}

	if (err) {
		dev_err_ratelimited(priv->dev,
				    "SDIO CMD52 read16 failed at %#x: %d\n",
				    addr, err);
		return 0;
	}

	val = data[0] | ((u16)data[1] << 8);

	return val;
}

static u32 rtl8xxxu_sdio_read32(struct rtl8xxxu_priv *priv, u16 addr)
{
	struct sdio_func *func = priv->sdio_func;
	unsigned int sdio_addr = rtl8xxxu_sdio_reg_addr(addr);
	u8 data[4];
	u32 val;
	int err;

	sdio_claim_host(func);
	if (addr < 0x100) {
		bool suspend = false;

		err = rtl8xxxu_sdio_hci_resume(priv, &suspend);
		if (!err)
			err = rtl8xxxu_sdio_read_cmd52(func, sdio_addr, data,
						       sizeof(data));
		if (suspend) {
			int suspend_err;

			suspend_err = rtl8xxxu_sdio_hci_suspend(priv, suspend);
			if (!err)
				err = suspend_err;
		}
		if (!err)
			val = data[0] | ((u32)data[1] << 8) |
			      ((u32)data[2] << 16) | ((u32)data[3] << 24);
	} else {
		val = sdio_readl(func, sdio_addr, &err);
	}
	sdio_release_host(func);

	if (err) {
		dev_err_ratelimited(priv->dev,
				    "SDIO read32 failed at %#x: %d\n",
				    addr, err);
		return 0;
	}

	return val;
}

static int rtl8xxxu_sdio_write8(struct rtl8xxxu_priv *priv, u16 addr,
				u8 val)
{
	struct sdio_func *func = priv->sdio_func;
	unsigned int sdio_addr = rtl8xxxu_sdio_reg_addr(addr);
	int err;

	{
		bool suspend = false;

		sdio_claim_host(func);
		if (addr < 0x100)
			err = rtl8xxxu_sdio_hci_resume(priv, &suspend);
		else
			err = 0;

		if (!err)
			sdio_writeb(func, val, sdio_addr, &err);

		if (suspend) {
			int suspend_err = rtl8xxxu_sdio_hci_suspend(priv, suspend);

			if (!err)
				err = suspend_err;
		}
		sdio_release_host(func);
	}

	if (err)
		dev_err_ratelimited(priv->dev,
				    "SDIO write8 failed at %#x: %d\n",
				    addr, err);
	else
		return sizeof(u8);

	return err;
}

static int rtl8xxxu_sdio_write16(struct rtl8xxxu_priv *priv, u16 addr,
				 u16 val)
{
	struct sdio_func *func = priv->sdio_func;
	unsigned int sdio_addr = rtl8xxxu_sdio_reg_addr(addr);
	int err;

	sdio_claim_host(func);
	if (addr < 0x100) {
		bool suspend = false;
		__le16 data = cpu_to_le16(val);

		err = rtl8xxxu_sdio_hci_resume(priv, &suspend);
		if (!err)
			err = rtl8xxxu_sdio_write_cmd52(func, sdio_addr,
							(const u8 *)&data,
							sizeof(data));
		if (suspend) {
			int suspend_err;

			suspend_err = rtl8xxxu_sdio_hci_suspend(priv, suspend);
			if (!err)
				err = suspend_err;
		}
	} else {
		sdio_writew(func, val, sdio_addr, &err);
	}
	sdio_release_host(func);

	if (err)
		dev_err_ratelimited(priv->dev,
				    "SDIO write16 failed at %#x: %d\n",
				    addr, err);
	else
		return sizeof(u16);

	return err;
}

static int rtl8xxxu_sdio_write32(struct rtl8xxxu_priv *priv, u16 addr,
				 u32 val)
{
	struct sdio_func *func = priv->sdio_func;
	unsigned int sdio_addr = rtl8xxxu_sdio_reg_addr(addr);
	int err;

	sdio_claim_host(func);
	if (addr < 0x100) {
		bool suspend = false;
		__le32 data = cpu_to_le32(val);

		err = rtl8xxxu_sdio_hci_resume(priv, &suspend);
		if (!err)
			err = rtl8xxxu_sdio_write_cmd52(func, sdio_addr,
							(const u8 *)&data,
							sizeof(data));
		if (suspend) {
			int suspend_err;

			suspend_err = rtl8xxxu_sdio_hci_suspend(priv, suspend);
			if (!err)
				err = suspend_err;
		}
	} else {
		sdio_writel(func, val, sdio_addr, &err);
	}
	sdio_release_host(func);

	if (err)
		dev_err_ratelimited(priv->dev,
				    "SDIO write32 failed at %#x: %d\n",
				    addr, err);
	else
		return sizeof(u32);

	return err;
}

static int rtl8xxxu_sdio_writeN(struct rtl8xxxu_priv *priv, u16 addr, u8 *buf, u16 len)
{
	struct sdio_func *func = priv->sdio_func;
	unsigned int sdio_addr = rtl8xxxu_sdio_reg_addr(addr);
	unsigned int offset = 0;
	u32 val;
	int err = 0;

	/*
	 * The RTL8188F vendor SDIO driver downloads firmware using 32-bit
	 * register writes, followed by byte writes for the final remainder.
	 * Keep the same access pattern instead of sending the whole firmware
	 * page as one CMD53 memory transfer.
	 */
	sdio_claim_host(func);
	while (len - offset >= sizeof(val)) {
		memcpy(&val, buf + offset, sizeof(val));
		val = le32_to_cpu((__force __le32)val);
		sdio_writel(func, val, sdio_addr + offset, &err);
		if (err)
			break;
		offset += sizeof(val);
	}

	while (!err && offset < len) {
		sdio_writeb(func, buf[offset], sdio_addr + offset, &err);
		offset++;
	}
	sdio_release_host(func);

	if (err)
		dev_err_ratelimited(priv->dev,
				    "SDIO writeN failed at %#x, len %u: %d\n",
				    addr, len, err);

	return err ? err : len;
}

static int rtl8xxxu_sdio_local_write32(struct rtl8xxxu_priv *priv,
				       unsigned int addr, u32 val)
{
	struct sdio_func *func = priv->sdio_func;
	int err;

	sdio_claim_host(func);
	sdio_writel(func, val, addr, &err);
	sdio_release_host(func);

	return err;
}

static void rtl8xxxu_sdio_tx_status(struct rtl8xxxu_priv *priv,
				    struct sk_buff *skb, bool success)
{
	struct ieee80211_tx_info *tx_info = IEEE80211_SKB_CB(skb);

	skb_pull(skb, priv->fops->tx_desc_size);
	ieee80211_tx_info_clear_status(tx_info);
	tx_info->status.rates[0].idx = -1;
	tx_info->status.rates[0].count = 0;
	if (success)
		tx_info->flags |= IEEE80211_TX_STAT_ACK;

	ieee80211_tx_status_irqsafe(priv->hw, skb);
}

/* Map the descriptor queue to the RTL8188F SDIO TX FIFO. */
static int rtl8xxxu_sdio_tx_fifo(u32 queue, u8 *device_id, u8 *page_idx)
{
	switch (queue) {
	case TXDESC_QUEUE_VO:
	case TXDESC_QUEUE_BEACON:
	case TXDESC_QUEUE_HIGH:
	case TXDESC_QUEUE_MGNT:
	case TXDESC_QUEUE_CMD:
		*device_id = RTL8XXXU_SDIO_TX_HIQ_DEVICE_ID;
		*page_idx = 0;
		break;
	case TXDESC_QUEUE_VI:
		*device_id = RTL8XXXU_SDIO_TX_MIQ_DEVICE_ID;
		*page_idx = 1;
		break;
	case TXDESC_QUEUE_BE:
	case TXDESC_QUEUE_BK:
		*device_id = RTL8XXXU_SDIO_TX_LOQ_DEVICE_ID;
		*page_idx = 2;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static u8 rtl8xxxu_sdio_get_free_pages(struct sdio_func *func, int page_idx, int *err)
{
	return sdio_readb(func, RTL8XXXU_SDIO_REG_FREE_TXPG + page_idx * 2, err);
}

static void rtl8xxxu_sdio_tx_work(struct work_struct *work)
{
	struct rtl8xxxu_priv *priv = container_of(to_delayed_work(work),
						  struct rtl8xxxu_priv,
						  sdio_tx_work);
	struct sdio_func *func = priv->sdio_func;
	struct sk_buff *skb;

	while (READ_ONCE(priv->sdio_running)) {
		struct rtl8xxxu_txdesc32 *tx_desc;
		unsigned int transfer_len, fifo_addr = 0, pages_needed;
		u8 device_id, page_idx, free_pages = 0, oqt_free = 0, public_pages = 0;
		u32 queue;
		u8 *tx_buf;
		bool allocated = false, have_resources;
		bool write_attempted = false;
		int err;

		skb = skb_dequeue(&priv->sdio_tx_queue);
		if (!skb)
			break;

		tx_desc = (struct rtl8xxxu_txdesc32 *)skb->data;
		queue = (le32_to_cpu(tx_desc->txdw1) & TXDESC_QUEUE_MASK) >>
			TXDESC_QUEUE_SHIFT;
		err = rtl8xxxu_sdio_tx_fifo(queue, &device_id, &page_idx);
		if (err) {
			dev_warn_ratelimited(priv->dev,
					     "unsupported SDIO TX queue %u\n",
					     queue);
			rtl8xxxu_sdio_tx_status(priv, skb, false);
			continue;
		}

		/* The RTL8188F TX packet buffer is allocated in 128-byte pages. */
		transfer_len = ALIGN(skb->len, 4);
		if (transfer_len == skb->len)
			transfer_len += 4;

		transfer_len = sdio_align_size(func, transfer_len);
		if (!transfer_len ||
		    transfer_len > (RTL8XXXU_SDIO_TX_FIFO_MASK << 2)) {
			dev_warn_ratelimited(priv->dev,
					     "invalid SDIO TX length %u\n",
					     transfer_len);
			rtl8xxxu_sdio_tx_status(priv, skb, false);
			continue;
		}

		/* CMD53 may transfer more bytes than the skb contains. */
		tx_buf = skb->data;
		if (transfer_len != skb->len) {
			tx_buf = kzalloc(transfer_len, GFP_KERNEL);
			if (!tx_buf) {
				rtl8xxxu_sdio_tx_status(priv, skb, false);
				continue;
			}
			allocated = true;
			memcpy(tx_buf, skb->data, skb->len);
		}

		pages_needed = DIV_ROUND_UP(transfer_len,
					    RTL8XXXU_SDIO_TX_PAGE_SIZE);
		sdio_claim_host(func);
		free_pages = rtl8xxxu_sdio_get_free_pages(func, page_idx, &err);
		if (!err)
			public_pages = rtl8xxxu_sdio_get_free_pages(func,
								    RTL8XXXU_SDIO_PUB_QUEUE_IDX,
								    &err);

		if (!err)
			oqt_free = sdio_readb(func,
					      RTL8XXXU_SDIO_REG_AC_OQT_FREEPG,
					      &err);
		else
			oqt_free = 0;

		have_resources = !err && (public_pages + free_pages) >= pages_needed && oqt_free;
		if (have_resources) {
			/* The FIFO address carries the transfer length in words. */
			fifo_addr = (device_id << 13) | (transfer_len >> 2);
			write_attempted = true;
			err = sdio_writesb(func, fifo_addr, tx_buf, transfer_len);
		}
		sdio_release_host(func);

		if (allocated)
			kfree(tx_buf);

		if (err) {
			dev_err_ratelimited(priv->dev,
					    "SDIO TX FIFO write failed: %d\n", err);
			rtl8xxxu_sdio_tx_status(priv, skb, false);
			continue;
		}

		if (!have_resources) {
			/* No hardware resources: retry after the firmware drains TX. */
			skb_queue_head(&priv->sdio_tx_queue, skb);
			mod_delayed_work(system_dfl_wq, &priv->sdio_tx_work,
					 RTL8XXXU_SDIO_TX_POLL_INTERVAL);
			break;
		}

		rtl8xxxu_sdio_tx_status(priv, skb, true);
	}

	if (READ_ONCE(priv->sdio_running) &&
	    atomic_read(&priv->sdio_tx_stopped) &&
	    skb_queue_len(&priv->sdio_tx_queue) <
	    RTL8XXXU_SDIO_TX_QUEUE_LOW_WATER) {
		if (atomic_xchg(&priv->sdio_tx_stopped, 0))
			ieee80211_wake_queues(priv->hw);
	}
}

static int rtl8xxxu_sdio_tx(struct rtl8xxxu_priv *priv, struct sk_buff *skb,
			    u32 queue)
{
	u8 device_id, page_idx;
	int err;

	if (!READ_ONCE(priv->sdio_running))
		return -ESHUTDOWN;

	err = rtl8xxxu_sdio_tx_fifo(queue, &device_id, &page_idx);
	if (err)
		return err;

	skb_queue_tail(&priv->sdio_tx_queue, skb);
	if (skb_queue_len(&priv->sdio_tx_queue) >=
	    RTL8XXXU_SDIO_TX_QUEUE_HIGH_WATER) {
		if (!atomic_xchg(&priv->sdio_tx_stopped, 1))
			ieee80211_stop_queues(priv->hw);
	}

	mod_delayed_work(system_dfl_wq, &priv->sdio_tx_work, 0);

	return 0;
}

/*
 * The SDIO IRQ callback runs with the host claimed.  Keep it short: read and
 * acknowledge the local interrupt status, then defer FIFO access to workqueue
 * context where the worker can claim the host itself.
 */
static void rtl8xxxu_sdio_interrupt(struct sdio_func *func)
{
	struct rtl8xxxu_priv *priv = sdio_get_drvdata(func);
	u32 status = 0;
	int i, err;

	if (!priv || !READ_ONCE(priv->sdio_running))
		return;

	for (i = 0; i < sizeof(status); i++) {
		u8 val;

		val = sdio_readb(func, RTL8XXXU_SDIO_REG_HISR + i, &err);
		if (err) {
			dev_err_ratelimited(priv->dev,
					    "failed to read SDIO interrupt status: %d\n",
					    err);
			return;
		}
		status |= (u32)val << (i * 8);
	}

	status &= READ_ONCE(priv->sdio_himr);
	if (!status)
		return;

	/* HISR bits are write-one-to-clear. */
	for (i = 0; i < sizeof(status); i++) {
		u8 val = status >> (i * 8);

		if (!val)
			continue;
		sdio_writeb(func, val, RTL8XXXU_SDIO_REG_HISR + i, &err);
		if (err) {
			dev_err_ratelimited(priv->dev,
					    "failed to acknowledge SDIO interrupt: %d\n",
					    err);
			return;
		}
	}

	if (status & RTL8XXXU_SDIO_HISR_RX_REQUEST)
		schedule_work(&priv->sdio_rx_work);
}

static void rtl8xxxu_sdio_rx_work(struct work_struct *work)
{
	struct rtl8xxxu_priv *priv = container_of(work, struct rtl8xxxu_priv,
						  sdio_rx_work);
	struct sdio_func *func = priv->sdio_func;

	while (READ_ONCE(priv->sdio_running)) {
		struct sk_buff *skb;
		unsigned int read_len, transfer_len, addr;
		u32 rx_len;
		u8 extra_len;
		int err;

		sdio_claim_host(func);
		rx_len = sdio_readw(func, RTL8XXXU_SDIO_REG_RX0_REQ_LEN, &err);
		if (err || !rx_len) {
			sdio_release_host(func);
			if (err)
				dev_err_ratelimited(priv->dev,
						    "failed to read SDIO RX length: %d\n",
						    err);
			break;
		}

		/* Match the RTL8188F vendor driver's extended length encoding. */
		if (!(rx_len % 256)) {
			extra_len = sdio_readb(func,
					       RTL8XXXU_SDIO_REG_RX0_REQ_LEN,
					       &err);
			if (err) {
				sdio_release_host(func);
				dev_err_ratelimited(priv->dev,
						    "failed to read extended SDIO RX length: %d\n",
						    err);
				break;
			}
			rx_len += extra_len;
		}

		if (!rx_len || rx_len > RTL8XXXU_SDIO_RX_DMA_SIZE) {
			sdio_release_host(func);
			dev_warn_ratelimited(priv->dev,
					     "invalid SDIO RX length %u\n", rx_len);
			break;
		}

		read_len = rx_len;
		transfer_len = sdio_align_size(func, read_len);
		if (transfer_len < read_len ||
		    transfer_len > RTL8XXXU_SDIO_RX_DMA_SIZE) {
			sdio_release_host(func);
			dev_warn_ratelimited(priv->dev,
					     "invalid aligned SDIO RX length %u\n",
					     transfer_len);
			break;
		}

		skb = __netdev_alloc_skb(NULL, transfer_len, GFP_KERNEL);
		if (!skb) {
			sdio_release_host(func);
			dev_warn_ratelimited(priv->dev,
					     "failed to allocate SDIO RX buffer\n");
			break;
		}

		addr = (RTL8XXXU_SDIO_RX_DEVICE_ID << 13) |
		       (priv->sdio_rx_seq++ & RTL8XXXU_SDIO_RX_FIFO_MASK);
		err = sdio_readsb(func, skb->data, addr, transfer_len);
		sdio_release_host(func);

		if (err) {
			dev_err_ratelimited(priv->dev,
					    "SDIO RX FIFO read failed: %d\n", err);
			dev_kfree_skb(skb);
			break;
		}

		skb_put(skb, read_len);
		priv->fops->parse_rx_desc(priv, skb);
	}
}

static int rtl8xxxu_sdio_start(struct ieee80211_hw *hw)
{
	struct rtl8xxxu_priv *priv = hw->priv;
	int err;

	priv->fops->enable_rf(priv);

	rtl8xxxu_write16(priv, REG_RXFLTMAP2, 0xffff);
	rtl8xxxu_write16(priv, REG_RXFLTMAP0, 0xffff);
	rtl8xxxu_write32_mask(priv, REG_OFDM0_XA_AGC_CORE1,
			      OFDM0_X_AGC_CORE1_IGI_MASK, 0x1e);

	WRITE_ONCE(priv->sdio_himr, RTL8XXXU_SDIO_HISR_RX_REQUEST);
	atomic_set(&priv->sdio_tx_stopped, 0);
	WRITE_ONCE(priv->sdio_running, true);
	err = rtl8xxxu_sdio_local_write32(priv, RTL8XXXU_SDIO_REG_HIMR,
					  RTL8XXXU_SDIO_HISR_RX_REQUEST);
	if (err) {
		WRITE_ONCE(priv->sdio_running, false);
		WRITE_ONCE(priv->sdio_himr, 0);
		priv->fops->disable_rf(priv);
		return err;
	}
	schedule_delayed_work(&priv->ra_watchdog, 2 * HZ);

	return 0;
}

static void rtl8xxxu_sdio_stop(struct ieee80211_hw *hw, bool suspend)
{
	struct rtl8xxxu_priv *priv = hw->priv;
	struct sk_buff *skb;

	(void)suspend;

	WRITE_ONCE(priv->sdio_running, false);
	WRITE_ONCE(priv->sdio_himr, 0);
	rtl8xxxu_sdio_local_write32(priv, RTL8XXXU_SDIO_REG_HIMR, 0);
	cancel_work_sync(&priv->sdio_rx_work);
	cancel_delayed_work_sync(&priv->sdio_tx_work);
	while ((skb = skb_dequeue(&priv->sdio_tx_queue)))
		rtl8xxxu_sdio_tx_status(priv, skb, false);
	atomic_set(&priv->sdio_tx_stopped, 0);

	rtl8xxxu_write8(priv, REG_TXPAUSE, 0xff);
	rtl8xxxu_write16(priv, REG_RXFLTMAP0, 0);
	rtl8xxxu_write16(priv, REG_RXFLTMAP2, 0);
	priv->fops->disable_rf(priv);

	cancel_work_sync(&priv->c2hcmd_work);
	cancel_delayed_work_sync(&priv->ra_watchdog);
	cancel_delayed_work_sync(&priv->update_beacon_work);
}

static const struct rtl8xxxu_bus_ops rtl8xxxu_sdio_bus_ops = {
	.read8 = rtl8xxxu_sdio_read8,
	.read16 = rtl8xxxu_sdio_read16,
	.read32 = rtl8xxxu_sdio_read32,
	.write8 = rtl8xxxu_sdio_write8,
	.write16 = rtl8xxxu_sdio_write16,
	.write32 = rtl8xxxu_sdio_write32,
	.writeN = rtl8xxxu_sdio_writeN,
	.tx = rtl8xxxu_sdio_tx,
	.start = rtl8xxxu_sdio_start,
	.stop = rtl8xxxu_sdio_stop,
};

static int rtl8xxxu_sdio_init(struct rtl8xxxu_priv *priv, struct sdio_func *func)
{
	int ret;

	priv->sdio_func = func;
	sdio_claim_host(func);
	ret = sdio_enable_func(func);
	if (ret)
		goto out;

	priv->sdio_func_enabled = true;
	ret = sdio_set_block_size(func, 512);
	if (ret) {
		sdio_disable_func(func);
		priv->sdio_func_enabled = false;
		goto out;
	}
out:
	sdio_release_host(func);

	if (ret) {
		dev_err(priv->dev, "failed to initialize SDIO function: %d\n",
			ret);
		priv->sdio_func = NULL;
		return ret;
	}

	priv->bus_ops = &rtl8xxxu_sdio_bus_ops;
	/*
	 * SDIO exposes the three hardware TX queues directly.  The shared
	 * queue-priority and reserved-page setup uses these fields to select
	 * the high, normal and low queue mappings.
	 */
	priv->ep_tx_high_queue = 1;
	priv->ep_tx_normal_queue = 1;
	priv->ep_tx_low_queue = 1;
	priv->ep_tx_count = 3;
	priv->sdio_himr = 0;
	priv->sdio_rx_seq = 0;
	INIT_WORK(&priv->sdio_rx_work, rtl8xxxu_sdio_rx_work);
	skb_queue_head_init(&priv->sdio_tx_queue);
	INIT_DELAYED_WORK(&priv->sdio_tx_work, rtl8xxxu_sdio_tx_work);
	atomic_set(&priv->sdio_tx_stopped, 0);
	sdio_set_drvdata(func, priv);

	sdio_claim_host(func);
	ret = sdio_claim_irq(func, rtl8xxxu_sdio_interrupt);
	sdio_release_host(func);
	if (ret) {
		dev_err(priv->dev, "failed to claim SDIO IRQ: %d\n", ret);
		sdio_set_drvdata(func, NULL);
		sdio_claim_host(func);
		sdio_disable_func(func);
		sdio_release_host(func);
		priv->sdio_func_enabled = false;
		priv->sdio_func = NULL;
		priv->bus_ops = NULL;
		return ret;
	}

	priv->sdio_irq_claimed = true;
	return 0;
}

static void rtl8xxxu_sdio_deinit(struct rtl8xxxu_priv *priv)
{
	struct sdio_func *func = priv->sdio_func;
	struct sk_buff *skb;

	if (!func)
		return;

	WRITE_ONCE(priv->sdio_running, false);
	WRITE_ONCE(priv->sdio_himr, 0);
	if (priv->sdio_func_enabled)
		rtl8xxxu_sdio_local_write32(priv, RTL8XXXU_SDIO_REG_HIMR, 0);

	cancel_work_sync(&priv->sdio_rx_work);
	cancel_delayed_work_sync(&priv->sdio_tx_work);
	while ((skb = skb_dequeue(&priv->sdio_tx_queue)))
		rtl8xxxu_sdio_tx_status(priv, skb, false);
	atomic_set(&priv->sdio_tx_stopped, 0);

	if (priv->sdio_irq_claimed) {
		sdio_claim_host(func);
		sdio_release_irq(func);
		sdio_release_host(func);
		priv->sdio_irq_claimed = false;
	}

	sdio_set_drvdata(func, NULL);
	if (priv->sdio_func_enabled) {
		sdio_claim_host(func);
		sdio_disable_func(func);
		sdio_release_host(func);
		priv->sdio_func_enabled = false;
	}

	priv->sdio_func = NULL;
	priv->bus_ops = NULL;
}

static int rtl8xxxu_sdio_probe(struct sdio_func *func,
			       const struct sdio_device_id *id)
{
	struct rtl8xxxu_priv *priv;
	struct ieee80211_hw *hw;
	int ret;

	hw = ieee80211_alloc_hw(sizeof(*priv), &rtl8xxxu_ops);
	if (!hw)
		return -ENOMEM;

	priv = hw->priv;
	priv->hw = hw;
	priv->dev = &func->dev;
	priv->fops = (struct rtl8xxxu_fileops *)id->driver_data;
	rtl8xxxu_init_priv(priv);

	ret = rtl8xxxu_sdio_init(priv, func);
	if (ret)
		goto err_free_hw;

	ret = rtl8xxxu_init_hw(hw);
	if (ret)
		goto err_sdio_deinit;

	return 0;

err_sdio_deinit:
	if (priv->power_on_attempted)
		priv->fops->power_off(priv);
	rtl8xxxu_sdio_deinit(priv);
err_free_hw:
	kfree(priv->fw_data);
	mutex_destroy(&priv->syson_indirect_access_mutex);
	mutex_destroy(&priv->h2c_mutex);
	mutex_destroy(&priv->sta_mutex);
	ieee80211_free_hw(hw);

	return ret;
}

static void rtl8xxxu_sdio_remove(struct sdio_func *func)
{
	struct rtl8xxxu_priv *priv = sdio_get_drvdata(func);
	struct ieee80211_hw *hw = priv->hw;

	rtl8xxxu_deinit_led(priv);
	ieee80211_unregister_hw(hw);
	priv->fops->power_off(priv);
	rtl8xxxu_sdio_deinit(priv);

	dev_info(priv->dev, "disconnecting SDIO device\n");

	kfree(priv->fw_data);
	mutex_destroy(&priv->syson_indirect_access_mutex);
	mutex_destroy(&priv->h2c_mutex);
	mutex_destroy(&priv->sta_mutex);
	ieee80211_free_hw(hw);
}

static const struct sdio_device_id rtl8xxxu_sdio_ids[] = {
	{ SDIO_DEVICE(0x024c, 0xf179),
	  .driver_data = (kernel_ulong_t)&rtl8188fu_fops },
#ifdef CONFIG_RTL8XXXS_UNTESTED
	{ SDIO_DEVICE(0x024c, 0xb723),
	  .driver_data = (kernel_ulong_t)&rtl8723bu_fops },
	{ SDIO_DEVICE(0x024c, 0x8179),
	  .driver_data = (kernel_ulong_t)&rtl8188eu_fops },
	{ SDIO_DEVICE(0x024c, 0x818B),
	  .driver_data = (kernel_ulong_t)&rtl8192eu_fops},
	{ SDIO_DEVICE(0x024c, 0x818C),
	  .driver_data = (kernel_ulong_t)&rtl8192fu_fops},
	{ SDIO_DEVICE(0x024c, 0xF192),
	  .driver_data = (kernel_ulong_t)&rtl8192fu_fops},
#endif
	{ }
};
MODULE_DEVICE_TABLE(sdio, rtl8xxxu_sdio_ids);

static struct sdio_driver rtl8xxxu_sdio_driver = {
	.name = "rtl8xxxs",
	.id_table = rtl8xxxu_sdio_ids,
	.probe = rtl8xxxu_sdio_probe,
	.remove = rtl8xxxu_sdio_remove,
};

module_sdio_driver(rtl8xxxu_sdio_driver);
MODULE_DESCRIPTION("RTL8XXXS SDIO mac80211 Wireless LAN Driver");
MODULE_LICENSE("GPL");

