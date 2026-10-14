// SPDX-License-Identifier: BSD-3-Clause-Clear
/* Copyright (C) 2023 MediaTek Inc. */

#include "mt7925.h"
#include "mac.h"
#include "mcu.h"

static int
mt7925_reg_set(void *data, u64 val)
{
	struct mt792x_dev *dev = data;
	u32 regval = val;

	mt792x_mutex_acquire(dev);
	mt7925_mcu_regval(dev, dev->mt76.debugfs_reg, &regval, true);
	mt792x_mutex_release(dev);

	return 0;
}

static int
mt7925_reg_get(void *data, u64 *val)
{
	struct mt792x_dev *dev = data;
	u32 regval;
	int ret;

	mt792x_mutex_acquire(dev);
	ret = mt7925_mcu_regval(dev, dev->mt76.debugfs_reg, &regval, false);
	mt792x_mutex_release(dev);
	if (!ret)
		*val = regval;

	return 0;
}

DEFINE_DEBUGFS_ATTRIBUTE(fops_regval, mt7925_reg_get, mt7925_reg_set,
			 "0x%08llx\n");
static int
mt7925_fw_debug_set(void *data, u64 val)
{
	struct mt792x_dev *dev = data;

	mt792x_mutex_acquire(dev);

	dev->fw_debug = (u8)val;
	mt7925_mcu_fw_log_2_host(dev, dev->fw_debug);

	mt792x_mutex_release(dev);

	return 0;
}

static int
mt7925_fw_debug_get(void *data, u64 *val)
{
	struct mt792x_dev *dev = data;

	*val = dev->fw_debug;

	return 0;
}

DEFINE_DEBUGFS_ATTRIBUTE(fops_fw_debug, mt7925_fw_debug_get,
			 mt7925_fw_debug_set, "%lld\n");

DEFINE_SHOW_ATTRIBUTE(mt792x_tx_stats);

static void
mt7925_seq_puts_array(struct seq_file *file, const char *str,
		      s8 val[][2], int len, u8 band_idx)
{
	int i;

	seq_printf(file, "%-22s:", str);
	for (i = 0; i < len; i++)
		if (val[i][band_idx] == 127)
			seq_printf(file, " %6s", "N.A");
		else
			seq_printf(file, " %6d", val[i][band_idx]);
	seq_puts(file, "\n");
}

#define mt7925_print_txpwr_entry(prefix, rate, idx)	\
({							\
	mt7925_seq_puts_array(s, #prefix " (tmac)",	\
			      txpwr->rate,		\
			      ARRAY_SIZE(txpwr->rate),	\
			      idx);			\
})

static inline void
mt7925_eht_txpwr(struct seq_file *s, struct mt7925_txpwr *txpwr, u8 band_idx)
{
	seq_printf(s, "%-22s  %6s %6s %6s %6s %6s %6s %6s %6s %6s %6s %6s %6s %6s %6s %6s %6s\n",
		   " ", "mcs0", "mcs1", "mcs2", "mcs3", "mcs4", "mcs5",
		   "mcs6", "mcs7", "mcs8", "mcs9", "mcs10", "mcs11",
		   "mcs12", "mcs13", "mcs14", "mcs15");
	mt7925_print_txpwr_entry(EHT26, eht26, band_idx);
	mt7925_print_txpwr_entry(EHT52, eht52, band_idx);
	mt7925_print_txpwr_entry(EHT106, eht106, band_idx);
	mt7925_print_txpwr_entry(EHT242, eht242, band_idx);
	mt7925_print_txpwr_entry(EHT484, eht484, band_idx);

	mt7925_print_txpwr_entry(EHT996, eht996, band_idx);
	mt7925_print_txpwr_entry(EHT996x2, eht996x2, band_idx);
	mt7925_print_txpwr_entry(EHT996x4, eht996x4, band_idx);
	mt7925_print_txpwr_entry(EHT26_52, eht26_52, band_idx);
	mt7925_print_txpwr_entry(EHT26_106, eht26_106, band_idx);
	mt7925_print_txpwr_entry(EHT484_242, eht484_242, band_idx);
	mt7925_print_txpwr_entry(EHT996_484, eht996_484, band_idx);
	mt7925_print_txpwr_entry(EHT996_484_242, eht996_484_242, band_idx);
	mt7925_print_txpwr_entry(EHT996x2_484, eht996x2_484, band_idx);
	mt7925_print_txpwr_entry(EHT996x3, eht996x3, band_idx);
	mt7925_print_txpwr_entry(EHT996x3_484, eht996x3_484, band_idx);
}

static int
mt7925_txpwr(struct seq_file *s, void *data)
{
	struct mt792x_dev *dev = dev_get_drvdata(s->private);
	struct mt7925_txpwr *txpwr = NULL;
	u8 band_idx = dev->mphy.band_idx;
	int ret = 0;

	txpwr = devm_kmalloc(dev->mt76.dev, sizeof(*txpwr), GFP_KERNEL);

	if (!txpwr)
		return -ENOMEM;

	mt792x_mutex_acquire(dev);
	ret = mt7925_get_txpwr_info(dev, band_idx, txpwr);
	mt792x_mutex_release(dev);

	if (ret)
		goto out;

	seq_printf(s, "%-22s  %6s %6s %6s %6s\n",
		   " ", "1m", "2m", "5m", "11m");
	mt7925_print_txpwr_entry(CCK, cck, band_idx);

	seq_printf(s, "%-22s  %6s %6s %6s %6s %6s %6s %6s %6s\n",
		   " ", "6m", "9m", "12m", "18m", "24m", "36m",
		   "48m", "54m");
	mt7925_print_txpwr_entry(OFDM, ofdm, band_idx);

	seq_printf(s, "%-22s  %6s %6s %6s %6s %6s %6s %6s %6s\n",
		   " ", "mcs0", "mcs1", "mcs2", "mcs3", "mcs4", "mcs5",
		   "mcs6", "mcs7");
	mt7925_print_txpwr_entry(HT20, ht20, band_idx);

	seq_printf(s, "%-22s  %6s %6s %6s %6s %6s %6s %6s %6s %6s\n",
		   " ", "mcs0", "mcs1", "mcs2", "mcs3", "mcs4", "mcs5",
		   "mcs6", "mcs7", "mcs32");
	mt7925_print_txpwr_entry(HT40, ht40, band_idx);

	seq_printf(s, "%-22s  %6s %6s %6s %6s %6s %6s %6s %6s %6s %6s %6s %6s\n",
		   " ", "mcs0", "mcs1", "mcs2", "mcs3", "mcs4", "mcs5",
		   "mcs6", "mcs7", "mcs8", "mcs9", "mcs10", "mcs11");
	mt7925_print_txpwr_entry(VHT20, vht20, band_idx);
	mt7925_print_txpwr_entry(VHT40, vht40, band_idx);

	mt7925_print_txpwr_entry(VHT80, vht80, band_idx);
	mt7925_print_txpwr_entry(VHT160, vht160, band_idx);

	mt7925_print_txpwr_entry(HE26, he26, band_idx);
	mt7925_print_txpwr_entry(HE52, he52, band_idx);
	mt7925_print_txpwr_entry(HE106, he106, band_idx);
	mt7925_print_txpwr_entry(HE242, he242, band_idx);
	mt7925_print_txpwr_entry(HE484, he484, band_idx);

	mt7925_print_txpwr_entry(HE996, he996, band_idx);
	mt7925_print_txpwr_entry(HE996x2, he996x2, band_idx);

	mt7925_eht_txpwr(s, txpwr, band_idx);

out:
	devm_kfree(dev->mt76.dev, txpwr);
	return ret;
}

static int
mt7925_pm_set(void *data, u64 val)
{
	struct mt792x_dev *dev = data;
	struct mt76_connac_pm *pm = &dev->pm;

	if (mt76_is_usb(&dev->mt76))
		return -EOPNOTSUPP;

	mutex_lock(&dev->mt76.mutex);

	if (val == pm->enable_user)
		goto out;

	if (!pm->enable_user) {
		pm->stats.last_wake_event = jiffies;
		pm->stats.last_doze_event = jiffies;
	}
	/* make sure the chip is awake here and ps_work is scheduled
	 * just at end of the this routine.
	 */
	pm->enable = false;
	mt76_connac_pm_wake(&dev->mphy, pm);

	pm->enable_user = val;
	mt7925_set_runtime_pm(dev);
	mt76_connac_power_save_sched(&dev->mphy, pm);
out:
	mutex_unlock(&dev->mt76.mutex);

	return 0;
}

static int
mt7925_pm_get(void *data, u64 *val)
{
	struct mt792x_dev *dev = data;

	*val = dev->pm.enable_user;

	return 0;
}

DEFINE_DEBUGFS_ATTRIBUTE(fops_pm, mt7925_pm_get, mt7925_pm_set, "%lld\n");

static int
mt7925_deep_sleep_set(void *data, u64 val)
{
	struct mt792x_dev *dev = data;
	struct mt76_connac_pm *pm = &dev->pm;
	bool monitor = !!(dev->mphy.hw->conf.flags & IEEE80211_CONF_MONITOR);
	bool enable = !!val;

	if (mt76_is_usb(&dev->mt76))
		return -EOPNOTSUPP;

	mt792x_mutex_acquire(dev);
	if (pm->ds_enable_user == enable)
		goto out;

	pm->ds_enable_user = enable;
	pm->ds_enable = enable && !monitor;
	mt7925_mcu_set_deep_sleep(dev, pm->ds_enable);
out:
	mt792x_mutex_release(dev);

	return 0;
}

static int
mt7925_deep_sleep_get(void *data, u64 *val)
{
	struct mt792x_dev *dev = data;

	*val = dev->pm.ds_enable_user;

	return 0;
}

DEFINE_DEBUGFS_ATTRIBUTE(fops_ds, mt7925_deep_sleep_get,
			 mt7925_deep_sleep_set, "%lld\n");

DEFINE_DEBUGFS_ATTRIBUTE(fops_pm_idle_timeout, mt792x_pm_idle_timeout_get,
			 mt792x_pm_idle_timeout_set, "%lld\n");

static int mt7925_chip_reset(void *data, u64 val)
{
	struct mt792x_dev *dev = data;
	int ret = 0;

	switch (val) {
	case 1:
		/* Reset wifisys directly. */
		mt792x_reset(&dev->mt76);
		break;
	default:
		/* Collect the core dump before reset wifisys. */
		mt792x_mutex_acquire(dev);
		ret = mt7925_mcu_chip_config(dev, "assert");
		mt792x_mutex_release(dev);
		break;
	}

	return ret;
}

DEFINE_DEBUGFS_ATTRIBUTE(fops_reset, NULL, mt7925_chip_reset, "%lld\n");

/* WTBL dump
 *
 * Usage:
 *   echo <idx> > /sys/kernel/debug/ieee80211/phy1/mt76/wtbl_idx
 *   cat  /sys/kernel/debug/ieee80211/phy1/mt76/get_wtbl
 *
 * LMAC WTBL has 36 dwords per entry (connac3x).
 */
#define MT792x_WTBL_LMAC_DWORDS	36

static int
mt7925_wtbl_idx_set(void *data, u64 val)
{
	struct mt792x_dev *dev = data;

	dev->wtbl_dump_idx = (u32)val;

	return 0;
}

static int
mt7925_wtbl_idx_get(void *data, u64 *val)
{
	struct mt792x_dev *dev = data;

	*val = dev->wtbl_dump_idx;

	return 0;
}

DEFINE_DEBUGFS_ATTRIBUTE(fops_wtbl_idx, mt7925_wtbl_idx_get,
			 mt7925_wtbl_idx_set, "%llu\n");

static int
mt7925_wtbl_read(struct seq_file *s, void *data)
{
	struct mt792x_dev *dev = dev_get_drvdata(s->private);
	u32 idx = dev->wtbl_dump_idx;
	u32 wdu_cr, wducr_val, base;
	u32 dw0, dw1;
	int i;

	if (!mt76_is_mmio(&dev->mt76)) {
		seq_puts(s, "WTBL direct dump not supported on this interface\n");
		return 0;
	}

	if (idx >= MT792x_WTBL_SIZE) {
		seq_printf(s, "Invalid WTBL idx %u (max %u)\n",
			   idx, MT792x_WTBL_SIZE - 1);
		return 0;
	}

	mt792x_mutex_acquire(dev);

	/* mt7925_mac_wtbl_lmac_addr() writes WDUCR group selection and
	 * returns the mapped register address for DW 0 of this WCID.
	 */
	base = mt7925_mac_wtbl_lmac_addr(dev, idx, 0);
	wdu_cr = is_mt7928(&dev->mt76) ? MT7928_WTBLON_TOP_WDUCR :
					  MT7925_WTBLON_TOP_WDUCR;
	wducr_val = mt76_rr(dev, wdu_cr);

	/* DW0[15:0] + DW1[31:0] encode the link address */
	dw0 = mt76_rr(dev, base);
	dw1 = mt76_rr(dev, base + 4);

	seq_printf(s, "Dump WTBL info of WLAN_IDX: %u\n", idx);
	seq_printf(s, "LMAC WTBL Addr: group:0x%08x=0x%08x addr: 0x%08x\n",
		   wdu_cr, wducr_val, base);
	seq_printf(s, "LinkAddr: %02x:%02x:%02x:%02x:%02x:%02x\n",
		   dw1 & 0xff, (dw1 >> 8) & 0xff,
		   (dw1 >> 16) & 0xff, (dw1 >> 24) & 0xff,
		   dw0 & 0xff, (dw0 >> 8) & 0xff);

	seq_puts(s, "\nLMAC WTBL raw data:\n");
	for (i = 0; i < MT792x_WTBL_LMAC_DWORDS; i++)
		seq_printf(s, "DW%02d: 0x%08x\n", i,
			   mt76_rr(dev, base + i * 4));

	mt792x_mutex_release(dev);

	return 0;
}

/* mt7925_dmashdl_read: standard DMASHDL (MT7925/MT7927 only).
 * MT7928 uses DMASHDL Lite; see mt7928_dmashdl_lite_read below.
 */
static int
mt7925_dmashdl_read(struct seq_file *s, void *data)
{
	struct mt792x_dev *dev = dev_get_drvdata(s->private);
	u32 total_src = 0, total_rsv = 0;
	u32 ffa_cnt, free_pg_cnt;
	u32 ple_rsv, ple_src;
	u32 val;
	int i;

	if (!mt76_is_mmio(&dev->mt76)) {
		seq_puts(s, "DMASHDL dump not supported on this interface\n");
		return 0;
	}

	mt792x_mutex_acquire(dev);

	seq_puts(s, "DMASHDL Info:\n");

	val = mt76_rr(dev, MT_DMASHDL_REFILL);
	seq_printf(s, "\tRefill control(0x%08x): 0x%08x\n",
		   MT_DMASHDL_REFILL, val);

	val = mt76_rr(dev, MT_DMASHDL_PKT_MAX_SIZE);
	seq_printf(s, "\tPkt max size(0x%08x): 0x%08x\n",
		   MT_DMASHDL_PKT_MAX_SIZE, val);
	seq_printf(s, "\t\tPLE pkt max=0x%03lx, PSE pkt max=0x%03lx\n",
		   FIELD_GET(MT_DMASHDL_PKT_MAX_SIZE_PLE, val),
		   FIELD_GET(MT_DMASHDL_PKT_MAX_SIZE_PSE, val));

	val = mt76_rr(dev, MT_DMASHDL_ERROR_FLAG_CTRL);
	seq_printf(s, "\tError flag ctrl(0x%08x): 0x%08x\n",
		   MT_DMASHDL_ERROR_FLAG_CTRL, val);

	for (i = 0; i < 15; i++) {
		u32 quota = mt76_rr(dev, MT_DMASHDL_GROUP_QUOTA(i));
		u32 status = mt76_rr(dev, MT_DMASHDL_STATUS_RD_GP(i));
		u32 rsv = FIELD_GET(MT_DMASHDL_STATUS_RD_GP_RSV, status);
		u32 src = FIELD_GET(MT_DMASHDL_STATUS_RD_GP_SRC, status);

		seq_printf(s, "\tGroup %2d: quota(min/max)=0x%03lx/0x%03lx, used/rsv=0x%03x/0x%03x\n",
			   i,
			   FIELD_GET(MT_DMASHDL_GROUP_QUOTA_MIN, quota),
			   FIELD_GET(MT_DMASHDL_GROUP_QUOTA_MAX, quota),
			   src, rsv);
		total_src += src;
		total_rsv += rsv;
	}

	val = mt76_rr(dev, MT_DMASHDL_STATUS_RD);
	free_pg_cnt = FIELD_GET(MT_DMASHDL_STATUS_RD_FREE_PG, val);
	ffa_cnt = FIELD_GET(MT_DMASHDL_STATUS_RD_FFA, val);
	seq_printf(s, "\tStatus_RD(0x%08x): 0x%08x\n",
		   MT_DMASHDL_STATUS_RD, val);
	seq_printf(s, "\t\tfree page cnt=0x%03x, ffa cnt=0x%03x\n",
		   free_pg_cnt, ffa_cnt);

	/* Counter mismatch check against PLE HIF page counters */
	seq_puts(s, "\nDMASHDL Counter Check:\n");
	val = mt76_rr(dev, MT_PLE_HIF_PG_INFO);
	ple_rsv = FIELD_GET(MT_WF_PG_INFO_RSV_CNT, val);
	ple_src = FIELD_GET(MT_WF_PG_INFO_SRC_CNT, val);
	seq_printf(s, "\tPLE: used/rsv pages of HIF group=0x%03x/0x%03x\n",
		   ple_src, ple_rsv);
	seq_printf(s, "\tDMASHDL: total used pages of group0~14=0x%03x\n",
		   total_src);
	if (ple_src != total_src)
		seq_puts(s, "\t[MISMATCH] PLE used pages != DMASHDL total used\n");
	seq_printf(s, "\tDMASHDL: total rsv pages of group0~14=0x%03x\n",
		   total_rsv);
	seq_printf(s, "\tDMASHDL: total ffa pages=0x%03x, total free pages=0x%03x\n",
		   ffa_cnt, free_pg_cnt);
	if (free_pg_cnt != total_rsv + ffa_cnt)
		seq_puts(s, "\t[MISMATCH] free pages != rsv + ffa\n");
	if (free_pg_cnt != ple_rsv)
		seq_puts(s, "\t[MISMATCH] free pages != PLE rsv pages\n");
	if (ple_src == total_src && free_pg_cnt == total_rsv + ffa_cnt &&
	    free_pg_cnt == ple_rsv)
		seq_puts(s, "\tDMASHDL: no counter mismatch\n");

	mt792x_mutex_release(dev);
	return 0;
}

/* mt7928_dmashdl_lite_read: DMASHDL Lite (MT7928 only, base 0x20026200).
 * Unlike full DMASHDL, Lite splits runtime state into separate registers:
 *   GROUP_CONTROL (+0x100): min/max quota (config)
 *   GROUP_SRC_CNT (+0x200): pages sourced (in-use) per group (runtime)
 *   GROUP_ACK_CNT (+0x300): pages acknowledged (returned) per group (runtime)
 *   GROUP_VALID   (+0x400): bitmap of groups with active page allocations
 */
static int
mt7928_dmashdl_lite_read(struct seq_file *s, void *data)
{
	struct mt792x_dev *dev = dev_get_drvdata(s->private);
	u32 disable0, disable1, valid0, valid1;
	u32 total_src = 0, total_ack = 0;
	u32 ple_rsv, ple_src;
	u32 val;
	int i;

	if (!mt76_is_mmio(&dev->mt76)) {
		seq_puts(s, "DMASHDL Lite dump not supported on this interface\n");
		return 0;
	}

	mt792x_mutex_acquire(dev);

	seq_puts(s, "DMASHDL Lite Info (MT7928):\n");

	val = mt76_rr(dev, MT_DMASHDL_LITE_MAIN_CONTROL);
	seq_printf(s, "\tMain control(0x%08x): 0x%08x\n",
		   MT_DMASHDL_LITE_MAIN_CONTROL, val);

	val = mt76_rr(dev, MT_DMASHDL_LITE_PAGE_SIZE);
	seq_printf(s, "\tPage size(0x%08x): 0x%08x\n",
		   MT_DMASHDL_LITE_PAGE_SIZE, val);
	seq_printf(s, "\t\tPSE page size=0x%04lx, PLE page size=0x%04lx\n",
		   FIELD_GET(MT_DMASHDL_LITE_PSE_PAGE_SIZE_MASK, val),
		   FIELD_GET(MT_DMASHDL_LITE_PLE_PAGE_SIZE_MASK, val));

	val = mt76_rr(dev, MT_DMASHDL_LITE_PKT_MAX_SIZE);
	seq_printf(s, "\tPkt max size(0x%08x): 0x%08x\n",
		   MT_DMASHDL_LITE_PKT_MAX_SIZE, val);
	seq_printf(s, "\t\tPSE pkt max=0x%04lx, PLE pkt max=0x%04lx\n",
		   FIELD_GET(MT_DMASHDL_LITE_PSE_PKT_MAX_SIZE_MASK, val),
		   FIELD_GET(MT_DMASHDL_LITE_PLE_PKT_MAX_SIZE_MASK, val));

	val = mt76_rr(dev, MT_DMASHDL_LITE_GROUP_SN_CHK0);
	seq_printf(s, "\tGroup SN check[31:0](0x%08x):  0x%08x\n",
		   MT_DMASHDL_LITE_GROUP_SN_CHK0, val);
	val = mt76_rr(dev, MT_DMASHDL_LITE_GROUP_SN_CHK1);
	seq_printf(s, "\tGroup SN check[63:32](0x%08x): 0x%08x\n",
		   MT_DMASHDL_LITE_GROUP_SN_CHK1, val);
	val = mt76_rr(dev, MT_DMASHDL_LITE_GROUP_UDF_CHK0);
	seq_printf(s, "\tGroup UDF check[31:0](0x%08x):  0x%08x\n",
		   MT_DMASHDL_LITE_GROUP_UDF_CHK0, val);
	val = mt76_rr(dev, MT_DMASHDL_LITE_GROUP_UDF_CHK1);
	seq_printf(s, "\tGroup UDF check[63:32](0x%08x): 0x%08x\n",
		   MT_DMASHDL_LITE_GROUP_UDF_CHK1, val);

	disable0 = mt76_rr(dev, MT_DMASHDL_LITE_GROUP_DISABLE0);
	seq_printf(s, "\tGroup disable[31:0](0x%08x):  0x%08x\n",
		   MT_DMASHDL_LITE_GROUP_DISABLE0, disable0);
	disable1 = mt76_rr(dev, MT_DMASHDL_LITE_GROUP_DISABLE1);
	seq_printf(s, "\tGroup disable[63:32](0x%08x): 0x%08x\n",
		   MT_DMASHDL_LITE_GROUP_DISABLE1, disable1);

	valid0 = mt76_rr(dev, MT_DMASHDL_LITE_GROUP_VALID_0_31);
	seq_printf(s, "\tGroup valid[31:0](0x%08x):  0x%08x\n",
		   MT_DMASHDL_LITE_GROUP_VALID_0_31, valid0);
	valid1 = mt76_rr(dev, MT_DMASHDL_LITE_GROUP_VALID_32_63);
	seq_printf(s, "\tGroup valid[63:32](0x%08x): 0x%08x\n",
		   MT_DMASHDL_LITE_GROUP_VALID_32_63, valid1);

	seq_puts(s, "\tQ mapping (q2group):\n");
	for (i = 0; i < 8; i++) {
		val = mt76_rr(dev, MT_DMASHDL_LITE_Q_MAP(i));
		seq_printf(s, "\t\tQ_MAP[%d](0x%08x): 0x%08x\n",
			   i, MT_DMASHDL_LITE_Q_MAP(i), val);
	}

	seq_puts(s, "\tGroup status (skipping disabled+zero quota):\n");
	for (i = 0; i < DMASHDL_LITE_GROUP_NUM; i++) {
		u32 disable = i < 32 ? disable0 : disable1;
		bool enabled = !(disable & BIT(i % 32));
		u32 quota, min_q, max_q, src, ack_reg;
		u32 pktin, add_ret, ret;

		quota = mt76_rr(dev, MT_DMASHDL_LITE_GROUP_QUOTA(i));
		if (!enabled && !quota)
			continue;

		min_q = FIELD_GET(MT_DMASHDL_LITE_GROUP_MIN_QUOTA_MASK, quota);
		max_q = FIELD_GET(MT_DMASHDL_LITE_GROUP_MAX_QUOTA_MASK, quota);
		src     = mt76_rr(dev, MT_DMASHDL_LITE_GROUP_SRC_CNT(i));
		src     = FIELD_GET(MT_DMASHDL_LITE_GROUP_SRC_CNT_MASK, src);
		ack_reg = mt76_rr(dev, MT_DMASHDL_LITE_GROUP_ACK_CNT(i));
		pktin   = FIELD_GET(MT_DMASHDL_LITE_ACK_PKTIN_CNT,   ack_reg);
		add_ret = FIELD_GET(MT_DMASHDL_LITE_ACK_ADD_RET_CNT, ack_reg);
		ret     = FIELD_GET(MT_DMASHDL_LITE_ACK_RET_CNT,     ack_reg);

		seq_printf(s, "\tGroup %2d: quota(min/max)=0x%03x/0x%03x, src=0x%02x, ack(add_ret/pktin/ret)=0x%02x/0x%02x/0x%02x%s\n",
			   i, min_q, max_q, src, add_ret, pktin, ret,
			   enabled ? "" : " [disabled]");
		if (enabled) {
			total_src += src;
			total_ack += ret;
		}
	}
	seq_printf(s, "\tTotal (enabled groups): src=0x%03x, ack_ret=0x%03x\n",
		   total_src, total_ack);

	/* Counter mismatch check against PLE HIF page counters */
	seq_puts(s, "\nDMASHDL Lite Counter Check:\n");
	val = mt76_rr(dev, MT_PLE_HIF_PG_INFO);
	ple_rsv = FIELD_GET(MT_WF_PG_INFO_RSV_CNT, val);
	ple_src = FIELD_GET(MT_WF_PG_INFO_SRC_CNT, val);
	seq_printf(s, "\tPLE: used/rsv pages of HIF group=0x%03x/0x%03x\n",
		   ple_src, ple_rsv);
	seq_printf(s, "\tDMASHDL Lite: total src=0x%03x, total ack_ret=0x%03x\n",
		   total_src, total_ack);
	if (ple_src != total_src)
		seq_puts(s, "\t[MISMATCH] PLE used pages != DMASHDL Lite total src\n");
	else
		seq_puts(s, "\tDMASHDL Lite: no counter mismatch\n");

	seq_puts(s, "\nPLE Page Counters:\n");

	val = mt76_rr(dev, MT_PLE_FREEPG_CNT);
	seq_printf(s, "\tPLE free pages(0x%08x): total=0x%03lx, ffa=0x%03lx\n",
		   MT_PLE_FREEPG_CNT,
		   FIELD_GET(MT_WF_FREEPG_FREE_CNT, val),
		   FIELD_GET(MT_WF_FREEPG_FFA_CNT, val));

	val = mt76_rr(dev, MT_PLE_HIF_WMTXD_PG_INFO);
	seq_printf(s, "\tPLE WMTXD group(0x%08x):     used/rsv=0x%03lx/0x%03lx\n",
		   MT_PLE_HIF_WMTXD_PG_INFO,
		   FIELD_GET(MT_WF_PG_INFO_SRC_CNT, val),
		   FIELD_GET(MT_WF_PG_INFO_RSV_CNT, val));

	val = mt76_rr(dev, MT_PLE_HIF_TXCMD_PG_INFO);
	seq_printf(s, "\tPLE HIF_TXCMD group(0x%08x): used/rsv=0x%03lx/0x%03lx\n",
		   MT_PLE_HIF_TXCMD_PG_INFO,
		   FIELD_GET(MT_WF_PG_INFO_SRC_CNT, val),
		   FIELD_GET(MT_WF_PG_INFO_RSV_CNT, val));

	val = mt76_rr(dev, MT_PLE_CPU_PG_INFO);
	seq_printf(s, "\tPLE CPU group(0x%08x):       used/rsv=0x%03lx/0x%03lx\n",
		   MT_PLE_CPU_PG_INFO,
		   FIELD_GET(MT_WF_PG_INFO_SRC_CNT, val),
		   FIELD_GET(MT_WF_PG_INFO_RSV_CNT, val));

	mt792x_mutex_release(dev);
	return 0;
}

static int
mt7925_ple_read(struct seq_file *s, void *data)
{
	struct mt792x_dev *dev = dev_get_drvdata(s->private);
	u32 pbuf_ctrl, val;
	u32 fpg_cnt, ffa_cnt, fpg_head, fpg_tail;
	u32 max_q, min_q, rsv_pg, used_pg;

	if (!mt76_is_mmio(&dev->mt76)) {
		seq_puts(s, "PLE dump not supported on this interface\n");
		return 0;
	}

	mt792x_mutex_acquire(dev);

	pbuf_ctrl = mt76_rr(dev, MT_PLE_PBUF_CTRL);
	seq_puts(s, "PLE Configuration Info:\n");
	seq_printf(s, "\tPacket Buffer Control(0x%08x): 0x%08x\n",
		   MT_PLE_PBUF_CTRL, pbuf_ctrl);
	seq_printf(s, "\t\tPage Size=%d(%d bytes/page), Offset=%d, Total=%d pages\n",
		   (int)FIELD_GET(MT_WF_PBUF_PAGE_SIZE, pbuf_ctrl),
		   FIELD_GET(MT_WF_PBUF_PAGE_SIZE, pbuf_ctrl) ? 128 : 64,
		   (int)FIELD_GET(MT_WF_PBUF_PBUF_OFFSET, pbuf_ctrl),
		   (int)FIELD_GET(MT_WF_PBUF_TOTAL_PAGES, pbuf_ctrl));

	val = mt76_rr(dev, MT_PLE_INT_N9_ERR_STS);
	seq_printf(s, "\tINT_N9_ERR_STS(0x%08x): 0x%08x\n",
		   MT_PLE_INT_N9_ERR_STS, val);
	val = mt76_rr(dev, MT_PLE_INT_N9_ERR_STS_1);
	seq_printf(s, "\tINT_N9_ERR_STS_1(0x%08x): 0x%08x\n",
		   MT_PLE_INT_N9_ERR_STS_1, val);

	seq_puts(s, "PLE Page Flow Control:\n");

	val = mt76_rr(dev, MT_PLE_FREEPG_CNT);
	fpg_cnt = FIELD_GET(MT_WF_FREEPG_FREE_CNT, val);
	ffa_cnt = FIELD_GET(MT_WF_FREEPG_FFA_CNT, val);
	seq_printf(s, "\tFree page counter(0x%08x): 0x%08x\n",
		   MT_PLE_FREEPG_CNT, val);
	seq_printf(s, "\t\ttotal free=0x%03x, ffa=0x%03x\n", fpg_cnt, ffa_cnt);

	val = mt76_rr(dev, MT_PLE_FREEPG_HEAD_TAIL);
	fpg_head = FIELD_GET(MT_WF_FREEPG_HEAD, val);
	fpg_tail = FIELD_GET(MT_WF_FREEPG_TAIL, val);
	seq_printf(s, "\tFree page head/tail(0x%08x): 0x%08x\n",
		   MT_PLE_FREEPG_HEAD_TAIL, val);
	seq_printf(s, "\t\ttail/head=0x%03x/0x%03x\n", fpg_tail, fpg_head);

	/* HIF group */
	val = mt76_rr(dev, MT_PLE_PG_HIF_GROUP);
	max_q = FIELD_GET(MT_WF_GROUP_QUOTA_MAX, val);
	min_q = FIELD_GET(MT_WF_GROUP_QUOTA_MIN, val);
	seq_printf(s, "\tHIF group quota(0x%08x): 0x%08x (max/min=0x%03x/0x%03x)\n",
		   MT_PLE_PG_HIF_GROUP, val, max_q, min_q);
	val = mt76_rr(dev, MT_PLE_HIF_PG_INFO);
	used_pg = FIELD_GET(MT_WF_PG_INFO_SRC_CNT, val);
	rsv_pg  = FIELD_GET(MT_WF_PG_INFO_RSV_CNT, val);
	seq_printf(s, "\tHIF group status(0x%08x): 0x%08x (used/rsv=0x%03x/0x%03x)\n",
		   MT_PLE_HIF_PG_INFO, val, used_pg, rsv_pg);

	/* WMTXD group */
	val = mt76_rr(dev, MT_PLE_PG_HIF_WMTXD_GROUP);
	max_q = FIELD_GET(MT_WF_GROUP_QUOTA_MAX, val);
	min_q = FIELD_GET(MT_WF_GROUP_QUOTA_MIN, val);
	seq_printf(s, "\tWMTXD group quota(0x%08x): 0x%08x (max/min=0x%03x/0x%03x)\n",
		   MT_PLE_PG_HIF_WMTXD_GROUP, val, max_q, min_q);
	val = mt76_rr(dev, MT_PLE_HIF_WMTXD_PG_INFO);
	used_pg = FIELD_GET(MT_WF_PG_INFO_SRC_CNT, val);
	rsv_pg  = FIELD_GET(MT_WF_PG_INFO_RSV_CNT, val);
	seq_printf(s, "\tWMTXD group status(0x%08x): 0x%08x (used/rsv=0x%03x/0x%03x)\n",
		   MT_PLE_HIF_WMTXD_PG_INFO, val, used_pg, rsv_pg);

	/* HIF_TXCMD group */
	val = mt76_rr(dev, MT_PLE_PG_HIF_TXCMD_GROUP);
	max_q = FIELD_GET(MT_WF_GROUP_QUOTA_MAX, val);
	min_q = FIELD_GET(MT_WF_GROUP_QUOTA_MIN, val);
	seq_printf(s, "\tHIF_TXCMD group quota(0x%08x): 0x%08x (max/min=0x%03x/0x%03x)\n",
		   MT_PLE_PG_HIF_TXCMD_GROUP, val, max_q, min_q);
	val = mt76_rr(dev, MT_PLE_HIF_TXCMD_PG_INFO);
	used_pg = FIELD_GET(MT_WF_PG_INFO_SRC_CNT, val);
	rsv_pg  = FIELD_GET(MT_WF_PG_INFO_RSV_CNT, val);
	seq_printf(s, "\tHIF_TXCMD group status(0x%08x): 0x%08x (used/rsv=0x%03x/0x%03x)\n",
		   MT_PLE_HIF_TXCMD_PG_INFO, val, used_pg, rsv_pg);

	/* CPU group */
	val = mt76_rr(dev, MT_PLE_PG_CPU_GROUP);
	max_q = FIELD_GET(MT_WF_GROUP_QUOTA_MAX, val);
	min_q = FIELD_GET(MT_WF_GROUP_QUOTA_MIN, val);
	seq_printf(s, "\tCPU group quota(0x%08x): 0x%08x (max/min=0x%03x/0x%03x)\n",
		   MT_PLE_PG_CPU_GROUP, val, max_q, min_q);
	val = mt76_rr(dev, MT_PLE_CPU_PG_INFO);
	used_pg = FIELD_GET(MT_WF_PG_INFO_SRC_CNT, val);
	rsv_pg  = FIELD_GET(MT_WF_PG_INFO_RSV_CNT, val);
	seq_printf(s, "\tCPU group status(0x%08x): 0x%08x (used/rsv=0x%03x/0x%03x)\n",
		   MT_PLE_CPU_PG_INFO, val, used_pg, rsv_pg);

	val = mt76_rr(dev, MT_PLE_QUEUE_EMPTY);
	seq_printf(s, "\tQueue empty(0x%08x): 0x%08x%s\n",
		   MT_PLE_QUEUE_EMPTY, val,
		   (val & MT_PLE_QUEUE_EMPTY_ALL_AC) ? " [ALL AC EMPTY]" : "");

	mt792x_mutex_release(dev);
	return 0;
}

static int
mt7925_pse_read(struct seq_file *s, void *data)
{
	struct mt792x_dev *dev = dev_get_drvdata(s->private);
	u32 pbuf_ctrl, val;
	u32 fpg_cnt, ffa_cnt, fpg_head, fpg_tail;
	u32 max_q, min_q, rsv_pg, used_pg;
	static const struct {
		const char *name;
		u32 qreg, ireg;
	} pse_groups[] = {
		{ "HIF0",  MT_PSE_PG_HIF0_GROUP,  MT_PSE_HIF0_PG_INFO },
		{ "HIF1",  MT_PSE_PG_HIF1_GROUP,  MT_PSE_HIF1_PG_INFO },
		{ "HIF2",  MT_PSE_PG_HIF2_GROUP,  MT_PSE_HIF2_PG_INFO },
		{ "CPU",   MT_PSE_PG_CPU_GROUP,   MT_PSE_CPU_PG_INFO },
		{ "PLE",   MT_PSE_PG_PLE_GROUP,   MT_PSE_PLE_PG_INFO },
		{ "LMAC0", MT_PSE_PG_LMAC0_GROUP, MT_PSE_LMAC0_PG_INFO },
		{ "LMAC1", MT_PSE_PG_LMAC1_GROUP, MT_PSE_LMAC1_PG_INFO },
		{ "LMAC2", MT_PSE_PG_LMAC2_GROUP, MT_PSE_LMAC2_PG_INFO },
		{ "LMAC3", MT_PSE_PG_LMAC3_GROUP, MT_PSE_LMAC3_PG_INFO },
		{ "MDP",   MT_PSE_PG_MDP_GROUP,   MT_PSE_MDP_PG_INFO },
	};
	int i;

	if (!mt76_is_mmio(&dev->mt76)) {
		seq_puts(s, "PSE dump not supported on this interface\n");
		return 0;
	}

	mt792x_mutex_acquire(dev);

	pbuf_ctrl = mt76_rr(dev, MT_PSE_PBUF_CTRL);
	seq_puts(s, "PSE Configuration Info:\n");
	seq_printf(s, "\tPacket Buffer Control(0x%08x): 0x%08x\n",
		   MT_PSE_PBUF_CTRL, pbuf_ctrl);
	seq_printf(s, "\t\tPage Size=%d(%d bytes/page), Offset=%d, Total=%d pages\n",
		   (int)FIELD_GET(MT_WF_PBUF_PAGE_SIZE, pbuf_ctrl),
		   FIELD_GET(MT_WF_PBUF_PAGE_SIZE, pbuf_ctrl) ? 256 : 128,
		   (int)FIELD_GET(MT_WF_PBUF_PBUF_OFFSET, pbuf_ctrl),
		   (int)FIELD_GET(MT_WF_PBUF_TOTAL_PAGES, pbuf_ctrl));

	val = mt76_rr(dev, MT_PSE_INT_N9_ERR_STS);
	seq_printf(s, "\tINT_N9_ERR_STS(0x%08x): 0x%08x\n",
		   MT_PSE_INT_N9_ERR_STS, val);
	val = mt76_rr(dev, MT_PSE_INT_N9_ERR1_STS);
	seq_printf(s, "\tINT_N9_ERR1_STS(0x%08x): 0x%08x\n",
		   MT_PSE_INT_N9_ERR1_STS, val);

	val = mt76_rr(dev, MT_PSE_QUEUE_EMPTY);
	seq_printf(s, "\tQueue empty(0x%08x): 0x%08x\n",
		   MT_PSE_QUEUE_EMPTY, val);

	seq_puts(s, "PSE Page Flow Control:\n");

	val = mt76_rr(dev, MT_PSE_FREEPG_CNT);
	fpg_cnt = FIELD_GET(MT_WF_FREEPG_FREE_CNT, val);
	ffa_cnt = FIELD_GET(MT_WF_FREEPG_FFA_CNT, val);
	seq_printf(s, "\tFree page counter(0x%08x): 0x%08x\n",
		   MT_PSE_FREEPG_CNT, val);
	seq_printf(s, "\t\ttotal free=0x%03x, ffa=0x%03x\n", fpg_cnt, ffa_cnt);

	val = mt76_rr(dev, MT_PSE_FREEPG_HEAD_TAIL);
	fpg_head = FIELD_GET(MT_WF_FREEPG_HEAD, val);
	fpg_tail = FIELD_GET(MT_WF_FREEPG_TAIL, val);
	seq_printf(s, "\tFree page head/tail(0x%08x): 0x%08x\n",
		   MT_PSE_FREEPG_HEAD_TAIL, val);
	seq_printf(s, "\t\ttail/head=0x%03x/0x%03x\n", fpg_tail, fpg_head);

	for (i = 0; i < ARRAY_SIZE(pse_groups); i++) {
		u32 qreg = pse_groups[i].qreg, ireg = pse_groups[i].ireg;

		val = mt76_rr(dev, qreg);
		max_q = FIELD_GET(MT_WF_GROUP_QUOTA_MAX, val);
		min_q = FIELD_GET(MT_WF_GROUP_QUOTA_MIN, val);
		seq_printf(s, "\t%s group quota(0x%08x): 0x%08x (max/min=0x%03x/0x%03x)\n",
			   pse_groups[i].name, qreg, val, max_q, min_q);

		val = mt76_rr(dev, ireg);
		used_pg = FIELD_GET(MT_WF_PG_INFO_SRC_CNT, val);
		rsv_pg  = FIELD_GET(MT_WF_PG_INFO_RSV_CNT, val);
		seq_printf(s, "\t%s group status(0x%08x): 0x%08x (used/rsv=0x%03x/0x%03x)\n",
			   pse_groups[i].name, ireg, val, used_pg, rsv_pg);
	}

	mt792x_mutex_release(dev);
	return 0;
}

int mt7925_init_debugfs(struct mt792x_dev *dev)
{
	struct dentry *dir;

	dir = mt76_register_debugfs_fops(&dev->mphy, &fops_regval);

	if (mt76_is_mmio(&dev->mt76))
		debugfs_create_devm_seqfile(dev->mt76.dev, "xmit-queues",
					    dir, mt792x_queues_read);
	else
		debugfs_create_devm_seqfile(dev->mt76.dev, "xmit-queues",
					    dir, mt76_queues_read);

	debugfs_create_devm_seqfile(dev->mt76.dev, "acq", dir,
				    mt792x_queues_acq);
	debugfs_create_devm_seqfile(dev->mt76.dev, "txpower_sku", dir,
				    mt7925_txpwr);
	debugfs_create_file("tx_stats", 0400, dir, dev, &mt792x_tx_stats_fops);
	debugfs_create_file("fw_debug", 0600, dir, dev, &fops_fw_debug);
	debugfs_create_file("runtime-pm", 0600, dir, dev, &fops_pm);
	debugfs_create_file("idle-timeout", 0600, dir, dev,
			    &fops_pm_idle_timeout);
	debugfs_create_file("chip_reset", 0600, dir, dev, &fops_reset);
	debugfs_create_devm_seqfile(dev->mt76.dev, "runtime_pm_stats", dir,
				    mt792x_pm_stats);
	debugfs_create_file("deep-sleep", 0600, dir, dev, &fops_ds);

	debugfs_create_file("wtbl_idx", 0600, dir, dev, &fops_wtbl_idx);
	debugfs_create_devm_seqfile(dev->mt76.dev, "get_wtbl", dir,
				    mt7925_wtbl_read);
	debugfs_create_devm_seqfile(dev->mt76.dev, "dmashdl_info", dir,
				    is_mt7928(&dev->mt76) ?
				    mt7928_dmashdl_lite_read :
				    mt7925_dmashdl_read);
	debugfs_create_devm_seqfile(dev->mt76.dev, "ple_info", dir,
				    mt7925_ple_read);
	debugfs_create_devm_seqfile(dev->mt76.dev, "pse_info", dir,
				    mt7925_pse_read);

	return 0;
}
