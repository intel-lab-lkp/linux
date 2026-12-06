// SPDX-License-Identifier: GPL-2.0-only
/* Copyright(c) 2026 Alex Novak <neur-alx@agentmail.to> */

#include <linux/bitops.h>
#include <linux/bitrev.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include "main.h"
#include "fw.h"
#include "mac.h"
#include "phy.h"
#include "reg.h"
#include "rx.h"
#include "sdio.h"
#include "tx.h"
#include "rtw8723x.h"
#include "rtws9082c.h"
#include "rtws9082c_table.h"

struct s9082c_tx_desc {
	__le32 w0;
	__le32 w1;
	__le32 w2;
	__le32 w3;
	__le32 w4;
	__le32 w5;
	__le32 w6;
	__le32 w7;
} __packed;

/* S9082C 32-byte TX descriptor (w0..w7) */
#define S9082C_TXD_W0_FS			BIT(27)
#define S9082C_TXD_W0_OWN			BIT(31)
#define S9082C_TXD_W1_MACID			GENMASK(5, 0)
#define S9082C_TXD_W1_RATE_ID			GENMASK(19, 16)
#define S9082C_TXD_W1_NAVUSEHDR			BIT(20)
#define S9082C_TXD_W1_PKT_OFFSET		GENMASK(30, 26)
#define S9082C_TXD_W2_BK			BIT(16)
#define S9082C_TXD_W3_SW_SEQ			GENMASK(27, 16)
#define S9082C_TXD_W3_EN_HWSEQ			BIT(31)
#define S9082C_TXD_W4_RTSRATE			GENMASK(4, 0)
#define S9082C_TXD_W4_HW_SSN_SEL		GENMASK(7, 6)
#define S9082C_TXD_W4_USE_RATE			BIT(8)
#define S9082C_TXD_W4_DISDATAFB			BIT(10)
#define S9082C_TXD_W4_USE_RTS			BIT(12)
#define S9082C_TXD_W4_HW_RTS_EN			BIT(13)
#define S9082C_TXD_W4_DATA_STBC			GENMASK(23, 22)
#define S9082C_TXD_W4_DATA_SHORT		BIT(24)
#define S9082C_TXD_W4_DATA_BW			BIT(25)
#define S9082C_TXD_W4_RTS_SHORT			BIT(26)
#define S9082C_TXD_W5_DATARATE			GENMASK(5, 0)
#define S9082C_TXD_W5_SGI			BIT(6)
#define S9082C_TXD_W5_DATARATE_FB_LIMIT		GENMASK(12, 8)
#define S9082C_TXD_W5_RTS_FB_LIMIT		GENMASK(16, 13)
#define S9082C_TXD_W6_MAX_AGG_NUM		GENMASK(15, 11)
#define S9082C_TXD_W7_SW_DEFINE			GENMASK(27, 16)

/* S9082C 24-byte RX descriptor (w0..w5) */
#define S9082C_RXD_W0_TXRPT2_LEN		GENMASK(9, 0)
#define S9082C_RXD_W1_MACID			GENMASK(4, 0)
#define S9082C_RXD_W3_RX_RATE			GENMASK(5, 0)
#define S9082C_RXD_W3_BW			BIT(9)
#define S9082C_RXD_W3_RPT_SEL			GENMASK(15, 14)

#define S9082C_RX_RPT_NORMAL			0
#define S9082C_RX_RPT_TX1			1
#define S9082C_RX_RPT_TX2			2
#define S9082C_RX_RPT_HIS			3
#define S9082C_TX_RPT1_LEN			8

#define S9082C_FW_HDR_SIG_MASK			0xfff0
#define S9082C_FW_HDR_SIG_88E			0x88e0
#define S9082C_FW_MAX_SIZE			16384

#define S9082C_SDIO_LOCAL_BASE			0x2000
#define S9082C_SDIO_MAC_OFFSET			0x4000
#define S9082C_SDIO_OQT_FREE_PG			(SDIO_LOCAL_OFFSET + 0x0025)
#define S9082C_HSSI1_PI_EN			BIT(8)
#define S9082C_HSSI2_ADDR_MSK			GENMASK(30, 23)
#define S9082C_HSSI2_TRIG			BIT(31)
#define S9082C_SIPI_ADDR_MSK			GENMASK(27, 20)
#define S9082C_RFCFGCH_CH_MSK			GENMASK(9, 0)
#define S9082C_RFCFGCH_BW_MSK			GENMASK(11, 10)
#define S9082C_RFCFGCH_TX_MSK			GENMASK(14, 12)
#define S9082C_XTAL_CAP_MSK			GENMASK(5, 0)
#define S9082C_XTAL_CAP_LO_MSK			GENMASK(5, 0)
#define S9082C_XTAL_CAP_HI_MSK			GENMASK(11, 6)
#define S9082C_XTAL_CTRL_MSK			GENMASK(22, 11)
#define S9082C_CCK_AGC_LNA_MSK			GENMASK(7, 5)
#define S9082C_CCK_AGC_VGA_MSK			GENMASK(4, 0)
#define S9082C_OFDM_GAIN_MSK			GENMASK(5, 0)
#define S9082C_OFDM_PWDB_MSK			GENMASK(7, 1)
#define S9082C_OFDM_BW40_RES_MSK		GENMASK(11, 10)
#define S9082C_MAC_BW40_OFFSET_MSK		GENMASK(7, 5)
#define S9082C_BB_BW40_OFFSET_MSK		GENMASK(1, 0)
#define S9082C_BB_PWR_SAV5_BW40_MSK		GENMASK(27, 26)
#define S9082C_BB_CCK_OFDM_EN_MSK		GENMASK(25, 24)
#define S9082C_IQK_TX0_EXT_A_BIT		BIT(24)
#define S9082C_IQK_TX0_EXT_C_BIT		BIT(26)
#define S9082C_IQK_A_PI_MOD_MSK			GENMASK(31, 8)
#define S9082C_IQK_RX_PATH_MSK			GENMASK(27, 24)

static const struct rtw_pwr_seq_cmd s9082c_enable_seq[] = {
	{0x0086,
	 RTW_PWR_CUT_ALL_MSK,
	 RTW_PWR_INTF_SDIO_MSK,
	 RTW_PWR_ADDR_SDIO,
	 RTW_PWR_CMD_WRITE, 0x08, 0x00},
	{0x0086,
	 RTW_PWR_CUT_ALL_MSK,
	 RTW_PWR_INTF_SDIO_MSK,
	 RTW_PWR_ADDR_SDIO,
	 RTW_PWR_CMD_POLLING, 0x04, 0x04},
	{0x0005,
	 RTW_PWR_CUT_ALL_MSK,
	 RTW_PWR_INTF_ALL_MSK,
	 RTW_PWR_ADDR_MAC,
	 RTW_PWR_CMD_WRITE, 0x18, 0x00},
	{0x0006,
	 RTW_PWR_CUT_ALL_MSK,
	 RTW_PWR_INTF_ALL_MSK,
	 RTW_PWR_ADDR_MAC,
	 RTW_PWR_CMD_POLLING, 0x40, 0x40},
	{0x0002,
	 RTW_PWR_CUT_ALL_MSK,
	 RTW_PWR_INTF_ALL_MSK,
	 RTW_PWR_ADDR_MAC,
	 RTW_PWR_CMD_WRITE, 0xc0, 0x00},
	{0x0026,
	 RTW_PWR_CUT_ALL_MSK,
	 RTW_PWR_INTF_ALL_MSK,
	 RTW_PWR_ADDR_MAC,
	 RTW_PWR_CMD_WRITE, 0x01, 0x01},
	{0x0005,
	 RTW_PWR_CUT_ALL_MSK,
	 RTW_PWR_INTF_ALL_MSK,
	 RTW_PWR_ADDR_MAC,
	 RTW_PWR_CMD_WRITE, 0x01, 0x00},
	{0x0005,
	 RTW_PWR_CUT_ALL_MSK,
	 RTW_PWR_INTF_ALL_MSK,
	 RTW_PWR_ADDR_MAC,
	 RTW_PWR_CMD_WRITE, 0x18, 0x00},
	{0x0005,
	 RTW_PWR_CUT_ALL_MSK,
	 RTW_PWR_INTF_ALL_MSK,
	 RTW_PWR_ADDR_MAC,
	 RTW_PWR_CMD_WRITE, 0x80, 0x80},
	{0x0005,
	 RTW_PWR_CUT_ALL_MSK,
	 RTW_PWR_INTF_ALL_MSK,
	 RTW_PWR_ADDR_MAC,
	 RTW_PWR_CMD_POLLING, 0x80, 0x00},
	{0x0023,
	 RTW_PWR_CUT_ALL_MSK,
	 RTW_PWR_INTF_ALL_MSK,
	 RTW_PWR_ADDR_MAC,
	 RTW_PWR_CMD_WRITE, 0x08, 0x00},
	{0xFFFF,
	 RTW_PWR_CUT_ALL_MSK,
	 RTW_PWR_INTF_ALL_MSK,
	 0,
	 RTW_PWR_CMD_END, 0, 0},
};

static const struct rtw_pwr_seq_cmd s9082c_disable_seq[] = {
	{0x001F,
	 RTW_PWR_CUT_ALL_MSK,
	 RTW_PWR_INTF_ALL_MSK,
	 RTW_PWR_ADDR_MAC,
	 RTW_PWR_CMD_WRITE, 0xff, 0x00},
	{0x0023,
	 RTW_PWR_CUT_ALL_MSK,
	 RTW_PWR_INTF_ALL_MSK,
	 RTW_PWR_ADDR_MAC,
	 RTW_PWR_CMD_WRITE, 0x08, 0x08},
	{0x0005,
	 RTW_PWR_CUT_ALL_MSK,
	 RTW_PWR_INTF_ALL_MSK,
	 RTW_PWR_ADDR_MAC,
	 RTW_PWR_CMD_WRITE, 0x40, 0x40},
	{0x0005,
	 RTW_PWR_CUT_ALL_MSK,
	 RTW_PWR_INTF_ALL_MSK,
	 RTW_PWR_ADDR_MAC,
	 RTW_PWR_CMD_POLLING, 0x40, 0x00},
	{0x0026,
	 RTW_PWR_CUT_ALL_MSK,
	 RTW_PWR_INTF_ALL_MSK,
	 RTW_PWR_ADDR_MAC,
	 RTW_PWR_CMD_WRITE, 0x01, 0x01},
	{0x0005,
	 RTW_PWR_CUT_ALL_MSK,
	 RTW_PWR_INTF_ALL_MSK,
	 RTW_PWR_ADDR_MAC,
	 RTW_PWR_CMD_WRITE, 0x18, 0x10},
	{0x0007,
	 RTW_PWR_CUT_ALL_MSK,
	 RTW_PWR_INTF_SDIO_MSK,
	 RTW_PWR_ADDR_MAC,
	 RTW_PWR_CMD_WRITE, 0xff, 0x00},
	{0x0041,
	 RTW_PWR_CUT_ALL_MSK,
	 RTW_PWR_INTF_SDIO_MSK,
	 RTW_PWR_ADDR_MAC,
	 RTW_PWR_CMD_WRITE, 0x08, 0x00},
	{0x0086,
	 RTW_PWR_CUT_ALL_MSK,
	 RTW_PWR_INTF_SDIO_MSK,
	 RTW_PWR_ADDR_SDIO,
	 RTW_PWR_CMD_WRITE, 0x08, 0x08},
	{0x0086,
	 RTW_PWR_CUT_ALL_MSK,
	 RTW_PWR_INTF_SDIO_MSK,
	 RTW_PWR_ADDR_SDIO,
	 RTW_PWR_CMD_POLLING, 0x04, 0x00},
	{0xFFFF,
	 RTW_PWR_CUT_ALL_MSK,
	 RTW_PWR_INTF_ALL_MSK,
	 0,
	 RTW_PWR_CMD_END, 0, 0},
};

static const struct rtw_pwr_seq_cmd * const s9082c_card_enable_flow[] = {
	s9082c_enable_seq,
	NULL
};

static const struct rtw_pwr_seq_cmd * const s9082c_card_disable_flow[] = {
	s9082c_disable_seq,
	NULL
};

static const struct rtw_rfe_def s9082c_rfe_defs[] = {
	[0] = { .phy_pg_tbl = &s9082c_bb_pg_tbl,
		.txpwr_lmt_tbl = &s9082c_txpwr_lmt_tbl, },
};

static const struct rtw_rqpn s9082c_rqpn_table[] = {
	{RTW_DMA_MAPPING_LOW, RTW_DMA_MAPPING_LOW,
	 RTW_DMA_MAPPING_NORMAL, RTW_DMA_MAPPING_HIGH,
	 RTW_DMA_MAPPING_HIGH, RTW_DMA_MAPPING_HIGH},
};

/*
 * The "_nd" (non-descrambled) baseband registers are accessed directly
 * without per-byte bit-reversal (matching the vendor _nd BB register path).
 */
static bool s9082c_is_nd_bbreg(u32 addr)
{
	u32 off = addr & 0x0fff;

	switch (off) {
	case 0x824:
	case 0x82c:
	case 0xa20:
	case 0xa24:
	case 0xa28:
	case 0xc4c:
	case 0xc50:
	case 0xc58:
	case 0xc80:
	case 0xc88:
	case 0xc94:
	case 0xe00:
		return true;
	default:
		return false;
	}
}

static u32 s9082c_read_bbreg(struct rtw_dev *rtwdev, u32 addr, u32 mask)
{
	u32 orig;

	orig = rtw_read32(rtwdev, addr);
	if (!s9082c_is_nd_bbreg(addr))
		orig = bitrev8x4(orig);

	if (mask != MASKDWORD)
		orig = (orig & mask) >> __ffs(mask);

	return orig;
}

static void s9082c_write_bbreg(struct rtw_dev *rtwdev, u32 addr, u32 mask,
			       u32 data)
{
	bool is_nd = s9082c_is_nd_bbreg(addr);
	u32 orig;

	if (mask != MASKDWORD) {
		orig = rtw_read32(rtwdev, addr);
		if (!is_nd)
			orig = bitrev8x4(orig);
		data = (orig & ~mask) | ((data << __ffs(mask)) & mask);
	}

	if (!is_nd)
		data = bitrev8x4(data);
	rtw_write32(rtwdev, addr, data);
}

static u32 s9082c_read_rf(struct rtw_dev *rtwdev, enum rtw_rf_path rf_path,
			  u32 addr, u32 mask)
{
	const struct rtw_rf_sipi_addr *sipi;
	u32 tmplong, tmplong2, val;
	u8 pi_en;

	sipi = &rtwdev->chip->rf_sipi_read_addr[rf_path];
	addr &= 0xff;

	tmplong = rtw_read32(rtwdev, sipi->hssi_2) & ~S9082C_HSSI2_TRIG;
	tmplong2 = tmplong | S9082C_HSSI2_TRIG;
	u32p_replace_bits(&tmplong2, addr, S9082C_HSSI2_ADDR_MSK);

	rtw_write32(rtwdev, sipi->hssi_2, tmplong);
	usleep_range(10, 20);
	rtw_write32(rtwdev, sipi->hssi_2, tmplong2);
	usleep_range(110, 150);

	pi_en = s9082c_read_bbreg(rtwdev, sipi->hssi_1, S9082C_HSSI1_PI_EN);
	if (pi_en)
		val = s9082c_read_bbreg(rtwdev, sipi->lssi_read_pi, RFREG_MASK);
	else
		val = s9082c_read_bbreg(rtwdev, sipi->lssi_read, RFREG_MASK);

	if (mask != RFREG_MASK)
		val = (val & mask) >> __ffs(mask);

	return val;
}

static bool s9082c_write_rf(struct rtw_dev *rtwdev, enum rtw_rf_path rf_path,
			    u32 addr, u32 mask, u32 data)
{
	const struct rtw_chip_info *chip = rtwdev->chip;
	u32 orig, val;

	addr &= 0xff;
	if (mask != RFREG_MASK) {
		orig = s9082c_read_rf(rtwdev, rf_path, addr, RFREG_MASK);
		data = (orig & ~mask) | ((data << __ffs(mask)) & mask);
	}

	val = u32_encode_bits(addr, S9082C_SIPI_ADDR_MSK) | (data & RFREG_MASK);
	s9082c_write_bbreg(rtwdev, chip->rf_sipi_addr[rf_path], MASKDWORD, val);

	return true;
}

static void s9082c_efuse_grant(struct rtw_dev *rtwdev, bool enable)
{
	u16 val16;

	if (!enable) {
		rtw_write8(rtwdev, REG_EFUSE_ACCESS, 0x00);
		return;
	}

	rtw_write8(rtwdev, REG_EFUSE_ACCESS, 0x96);

	val16 = rtw_read16(rtwdev, REG_SYS_FUNC_EN);
	if (!(val16 & 0x0800))
		rtw_write16(rtwdev, REG_SYS_FUNC_EN, val16 | 0x0800);

	val16 = rtw_read16(rtwdev, REG_SYS_CLKR);
	if ((val16 & 0x0044) != 0x0044)
		rtw_write16(rtwdev, REG_SYS_CLKR, val16 | 0x0044);
}

static int s9082c_dump_physical_efuse(struct rtw_dev *rtwdev, u8 *map)
{
	const struct rtw_chip_info *chip = rtwdev->chip;
	u32 size = rtwdev->efuse.physical_size;
	u32 efuse_ctl, addr;
	u8 val8;
	int ret;

	chip->ops->cfg_ldo25(rtwdev, false);

	for (addr = 0; addr < size; addr++) {
		rtw_write8(rtwdev, REG_EFUSE_CTRL + 1, bitrev8(addr & 0xff));
		val8 = rtw_read8(rtwdev, REG_EFUSE_CTRL + 2);
		rtw_write8(rtwdev, REG_EFUSE_CTRL + 2,
			   (val8 & 0x3f) | bitrev8((addr >> 8) & 0x03));
		val8 = rtw_read8(rtwdev, REG_EFUSE_CTRL + 3);
		rtw_write8(rtwdev, REG_EFUSE_CTRL + 3, val8 & 0xfe);

		ret = read_poll_timeout(rtw_read32, efuse_ctl,
					efuse_ctl == U32_MAX ||
					(efuse_ctl & BIT(24)),
					10, 100000, false, rtwdev,
					REG_EFUSE_CTRL);
		if (efuse_ctl == U32_MAX)
			return -EIO;
		if (ret)
			return -EBUSY;

		fsleep(50);
		efuse_ctl = rtw_read32(rtwdev, REG_EFUSE_CTRL);
		if (efuse_ctl == U32_MAX)
			return -EIO;
		map[addr] = (u8)(efuse_ctl & 0xff);
	}

	return 0;
}

static int s9082c_read_efuse(struct rtw_dev *rtwdev, u8 *log_map, u8 *phy_map)
{
	struct rtw_efuse *efuse = &rtwdev->efuse;
	int ret;

	ret = rtw8723x_read_efuse(rtwdev, log_map, phy_map);
	if (ret)
		return ret;

	efuse->hw_cap.nss = 1;
	efuse->hw_cap.bw = BIT(RTW_CHANNEL_WIDTH_20) |
			   BIT(RTW_CHANNEL_WIDTH_40);

	return 0;
}

static void s9082c_mcu_io_reset(struct rtw_dev *rtwdev, bool reset)
{
	u8 val;

	val = rtw_read8(rtwdev, REG_RSV_CTRL);
	rtw_write8(rtwdev, REG_RSV_CTRL, val & ~BIT(6));

	val = rtw_read8(rtwdev, REG_RSV_CTRL + 1);
	if (reset)
		val &= ~BIT(4);
	else
		val |= BIT(4);
	rtw_write8(rtwdev, REG_RSV_CTRL + 1, val);
}

static void s9082c_8051_reset(struct rtw_dev *rtwdev)
{
	u8 val;

	s9082c_mcu_io_reset(rtwdev, true);
	val = rtw_read8(rtwdev, REG_SYS_FUNC_EN + 1);
	rtw_write8(rtwdev, REG_SYS_FUNC_EN + 1, val & ~BIT(5));
	s9082c_mcu_io_reset(rtwdev, false);
	rtw_write8(rtwdev, REG_SYS_FUNC_EN + 1, val | BIT(5));
}

static void s9082c_write_fw_page(struct rtw_dev *rtwdev, u32 page,
				 const u8 *data, u32 size)
{
	u32 write_addr = FW_START_ADDR_LEGACY;
	u8 buf[DLFW_BLK_SIZE_LEGACY];
	u32 block_nr, remain, i, j;
	__le32 tmp;
	u8 val;

	val = rtw_read8(rtwdev, REG_MCUFW_CTRL + 2);
	val = (val & 0x1f) | bitrev8(page & 0x07);
	rtw_write8(rtwdev, REG_MCUFW_CTRL + 2, val);

	block_nr = size >> DLFW_BLK_SIZE_SHIFT_LEGACY;
	remain = size & (DLFW_BLK_SIZE_LEGACY - 1);

	for (i = 0; i < block_nr; i++) {
		for (j = 0; j < DLFW_BLK_SIZE_LEGACY; j++)
			buf[j] = rol8(data[j], 4);

		memcpy(&tmp, buf, DLFW_BLK_SIZE_LEGACY);
		rtw_write32(rtwdev, write_addr, le32_to_cpu(tmp));
		write_addr += DLFW_BLK_SIZE_LEGACY;
		data += DLFW_BLK_SIZE_LEGACY;
	}

	for (i = 0; i < remain; i++)
		rtw_write8(rtwdev, write_addr + i, rol8(data[i], 4));
}

static int s9082c_download_fw(struct rtw_dev *rtwdev, struct rtw_fw_state *fw)
{
	u32 total_pages, last_page_size, page, val32;
	const struct rtw_fw_hdr_legacy *hdr;
	const u8 *data = fw->firmware->data;
	u32 size = fw->firmware->size;
	int ret;

	if (size >= sizeof(*hdr)) {
		hdr = (const struct rtw_fw_hdr_legacy *)data;
		if ((le16_to_cpu(hdr->signature) & S9082C_FW_HDR_SIG_MASK) ==
		    S9082C_FW_HDR_SIG_88E) {
			data += sizeof(*hdr);
			size -= sizeof(*hdr);
		}
	}

	if (!size || size > S9082C_FW_MAX_SIZE) {
		rtw_err(rtwdev, "invalid firmware size %u\n", size);
		return -EINVAL;
	}

	if (rtw_read8(rtwdev, REG_MCUFW_CTRL) & BIT(0)) {
		rtw_write8(rtwdev, REG_MCUFW_CTRL, 0x00);
		s9082c_8051_reset(rtwdev);
	}

	rtw_write8_set(rtwdev, REG_MCUFW_CTRL, BIT(7));
	rtw_write8_clr(rtwdev, REG_MCUFW_CTRL + 2, BIT(4));
	rtw_write8_set(rtwdev, REG_MCUFW_CTRL, BIT(5));

	total_pages = size >> DLFW_PAGE_SIZE_SHIFT_LEGACY;
	last_page_size = size & (DLFW_PAGE_SIZE_LEGACY - 1);

	for (page = 0; page < total_pages; page++) {
		s9082c_write_fw_page(rtwdev, page, data, DLFW_PAGE_SIZE_LEGACY);
		data += DLFW_PAGE_SIZE_LEGACY;
	}
	if (last_page_size)
		s9082c_write_fw_page(rtwdev, page, data, last_page_size);

	ret = read_poll_timeout(rtw_read32, val32,
				val32 == U32_MAX || (val32 & BIT(5)),
				50, 50000, false, rtwdev, REG_MCUFW_CTRL);

	if (val32 == U32_MAX) {
		rtw_err(rtwdev, "firmware checksum read error\n");
		return -EIO;
	}

	rtw_write8_clr(rtwdev, REG_MCUFW_CTRL, BIT(7));
	rtw_write8(rtwdev, REG_MCUFW_CTRL + 1, 0x00);
	if (ret) {
		rtw_err(rtwdev, "firmware checksum timeout\n");
		return -EBUSY;
	}

	val32 = rtw_read32(rtwdev, REG_MCUFW_CTRL);
	if (val32 == U32_MAX)
		return -EIO;
	val32 = (val32 | BIT(6)) & ~BIT(1);
	rtw_write32(rtwdev, REG_MCUFW_CTRL, val32);
	s9082c_8051_reset(rtwdev);

	ret = read_poll_timeout(rtw_read32, val32,
				val32 == U32_MAX || (val32 & BIT(1)),
				50, 200000, false, rtwdev, REG_MCUFW_CTRL);
	if (val32 == U32_MAX) {
		rtw_err(rtwdev, "firmware ready read error\n");
		return -EIO;
	}
	if (ret) {
		rtw_err(rtwdev, "firmware ready timeout\n");
		return -EBUSY;
	}

	rtw_write8(rtwdev, REG_HMETFR, bitrev8(0x0f));
	rtw_hci_setup(rtwdev);
	rtwdev->h2c.last_box_num = 0;
	rtwdev->h2c.seq = 0;
	set_bit(RTW_FLAG_FW_RUNNING, rtwdev->flags);

	return 0;
}

static int s9082c_llt_write(struct rtw_dev *rtwdev, u32 addr, u32 data)
{
	u32 val;
	int ret;

	val = bitrev8x4(((addr & 0xff) << 8) | (data & 0xff) | BIT(30));
	rtw_write32(rtwdev, REG_LLT_INIT, val);

	ret = read_poll_timeout(rtw_read32, val,
				val == U32_MAX || !(val & (BIT(24) | BIT(25))),
				5, 100, false, rtwdev, REG_LLT_INIT);
	if (val == U32_MAX)
		return -EIO;
	if (ret) {
		rtw_err(rtwdev, "failed to write LLT at %u\n", addr);
		return -EBUSY;
	}

	return 0;
}

static int s9082c_init_trx_cfg(struct rtw_dev *rtwdev)
{
	u16 last_entry = (rtwdev->chip->txff_size / rtwdev->chip->page_size) - 1;
	const struct rtw_chip_info *chip = rtwdev->chip;
	struct rtw_fifo_conf *fifo = &rtwdev->fifo;
	u8 boundary = (chip->txff_size / chip->page_size) -
		      chip->rsvd_drv_pg_num;
	u16 val16;
	int ret;
	u32 i;

	fifo->rqpn = &chip->rqpn_table[0];
	fifo->rsvd_drv_pg_num = chip->rsvd_drv_pg_num;
	fifo->rsvd_pg_num = chip->rsvd_drv_pg_num;
	fifo->txff_pg_num = chip->txff_size >> TX_PAGE_SIZE_SHIFT;
	fifo->rsvd_boundary = boundary;
	fifo->acq_pg_num = boundary;
	fifo->rsvd_h2c_info_addr = boundary;
	fifo->rsvd_drv_addr = boundary;

	/* Program S9082C scrambled RQPN (HPQ=0, LPQ=9, PUBQ=238 -> 0x01779000) */
	rtw_write8(rtwdev, REG_RQPN_NPQ, 0x00);
	rtw_write32(rtwdev, REG_RQPN, 0x01779000);
	rtw_write16(rtwdev, 0x0218, 0xeeee);
	rtw_write16(rtwdev, 0x021a, 0xeeee);
	rtw_write16(rtwdev, 0x021c, 0x3e3e);

	val16 = (rtw_read16(rtwdev, REG_TXDMA_PQ_MAP) & 0x00e0) | 0xaf0d;
	rtw_write16(rtwdev, REG_TXDMA_PQ_MAP, val16);

	rtw_write16(rtwdev, 0x0116, 0xbcff);
	rtw_write8(rtwdev, 0x0104, 0x88);

	rtw_write8(rtwdev, SDIO_LOCAL_OFFSET | 0x0000, 0x04);
	rtw_write8(rtwdev, SDIO_LOCAL_OFFSET | 0x0080, 0x00);

	rtw_write32(rtwdev, 0x0610, 0x87654321);
	rtw_write32(rtwdev, 0x0700, 0x87654321);

	for (i = 0; i < boundary - 1; i++) {
		ret = s9082c_llt_write(rtwdev, i, i + 1);
		if (ret)
			return ret;
	}

	ret = s9082c_llt_write(rtwdev, boundary - 1, 0xff);
	if (ret)
		return ret;

	for (i = boundary; i < last_entry; i++) {
		ret = s9082c_llt_write(rtwdev, i, i + 1);
		if (ret)
			return ret;
	}

	return s9082c_llt_write(rtwdev, last_entry, boundary);
}

static void s9082c_send_h2c_cmd(struct rtw_dev *rtwdev, u8 *h2c)
{
	struct rtw_h2c_cmd *h2c_cmd = (struct rtw_h2c_cmd *)h2c;
	u32 box_reg, box_ex_reg;
	u8 box_state, box;
	int ret;

	lockdep_assert_held(&rtwdev->mutex);

	box = rtwdev->h2c.last_box_num;
	switch (box) {
	case 0:
		box_reg = REG_HMEBOX0;
		box_ex_reg = REG_HMEBOX0_EX;
		break;
	case 1:
		box_reg = REG_HMEBOX1;
		box_ex_reg = REG_HMEBOX1_EX;
		break;
	case 2:
		box_reg = REG_HMEBOX2;
		box_ex_reg = REG_HMEBOX2_EX;
		break;
	case 3:
		box_reg = REG_HMEBOX3;
		box_ex_reg = REG_HMEBOX3_EX;
		break;
	default:
		WARN(1, "invalid h2c mail box number\n");
		return;
	}

	ret = read_poll_timeout_atomic(rtw_read8, box_state,
				       !(box_state & BIT(7 - box)),
				       100, 3000, false, rtwdev, REG_HMETFR);
	if (ret) {
		rtw_err(rtwdev, "failed to send h2c command\n");
		return;
	}

	rtw_write32(rtwdev, box_ex_reg,
		    bitrev8x4(le32_to_cpu(h2c_cmd->msg_ext)));
	rtw_write32(rtwdev, box_reg,
		    bitrev8x4(le32_to_cpu(h2c_cmd->msg)));

	if (++rtwdev->h2c.last_box_num >= 4)
		rtwdev->h2c.last_box_num = 0;
}

static int s9082c_init_system_cfg(struct rtw_dev *rtwdev)
{
	rtw_write16_set(rtwdev, REG_APS_FSMCO, 0x0008);
	rtw_write16_set(rtwdev, REG_CR, 0x60fc);

	return 0;
}

static int s9082c_mac_init(struct rtw_dev *rtwdev)
{
	size_t i;

	for (i = 0; i < s9082c_mac_init_seq_len; i++) {
		rtw_write32(rtwdev, s9082c_mac_init_seq[i].reg,
			    s9082c_mac_init_seq[i].val);
		udelay(1);
	}

	rtw_write16(rtwdev, REG_MAX_AGGR_NUM, 0xe0e0);
	rtw_write16_set(rtwdev, REG_APS_FSMCO, 0x0008);
	rtw_write16_set(rtwdev, REG_CR, 0x60fc);

	return 0;
}

static void s9082c_set_rf_path_switch(struct rtw_dev *rtwdev, bool is_main)
{
	rtw_write8_set(rtwdev, REG_LEDCFG2, 0x01);
	s9082c_write_bbreg(rtwdev, 0x0878, 0x2000, 1);
	s9082c_write_bbreg(rtwdev, 0x0870, 0x300, 0);
	rtw_write16(rtwdev, 0x0914, 0x4080);
	s9082c_write_bbreg(rtwdev, 0x0860, 0x7000, is_main ? 1 : 0);
	s9082c_write_bbreg(rtwdev, 0x0864, 0x38, is_main ? 1 : 0);
}

static int s9082c_mac_postinit(struct rtw_dev *rtwdev)
{
	static const u32 pa_bias[] = { 0x0f406, 0x4f406, 0x8f406, 0xcf406 };
	u32 rcr = BIT_APM | BIT_AM | BIT_AB | BIT_CBSSID_DATA | BIT_CBSSID_BCN |
		  BIT_AMF | BIT_HTC_LOC_CTRL | BIT_APP_PHYSTS | BIT_APP_ICV |
		  BIT_APP_MIC | BIT_APP_FCS;
	size_t i;
	u8 val8;

	/* Restore S9082C bit-reversed buffer boundaries & RX drv info size */
	rtw_write8(rtwdev, REG_BCNQ_BDNY, 0x1f);
	rtw_write8(rtwdev, REG_MGQ_BDNY, 0x1f);
	rtw_write8(rtwdev, REG_WMAC_LBK_BF_HD, 0x1f);
	rtw_write8(rtwdev, REG_TRXFF_BNDY, 0x1f);
	rtw_write8(rtwdev, REG_DWBCN0_CTRL + 1, rtwdev->fifo.rsvd_boundary);
	rtw_write8(rtwdev, REG_RX_DRVINFO_SZ, 0x20);

	/* WMAC RCR, RX filter map & retry/TX-report controls (bit-reversed) */
	rtwdev->hal.rcr = rcr;
	rtw_mac_write32(rtwdev, REG_RCR, rcr);
	rtwdev->hal.rxfltmap1 = 0x2000;
	rtw_write16(rtwdev, REG_RXFLTMAP1, rtwdev->hal.rxfltmap1);
	rtw_write16(rtwdev, REG_RXFLTMAP0, 0xffff);
	rtw_write16(rtwdev, REG_RXFLTMAP2, 0xffff);

	/* SIFS (16 us OFDM / 10 us CCK), retry limit, ACK timeout (64 us) */
	rtw_mac_write16(rtwdev, REG_SPEC_SIFS, 0x100a);
	rtw_mac_write16(rtwdev, REG_MAC_SPEC_SIFS, 0x100a);
	rtw_mac_write16(rtwdev, REG_SIFS, 0x100a);
	rtw_mac_write16(rtwdev, REG_SIFS + 2, 0x100a);
	rtw_mac_write16(rtwdev, REG_RETRY_LIMIT, 0x3030);
	rtw_mac_write8_set(rtwdev, REG_FWHW_TXQ_CTRL, BIT(7));
	rtw_mac_write8(rtwdev, REG_ACKTO, 0x40);
	rtw_mac_write32(rtwdev, REG_PKT_VO_VI_LIFE_TIME, 0x04000400);
	rtw_mac_write32(rtwdev, REG_BAR_MODE_CTRL, 0x0201ffff);

	rtw_write8(rtwdev, REG_FWHW_TXQ_CTRL + 1, 0xf8);
	rtw_write8_set(rtwdev, REG_TX_RPT_CTRL, 0xc0);
	rtw_write8(rtwdev, REG_TX_RPT_CTRL + 1, 0x40);
	rtw_write16(rtwdev, REG_TX_RPT_TIME, 0xb30f);
	val8 = rtw_read8(rtwdev, 0x04d3);
	rtw_write8(rtwdev, 0x04d3, (val8 & ~0x01) | 0x80);

	rtw_write16(rtwdev, REG_TXDMA_OFFSET_CHK,
		    (rtw_read16(rtwdev, REG_TXDMA_OFFSET_CHK) & ~BIT_DROP_DATA_EN) |
		    0x4000);
	rtw_write8(rtwdev, REG_HWSEQ_CTRL, 0xff);
	rtw_mac_write32_mask(rtwdev, REG_RRSR, 0xfffff, RRSR_INIT_2G);
	rtwdev->dm_info.rrsr_val_init = RRSR_INIT_2G;
	rtw_write8_set(rtwdev, REG_CR, 0x03);

	/* PA bias on RF 0x15 across synthesizer sub-bands 0..3 & LED GPIO */
	for (i = 0; i < ARRAY_SIZE(pa_bias); i++)
		s9082c_write_rf(rtwdev, RF_PATH_A, 0x15, RFREG_MASK, pa_bias[i]);

	val8 = rtw_read8(rtwdev, 0x0016);
	rtw_write8(rtwdev, 0x0016, (val8 & 0xf0) | 0x01);
	rtw_write8(rtwdev, 0x0016, (val8 & 0xf0) | 0x09);

	return 0;
}

static void s9082c_phy_set_param(struct rtw_dev *rtwdev)
{
	u32 cap = u8_get_bits(rtwdev->efuse.crystal_cap, S9082C_XTAL_CAP_MSK);
	u32 rfintfs, hssi;
	size_t i;

	rtw_write16_set(rtwdev, REG_SYS_FUNC_EN, 0x4c0);
	rtw_write8(rtwdev, REG_RF_CTRL, 0xe0);
	rtw_write8(rtwdev, REG_SYS_FUNC_EN, 0xc7);

	for (i = 0; i < s9082c_phy_init_seq_len; i++) {
		const struct s9082c_phy_step *step = &s9082c_phy_init_seq[i];

		if (step->op == S9082C_OP_DIRECT) {
			rtw_write32(rtwdev, step->reg, step->val);
		} else if (step->op == S9082C_OP_BB_ND) {
			u32 orig = rtw_read32(rtwdev, step->reg);
			u32 shift = __ffs(step->mask);
			u32 data;

			data = (orig & ~step->mask) |
			       ((step->val << shift) & step->mask);
			rtw_write32(rtwdev, step->reg, data);
		} else {
			s9082c_write_bbreg(rtwdev, step->reg, step->mask,
					   step->val);
		}
		udelay(1);
	}

	for (i = 0; i < s9082c_agc_init_seq_len; i++) {
		rtw_write32(rtwdev, s9082c_agc_init_seq[i].reg,
			    s9082c_agc_init_seq[i].val);
		udelay(1);
	}

	/* Set crystal cap before XTAL PLL quirk (0x0024 mask overlaps 0x0026) */
	cap = u32_encode_bits(cap, S9082C_XTAL_CAP_LO_MSK) |
	      u32_encode_bits(cap, S9082C_XTAL_CAP_HI_MSK);
	s9082c_write_bbreg(rtwdev, REG_AFE_XTAL_CTRL, S9082C_XTAL_CTRL_MSK, cap);
	rtw_write16(rtwdev, REG_AFE_XTAL_CTRL + 2, VAL_S9082C_PLL_FIX);

	rfintfs = s9082c_read_bbreg(rtwdev, 0x0870, BIT(4));

	s9082c_write_bbreg(rtwdev, 0x0860, BIT(20), 1);
	udelay(1);
	s9082c_write_bbreg(rtwdev, 0x0860, BIT(4), 1);
	udelay(1);
	hssi = rtw_read32(rtwdev, 0x0824);
	rtw_write32(rtwdev, 0x0824, hssi & ~(BIT(10) | BIT(11)));
	udelay(1);

	for (i = 0; i < s9082c_rf_init_seq_len; i++) {
		rtw_write32(rtwdev, rtwdev->chip->rf_sipi_addr[RF_PATH_A],
			    s9082c_rf_init_seq[i].val);
		if (s9082c_rf_init_seq[i].sleep_ms)
			msleep(s9082c_rf_init_seq[i].sleep_ms);
		else
			usleep_range(10, 20);
	}

	s9082c_write_bbreg(rtwdev, 0x0870, BIT(4), rfintfs);
	rtwdev->hal.ch_param[0] = 0x07407;

	/* Enable CCK and OFDM baseband RX blocks cleared by the PHY sequence */
	s9082c_write_bbreg(rtwdev, REG_FPGA0_RFMOD,
			   S9082C_BB_CCK_OFDM_EN_MSK, 0x3);

	s9082c_set_rf_path_switch(rtwdev, true);
	rtw_phy_init(rtwdev);
}

static void s9082c_set_channel(struct rtw_dev *rtwdev, u8 channel,
			       u8 bw, u8 primary_chan_idx)
{
	struct rtw_hal *hal = &rtwdev->hal;
	u8 bw_opmode, offset40 = 0;
	u32 val;

	if (!channel)
		channel = 1;

	/* Mask LCK bit 15 so channel switches do not re-trigger VCO cal */
	val = hal->ch_param[0];
	if (!(val & S9082C_RFCFGCH_TX_MSK))
		val |= 0x07400;
	val &= ~BIT_LCK;
	u32p_replace_bits(&val, channel, S9082C_RFCFGCH_CH_MSK);
	hal->ch_param[0] = val;
	s9082c_write_rf(rtwdev, RF_PATH_A, RF_CFGCH, RFREG_MASK, val);

	bw_opmode = rtw_read8(rtwdev, 0x0603);
	if (bw == RTW_CHANNEL_WIDTH_20) {
		rtw_write8(rtwdev, 0x0603, bw_opmode | 0x20);
		s9082c_write_bbreg(rtwdev, REG_FPGA0_RFMOD, BIT_MASK_RFMOD, 0x00);
		s9082c_write_bbreg(rtwdev, REG_FPGA1_RFMOD, BIT_MASK_RFMOD, 0x00);
		u32p_replace_bits(&val, 0x3, S9082C_RFCFGCH_BW_MSK);
	} else {
		if (primary_chan_idx == RTW_SC_20_LOWER)
			offset40 = 1;
		else if (primary_chan_idx == RTW_SC_20_UPPER)
			offset40 = 2;

		rtw_write8(rtwdev, 0x0603, bw_opmode & ~0x20);
		rtw_write8(rtwdev, 0x0442,
			   (rtw_read8(rtwdev, 0x0442) & 0x09) |
			   bitrev8(u8_encode_bits(offset40,
						  S9082C_MAC_BW40_OFFSET_MSK)));
		s9082c_write_bbreg(rtwdev, REG_FPGA0_RFMOD, BIT_MASK_RFMOD, 0x01);
		s9082c_write_bbreg(rtwdev, REG_FPGA1_RFMOD, BIT_MASK_RFMOD, 0x01);
		s9082c_write_bbreg(rtwdev, REG_CCK0_SYS, BIT_CCK_SIDE_BAND,
				   u8_get_bits(offset40, BIT(1)));
		s9082c_write_bbreg(rtwdev, REG_OFDM_FA_RSTD_11N,
				   S9082C_OFDM_BW40_RES_MSK,
				   u8_get_bits(offset40,
					       S9082C_BB_BW40_OFFSET_MSK));
		s9082c_write_bbreg(rtwdev, REG_BB_PWR_SAV5_11N,
				   S9082C_BB_PWR_SAV5_BW40_MSK,
				   offset40 == 1 ? 2 : 1);
		u32p_replace_bits(&val, 0x1, S9082C_RFCFGCH_BW_MSK);
	}
	hal->ch_param[0] = val;
	s9082c_write_rf(rtwdev, RF_PATH_A, RF_CFGCH, RFREG_MASK, val);

	/* Spur calibration for channels 13/14 or 40 MHz channel 11 */
	if (channel == 13 || channel == 14 ||
	    (bw == RTW_CHANNEL_WIDTH_40 && channel == 11)) {
		s9082c_write_bbreg(rtwdev, REG_OFDM0_RXDSP, BIT_EN_RXDSP, 1);
		s9082c_write_bbreg(rtwdev, 0x0d3c, 0x1c0, 2);
	} else {
		s9082c_write_bbreg(rtwdev, REG_OFDM0_RXDSP, BIT_EN_RXDSP, 0);
	}
}

static void s9082c_query_phy_status_cck(struct rtw_dev *rtwdev, void *phy_raw,
					struct rtw_rx_pkt_stat *pkt_stat)
{
	static const s8 lna_gain_smic[8] = { 17, -1, -13, 0, -32, -35, -38, -36 };
	static const s8 lna_gain_tsmc[8] = { 29, 20, 12, 3, -6, -15, -24, -33 };
	struct phy_status_8723x *phy_status = phy_raw;
	s8 lna_gain, rx_power;
	s8 min_rx_power = -120;
	u8 lna_idx, vga_idx;

	lna_idx = u8_get_bits(phy_status->cck_agc_rpt_ofdm_cfosho_a,
			      S9082C_CCK_AGC_LNA_MSK);
	vga_idx = u8_get_bits(phy_status->cck_agc_rpt_ofdm_cfosho_a,
			      S9082C_CCK_AGC_VGA_MSK);

	if (rtwdev->hal.cut_version >= 8)
		lna_gain = lna_gain_smic[lna_idx];
	else
		lna_gain = lna_gain_tsmc[lna_idx];

	rx_power = lna_gain - (2 * vga_idx);

	pkt_stat->bw = RTW_CHANNEL_WIDTH_20;
	pkt_stat->rx_power[RF_PATH_A] = rx_power;
	pkt_stat->rssi = rtw_phy_rf_power_2_rssi(pkt_stat->rx_power, 1);
	pkt_stat->signal_power = max(pkt_stat->rx_power[RF_PATH_A],
				     min_rx_power);
	rtwdev->dm_info.rssi[RF_PATH_A] = pkt_stat->rssi;
}

static void s9082c_query_phy_status_ofdm(struct rtw_dev *rtwdev, void *phy_raw,
					 struct rtw_rx_pkt_stat *pkt_stat)
{
	struct rtw_dm_info *dm_info = &rtwdev->dm_info;
	struct phy_status_8723x *phy_status = phy_raw;
	s8 val_s8;

	val_s8 = u8_get_bits(phy_status->path_agc[RF_PATH_A].gain,
			     S9082C_OFDM_GAIN_MSK);
	pkt_stat->rx_power[RF_PATH_A] = (val_s8 * 2) - 110;
	pkt_stat->rssi = rtw_phy_rf_power_2_rssi(pkt_stat->rx_power, 1);
	pkt_stat->rx_snr[RF_PATH_A] = phy_status->path_rxsnr[RF_PATH_A];

	val_s8 = u8_get_bits(phy_status->cck_sig_qual_ofdm_pwdb_all,
			     S9082C_OFDM_PWDB_MSK);
	pkt_stat->signal_power = val_s8 - 110;

	pkt_stat->rx_evm[RF_PATH_A] = phy_status->stream_rxevm[RF_PATH_A];
	pkt_stat->cfo_tail[RF_PATH_A] = phy_status->path_cfotail[RF_PATH_A];

	dm_info->curr_rx_rate = pkt_stat->rate;
	dm_info->rssi[RF_PATH_A] = pkt_stat->rssi;
	dm_info->rx_snr[RF_PATH_A] = pkt_stat->rx_snr[RF_PATH_A] >> 1;
	dm_info->cfo_tail[RF_PATH_A] = (pkt_stat->cfo_tail[RF_PATH_A] * 5) >> 1;

	val_s8 = (s8)pkt_stat->rx_evm[RF_PATH_A];
	val_s8 = clamp_t(s8, -val_s8 >> 1, 0, 64);
	val_s8 &= S9082C_OFDM_GAIN_MSK;
	dm_info->rx_evm_dbm[RF_PATH_A] = val_s8;
}

static void s9082c_query_phy_status(struct rtw_dev *rtwdev, u8 *phy_status,
				    struct rtw_rx_pkt_stat *pkt_stat)
{
	if (pkt_stat->rate <= DESC_RATE11M)
		s9082c_query_phy_status_cck(rtwdev, phy_status, pkt_stat);
	else
		s9082c_query_phy_status_ofdm(rtwdev, phy_status, pkt_stat);
}

static void s9082c_set_tx_power_index(struct rtw_dev *rtwdev)
{
	static const struct rtw_hw_reg s9082c_txagc[] = {
		[DESC_RATE1M]	= { .addr = 0x0e08, .mask = 0x0000ff00 },
		[DESC_RATE2M]	= { .addr = 0x086c, .mask = 0x0000ff00 },
		[DESC_RATE5_5M]	= { .addr = 0x086c, .mask = 0x00ff0000 },
		[DESC_RATE11M]	= { .addr = 0x086c, .mask = 0xff000000 },
		[DESC_RATE6M]	= { .addr = 0x0e00, .mask = 0x000000ff },
		[DESC_RATE9M]	= { .addr = 0x0e00, .mask = 0x0000ff00 },
		[DESC_RATE12M]	= { .addr = 0x0e00, .mask = 0x00ff0000 },
		[DESC_RATE18M]	= { .addr = 0x0e00, .mask = 0xff000000 },
		[DESC_RATE24M]	= { .addr = 0x0e04, .mask = 0x000000ff },
		[DESC_RATE36M]	= { .addr = 0x0e04, .mask = 0x0000ff00 },
		[DESC_RATE48M]	= { .addr = 0x0e04, .mask = 0x00ff0000 },
		[DESC_RATE54M]	= { .addr = 0x0e04, .mask = 0xff000000 },
		[DESC_RATEMCS0]	= { .addr = 0x0e10, .mask = 0x000000ff },
		[DESC_RATEMCS1]	= { .addr = 0x0e10, .mask = 0x0000ff00 },
		[DESC_RATEMCS2]	= { .addr = 0x0e10, .mask = 0x00ff0000 },
		[DESC_RATEMCS3]	= { .addr = 0x0e10, .mask = 0xff000000 },
		[DESC_RATEMCS4]	= { .addr = 0x0e14, .mask = 0x000000ff },
		[DESC_RATEMCS5]	= { .addr = 0x0e14, .mask = 0x0000ff00 },
		[DESC_RATEMCS6]	= { .addr = 0x0e14, .mask = 0x00ff0000 },
		[DESC_RATEMCS7]	= { .addr = 0x0e14, .mask = 0xff000000 },
	};
	struct rtw_hal *hal = &rtwdev->hal;
	u8 rate;

	for (rate = DESC_RATE1M; rate <= DESC_RATEMCS7; rate++) {
		if (!s9082c_txagc[rate].addr)
			continue;
		s9082c_write_bbreg(rtwdev, s9082c_txagc[rate].addr,
				   s9082c_txagc[rate].mask,
				   hal->tx_pwr_tbl[RF_PATH_A][rate]);
	}
}

static void s9082c_false_alarm_statistics(struct rtw_dev *rtwdev)
{
	/* S9082C uses bit-reversed BB FA counters; avoid raw 8723x reads */
}

static void s9082c_lc_calibrate(struct rtw_dev *rtwdev)
{
	u32 rf_amode = 0, lc_cal;
	u8 tmpreg;

	tmpreg = rtw_read8(rtwdev, REG_CTX);
	if (tmpreg & 0x0e)
		rtw_write8(rtwdev, REG_CTX, tmpreg & ~0x0e);
	else
		rtw_write8(rtwdev, REG_TXPAUSE, 0xff);

	if (tmpreg & 0x0e) {
		rf_amode = s9082c_read_rf(rtwdev, RF_PATH_A, 0x00, RFREG_MASK);
		s9082c_write_rf(rtwdev, RF_PATH_A, 0x00, RFREG_MASK,
				(rf_amode & 0x8ffff) | 0x10000);
	}

	lc_cal = s9082c_read_rf(rtwdev, RF_PATH_A, RF_CFGCH, RFREG_MASK);
	s9082c_write_rf(rtwdev, RF_PATH_A, RF_CFGCH, RFREG_MASK,
			lc_cal | BIT_LCK);

	msleep(100);

	if (tmpreg & 0x0e) {
		rtw_write8(rtwdev, REG_CTX, tmpreg);
		s9082c_write_rf(rtwdev, RF_PATH_A, 0x00, RFREG_MASK, rf_amode);
	} else {
		rtw_write8(rtwdev, REG_TXPAUSE, 0x00);
	}

	s9082c_write_rf(rtwdev, RF_PATH_A, RF_CFGCH, RFREG_MASK, lc_cal);
}

static u8 s9082c_path_a_tx_iqk(struct rtw_dev *rtwdev)
{
	u32 eac, e94, e9c;

	rtw_write32(rtwdev, REG_TXIQK_TONE_A_11N, 0x08003138);
	rtw_write32(rtwdev, REG_RXIQK_TONE_A_11N, 0x0c003138);
	rtw_write32(rtwdev, REG_TXIQK_PI_A_11N, 0x4128c054);
	rtw_write32(rtwdev, REG_RXIQK_PI_A_11N, 0x14680000);
	rtw_write32(rtwdev, REG_IQK_AGC_RSP_11N, 0x00629488);
	rtw_write32(rtwdev, REG_IQK_AGC_PTS_11N, 0x9f000000);
	rtw_write32(rtwdev, REG_IQK_AGC_PTS_11N, 0x1f000000);
	fsleep(10000);

	eac = rtw_read32(rtwdev, REG_IQK_RES_RY);
	e94 = rtw_read32(rtwdev, REG_IQK_RES_TX);
	e9c = s9082c_read_bbreg(rtwdev, REG_IQK_RES_TY, MASKDWORD);

	if (!(eac & BIT_IQK_TX_FAIL) &&
	    u32_get_bits(e94, BIT_MASK_RES_TX) != IQK_TX_X_ERR &&
	    u32_get_bits(e9c, BIT_MASK_RES_TY) != IQK_TX_Y_ERR)
		return IQK_TX_OK;

	return 0;
}

static u8 s9082c_path_a_rx_iqk(struct rtw_dev *rtwdev)
{
	u32 eac, e94, e9c, ea4, u4tmp;

	s9082c_write_bbreg(rtwdev, REG_FPGA0_IQK_11N, S9082C_IQK_A_PI_MOD_MSK, 0);
	rtw_write32(rtwdev, 0x0840, 0x701f0005);
	rtw_write32(rtwdev, 0x0840, 0xc0c00000);
	rtw_write32(rtwdev, 0x0840, 0xc00800f0);
	rtw_write32(rtwdev, 0x0840, 0xc0f488de);
	s9082c_write_bbreg(rtwdev, REG_FPGA0_IQK_11N, S9082C_IQK_A_PI_MOD_MSK,
			   EN_IQK);
	rtw_write32(rtwdev, REG_TXIQK_11N, 0x80003e00);
	rtw_write32(rtwdev, REG_RXIQK_11N, 0x81001200);
	rtw_write32(rtwdev, REG_TXIQK_TONE_A_11N, 0x08003138);
	rtw_write32(rtwdev, REG_RXIQK_TONE_A_11N, 0x0c003138);
	rtw_write32(rtwdev, REG_TXIQK_PI_A_11N, 0x41681020);
	rtw_write32(rtwdev, REG_RXIQK_PI_A_11N, 0x14680000);
	rtw_write32(rtwdev, REG_IQK_AGC_RSP_11N, 0x00629588);
	rtw_write32(rtwdev, REG_IQK_AGC_PTS_11N, 0x9f000000);
	rtw_write32(rtwdev, REG_IQK_AGC_PTS_11N, 0x1f000000);
	fsleep(10000);

	eac = rtw_read32(rtwdev, REG_IQK_RES_RY);
	e94 = rtw_read32(rtwdev, REG_IQK_RES_TX);
	e9c = s9082c_read_bbreg(rtwdev, REG_IQK_RES_TY, MASKDWORD);

	if ((eac & BIT_IQK_TX_FAIL) ||
	    u32_get_bits(e94, BIT_MASK_RES_TX) == IQK_TX_X_ERR ||
	    u32_get_bits(e9c, BIT_MASK_RES_TY) == IQK_TX_Y_ERR)
		return 0;

	u4tmp = BIT_SET_TXIQK_11N(u32_get_bits(e94, BIT_MASK_RES_TX),
				  u32_get_bits(e9c, BIT_MASK_RES_TY));
	s9082c_write_bbreg(rtwdev, REG_TXIQK_11N, MASKDWORD, u4tmp);
	rtw_write32(rtwdev, REG_FPGA0_IQK_11N, RST_IQK);
	rtw_write32(rtwdev, 0x0840, 0x701f0005);
	rtw_write32(rtwdev, 0x0840, 0xc0c00000);
	rtw_write32(rtwdev, 0x0840, 0xc00800f0);
	rtw_write32(rtwdev, 0x0840, 0xc0f4fe5f);
	s9082c_write_bbreg(rtwdev, REG_FPGA0_IQK_11N, S9082C_IQK_A_PI_MOD_MSK,
			   EN_IQK);
	rtw_write32(rtwdev, REG_RXIQK_11N, 0x80001200);
	rtw_write32(rtwdev, REG_TXIQK_TONE_A_11N, 0x0c003138);
	rtw_write32(rtwdev, REG_RXIQK_TONE_A_11N, 0x08003138);
	rtw_write32(rtwdev, REG_TXIQK_PI_A_11N, 0x416830a0);
	rtw_write32(rtwdev, REG_RXIQK_PI_A_11N, 0x146830a0);
	rtw_write32(rtwdev, REG_IQK_AGC_RSP_11N, 0x00629588);
	rtw_write32(rtwdev, REG_IQK_AGC_PTS_11N, 0x9f000000);
	rtw_write32(rtwdev, REG_IQK_AGC_PTS_11N, 0x1f000000);
	fsleep(10000);

	eac = rtw_read32(rtwdev, REG_IQK_RES_RY);
	ea4 = rtw_read32(rtwdev, REG_IQK_RES_RX);

	if (!(eac & BIT_IQK_RX_FAIL) &&
	    u32_get_bits(ea4, BIT_MASK_RES_RX) != IQK_RX_X_ERR &&
	    u32_get_bits(eac, BIT_MASK_RES_RY) != IQK_RX_Y_ERR)
		return IQK_TX_OK | IQK_RX_OK;

	return IQK_TX_OK;
}

static void s9082c_iqk_single(struct rtw_dev *rtwdev, s32 result[][8], u8 t,
			      u32 *adda_backup, u32 *iqk_bb_backup,
			      u8 *raw_txpause, u8 *raw_bcn_ctrl,
			      u8 *raw_bcn_clint0, u32 *raw_040, u8 *pi_mode)
{
	const u32 *iqk_bb_regs = rtw8723x_common.iqk_bb_regs;
	const u32 *adda_regs = rtw8723x_common.iqk_adda_regs;
	u8 i, patha_ok;

	if (t == 0) {
		for (i = 0; i < RTW8723X_IQK_ADDA_REG_NUM; i++)
			adda_backup[i] = rtw_read32(rtwdev, adda_regs[i]);
		*raw_txpause = rtw_read8(rtwdev, REG_TXPAUSE);
		*raw_bcn_ctrl = rtw_read8(rtwdev, REG_BCN_CTRL);
		*raw_bcn_clint0 = rtw_read8(rtwdev, REG_BCN_CTRL_CLINT0);
		*raw_040 = rtw_read32(rtwdev, REG_GPIO_MUXCFG);
		for (i = 0; i < RTW8723X_IQK_BB_REG_NUM; i++)
			iqk_bb_backup[i] = rtw_read32(rtwdev, iqk_bb_regs[i]);
	}

	rtw_write32(rtwdev, 0x085c, 0xd0d8a405);
	for (i = 1; i < RTW8723X_IQK_ADDA_REG_NUM; i++)
		rtw_write32(rtwdev, adda_regs[i], 0xd0dba405);

	if (t == 0)
		*pi_mode = s9082c_read_bbreg(rtwdev, 0x0820, S9082C_HSSI1_PI_EN);

	if (!(*pi_mode)) {
		rtw_write32(rtwdev, 0x0820, 0x80008000);
		rtw_write32(rtwdev, 0x0828, 0x80008000);
	}

	rtw_write8(rtwdev, REG_TXPAUSE, 0xfc);
	rtw_write8(rtwdev, REG_BCN_CTRL, (*raw_bcn_ctrl) & ~0x10);
	rtw_write8(rtwdev, REG_BCN_CTRL_CLINT0, (*raw_bcn_clint0) & ~0x10);
	rtw_write8(rtwdev, REG_GPIO_MUXCFG, ((u8)(*raw_040)) & ~0x04);

	s9082c_write_bbreg(rtwdev, REG_CCK_ANT_SEL_11N, S9082C_IQK_RX_PATH_MSK,
			   0xf);
	rtw_write32(rtwdev, REG_BB_RX_PATH_11N, 0xc0056a00);
	rtw_write32(rtwdev, REG_TRMUX_11N, 0x00100027);
	rtw_write32(rtwdev, REG_BB_PWR_SAV1_11N, 0x44040200);
	s9082c_write_bbreg(rtwdev, 0x0870, BIT(10), 1);
	s9082c_write_bbreg(rtwdev, 0x0870, BIT(26), 1);
	s9082c_write_bbreg(rtwdev, 0x0860, BIT(10), 0);
	s9082c_write_bbreg(rtwdev, 0x0864, BIT(10), 0);
	rtw_write32(rtwdev, 0x0b68, 0xf0060000);
	s9082c_write_bbreg(rtwdev, REG_FPGA0_IQK_11N, S9082C_IQK_A_PI_MOD_MSK,
			   EN_IQK);
	rtw_write32(rtwdev, REG_TXIQK_11N, 0x80003e00);
	rtw_write32(rtwdev, REG_RXIQK_11N, 0x81001200);

	for (i = 0; i < PATH_IQK_RETRY; i++) {
		patha_ok = s9082c_path_a_tx_iqk(rtwdev);
		if (patha_ok == IQK_TX_OK) {
			result[t][0] = u32_get_bits(rtw_read32(rtwdev,
							       REG_IQK_RES_TX),
						    BIT_MASK_RES_TX);
			result[t][1] = s9082c_read_bbreg(rtwdev, REG_IQK_RES_TY,
							 BIT_MASK_RES_TY);
			break;
		}
	}

	for (i = 0; i < PATH_IQK_RETRY; i++) {
		patha_ok = s9082c_path_a_rx_iqk(rtwdev);
		if (patha_ok == (IQK_TX_OK | IQK_RX_OK)) {
			result[t][2] = u32_get_bits(rtw_read32(rtwdev,
							       REG_IQK_RES_RX),
						    BIT_MASK_RES_RX);
			result[t][3] = u32_get_bits(rtw_read32(rtwdev,
							       REG_IQK_RES_RY),
						    BIT_MASK_RES_RY);
			break;
		}
	}

	s9082c_write_bbreg(rtwdev, REG_FPGA0_IQK_11N, S9082C_IQK_A_PI_MOD_MSK, 0);
	s9082c_write_rf(rtwdev, RF_PATH_A, 0xef, RFREG_MASK, 0x000a0);

	if (t != 0) {
		if (!(*pi_mode)) {
			rtw_write32(rtwdev, 0x0820, 0x80000000);
			rtw_write32(rtwdev, 0x0828, 0x80000000);
		}
		for (i = 0; i < RTW8723X_IQK_ADDA_REG_NUM; i++)
			rtw_write32(rtwdev, adda_regs[i], adda_backup[i]);
		rtw_write8(rtwdev, REG_TXPAUSE, *raw_txpause);
		rtw_write8(rtwdev, REG_BCN_CTRL, *raw_bcn_ctrl);
		rtw_write8(rtwdev, REG_BCN_CTRL_CLINT0, *raw_bcn_clint0);
		rtw_write32(rtwdev, REG_GPIO_MUXCFG, *raw_040);
		for (i = 0; i < RTW8723X_IQK_BB_REG_NUM; i++)
			rtw_write32(rtwdev, iqk_bb_regs[i], iqk_bb_backup[i]);
		rtw_write32(rtwdev, 0x0840, 0x00c074cb);
		rtw_write32(rtwdev, REG_TXIQK_TONE_A_11N, 0x80003100);
		rtw_write32(rtwdev, REG_RXIQK_TONE_A_11N, 0x80003100);
	}
}

static bool s9082c_iqk_similarity(s32 result[][8], u8 c1, u8 c2)
{
	u32 i, j, diff, sim_bitmap = 0;
	u8 final_candidate = 0xff;

	for (i = 0; i < 4; i++) {
		diff = abs(result[c1][i] - result[c2][i]);
		if (diff > MAX_TOLERANCE) {
			if (i == 2 && !sim_bitmap) {
				if (result[c1][i] + result[c1][i + 1] == 0)
					final_candidate = c2;
				else if (result[c2][i] + result[c2][i + 1] == 0)
					final_candidate = c1;
				else
					sim_bitmap |= BIT(i);
			} else {
				sim_bitmap |= BIT(i);
			}
		}
	}

	if (sim_bitmap == 0) {
		if (final_candidate != 0xff) {
			for (j = 0; j < 2; j++)
				result[3][j] = result[final_candidate][j];
			return false;
		}
		return true;
	}

	if (!(sim_bitmap & 0x0f)) {
		for (i = 0; i < 4; i++)
			result[3][i] = result[c1][i];
		return false;
	}

	return false;
}

static void s9082c_iq_calibrate(struct rtw_dev *rtwdev)
{
	u32 adda_backup[RTW8723X_IQK_ADDA_REG_NUM];
	u32 iqk_bb_backup[RTW8723X_IQK_BB_REG_NUM];
	u8 raw_bcn_ctrl = 0, raw_bcn_clint0 = 0;
	u8 t, idx, final_candidate = 0xff;
	u8 raw_txpause = 0, pi_mode = 0;
	s32 result[4][8] = {};
	s32 reg_tmp = 0;
	u32 raw_040 = 0;

	for (t = 0; t < 3; t++) {
		s9082c_iqk_single(rtwdev, result, t, adda_backup,
				  iqk_bb_backup, &raw_txpause, &raw_bcn_ctrl,
				  &raw_bcn_clint0, &raw_040, &pi_mode);
		if (t == 1) {
			if (s9082c_iqk_similarity(result, 0, 1)) {
				final_candidate = 0;
				break;
			}
		} else if (t == 2) {
			if (s9082c_iqk_similarity(result, 0, 2)) {
				final_candidate = 0;
				break;
			}
			if (s9082c_iqk_similarity(result, 1, 2)) {
				final_candidate = 1;
				break;
			}
			for (idx = 0; idx < 4; idx++)
				reg_tmp += result[3][idx];
			final_candidate = reg_tmp ? 3 : 0xff;
		}
	}

	if (final_candidate != 0xff && result[final_candidate][0] != 0) {
		s32 oldval_0 = u32_get_bits(rtw_read32(rtwdev, REG_OFDM_0_XA_TX_IQ_IMBALANCE),
					    BIT_MASK_TXIQ_ELM_D);
		s32 x = iqkxy_to_s32(result[final_candidate][0]);
		s32 y = iqkxy_to_s32(result[final_candidate][1]);
		s32 tx0_a_ext, tx0_c_ext, tx0_a, tx0_c;
		u32 c4c;

		tx0_a = iqk_mult(x, oldval_0, &tx0_a_ext);
		tx0_c = iqk_mult(y, oldval_0, &tx0_c_ext);

		s9082c_write_bbreg(rtwdev, REG_OFDM_0_XA_TX_IQ_IMBALANCE,
				   BIT_MASK_TXIQ_ELM_A,
				   tx0_a & BIT_MASK_TXIQ_ELM_A);

		c4c = rtw_read32(rtwdev, REG_OFDM_0_ECCA_THRESHOLD);
		u32p_replace_bits(&c4c, tx0_a_ext, S9082C_IQK_TX0_EXT_A_BIT);
		u32p_replace_bits(&c4c, tx0_c_ext, S9082C_IQK_TX0_EXT_C_BIT);

		s9082c_write_bbreg(rtwdev, REG_TXIQK_MATRIXA_LSB2_11N,
				   GENMASK(31, 28), BIT_SET_TXIQ_ELM_C1(tx0_c));
		s9082c_write_bbreg(rtwdev, REG_OFDM_0_XA_TX_IQ_IMBALANCE,
				   BIT_MASK_TXIQ_ELM_C,
				   BIT_SET_TXIQ_ELM_C2(tx0_c));

		rtw_write32(rtwdev, REG_OFDM_0_ECCA_THRESHOLD, c4c);

		if (result[final_candidate][2] != 0) {
			u32 rx_x = result[final_candidate][2];
			u32 rx_y = result[final_candidate][3];

			s9082c_write_bbreg(rtwdev, REG_A_RXIQI,
					   BIT_MASK_RXIQ_S1_X, rx_x);
			s9082c_write_bbreg(rtwdev, REG_A_RXIQI,
					   BIT_MASK_RXIQ_S1_Y1,
					   BIT_SET_RXIQ_S1_Y1(rx_y));
			s9082c_write_bbreg(rtwdev, REG_RXIQK_MATRIX_LSB_11N,
					   BIT_MASK_RXIQ_S1_Y2,
					   BIT_SET_RXIQ_S1_Y2(rx_y));
		}
	}
}

static void s9082c_phy_calibration(struct rtw_dev *rtwdev)
{
	s9082c_iq_calibrate(rtwdev);
	s9082c_lc_calibrate(rtwdev);
	s9082c_set_rf_path_switch(rtwdev, true);
}

static void s9082c_phy_cck_pd_set(struct rtw_dev *rtwdev, u8 new_lvl)
{
	u8 prev = rtwdev->dm_info.cck_pd_lv[RTW_CHANNEL_WIDTH_20][RF_PATH_A];

	rtw_phy_cck_pd_set(rtwdev, new_lvl);
	if (rtwdev->dm_info.cck_pd_lv[RTW_CHANNEL_WIDTH_20][RF_PATH_A] != prev)
		rtw_mac_write8(rtwdev, REG_CCK_PD_TH,
			       rtw_read8(rtwdev, REG_CCK_PD_TH));
}

static void s9082c_pwr_track(struct rtw_dev *rtwdev)
{
}

static void s9082c_fill_txdesc(struct rtw_dev *rtwdev,
			       struct rtw_tx_pkt_info *pkt_info,
			       struct sk_buff *skb)
{
	struct s9082c_tx_desc *tx_desc = (struct s9082c_tx_desc *)skb->data;
	bool bw40 = pkt_info->bw == RTW_CHANNEL_WIDTH_40;

	tx_desc->w0 = le32_encode_bits(pkt_info->tx_pkt_size, RTW_TX_DESC_W0_TXPKTSIZE) |
		      le32_encode_bits(pkt_info->offset, RTW_TX_DESC_W0_OFFSET) |
		      le32_encode_bits(pkt_info->bmc, RTW_TX_DESC_W0_BMC) |
		      le32_encode_bits(pkt_info->ls, RTW_TX_DESC_W0_LS) |
		      le32_encode_bits(1, S9082C_TXD_W0_FS) |
		      le32_encode_bits(1, S9082C_TXD_W0_OWN);

	tx_desc->w1 = le32_encode_bits(pkt_info->mac_id, S9082C_TXD_W1_MACID) |
		      le32_encode_bits(pkt_info->qsel, RTW_TX_DESC_W1_QSEL) |
		      le32_encode_bits(pkt_info->rate_id, S9082C_TXD_W1_RATE_ID) |
		      le32_encode_bits(pkt_info->nav_use_hdr, S9082C_TXD_W1_NAVUSEHDR) |
		      le32_encode_bits(pkt_info->sec_type, RTW_TX_DESC_W1_SEC_TYPE) |
		      le32_encode_bits(pkt_info->pkt_offset, S9082C_TXD_W1_PKT_OFFSET);

	tx_desc->w2 = le32_encode_bits(pkt_info->ampdu_en, RTW_TX_DESC_W2_AGG_EN) |
		      le32_encode_bits(!pkt_info->ampdu_en, S9082C_TXD_W2_BK) |
		      le32_encode_bits(pkt_info->report, RTW_TX_DESC_W2_SPE_RPT) |
		      le32_encode_bits(pkt_info->ampdu_density, RTW_TX_DESC_W2_AMPDU_DEN) |
		      le32_encode_bits(pkt_info->bt_null, RTW_TX_DESC_W2_BT_NULL);

	tx_desc->w3 = le32_encode_bits(pkt_info->seq, S9082C_TXD_W3_SW_SEQ) |
		      le32_encode_bits(pkt_info->en_hwseq, S9082C_TXD_W3_EN_HWSEQ);

	tx_desc->w4 = le32_encode_bits(pkt_info->hw_ssn_sel, S9082C_TXD_W4_HW_SSN_SEL) |
		      le32_encode_bits(pkt_info->use_rate, S9082C_TXD_W4_USE_RATE) |
		      le32_encode_bits(pkt_info->dis_rate_fallback, S9082C_TXD_W4_DISDATAFB) |
		      le32_encode_bits(pkt_info->rts, S9082C_TXD_W4_USE_RTS) |
		      le32_encode_bits(pkt_info->rts, S9082C_TXD_W4_HW_RTS_EN) |
		      le32_encode_bits(pkt_info->stbc, S9082C_TXD_W4_DATA_STBC) |
		      le32_encode_bits(pkt_info->short_gi, S9082C_TXD_W4_DATA_SHORT) |
		      le32_encode_bits(bw40, S9082C_TXD_W4_DATA_BW);

	tx_desc->w5 = le32_encode_bits(pkt_info->rate, S9082C_TXD_W5_DATARATE) |
		      le32_encode_bits(pkt_info->short_gi && pkt_info->rate >= DESC_RATEMCS0,
				       S9082C_TXD_W5_SGI) |
		      le32_encode_bits(0xf, S9082C_TXD_W5_RTS_FB_LIMIT);

	if (rtwdev->chip->old_datarate_fb_limit)
		tx_desc->w5 |= le32_encode_bits(0x1f, S9082C_TXD_W5_DATARATE_FB_LIMIT);

	tx_desc->w6 = le32_encode_bits(pkt_info->ampdu_factor,
				       S9082C_TXD_W6_MAX_AGG_NUM);

	tx_desc->w7 = le32_encode_bits(pkt_info->sn, S9082C_TXD_W7_SW_DEFINE);

	if (pkt_info->rts) {
		tx_desc->w4 |= le32_encode_bits(DESC_RATE24M, S9082C_TXD_W4_RTSRATE) |
			       le32_encode_bits(1, S9082C_TXD_W4_RTS_SHORT);
	}
}

static void s9082c_query_rx_desc(struct rtw_dev *rtwdev, void *rx_desc8,
				 struct rtw_rx_pkt_stat *pkt_stat)
{
	struct rtw_rx_desc *rx_desc = rx_desc8;
	u32 enc_type, swdec;
	u8 rpt_sel;

	rpt_sel = le32_get_bits(rx_desc->w3, S9082C_RXD_W3_RPT_SEL);
	pkt_stat->rpt_sel = rpt_sel;
	pkt_stat->is_c2h = rpt_sel != S9082C_RX_RPT_NORMAL;

	if (rpt_sel == S9082C_RX_RPT_TX1) {
		pkt_stat->pkt_len = S9082C_TX_RPT1_LEN;
		return;
	}

	if (rpt_sel == S9082C_RX_RPT_TX2) {
		pkt_stat->pkt_len = le32_get_bits(rx_desc->w0,
						  S9082C_RXD_W0_TXRPT2_LEN);
		return;
	}

	if (rpt_sel == S9082C_RX_RPT_HIS) {
		pkt_stat->pkt_len = le32_get_bits(rx_desc->w0,
						  RTW_RX_DESC_W0_PKT_LEN);
		return;
	}

	pkt_stat->pkt_len = le32_get_bits(rx_desc->w0, RTW_RX_DESC_W0_PKT_LEN);
	pkt_stat->crc_err = le32_get_bits(rx_desc->w0, RTW_RX_DESC_W0_CRC32);
	pkt_stat->icv_err = le32_get_bits(rx_desc->w0, RTW_RX_DESC_W0_ICV_ERR);
	pkt_stat->drv_info_sz = le32_get_bits(rx_desc->w0,
					      RTW_RX_DESC_W0_DRV_INFO_SIZE);
	enc_type = le32_get_bits(rx_desc->w0, RTW_RX_DESC_W0_ENC_TYPE);
	pkt_stat->shift = le32_get_bits(rx_desc->w0, RTW_RX_DESC_W0_SHIFT);
	pkt_stat->phy_status = le32_get_bits(rx_desc->w0, RTW_RX_DESC_W0_PHYST);
	swdec = le32_get_bits(rx_desc->w0, RTW_RX_DESC_W0_SWDEC);
	pkt_stat->decrypted = !swdec && enc_type != RX_DESC_ENC_NONE;

	pkt_stat->cam_id = le32_get_bits(rx_desc->w1, S9082C_RXD_W1_MACID);
	pkt_stat->rate = le32_get_bits(rx_desc->w3, S9082C_RXD_W3_RX_RATE);
	pkt_stat->bw = le32_get_bits(rx_desc->w3, S9082C_RXD_W3_BW) ?
		       RTW_CHANNEL_WIDTH_40 : RTW_CHANNEL_WIDTH_20;
	pkt_stat->tsf_low = le32_get_bits(rx_desc->w5, RTW_RX_DESC_W5_TSFL);
}

static void s9082c_rx_rpt_handle(struct rtw_dev *rtwdev, struct sk_buff *skb,
				 u32 pkt_offset, u8 rpt_sel)
{
	/*
	 * S9082C delivers TX ACK status as TX_REPORT1 and 8051 rate-adaptation
	 * counters as TX_REPORT2 instead of standard rtw88 C2H packets.
	 * Handle CCX ACK reports and ignore TX_REPORT2.
	 */
	if (rpt_sel == S9082C_RX_RPT_TX1 &&
	    skb->len >= pkt_offset + S9082C_TX_RPT1_LEN) {
		const u8 *rpt = skb->data + pkt_offset;

		if (rpt[0] & BIT(7))
			rtw_tx_report_ack(rtwdev, rpt[7], !!(rpt[1] & BIT(6)));
	}

	dev_kfree_skb_any(skb);
}

static void s9082c_fill_txdesc_checksum(struct rtw_dev *rtwdev,
					struct rtw_tx_pkt_info *pkt_info,
					u8 *txdesc)
{
	fill_txdesc_checksum_common(txdesc, 16);
}

static u32 s9082c_sdio_to_bus_offset(struct rtw_dev *rtwdev, u32 addr)
{
	switch (addr & RTW_SDIO_BUS_MSK) {
	case WLAN_IOREG_OFFSET:
		addr &= WLAN_IOREG_REG_MSK;
		if (addr < S9082C_SDIO_MAC_OFFSET)
			addr += S9082C_SDIO_MAC_OFFSET;
		addr |= FIELD_PREP(REG_SDIO_CMD_ADDR_MSK,
				   REG_SDIO_CMD_ADDR_MAC_REG);
		break;
	case SDIO_LOCAL_OFFSET:
		addr &= SDIO_LOCAL_REG_MSK;
		addr |= S9082C_SDIO_LOCAL_BASE;
		break;
	default:
		rtw_warn(rtwdev, "Cannot convert addr 0x%08x to bus offset",
			 addr);
	}

	return addr;
}

static u32 s9082c_sdio_get_tx_addr(struct rtw_dev *rtwdev, size_t size,
				   enum rtw_tx_queue_type queue)
{
	u32 port;

	switch (queue) {
	case RTW_TX_QUEUE_VO:
	case RTW_TX_QUEUE_BCN:
	case RTW_TX_QUEUE_MGMT:
	case RTW_TX_QUEUE_HI0:
	case RTW_TX_QUEUE_H2C:
		port = REG_SDIO_CMD_ADDR_TXFF_LOW;
		break;
	case RTW_TX_QUEUE_VI:
		port = REG_SDIO_CMD_ADDR_TXFF_HIGH;
		break;
	case RTW_TX_QUEUE_BE:
	case RTW_TX_QUEUE_BK:
		port = REG_SDIO_CMD_ADDR_TXFF_NORMAL;
		break;
	default:
		rtw_warn(rtwdev, "Unsupported queue for TX addr: 0x%02x\n",
			 queue);
		return 0;
	}

	return FIELD_PREP(REG_SDIO_CMD_ADDR_MSK, port) + DIV_ROUND_UP(size, 4);
}

static u32 s9082c_sdio_fixup_val(u32 val)
{
	u32 w = ((val & 0x55555555) << 1) | ((val & 0xaaaaaaaa) >> 1);

	return ((w & 0x33333333) << 2) | ((w & 0xcccccccc) >> 2);
}

static int s9082c_sdio_check_tx_credits(struct rtw_dev *rtwdev, u8 queue,
					size_t count)
{
	unsigned int pages_free, pages_needed;
	u32 free_txpg;
	u8 oqt_free;

	oqt_free = s9082c_sdio_fixup_val(rtw_read8(rtwdev,
						   S9082C_SDIO_OQT_FREE_PG));
	if (!oqt_free) {
		rtw_dbg(rtwdev, RTW_DBG_SDIO, "No free OQT space for queue %u\n",
			queue);
		return -EBUSY;
	}

	free_txpg = s9082c_sdio_fixup_val(rtw_read32(rtwdev,
						     REG_SDIO_FREE_TXPG));

	switch (queue) {
	case RTW_TX_QUEUE_VO:
	case RTW_TX_QUEUE_BCN:
	case RTW_TX_QUEUE_MGMT:
	case RTW_TX_QUEUE_HI0:
	case RTW_TX_QUEUE_H2C:
		pages_free = free_txpg & 0xff;
		break;
	case RTW_TX_QUEUE_VI:
		pages_free = (free_txpg >> 8) & 0xff;
		break;
	case RTW_TX_QUEUE_BE:
	case RTW_TX_QUEUE_BK:
		pages_free = (free_txpg >> 16) & 0xff;
		break;
	default:
		rtw_warn(rtwdev, "Unknown mapping for queue %u\n", queue);
		return -EINVAL;
	}

	pages_free += (free_txpg >> 24) & 0xff;
	pages_needed = DIV_ROUND_UP(count, rtwdev->chip->page_size);
	if (pages_needed > pages_free) {
		rtw_dbg(rtwdev, RTW_DBG_SDIO,
			"Not enough free pages (%u needed, %u free) in queue %u for %zu bytes\n",
			pages_needed, pages_free, queue, count);
		return -EBUSY;
	}

	return 0;
}

static void s9082c_sdio_enable_rx_agg(struct rtw_dev *rtwdev)
{
	rtw_write16(rtwdev, REG_RXDMA_AGG_PG_TH, 0x6024);
	rtw_write8_set(rtwdev, REG_TXDMA_PQ_MAP, 0x20);
	rtw_write8_set(rtwdev, REG_RXDMA_MODE, BIT_DMA_MODE);
}

static bool s9082c_sdio_use_cmd52(u32 addr)
{
	if ((addr & 0x1f000) == S9082C_SDIO_LOCAL_BASE)
		return true;

	if ((addr & FIELD_PREP(REG_SDIO_CMD_ADDR_MSK,
			       REG_SDIO_CMD_ADDR_MAC_REG)) &&
	    ((addr & 0xfff) < 0x100 || (addr & 0x1f000) == 0x15000))
		return true;

	return false;
}

static const struct rtw_chip_ops s9082c_ops = {
	.power_on		= rtw_power_on,
	.power_off		= rtw_power_off,
	.mac_init		= s9082c_mac_init,
	.mac_postinit		= s9082c_mac_postinit,
	.dump_physical_efuse	= s9082c_dump_physical_efuse,
	.read_efuse		= s9082c_read_efuse,
	.init_system_cfg	= s9082c_init_system_cfg,
	.download_fw		= s9082c_download_fw,
	.init_trx_cfg		= s9082c_init_trx_cfg,
	.send_h2c_cmd		= s9082c_send_h2c_cmd,
	.phy_set_param		= s9082c_phy_set_param,
	.set_channel		= s9082c_set_channel,
	.query_phy_status	= s9082c_query_phy_status,
	.read_rf		= s9082c_read_rf,
	.write_rf		= s9082c_write_rf,
	.set_tx_power_index	= s9082c_set_tx_power_index,
	.cfg_ldo25		= rtw8723x_cfg_ldo25,
	.efuse_grant		= s9082c_efuse_grant,
	.false_alarm_statistics	= s9082c_false_alarm_statistics,
	.phy_calibration	= s9082c_phy_calibration,
	.cck_pd_set		= s9082c_phy_cck_pd_set,
	.pwr_track		= s9082c_pwr_track,
	.fill_txdesc		= s9082c_fill_txdesc,
	.query_rx_desc		= s9082c_query_rx_desc,
	.rx_rpt_handle		= s9082c_rx_rpt_handle,
	.fill_txdesc_checksum	= s9082c_fill_txdesc_checksum,
	.sdio_to_bus_offset	= s9082c_sdio_to_bus_offset,
	.sdio_get_tx_addr	= s9082c_sdio_get_tx_addr,
	.sdio_check_tx_credits	= s9082c_sdio_check_tx_credits,
	.sdio_fixup_val		= s9082c_sdio_fixup_val,
	.sdio_enable_rx_agg	= s9082c_sdio_enable_rx_agg,
	.sdio_use_cmd52		= s9082c_sdio_use_cmd52,
};

const struct rtw_chip_info s9082c_hw_spec = {
	.ops = &s9082c_ops,
	.id = RTW_CHIP_TYPE_S9082C,
	.fw_name = "rtlwifi/rtl8188eufw.bin",
	.wlan_cpu = RTW_WCPU_8051,
	.tx_pkt_desc_sz = 32,
	.tx_buf_desc_sz = 16,
	.rx_pkt_desc_sz = 24,
	.rx_buf_desc_sz = 8,
	.phy_efuse_size = 512,
	.log_efuse_size = 512,
	.ptct_efuse_size = 0,
	.txff_size = 32768,
	.rxff_size = 10240,
	.rsvd_drv_pg_num = 8,
	.band = RTW_BAND_2G,
	.page_size = TX_PAGE_SIZE,
	.csi_buf_pg_num = 0,
	.dig_min = 0x20,
	.txgi_factor = 1,
	.is_pwr_by_rate_dec = true,
	.rx_ldpc = false,
	.tx_stbc = false,
	.max_power_index = 0x3f,
	.ampdu_density = IEEE80211_HT_MPDU_DENSITY_16,
	.hw_feature_report = false,
	.c2h_ra_report_size = 7,
	.old_datarate_fb_limit = true,
	.path_div_supported = false,
	.ht_supported = true,
	.vht_supported = false,
	.mac_reg_bitrev = true,
	.sdio_rx_align = 128,
	.lps_deep_mode_supported = 0,
	.sys_func_en = 0xfd,
	.pwr_on_seq = s9082c_card_enable_flow,
	.pwr_off_seq = s9082c_card_disable_flow,
	.rqpn_table = s9082c_rqpn_table,
	.prioq_addrs = &rtw8723x_common.prioq_addrs,
	.dig = rtw8723x_common.dig,
	.rf_sipi_addr = {0x840, 0x844},
	.rf_sipi_read_addr = rtw8723x_common.rf_sipi_addr,
	.rfe_defs = s9082c_rfe_defs,
	.rfe_defs_size = ARRAY_SIZE(s9082c_rfe_defs),
	.iqk_threshold = 8,
	.max_scan_ie_len = IEEE80211_MAX_DATA_LEN,
};
EXPORT_SYMBOL(s9082c_hw_spec);

MODULE_AUTHOR("Alex Novak <neur-alx@agentmail.to>");
MODULE_DESCRIPTION("SmartChip S9082C chip core");
MODULE_LICENSE("GPL");
MODULE_FIRMWARE("rtlwifi/rtl8188eufw.bin");
