// SPDX-License-Identifier: BSD-3-Clause-Clear

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/usb.h>

#include "mt7603.h"
#include "mac.h"
#include "mcu.h"

#define MT_UDMA_WLCFG_0			0x50029018
#define MT_UDMA_WLCFG_0_TX_EN		BIT(23)
#define MT_UDMA_WLCFG_0_RX_EN		BIT(22)
#define MT_UDMA_WLCFG_0_RX_AGG_EN	BIT(21)
#define MT_UDMA_WLCFG_0_RX_MPSZ_PAD0	BIT(18)
#define MT_UDMA_WLCFG_0_RX_AGG_LMT	GENMASK(15, 8)
#define MT_UDMA_WLCFG_0_RX_AGG_TO	GENMASK(7, 0)

static const struct usb_device_id mt7603u_device_table[] = {
	{ USB_DEVICE_AND_INTERFACE_INFO(0x0e8d, 0x7603, 0xff, 0xff, 0xff) },
	{ },
};

static const struct {
	u32 phys;
	u32 start;
	u32 size;
} mt7603u_mac_map[] = {
	{ 0x60000000, 0x20000, 0x200 },
	{ 0x60100000, 0x21000, 0x200 },
	{ 0x60110000, 0x21200, 0x200 },
	{ 0x60120000, 0x21400, 0x200 },
	{ 0x60130000, 0x21600, 0x200 },
	{ 0x60140000, 0x21800, 0x200 },
	{ 0x60150000, 0x21a00, 0x200 },
	{ 0x60160000, 0x21c00, 0x200 },
	{ 0x60170000, 0x21e00, 0x200 },
	{ 0x60180000, 0x22000, 0x1000 },
	{ 0x60190000, 0x23000, 0x200 },
	{ 0x601a0000, 0x23200, 0x200 },
	{ 0x60300000, 0x24000, 0x400 },
	{ 0x60310000, 0x24400, 0x200 },
	{ 0x60320000, 0x28000, 0x4000 },
	{ 0x60330000, 0x2c000, 0x200 },
	{ 0x60400000, 0x2d000, 0x200 },
};

static u32 mt7603u_addr(u32 addr)
{
	int i;

	if (addr < 0x2000)
		return 0x80020000 + addr;
	if (addr < 0x4000)
		return 0x80000000 + addr - 0x2000;
	if (addr < 0x8000)
		return 0x50000000 + addr - 0x4000;
	if (addr < 0x10000)
		return 0xa0000000 + addr - 0x8000;
	if (addr < 0x20000)
		return 0x60200000 + addr - 0x10000;
	if (addr < 0x40000) {
		for (i = 0; i < ARRAY_SIZE(mt7603u_mac_map); i++) {
			u32 start = mt7603u_mac_map[i].start;

			if (addr >= start && addr < start + mt7603u_mac_map[i].size)
				return mt7603u_mac_map[i].phys + addr - start;
		}
		return addr;
	}
	if (addr < 0x80000)
		return 0xa5000000 + addr - 0x40000;
	if (addr >= 0xc0000 && addr < 0xc0100)
		return 0x800c0000 + addr - 0xc0000;

	return addr;
}

static u32 mt7603u_rr(struct mt76_dev *dev, u32 addr)
{
	u32 ret;

	mutex_lock(&dev->usb.usb_ctrl_mtx);
	ret = ___mt76u_rr(dev, MT_VEND_READ_EXT, USB_DIR_IN | USB_TYPE_VENDOR,
			  mt7603u_addr(addr));
	mutex_unlock(&dev->usb.usb_ctrl_mtx);

	return ret;
}

static void mt7603u_wr(struct mt76_dev *dev, u32 addr, u32 val)
{
	mutex_lock(&dev->usb.usb_ctrl_mtx);
	___mt76u_wr(dev, MT_VEND_WRITE_EXT, USB_DIR_OUT | USB_TYPE_VENDOR,
		    mt7603u_addr(addr), val);
	mutex_unlock(&dev->usb.usb_ctrl_mtx);
}

static u32 mt7603u_rmw(struct mt76_dev *dev, u32 addr, u32 mask, u32 val)
{
	u32 phys = mt7603u_addr(addr);

	mutex_lock(&dev->usb.usb_ctrl_mtx);
	val |= ___mt76u_rr(dev, MT_VEND_READ_EXT,
			   USB_DIR_IN | USB_TYPE_VENDOR, phys) & ~mask;
	___mt76u_wr(dev, MT_VEND_WRITE_EXT, USB_DIR_OUT | USB_TYPE_VENDOR,
		    phys, val);
	mutex_unlock(&dev->usb.usb_ctrl_mtx);

	return val;
}

static void mt7603u_write_copy(struct mt76_dev *dev, u32 offset,
			       const void *data, int len)
{
	const u32 *val = data;
	int i;

	for (i = 0; i < len / 4; i++)
		mt7603u_wr(dev, offset + i * 4, val[i]);
}

static void mt7603u_read_copy(struct mt76_dev *dev, u32 offset,
			      void *data, int len)
{
	u32 *val = data;
	int i;

	for (i = 0; i < len / 4; i++)
		val[i] = mt7603u_rr(dev, offset + i * 4);
}

static int mt7603u_enable_udma(struct mt7603_dev *dev)
{
	u32 val;

	val = mt76_rr(dev, MT_UDMA_WLCFG_0);
	val &= ~(MT_UDMA_WLCFG_0_RX_AGG_EN | MT_UDMA_WLCFG_0_RX_AGG_LMT |
		 MT_UDMA_WLCFG_0_RX_AGG_TO);
	val |= MT_UDMA_WLCFG_0_TX_EN | MT_UDMA_WLCFG_0_RX_EN |
	       MT_UDMA_WLCFG_0_RX_MPSZ_PAD0 |
	       FIELD_PREP(MT_UDMA_WLCFG_0_RX_AGG_LMT, 0x15) |
	       FIELD_PREP(MT_UDMA_WLCFG_0_RX_AGG_TO, 0x80);
	mt76_wr(dev, MT_UDMA_WLCFG_0, val);

	return 0;
}

static int mt7603u_mcu_send_msg(struct mt76_dev *mdev, struct sk_buff *skb,
				int cmd, int *seq)
{
	struct mt7603_dev *dev = container_of(mdev, struct mt7603_dev, mt76);
	int ret, pad;

	mt7603_mcu_fill_msg(dev, skb, cmd, seq);

	pad = round_up(skb->len, 4) + 4 - skb->len;
	ret = mt76_skb_adjust_pad(skb, pad);
	if (ret < 0)
		goto out;

	ret = mt76u_bulk_msg(mdev, skb->data, skb->len, NULL, 1000,
			     MT_EP_OUT_INBAND_CMD);
out:
	dev_kfree_skb(skb);

	return ret;
}

static int mt7603u_mcu_init(struct mt7603_dev *dev)
{
	static const struct mt76_mcu_ops mt7603u_mcu_ops = {
		.headroom = sizeof(struct mt7603_mcu_txd),
		.tailroom = 8,
		.mcu_skb_send_msg = mt7603u_mcu_send_msg,
		.mcu_parse_response = mt7603_mcu_parse_response,
	};

	dev->mt76.mcu_ops = &mt7603u_mcu_ops;

	return mt7603_load_firmware(dev);
}

static int
mt7603u_tx_prepare_skb(struct mt76_dev *mdev, void *txwi_ptr,
		       enum mt76_txq_id qid, struct mt76_wcid *wcid,
		       struct ieee80211_sta *sta,
		       struct mt76_tx_info *tx_info)
{
	struct sk_buff *skb = tx_info->skb;
	__le32 *txwi;
	int ret, len, pad;

	ret = skb_cow_head(skb, MT_TXD_SIZE + 2);
	if (ret)
		return ret;

	pad = ieee80211_get_hdrlen_from_skb(skb) % 4 ? 2 : 0;
	mt76_insert_hdr_pad(skb);
	txwi = (__le32 *)(skb->data - MT_TXD_SIZE);
	memset(txwi, 0, MT_TXD_SIZE);
	ret = mt7603_tx_prepare_skb(mdev, txwi, qid, wcid, sta, tx_info);
	if (ret)
		return ret;

	le32p_replace_bits(&txwi[1], pad, MT_TXD1_HDR_PAD);
	skb_push(skb, MT_TXD_SIZE);
	len = round_up(skb->len, 4);
	le32p_replace_bits(&txwi[0], len, MT_TXD0_TX_BYTES);

	return mt76_skb_adjust_pad(skb, len + 4 - skb->len);
}

static void mt7603u_tx_complete_skb(struct mt76_dev *mdev,
				    struct mt76_queue_entry *e)
{
	struct sk_buff *skb = e->skb;
	int hdr_len;

	skb_pull(skb, MT_TXD_SIZE);
	hdr_len = ieee80211_get_hdrlen_from_skb(skb);
	if (hdr_len % 4) {
		memmove(skb->data + 2, skb->data, hdr_len);
		skb_pull(skb, 2);
	}
	mt76_tx_complete_skb(mdev, e->wcid, skb);
}

static int mt7603u_probe(struct usb_interface *usb_intf,
			 const struct usb_device_id *id)
{
	static const struct mt76_driver_ops drv_ops = {
		.txwi_size = MT_TXD_SIZE,
		.drv_flags = MT_DRV_RX_DMA_HDR | MT_DRV_HW_MGMT_TXQ |
			     MT_DRV_SW_RX_AIRTIME,
		.survey_flags = SURVEY_INFO_TIME_TX,
		.tx_prepare_skb = mt7603u_tx_prepare_skb,
		.tx_complete_skb = mt7603u_tx_complete_skb,
		.rx_skb = mt7603_queue_rx_skb,
		.sta_ps = mt7603_sta_ps,
		.sta_add = mt7603_sta_add,
		.sta_event = mt7603_sta_event,
		.sta_remove = mt7603_sta_remove,
		.update_survey = mt7603_update_channel,
		.set_channel = mt7603_set_channel,
	};
	static struct mt76_bus_ops bus_ops = {
		.rr = mt7603u_rr,
		.wr = mt7603u_wr,
		.rmw = mt7603u_rmw,
		.read_copy = mt7603u_read_copy,
		.write_copy = mt7603u_write_copy,
		.type = MT76_BUS_USB,
	};
	struct usb_device *udev = interface_to_usbdev(usb_intf);
	struct mt7603_dev *dev;
	struct mt76_dev *mdev;
	int ret;

	mdev = mt76_alloc_device(&usb_intf->dev, sizeof(*dev), &mt7603_ops,
				 &drv_ops);
	if (!mdev)
		return -ENOMEM;

	dev = container_of(mdev, struct mt7603_dev, mt76);
	udev = usb_get_dev(udev);
	usb_reset_device(udev);

	usb_set_intfdata(usb_intf, dev);

	ret = __mt76u_init(mdev, usb_intf, &bus_ops);
	if (ret < 0)
		goto error;

	mdev->rev = (mt76_rr(dev, MT_HW_CHIPID) << 16) |
		    (mt76_rr(dev, MT_HW_REV) & 0xff);
	dev_info(mdev->dev, "ASIC revision: %08x\n", mdev->rev);

	ret = mt7603u_enable_udma(dev);
	if (ret)
		goto error;

	ret = mt76u_alloc_mcu_queue(mdev);
	if (ret)
		goto error;

	ret = mt76u_alloc_queues(mdev);
	if (ret)
		goto error;

	set_bit(MT76_STATE_INITIALIZED, &dev->mphy.state);

	ret = mt7603u_mcu_init(dev);
	if (ret)
		goto error;

	mt76_hw(dev)->extra_tx_headroom = MT_TXD_SIZE + 2;

	ret = mt7603_register_device(dev);
	if (ret)
		goto error;

	return 0;

error:
	clear_bit(MT76_STATE_INITIALIZED, &dev->mphy.state);
	mt76u_queues_deinit(mdev);
	usb_set_intfdata(usb_intf, NULL);
	usb_put_dev(interface_to_usbdev(usb_intf));
	mt76_free_device(mdev);

	return ret;
}

static void mt7603u_disconnect(struct usb_interface *usb_intf)
{
	struct mt7603_dev *dev = usb_get_intfdata(usb_intf);

	if (!dev)
		return;

	if (test_bit(MT76_STATE_REGISTERED, &dev->mphy.state)) {
		mt76_unregister_device(&dev->mt76);
		mt7603_stop_pre_tbtt_timer(dev);
		cancel_work_sync(&dev->rate_work);
		cancel_work_sync(&dev->ps_work);
	}

	clear_bit(MT76_STATE_INITIALIZED, &dev->mphy.state);
	mt76u_queues_deinit(&dev->mt76);
	usb_set_intfdata(usb_intf, NULL);
	usb_put_dev(interface_to_usbdev(usb_intf));
	mt76_free_device(&dev->mt76);
}

MODULE_DEVICE_TABLE(usb, mt7603u_device_table);
MODULE_FIRMWARE(MT7603_FIRMWARE_E2);

static struct usb_driver mt7603u_driver = {
	.name		= KBUILD_MODNAME,
	.id_table	= mt7603u_device_table,
	.probe		= mt7603u_probe,
	.disconnect	= mt7603u_disconnect,
	.soft_unbind	= 1,
	.disable_hub_initiated_lpm = 1,
};
module_usb_driver(mt7603u_driver);

MODULE_DESCRIPTION("MediaTek MT7603U (USB) wireless driver");
MODULE_LICENSE("Dual BSD/GPL");
