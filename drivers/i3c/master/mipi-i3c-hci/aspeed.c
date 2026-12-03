// SPDX-License-Identifier: BSD-3-Clause
/*
 * Copyright (c) 2026 ASPEED Technology Inc.
 *
 * AST2700 vendor capability handling: resource acquisition, register
 * access, PHY timing initialization and DAA index support.
 */

#include <linux/bitfield.h>
#include <linux/circ_buf.h>
#include <linux/clk.h>
#include <linux/device.h>
#include <linux/i3c/master.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/reset.h>
#include <linux/string.h>

#include "hci.h"
#include "aspeed.h"

/*
 * The AST2700 vendor extended capability points to an in-house control
 * block and a PHY programming window inside the controller's register
 * space. The core clock and reset lines are only specified in the
 * AST2700 binding as well. All of it is ASPEED-specific, so it is kept
 * out of the generic struct i3c_hci and reached instead through its
 * vendor_data pointer.
 */
struct aspeed_i3c_vendor_data {
	void __iomem *inhouse_regs;
	void __iomem *phy_regs;
	struct clk *clk;
	/* Largest IBI payload length requested so far, protected by hci->lock */
	unsigned int ibi_terminate_len;
};

int hci_extcap_vendor_ASPEED(struct i3c_hci *hci, void __iomem *base)
{
	struct aspeed_i3c_vendor_data *vd = to_aspeed_vendor_data(hci);
	u32 offset;

	/* vendor_data only exists for controllers matched with this quirk */
	if (!(hci->quirks & HCI_QUIRK_VENDOR_RESOURCES))
		return 0;

	offset = readl(base + 0x04);
	vd->inhouse_regs = offset ? hci->base_regs + offset : NULL;
	offset = readl(base + 0x08);
	vd->phy_regs = offset ? hci->base_regs + offset : NULL;

	return 0;
}

bool aspeed_i3c_vendor_cap_found(struct i3c_hci *hci)
{
	struct aspeed_i3c_vendor_data *vd = to_aspeed_vendor_data(hci);

	return vd->inhouse_regs && vd->phy_regs;
}

static void aspeed_i3c_core_rst_assert(void *data)
{
	reset_control_assert(data);
}

int aspeed_i3c_alloc_resources(struct i3c_hci *hci, struct platform_device *pdev)
{
	struct aspeed_i3c_vendor_data *vd;
	struct reset_control *rst;
	int ret;

	vd = devm_kzalloc(&pdev->dev, sizeof(*vd), GFP_KERNEL);
	if (!vd)
		return -ENOMEM;
	hci->vendor_data = vd;

	rst = devm_reset_control_get_optional_exclusive(&pdev->dev, "core");
	if (IS_ERR(rst))
		return PTR_ERR(rst);

	ret = reset_control_assert(rst);
	if (ret)
		return ret;

	ret = reset_control_deassert(rst);
	if (ret)
		return ret;

	ret = devm_add_action_or_reset(&pdev->dev, aspeed_i3c_core_rst_assert, rst);
	if (ret)
		return ret;

	/*
	 * Unlike "core", "dma" is shared across every I3C instance and the
	 * DMA engine behind it does not tolerate being reset once running,
	 * so it is only ever deasserted here, never pulsed.
	 */
	rst = devm_reset_control_get_optional_shared_deasserted(&pdev->dev, "dma");
	if (IS_ERR(rst))
		return PTR_ERR(rst);

	vd->clk = devm_clk_get(&pdev->dev, NULL);
	if (IS_ERR(vd->clk))
		return PTR_ERR(vd->clk);

	return 0;
}

/*
 * The DAA index registers name the DAT slot being assigned during ENTDAA;
 * they live in the vendor capability block discovered at probe time. The
 * controller scans forward from the named slot across all four banks for
 * the first bit set to find the address to assign, so a bit left over
 * from a previous round must be cleared or it is mistaken for the current
 * one. This assumes exactly one index is armed per ENTDAA attempt,
 * matching hci_cmd_v1_daa()'s one-device-per-command loop; it is not
 * meant to arm multiple indices ahead of a single multi-device ENTDAA.
 */
void aspeed_i3c_set_daa_index(struct i3c_hci *hci, unsigned int dat_idx)
{
	void __iomem *inhouse_regs = to_aspeed_vendor_data(hci)->inhouse_regs;

	writel(0, inhouse_regs + ASPEED_I3C_DAA_INDEX0);
	writel(0, inhouse_regs + ASPEED_I3C_DAA_INDEX1);
	writel(0, inhouse_regs + ASPEED_I3C_DAA_INDEX2);
	writel(0, inhouse_regs + ASPEED_I3C_DAA_INDEX3);

	if (dat_idx < 32)
		writel(BIT(dat_idx), inhouse_regs + ASPEED_I3C_DAA_INDEX0);
	else if (dat_idx < 64)
		writel(BIT(dat_idx - 32), inhouse_regs + ASPEED_I3C_DAA_INDEX1);
	else if (dat_idx < 96)
		writel(BIT(dat_idx - 64), inhouse_regs + ASPEED_I3C_DAA_INDEX2);
	else
		writel(BIT(dat_idx - 96), inhouse_regs + ASPEED_I3C_DAA_INDEX3);
}

u32 aspeed_i3c_read(struct i3c_hci *hci, u32 reg)
{
	return readl(to_aspeed_vendor_data(hci)->inhouse_regs + reg);
}

void aspeed_i3c_write(struct i3c_hci *hci, u32 reg, u32 val)
{
	writel(val, to_aspeed_vendor_data(hci)->inhouse_regs + reg);
}

static void aspeed_i3c_ibi_write_threshold(struct i3c_hci *hci)
__must_hold(&hci->lock)
{
	struct aspeed_i3c_vendor_data *vd = to_aspeed_vendor_data(hci);

	aspeed_i3c_write(hci, ASPEED_I3C_MST_MRL,
			 ASPEED_I3C_IBI_TERMINATE_EN |
			 FIELD_PREP(ASPEED_I3C_IBI_TERMINATE_LEN,
				    vd->ibi_terminate_len));
}

void aspeed_i3c_ibi_grow_threshold(struct i3c_hci *hci, unsigned int ibi_max_len)
{
	struct aspeed_i3c_vendor_data *vd = to_aspeed_vendor_data(hci);

	/*
	 * The termination threshold is controller-wide while IBI requests
	 * for different devices can run in parallel, so serialize updates
	 * of the cached length and the register.
	 */
	guard(spinlock_irqsave)(&hci->lock);

	vd->ibi_terminate_len = max(vd->ibi_terminate_len, ibi_max_len);
	aspeed_i3c_ibi_write_threshold(hci);
}

/* A controller reset clears ASPEED_I3C_MST_MRL; reprogram it afterwards. */
void aspeed_i3c_ibi_restore_threshold(struct i3c_hci *hci)
{
	struct aspeed_i3c_vendor_data *vd = to_aspeed_vendor_data(hci);

	guard(spinlock_irqsave)(&hci->lock);

	if (vd->ibi_terminate_len)
		aspeed_i3c_ibi_write_threshold(hci);
}

/* Free TX FIFO entries derived from the vendor FIFO read/write pointers */
unsigned int aspeed_i3c_avail_tx_entries(struct i3c_hci *hci)
{
	u32 ptr = aspeed_i3c_read(hci, ASPEED_I3C_QUEUE_PTR0);
	unsigned int w = FIELD_GET(ASPEED_I3C_QUEUE_PTR0_TX_W, ptr);
	unsigned int r = FIELD_GET(ASPEED_I3C_QUEUE_PTR0_TX_R, ptr);

	return CIRC_SPACE(w, r, ASPEED_I3C_TX_QUEUE_ENTRIES);
}

static void aspeed_i3c_phy_write(struct i3c_hci *hci, u32 reg, u32 val)
{
	writel(val, to_aspeed_vendor_data(hci)->phy_regs + reg);
}

static u16 aspeed_i3c_ns_to_cnt(unsigned int ns, unsigned long period_ns)
{
	unsigned long cycles = DIV_ROUND_CLOSEST(ns, period_ns);

	/* All PHY counter fields are 11 bits wide */
	return min(max(cycles, 1) - 1, ASPEED_I3C_PHY_CNT_MAX);
}

static u32 aspeed_i3c_get_sdr_ctrl0_reg(struct i3c_hci *hci)
{
	struct i3c_bus *bus = i3c_master_get_bus(&hci->master);

	if (bus->scl_rate.i3c > 8000000)
		return ASPEED_I3C_PHY_I3C_SDR0_CTRL0;
	if (bus->scl_rate.i3c > 6000000)
		return ASPEED_I3C_PHY_I3C_SDR1_CTRL0;
	if (bus->scl_rate.i3c > 4000000)
		return ASPEED_I3C_PHY_I3C_SDR2_CTRL0;
	if (bus->scl_rate.i3c > 2000000)
		return ASPEED_I3C_PHY_I3C_SDR3_CTRL0;

	return ASPEED_I3C_PHY_I3C_SDR4_CTRL0;
}

struct aspeed_i3c_pullup_ohms {
	u32 ohms;
	u8 code;
};

/* SW_FORCE_CTRL strength selector to resistance, by pin voltage domain */
static const struct aspeed_i3c_pullup_ohms aspeed_i3c_pullup_hv[] = {
	{ 600, 1 },
	{ 470, 2 },
	{ 400, 3 },
};

static const struct aspeed_i3c_pullup_ohms aspeed_i3c_pullup_lv[] = {
	{ 750, 1 },
	{ 550, 2 },
	{ 317, 3 },
	{ 400, 4 },
	{ 261, 5 },
	{ 231, 6 },
	{ 177, 7 },
};

/* pinctrl-0 group names for each pin voltage domain */
static const char * const aspeed_i3c_hv_groups[] = {
	"HVI3C0", "HVI3C1", "HVI3C2", "HVI3C3",
	"HVI3C12", "HVI3C13", "HVI3C14", "HVI3C15",
};

static const char * const aspeed_i3c_lv_groups[] = {
	"I3C4", "I3C5", "I3C6", "I3C7",
	"I3C8", "I3C9", "I3C10", "I3C11",
};

static int aspeed_i3c_pin_is_hv(struct i3c_hci *hci, bool *is_hv)
{
	struct device_node *np = hci->master.dev.of_node;
	struct device_node *state;
	const char *group;
	int ret, i;

	state = of_parse_phandle(np, "pinctrl-0", 0);
	if (!state)
		return -ENODEV;

	ret = of_property_read_string(state, "groups", &group);
	if (ret)
		goto put_state;

	for (i = 0; i < ARRAY_SIZE(aspeed_i3c_hv_groups); i++) {
		if (!strcmp(group, aspeed_i3c_hv_groups[i])) {
			*is_hv = true;
			goto put_state;
		}
	}

	for (i = 0; i < ARRAY_SIZE(aspeed_i3c_lv_groups); i++) {
		if (!strcmp(group, aspeed_i3c_lv_groups[i])) {
			*is_hv = false;
			goto put_state;
		}
	}

	dev_err(&hci->master.dev, "unrecognized pinctrl-0 group \"%s\"\n",
		group);
	ret = -EINVAL;

put_state:
	of_node_put(state);
	return ret;
}

static int aspeed_i3c_pullup_code(struct i3c_hci *hci, bool is_hv, u32 ohms)
{
	const struct aspeed_i3c_pullup_ohms *map;
	size_t i, n;

	if (is_hv) {
		map = aspeed_i3c_pullup_hv;
		n = ARRAY_SIZE(aspeed_i3c_pullup_hv);
	} else {
		map = aspeed_i3c_pullup_lv;
		n = ARRAY_SIZE(aspeed_i3c_pullup_lv);
	}

	for (i = 0; i < n; i++)
		if (map[i].ohms == ohms)
			return map[i].code;

	dev_err(&hci->master.dev,
		"unsupported internal pull-up %u ohms for %s-voltage domain\n",
		ohms, is_hv ? "high" : "low");
	return -EINVAL;
}

int aspeed_i3c_phy_init(struct i3c_hci *hci)
{
	u16 hcnt, lcnt, total_cnt, min_tbit_cnt, cas_lcnt, cas_cnt, cbp_cnt;
	u32 pp_sda_hold = 0, cas_ns = 0, cbp_ns = 0, sr_p_low = 0;
	struct i3c_bus *bus = i3c_master_get_bus(&hci->master);
	u32 pp_high = 0, pp_low = 0, od_high = 0, od_low = 0;
	struct device_node *np = hci->master.dev.of_node;
	u32 sdr_ctrl0_reg, ctrl0, ctrl1, ctrl2;
	unsigned long core_rate, period_ns;
	u32 pullup_ohms = 0;

	core_rate = clk_get_rate(to_aspeed_vendor_data(hci)->clk);
	if (!core_rate) {
		dev_err(&hci->master.dev, "invalid core clock rate\n");
		return -EINVAL;
	}

	period_ns = DIV_ROUND_UP(NSEC_PER_SEC, core_rate);

	hcnt = aspeed_i3c_ns_to_cnt(ASPEED_I3C_PHY_I2C_FM_CAS_NS, period_ns);
	lcnt = aspeed_i3c_ns_to_cnt(ASPEED_I3C_PHY_I2C_FM_SU_STO_NS, period_ns);
	aspeed_i3c_phy_write(hci, ASPEED_I3C_PHY_I2C_FM_CTRL0,
			     FIELD_PREP(ASPEED_I3C_PHY_I2C_FM_CTRL0_CAS, hcnt) |
			     FIELD_PREP(ASPEED_I3C_PHY_I2C_FM_CTRL0_SU_STO, lcnt));

	hcnt = aspeed_i3c_ns_to_cnt(ASPEED_I3C_PHY_I2C_FM_SCL_H_NS, period_ns);
	lcnt = aspeed_i3c_ns_to_cnt(ASPEED_I3C_PHY_I2C_FM_SCL_L_NS, period_ns);
	aspeed_i3c_phy_write(hci, ASPEED_I3C_PHY_I2C_FM_CTRL1,
			     FIELD_PREP(ASPEED_I3C_PHY_I2C_FM_CTRL1_SCL_H, hcnt) |
			     FIELD_PREP(ASPEED_I3C_PHY_I2C_FM_CTRL1_SCL_L, lcnt));
	aspeed_i3c_phy_write(hci, ASPEED_I3C_PHY_I2C_FM_CTRL2,
			     FIELD_PREP(ASPEED_I3C_PHY_I2C_FM_CTRL2_ACK_H, hcnt) |
			     FIELD_PREP(ASPEED_I3C_PHY_I2C_FM_CTRL2_ACK_L, lcnt));

	hcnt = aspeed_i3c_ns_to_cnt(ASPEED_I3C_PHY_I2C_FM_HD_DAT_NS, period_ns);
	lcnt = aspeed_i3c_ns_to_cnt(ASPEED_I3C_PHY_I2C_FM_AHD_DAT_NS, period_ns);
	aspeed_i3c_phy_write(hci, ASPEED_I3C_PHY_I2C_FM_CTRL3,
			     FIELD_PREP(ASPEED_I3C_PHY_I2C_FM_CTRL3_HD_DAT, hcnt) |
			     FIELD_PREP(ASPEED_I3C_PHY_I2C_FM_CTRL3_AHD_DAT, lcnt));

	hcnt = aspeed_i3c_ns_to_cnt(ASPEED_I3C_PHY_I2C_FMP_CAS_NS, period_ns);
	lcnt = aspeed_i3c_ns_to_cnt(ASPEED_I3C_PHY_I2C_FMP_SU_STO_NS, period_ns);
	aspeed_i3c_phy_write(hci, ASPEED_I3C_PHY_I2C_FMP_CTRL0,
			     FIELD_PREP(ASPEED_I3C_PHY_I2C_FMP_CTRL0_CAS, hcnt) |
			     FIELD_PREP(ASPEED_I3C_PHY_I2C_FMP_CTRL0_SU_STO, lcnt));

	hcnt = aspeed_i3c_ns_to_cnt(ASPEED_I3C_PHY_I2C_FMP_SCL_H_NS, period_ns);
	lcnt = aspeed_i3c_ns_to_cnt(ASPEED_I3C_PHY_I2C_FMP_SCL_L_NS, period_ns);
	aspeed_i3c_phy_write(hci, ASPEED_I3C_PHY_I2C_FMP_CTRL1,
			     FIELD_PREP(ASPEED_I3C_PHY_I2C_FMP_CTRL1_SCL_H, hcnt) |
			     FIELD_PREP(ASPEED_I3C_PHY_I2C_FMP_CTRL1_SCL_L, lcnt));
	aspeed_i3c_phy_write(hci, ASPEED_I3C_PHY_I2C_FMP_CTRL2,
			     FIELD_PREP(ASPEED_I3C_PHY_I2C_FMP_CTRL2_ACK_H, hcnt) |
			     FIELD_PREP(ASPEED_I3C_PHY_I2C_FMP_CTRL2_ACK_L, lcnt));

	hcnt = aspeed_i3c_ns_to_cnt(ASPEED_I3C_PHY_I2C_FMP_HD_DAT_NS, period_ns);
	lcnt = aspeed_i3c_ns_to_cnt(ASPEED_I3C_PHY_I2C_FMP_AHD_DAT_NS, period_ns);
	aspeed_i3c_phy_write(hci, ASPEED_I3C_PHY_I2C_FMP_CTRL3,
			     FIELD_PREP(ASPEED_I3C_PHY_I2C_FMP_CTRL3_HD_DAT, hcnt) |
			     FIELD_PREP(ASPEED_I3C_PHY_I2C_FMP_CTRL3_AHD_DAT, lcnt));

	of_property_read_u32(np, "i3c-pp-scl-high-period-ns", &pp_high);
	of_property_read_u32(np, "i3c-pp-scl-low-period-ns", &pp_low);
	if (pp_high && pp_low) {
		hcnt = aspeed_i3c_ns_to_cnt(pp_high, period_ns);
		lcnt = aspeed_i3c_ns_to_cnt(pp_low, period_ns);
	} else {
		/*
		 * Each of hcnt/lcnt is programmed as N-1 (the PHY counts N
		 * cycles for a stored value of N-1), so pre-subtract 2 here
		 * to cancel the two implicit +1s and match the requested SCL
		 * period exactly. Clamp the pre-subtraction value so
		 * total_cnt cannot underflow when an unrealistically high
		 * scl_rate leaves less than 3 cycles per period.
		 */
		unsigned long cycles_per_scl = DIV_ROUND_UP(core_rate, bus->scl_rate.i3c);

		total_cnt = max_t(unsigned long, cycles_per_scl, 3) - 2;
		if (hci->master.bus.mode == I3C_BUS_MODE_PURE) {
			hcnt = DIV_ROUND_DOWN_ULL(total_cnt * 2, 5);
			lcnt = total_cnt - hcnt;
		} else {
			hcnt = DIV_ROUND_UP(I3C_BUS_THIGH_MIXED_MAX_NS,
					    period_ns) - 1;
			lcnt = total_cnt - hcnt;
		}
	}

	ctrl0 = FIELD_PREP(ASPEED_I3C_PHY_I3C_CTRL0_SCL_H, hcnt) |
		FIELD_PREP(ASPEED_I3C_PHY_I3C_CTRL0_SCL_L, lcnt);
	sdr_ctrl0_reg = aspeed_i3c_get_sdr_ctrl0_reg(hci);
	aspeed_i3c_phy_write(hci, sdr_ctrl0_reg, ctrl0);
	aspeed_i3c_phy_write(hci, ASPEED_I3C_PHY_I3C_SDR0_CTRL0, ctrl0);
	aspeed_i3c_phy_write(hci, ASPEED_I3C_PHY_I3C_DDR_CTRL0, ctrl0);

	min_tbit_cnt = DIV_ROUND_UP(60, period_ns) - 1;
	ctrl1 = FIELD_PREP(ASPEED_I3C_PHY_I3C_CTRL1_TBIT_H,
			   max_t(u16, hcnt, min_tbit_cnt)) |
		FIELD_PREP(ASPEED_I3C_PHY_I3C_CTRL1_TBIT_L,
			   max_t(u16, lcnt, min_tbit_cnt));
	aspeed_i3c_phy_write(hci, sdr_ctrl0_reg + ASPEED_I3C_PHY_CTRL1_OFFSET,
			     ctrl1);
	aspeed_i3c_phy_write(hci,
			     ASPEED_I3C_PHY_I3C_SDR0_CTRL0 +
			     ASPEED_I3C_PHY_CTRL1_OFFSET, ctrl1);
	aspeed_i3c_phy_write(hci, ASPEED_I3C_PHY_I3C_DDR_CTRL1, ctrl1);

	/*
	 * tCAS and tCBP default to a value derived from the SCL low period
	 * of the applicable bus context, clamped to the MIPI I3C minima
	 * (tCAS >= 38.4 ns, tCBP >= 19.2 ns). Explicit device tree values
	 * are used as-is; the binding carries the minima as constraints.
	 */
	if (hci->master.bus.mode == I3C_BUS_MODE_PURE)
		cas_lcnt = lcnt;
	else
		cas_lcnt = aspeed_i3c_ns_to_cnt(ASPEED_I3C_PHY_I2C_FM_SCL_L_NS,
						period_ns);
	of_property_read_u32(np, "i3c-cas-period-ns", &cas_ns);
	of_property_read_u32(np, "i3c-cbp-period-ns", &cbp_ns);
	cas_cnt = cas_ns ? aspeed_i3c_ns_to_cnt(cas_ns, period_ns)
			 : max_t(u16, cas_lcnt,
				 DIV_ROUND_UP(ASPEED_I3C_PHY_OD_MIN_CAS_NS_X10,
					      period_ns * 10) - 1);
	cbp_cnt = cbp_ns ? aspeed_i3c_ns_to_cnt(cbp_ns, period_ns)
			 : max_t(u16, cas_lcnt,
				 DIV_ROUND_UP(ASPEED_I3C_PHY_OD_MIN_CBP_NS_X10,
					      period_ns * 10) - 1);
	aspeed_i3c_phy_write(hci, ASPEED_I3C_PHY_I3C_OD_CTRL0,
			     FIELD_PREP(ASPEED_I3C_PHY_I3C_OD_CTRL0_CAS, cas_cnt) |
			     FIELD_PREP(ASPEED_I3C_PHY_I3C_OD_CTRL0_CBP, cbp_cnt));

	of_property_read_u32(np, "i3c-od-scl-high-period-ns", &od_high);
	of_property_read_u32(np, "i3c-od-scl-low-period-ns", &od_low);
	if (od_high && od_low) {
		hcnt = aspeed_i3c_ns_to_cnt(od_high, period_ns);
		lcnt = aspeed_i3c_ns_to_cnt(od_low, period_ns);
	} else {
		hcnt = aspeed_i3c_ns_to_cnt(ASPEED_I3C_PHY_OD_SCL_H_NS, period_ns);
		lcnt = aspeed_i3c_ns_to_cnt(ASPEED_I3C_PHY_OD_SCL_L_NS, period_ns);
	}
	aspeed_i3c_phy_write(hci, ASPEED_I3C_PHY_I3C_OD_CTRL1,
			     FIELD_PREP(ASPEED_I3C_PHY_I3C_OD_CTRL1_SCL_H, hcnt) |
			     FIELD_PREP(ASPEED_I3C_PHY_I3C_OD_CTRL1_SCL_L, lcnt));
	aspeed_i3c_phy_write(hci, ASPEED_I3C_PHY_I3C_OD_CTRL2,
			     FIELD_PREP(ASPEED_I3C_PHY_I3C_OD_CTRL2_ACK_H, hcnt) |
			     FIELD_PREP(ASPEED_I3C_PHY_I3C_OD_CTRL2_ACK_L, lcnt));

	hcnt = aspeed_i3c_ns_to_cnt(ASPEED_I3C_PHY_HD_DAT_NS, period_ns);
	lcnt = aspeed_i3c_ns_to_cnt(ASPEED_I3C_PHY_AHD_DAT_NS, period_ns);
	aspeed_i3c_phy_write(hci, ASPEED_I3C_PHY_I3C_OD_CTRL3,
			     FIELD_PREP(ASPEED_I3C_PHY_I3C_OD_CTRL3_HD_DAT, hcnt) |
			     FIELD_PREP(ASPEED_I3C_PHY_I3C_OD_CTRL3_AHD_DAT, lcnt));

	of_property_read_u32(np, "i3c-pp-sda-hold-ns", &pp_sda_hold);
	hcnt = aspeed_i3c_ns_to_cnt(pp_sda_hold ?: ASPEED_I3C_PHY_HD_DAT_NS,
				    period_ns);
	lcnt = aspeed_i3c_ns_to_cnt(pp_sda_hold ?: ASPEED_I3C_PHY_AHD_DAT_NS,
				    period_ns);
	ctrl2 = FIELD_PREP(ASPEED_I3C_PHY_I3C_CTRL2_HD_PP, hcnt) |
		FIELD_PREP(ASPEED_I3C_PHY_I3C_CTRL2_TBIT_HD_PP, lcnt);
	aspeed_i3c_phy_write(hci, sdr_ctrl0_reg + ASPEED_I3C_PHY_CTRL2_OFFSET,
			     ctrl2);
	aspeed_i3c_phy_write(hci,
			     ASPEED_I3C_PHY_I3C_SDR0_CTRL0 +
			     ASPEED_I3C_PHY_CTRL2_OFFSET, ctrl2);
	aspeed_i3c_phy_write(hci, ASPEED_I3C_PHY_I3C_DDR_CTRL2, ctrl2);

	of_property_read_u32(np, "i3c-sr-p-scl-low-period-ns", &sr_p_low);
	hcnt = aspeed_i3c_ns_to_cnt(ASPEED_I3C_PHY_SR_P_HD_NS, period_ns);
	lcnt = aspeed_i3c_ns_to_cnt(sr_p_low ?: ASPEED_I3C_PHY_SR_P_SCL_L_NS,
				    period_ns);
	aspeed_i3c_phy_write(hci, ASPEED_I3C_PHY_SR_P_PREPARE_CTRL,
			     FIELD_PREP(ASPEED_I3C_PHY_SR_P_PREPARE_HD, hcnt) |
			     FIELD_PREP(ASPEED_I3C_PHY_SR_P_PREPARE_SCL_L, lcnt));

	aspeed_i3c_phy_write(hci, ASPEED_I3C_PHY_PULLUP_EN, 0);

	of_property_read_u32(np, "bias-pull-up", &pullup_ohms);
	if (pullup_ohms) {
		int ret, strength;
		bool is_hv;

		ret = aspeed_i3c_pin_is_hv(hci, &is_hv);
		if (ret)
			return ret;

		strength = aspeed_i3c_pullup_code(hci, is_hv, pullup_ohms);
		if (strength < 0)
			return strength;

		aspeed_i3c_phy_write(hci, ASPEED_I3C_PHY_SW_FORCE_CTRL,
				     ASPEED_I3C_PHY_SW_FORCE_SCL_PU_EN |
				     ASPEED_I3C_PHY_SW_FORCE_SDA_PU_EN |
				     FIELD_PREP(ASPEED_I3C_PHY_SW_FORCE_SCL_PU_VAL,
						strength) |
				     FIELD_PREP(ASPEED_I3C_PHY_SW_FORCE_SDA_PU_VAL,
						strength));
	}

	hcnt = aspeed_i3c_ns_to_cnt(ASPEED_I3C_PHY_OD_DAP_NS, period_ns);
	aspeed_i3c_phy_write(hci, ASPEED_I3C_PHY_I3C_OD_CTRL4,
			     FIELD_PREP(ASPEED_I3C_PHY_I3C_OD_CTRL4_DAP, hcnt));

	return 0;
}
