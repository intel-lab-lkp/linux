// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2026 Nebula Matrix Limited.
 */
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/pci.h>
#include <linux/bits.h>
#include <linux/io.h>
#include <linux/spinlock.h>
#include <linux/bitfield.h>
#include "nbl_hw_leonis.h"
#include "../../nbl_include/nbl_def_hw.h"

/*
 * Firmware cleanup after driver_status=false is asynchronous and the
 * current hardware revision exposes no cleanup-complete status bit, so
 * this delay is best-effort only: it gives the firmware pass time to
 * settle before the caller returns, but cannot prove that it has.
 * Bounding the wait keeps a later probe from re-programming the per-PF
 * registers that pass reclaims (mailbox QINFO routing, qinfo registers)
 * while firmware is realistically still wiping them.  The chip-wide
 * datapath registers init_module() writes are not part of that pass and
 * stay programmed until chip reset.  The hard teardown ordering comes
 * from the device-link relationship between the sibling PFs and the
 * control PF.
 *
 * These bounds are empirical, not derived from a documented firmware
 * latency, and the hardware exposes no cleanup-complete bit, so the pass
 * cannot be awaited directly.  Its only observable effect is on the two
 * register sets named above: a kexec or a forced unload leaves them
 * programmed, the pass clears them, and a probe that finds them already
 * clear has nothing to wait for - which still does not prove that the
 * pass has finished.  A pass that outlives this window - an ECPU still
 * busy right after kexec, say - can therefore still race a later probe
 * and reclaim routing that probe has already programmed.  That case is
 * detected rather than prevented: nbl_dev_setup_chan_qinfo() reads the
 * QINFO entries back and fails the probe if they did not stick.
 */
#define NBL_FW_CLEANUP_SYNC_MIN_US	2000
#define NBL_FW_CLEANUP_SYNC_MAX_US	3000

static void nbl_hw_read_mbx_regs(struct nbl_hw_mgt *hw_mgt, u64 reg, u32 *data,
				 u32 len)
{
	u32 i;

	if (len % 4)
		return;
	if (reg >= (u64)hw_mgt->mailbox_bar_size ||
	    reg + len > (u64)hw_mgt->mailbox_bar_size) {
		dev_err_once(hw_mgt->common->dev,
			     "mbx read out of range: reg=0x%llx len=%u bar_size=%pa\n",
			     reg, len, &hw_mgt->mailbox_bar_size);
		return;
	}
	for (i = 0; i < len / 4; i++)
		data[i] = nbl_mbx_rd32(hw_mgt, reg + i * sizeof(u32));
}

static void nbl_hw_write_mbx_regs(struct nbl_hw_mgt *hw_mgt, u64 reg,
				  const u32 *data, u32 len)
{
	u32 i;

	if (len % 4)
		return;
	if (reg >= (u64)hw_mgt->mailbox_bar_size ||
	    reg + len > (u64)hw_mgt->mailbox_bar_size) {
		dev_err_once(hw_mgt->common->dev,
			     "mbx write out of range: reg=0x%llx len=%u bar_size=%pa\n",
			     reg, len, &hw_mgt->mailbox_bar_size);
		return;
	}
	for (i = 0; i < len / 4; i++)
		nbl_mbx_wr32(hw_mgt, reg + i * sizeof(u32), data[i]);
}

/*
 * Flush posted mailbox-BAR writes by reading back through the same
 * BAR.
 */
static void nbl_hw_flush_mbx_write(struct nbl_hw_mgt *hw_mgt, u64 reg)
{
	u32 data;

	nbl_hw_read_mbx_regs(hw_mgt, reg, &data, sizeof(data));
}

static void nbl_hw_rd_regs(struct nbl_hw_mgt *hw_mgt, u64 reg, u32 *data,
			   u32 len)
{
	u32 size = len / 4;
	u32 i;

	if (len % 4)
		return;
	for (i = 0; i < size; i++)
		data[i] = rd32(hw_mgt->hw_addr, reg + i * sizeof(u32));
}

static void nbl_hw_wr_regs(struct nbl_hw_mgt *hw_mgt, u64 reg, const u32 *data,
			   u32 len)
{
	u32 size = len / 4;
	u32 i;

	if (len % 4)
		return;
	for (i = 0; i < size; i++)
		wr32(hw_mgt->hw_addr, reg + i * sizeof(u32), data[i]);
}

static void nbl_hw_rd_regs_lock(struct nbl_hw_mgt *hw_mgt, u64 reg, u32 *data,
				u32 len)
{
	u32 size = len / 4;
	u32 i;

	if (len % 4)
		return;

	spin_lock(&hw_mgt->reg_lock);

	for (i = 0; i < size; i++)
		data[i] = rd32(hw_mgt->hw_addr, reg + i * sizeof(u32));
	spin_unlock(&hw_mgt->reg_lock);
}

static void nbl_hw_wr_regs_lock(struct nbl_hw_mgt *hw_mgt, u64 reg,
				const u32 *data, u32 len)
{
	u32 size = len / 4;
	u32 i;

	if (len % 4)
		return;
	spin_lock(&hw_mgt->reg_lock);
	for (i = 0; i < size; i++)
		wr32(hw_mgt->hw_addr, reg + i * sizeof(u32), data[i]);
	spin_unlock(&hw_mgt->reg_lock);
}

/*
 * Flush posted MEMORY-BAR writes by reading back a register that only
 * exists in the control-PF mapping.
 *
 * The mapped size does not derive from bar_len: nbl_hw_init_leonis()
 * maps PAGE_ALIGN_DOWN(NBL_MEM_BAR_TOTAL_SIZE - NBL_RDMA_NOTIFY_LEN)
 * (~64 MiB) when has_ctrl is set, and NBL_REG_NET_ONLY_LEN (8 KiB) when
 * it is not.  NBL_HW_DUMMY_REG (0x1300904) is only covered by the
 * control-PF mapping, so this must not be called on a net-only PF.
 *
 * Every current caller runs on the control PF: init_module()/
 * deinit_module() are has_ctrl-guarded in the resource layer, and the
 * MSI-X paths are either has_ctrl-guarded as well or dispatched to the
 * management PF.  The check below is therefore a defensive guard against
 * a future caller, not a reachable failure path.
 */
void nbl_hw_flush_writes(struct nbl_hw_mgt *hw_mgt)
{
	if (WARN_ON_ONCE(!hw_mgt->common->has_ctrl))
		return;

	nbl_hw_rd32(hw_mgt, NBL_HW_DUMMY_REG);
}

/*
 * Firmware reprograms these words after cold boot, FLR and bus reset, so
 * the control PF can be probed while that is still in flight.  The
 * resource layer reads the words once through nbl_hw_read_board_words()
 * and waits for a self-consistent snapshot before building its tables.
 * A word that still reads back as zero is therefore an unprogrammed
 * register, not an invalid configuration.  Initialize data=0 to guard
 * against nbl_hw_read_mbx_regs() early-return on bounds-check failure.
 */
static void nbl_hw_get_fw_eth_map(struct nbl_hw_mgt *hw_mgt, u32 *eth_map)
{
	u32 data = 0;

	nbl_hw_read_mbx_regs(hw_mgt, NBL_FW_BOARD_DW6_OFFSET, &data,
			     sizeof(data));
	*eth_map = FIELD_GET(NBL_FW_BOARD_DW6_ETH_BITMAP_MASK, data);
}

static u32 nbl_hw_get_quirks(struct nbl_hw_mgt *hw_mgt)
{
	u32 quirks = 0;

	/*
	 * Read the firmware quirk bitmap from the mailbox.  The word is its
	 * own capability advertisement: this ABI is required, so every
	 * supported firmware populates it, ~0U is the documented "no active
	 * quirks" sentinel, and there is no version field to gate the read
	 * on.  There is consequently no "firmware predating the quirk"
	 * fallback to describe.
	 *
	 * The register survives a kexec without FLR, so a word left behind
	 * by an older firmware cannot be told apart from a real bitmap by
	 * the word alone.  That is what the known-bit whitelist is for:
	 * anything outside NBL_QUIRK_KNOWN_MASK is reported and masked off,
	 * so a stray bit cannot silently select a non-default UVN prefetch
	 * mode.
	 *
	 * A word that firmware never populated reads as 0, which is
	 * equivalent to ~0U here: no bit is set, so the caller keeps its
	 * default.  That holds on a cold boot; after a kexec the register
	 * still holds the previous value, so the zero case is an extra
	 * safety net rather than the reason a stale word is harmless.  The
	 * mailbox read cannot fail - the register lies inside the
	 * NBL_BAR2_MAX_LEN (0x300) window nbl_hw_init_leonis() enforces
	 * before setting mailbox_bar_size - so the zero initialiser is
	 * defensive only.
	 */
	nbl_hw_read_mbx_regs(hw_mgt, NBL_LEONIS_QUIRKS_OFFSET, &quirks,
			     sizeof(u32));

	if (quirks == ~0u || quirks == 0)
		return 0;

	if (quirks & ~NBL_QUIRK_KNOWN_MASK) {
		dev_warn_once(hw_mgt->common->dev,
			      "unknown quirk bits 0x%08x, ignoring\n",
			      (u32)(quirks & ~NBL_QUIRK_KNOWN_MASK));
		quirks &= NBL_QUIRK_KNOWN_MASK;
	}

	if (quirks)
		dev_info(hw_mgt->common->dev, "firmware quirks 0x%08x\n",
			 quirks);

	return quirks;
}

static void nbl_configure_dped_checksum(struct nbl_hw_mgt *hw_mgt)
{
	u32 data = 0;

	/* DPED dped_l4_ck_cmd_40 for sctp */
	spin_lock(&hw_mgt->reg_lock);
	nbl_hw_rd_regs(hw_mgt, NBL_DPED_L4_CK_CMD_40_ADDR, &data, sizeof(data));
	data |= FIELD_PREP(NBL_DPED_L4_CK_CMD_40_EN_MASK, 1);
	nbl_hw_wr_regs(hw_mgt, NBL_DPED_L4_CK_CMD_40_ADDR, &data, sizeof(data));
	spin_unlock(&hw_mgt->reg_lock);
}

static void nbl_dped_init(struct nbl_hw_mgt *hw_mgt)
{
	spin_lock(&hw_mgt->reg_lock);
	nbl_hw_wr32(hw_mgt, NBL_DPED_VLAN_OFFSET, 0xC);
	nbl_hw_wr32(hw_mgt, NBL_DPED_DSCP_OFFSET_0, 0x8);
	nbl_hw_wr32(hw_mgt, NBL_DPED_DSCP_OFFSET_1, 0x4);
	spin_unlock(&hw_mgt->reg_lock);
	/* dped checksum offload */
	nbl_configure_dped_checksum(hw_mgt);
}

static void nbl_uped_init(struct nbl_hw_mgt *hw_mgt)
{
	u32 hw_edit = 0;

	/* V4 TCP: l3_len = 0 */
	spin_lock(&hw_mgt->reg_lock);
	nbl_hw_rd_regs(hw_mgt, NBL_UPED_HW_EDT_PROF_TABLE(NBL_UPED_V4_TCP_IDX),
		       &hw_edit, sizeof(hw_edit));
	hw_edit &= ~NBL_PED_HW_EDIT_PROFILE_L3_LEN_MASK;
	nbl_hw_wr_regs(hw_mgt, NBL_UPED_HW_EDT_PROF_TABLE(NBL_UPED_V4_TCP_IDX),
		       &hw_edit, sizeof(hw_edit));

	/* V6 TCP: l3_len = 1 */
	nbl_hw_rd_regs(hw_mgt, NBL_UPED_HW_EDT_PROF_TABLE(NBL_UPED_V6_TCP_IDX),
		       &hw_edit, sizeof(hw_edit));
	hw_edit = (hw_edit & ~NBL_PED_HW_EDIT_PROFILE_L3_LEN_MASK) |
		  FIELD_PREP(NBL_PED_HW_EDIT_PROFILE_L3_LEN_MASK, 1);
	nbl_hw_wr_regs(hw_mgt, NBL_UPED_HW_EDT_PROF_TABLE(NBL_UPED_V6_TCP_IDX),
		       &hw_edit, sizeof(hw_edit));
	spin_unlock(&hw_mgt->reg_lock);
}

static int nbl_shaping_eth_init(struct nbl_hw_mgt *hw_mgt, u8 eth_id, u8 speed)
{
	struct nbl_shaping_dvn_dport_u dvn_dport = { 0 };
	struct nbl_shaping_dport_u dport = { 0 };
	u32 rate, half_rate;
	u32 depth;
	u64 low_val, high_val;

	switch (speed) {
	case NBL_FW_PORT_SPEED_100G:
		rate = 100000;
		break;
	case NBL_FW_PORT_SPEED_50G:
		rate = 50000;
		break;
	case NBL_FW_PORT_SPEED_25G:
		rate = 25000;
		break;
	case NBL_FW_PORT_SPEED_10G:
		rate = 10000;
		break;
	default:
		dev_err(hw_mgt->common->dev,
			"Unsupported port speed %u for eth%u\n", speed, eth_id);
		return -EINVAL;
	}

	half_rate = rate / 2;
	depth = max_t(u32, rate * 2, NBL_LR_LEONIS_NET_BUCKET_DEPTH);

	/* 1. clear valid first
	 * dport and dvn_dport are zero-initialised above, so VALID=0 already
	 */
	spin_lock(&hw_mgt->reg_lock);
	nbl_hw_wr_regs(hw_mgt, NBL_SHAPING_DPORT_REG(eth_id), dport.data,
		       sizeof(dport));
	nbl_hw_wr_regs(hw_mgt, NBL_SHAPING_DVN_DPORT_REG(eth_id),
		       dvn_dport.data, sizeof(dvn_dport));

	/* 2. write config words (valid=0, safe) */
	low_val = FIELD_PREP(NBL_DPORT_CIR_MASK, rate) |
		  FIELD_PREP(NBL_DPORT_PIR_MASK, rate) |
		  FIELD_PREP(NBL_DPORT_DEPTH_MASK, depth) |
		  FIELD_PREP(NBL_DPORT_CBS_MASK_LOW, depth & 0x3F);
	high_val = FIELD_PREP(NBL_DPORT_CBS_MASK_HIGH, depth >> 6) |
		   FIELD_PREP(NBL_DPORT_PBS_MASK, depth);
	/* Fixed split, independent of host endian */
	dport.data[0] = lower_32_bits(low_val);
	dport.data[1] = upper_32_bits(low_val);
	dport.data[2] = lower_32_bits(high_val);
	dport.data[3] = upper_32_bits(high_val);

	low_val = FIELD_PREP(NBL_DPORT_CIR_MASK, half_rate) |
		  FIELD_PREP(NBL_DPORT_PIR_MASK, rate) |
		  FIELD_PREP(NBL_DPORT_DEPTH_MASK, depth) |
		  FIELD_PREP(NBL_DPORT_CBS_MASK_LOW, depth & 0x3F);
	high_val = FIELD_PREP(NBL_DPORT_CBS_MASK_HIGH, depth >> 6) |
		   FIELD_PREP(NBL_DPORT_PBS_MASK, depth);
	dvn_dport.data[0] = lower_32_bits(low_val);
	dvn_dport.data[1] = upper_32_bits(low_val);
	dvn_dport.data[2] = lower_32_bits(high_val);
	dvn_dport.data[3] = upper_32_bits(high_val);

	nbl_hw_wr_regs(hw_mgt, NBL_SHAPING_DPORT_REG(eth_id), dport.data,
		       sizeof(dport));
	nbl_hw_wr_regs(hw_mgt, NBL_SHAPING_DVN_DPORT_REG(eth_id),
		       dvn_dport.data, sizeof(dvn_dport));

	/* 3. commit: set valid last */
	low_val = FIELD_PREP(NBL_DPORT_VALID_MASK, 1);
	dport.data[0] |= lower_32_bits(low_val);

	low_val = FIELD_PREP(NBL_DPORT_VALID_MASK, 1);
	dvn_dport.data[0] |= lower_32_bits(low_val);

	nbl_hw_wr_regs(hw_mgt, NBL_SHAPING_DPORT_REG(eth_id), dport.data,
		       sizeof(dport));
	nbl_hw_wr_regs(hw_mgt, NBL_SHAPING_DVN_DPORT_REG(eth_id),
		       dvn_dport.data, sizeof(dvn_dport));
	spin_unlock(&hw_mgt->reg_lock);
	return 0;
}

static int nbl_shaping_init(struct nbl_hw_mgt *hw_mgt, u8 speed)
{
	struct nbl_shaping_net_u net_shaping = { 0 };
	u32 eth_bitmap = 0;
	u32 reg_val;
	int ret;
	int i;

	nbl_hw_get_fw_eth_map(hw_mgt, &eth_bitmap);
	for (i = 0; i < NBL_MAX_ETHERNET; i++) {
		if (!(eth_bitmap & BIT(i)))
			continue;
		ret = nbl_shaping_eth_init(hw_mgt, i, speed);
		if (ret)
			return ret;
	}
	/*
	 * Read-modify-write as one critical section: reg_lock is dropped
	 * between the two _lock() helpers, which would let another writer
	 * of this register land in the middle of the update.  Nothing
	 * else touches NBL_DSCH_PSHA_EN_ADDR today, but the RMW has to be
	 * atomic for that to stay true.
	 */
	spin_lock(&hw_mgt->reg_lock);
	nbl_hw_rd_regs(hw_mgt, NBL_DSCH_PSHA_EN_ADDR, &reg_val,
		       sizeof(reg_val));
	reg_val &= ~NBL_DSCH_PSHA_EN_MASK;
	reg_val |= FIELD_PREP(NBL_DSCH_PSHA_EN_MASK,
			      eth_bitmap & GENMASK(3, 0));
	nbl_hw_wr_regs(hw_mgt, NBL_DSCH_PSHA_EN_ADDR, &reg_val,
		       sizeof(reg_val));
	spin_unlock(&hw_mgt->reg_lock);

	for (i = 0; i < NBL_MAX_PF; i++) {
		nbl_hw_wr_regs_lock(hw_mgt, NBL_SHAPING_NET_REG(i),
				    net_shaping.data,
				    sizeof(net_shaping));
	}
	nbl_hw_flush_writes(hw_mgt);
	return 0;
}

static void nbl_dsch_qid_max_init(struct nbl_hw_mgt *hw_mgt)
{
	u32 quanta = 0;
	u32 qid_max = 0;

	quanta = FIELD_PREP(NBL_DSCH_VN_QUANTA_H_QUA_MASK, NBL_HOST_QUANTA) |
		 FIELD_PREP(NBL_DSCH_VN_QUANTA_E_QUA_MASK, NBL_ECPU_QUANTA);
	spin_lock(&hw_mgt->reg_lock);
	nbl_hw_wr_regs(hw_mgt, NBL_DSCH_VN_QUANTA_ADDR, &quanta,
		       sizeof(quanta));
	nbl_hw_rd_regs(hw_mgt, NBL_DSCH_HOST_QID_MAX, &qid_max,
		       sizeof(qid_max));
	qid_max &= ~NBL_DSCH_HOST_QID_MAX_MASK;
	qid_max |= FIELD_PREP(NBL_DSCH_HOST_QID_MAX_MASK, NBL_MAX_QUEUE_ID);
	nbl_hw_wr_regs(hw_mgt, NBL_DSCH_HOST_QID_MAX, &qid_max,
		       sizeof(qid_max));
	spin_unlock(&hw_mgt->reg_lock);
}

static int nbl_ustore_init(struct nbl_hw_mgt *hw_mgt, u8 eth_num)
{
	u32 eth_bitmap = 0;
	u32 drop_th = 0;
	u32 pkt_len = 0;
	u32 reg_val = 0;
	int i;

	/* Read current packet length config
	 *(to preserve other fields while updating 'min')
	 */
	spin_lock(&hw_mgt->reg_lock);
	nbl_hw_rd_regs(hw_mgt, NBL_USTORE_PKT_LEN_ADDR, &pkt_len,
		       sizeof(pkt_len));
	/* min arp packet length 42 (14 + 28) */
	pkt_len &= ~NBL_USTORE_PKT_LEN_MIN_MASK;
	pkt_len |= FIELD_PREP(NBL_USTORE_PKT_LEN_MIN_MASK, 42);
	nbl_hw_wr_regs(hw_mgt, NBL_USTORE_PKT_LEN_ADDR, &pkt_len,
		       sizeof(pkt_len));

	drop_th |= FIELD_PREP(NBL_USTORE_PORT_DROP_TH_EN_MASK, 1);
	if (eth_num == 1)
		drop_th |= FIELD_PREP(NBL_USTORE_PORT_DROP_TH_DISC_TH_MASK,
				      NBL_USTORE_SINGLE_ETH_DROP_TH);
	else if (eth_num == 2)
		drop_th |= FIELD_PREP(NBL_USTORE_PORT_DROP_TH_DISC_TH_MASK,
				      NBL_USTORE_DUAL_ETH_DROP_TH);
	else
		drop_th |= FIELD_PREP(NBL_USTORE_PORT_DROP_TH_DISC_TH_MASK,
				      NBL_USTORE_QUAD_ETH_DROP_TH);
	nbl_hw_get_fw_eth_map(hw_mgt, &eth_bitmap);
	for (i = 0; i < NBL_MAX_ETHERNET; i++) {
		if (!(eth_bitmap & BIT(i)))
			continue;
		nbl_hw_rd_regs(hw_mgt, NBL_USTORE_PORT_DROP_TH_REG_ARR(i),
			       &reg_val, sizeof(reg_val));
		reg_val &= ~(NBL_USTORE_PORT_DROP_TH_EN_MASK |
			    NBL_USTORE_PORT_DROP_TH_DISC_TH_MASK);
		reg_val |= drop_th;
		nbl_hw_wr_regs(hw_mgt, NBL_USTORE_PORT_DROP_TH_REG_ARR(i),
			       &reg_val, sizeof(reg_val));
	}

	/* Clear port drop/truncate counters by reading them
	 * (hardware has read-to-clear behavior for these registers)
	 */
	for (i = 0; i < NBL_MAX_ETHERNET; i++) {
		if (!(eth_bitmap & BIT(i)))
			continue;
		nbl_hw_rd32(hw_mgt, NBL_USTORE_BUF_PORT_DROP_PKT(i));
		nbl_hw_rd32(hw_mgt, NBL_USTORE_BUF_PORT_TRUN_PKT(i));
	}
	spin_unlock(&hw_mgt->reg_lock);
	return 0;
}

static void nbl_dstore_init(struct nbl_hw_mgt *hw_mgt, u8 speed)
{
	u32 eth_bitmap = 0;
	u32 drop_th = 0;
	u32 fc_th = 0;
	u32 bp_th = 0;
	int i;

	for (i = 0; i < NBL_DSTORE_PORT_DROP_TH_DEPTH; i++) {
		spin_lock(&hw_mgt->reg_lock);
		nbl_hw_rd_regs(hw_mgt, NBL_DSTORE_PORT_DROP_TH_REG(i), &drop_th,
			       sizeof(drop_th));
		drop_th &= ~NBL_DSTORE_PORT_DROP_EN_MASK;
		nbl_hw_wr_regs(hw_mgt, NBL_DSTORE_PORT_DROP_TH_REG(i), &drop_th,
			       sizeof(drop_th));
		spin_unlock(&hw_mgt->reg_lock);
	}

	spin_lock(&hw_mgt->reg_lock);
	nbl_hw_rd_regs(hw_mgt, NBL_DSTORE_DISC_BP_TH, &bp_th, sizeof(bp_th));
	bp_th |= FIELD_PREP(NBL_DSTORE_DISC_BP_TH_EN_MASK, 1);
	nbl_hw_wr_regs(hw_mgt, NBL_DSTORE_DISC_BP_TH, &bp_th, sizeof(bp_th));
	spin_unlock(&hw_mgt->reg_lock);

	nbl_hw_get_fw_eth_map(hw_mgt, &eth_bitmap);
	for (i = 0; i < NBL_MAX_ETHERNET; i++) {
		if (!(eth_bitmap & BIT(i)))
			continue;
		spin_lock(&hw_mgt->reg_lock);
		nbl_hw_rd_regs(hw_mgt, NBL_DSTORE_D_DPORT_FC_TH_REG(i), &fc_th,
			       sizeof(fc_th));
		fc_th &= ~(NBL_DSTORE_D_DPORT_FC_XOFF_TH_MASK |
			   NBL_DSTORE_D_DPORT_FC_XON_TH_MASK);
		if (speed == NBL_FW_PORT_SPEED_100G) {
			fc_th |=
				FIELD_PREP(NBL_DSTORE_D_DPORT_FC_XOFF_TH_MASK,
					   NBL_DSTORE_DROP_XOFF_TH_100G) |
				FIELD_PREP(NBL_DSTORE_D_DPORT_FC_XON_TH_MASK,
					   NBL_DSTORE_DROP_XON_TH_100G);
		} else {
			fc_th |=
				FIELD_PREP(NBL_DSTORE_D_DPORT_FC_XOFF_TH_MASK,
					   NBL_DSTORE_DROP_XOFF_TH) |
				FIELD_PREP(NBL_DSTORE_D_DPORT_FC_XON_TH_MASK,
					   NBL_DSTORE_DROP_XON_TH);
		}

		fc_th |= FIELD_PREP(NBL_DSTORE_D_DPORT_FC_FC_EN_MASK, 1);
		nbl_hw_wr_regs(hw_mgt, NBL_DSTORE_D_DPORT_FC_TH_REG(i), &fc_th,
			       sizeof(fc_th));
		spin_unlock(&hw_mgt->reg_lock);
	}
}

static void nbl_dvn_descreq_num_cfg(struct nbl_hw_mgt *hw_mgt, u8 descreq_num)
{
	u8 split_ring_num = (descreq_num >> 3) & 0x1;
	u8 ring_num = descreq_num & 0x7;
	u32 num_cfg;
	u32 reg_val;

	spin_lock(&hw_mgt->reg_lock);
	nbl_hw_rd_regs(hw_mgt, NBL_DVN_DESCREQ_NUM_CFG, &reg_val,
		       sizeof(reg_val));

	num_cfg = FIELD_PREP(NBL_DVN_DESCREQ_NUM_CFG_AVRING_DESREQ_NUM_CFG_MASK,
			     split_ring_num) |
		  FIELD_PREP(NBL_DVN_DESCREQ_NUM_CFG_PACKED_L1_NUM_MASK,
			     ring_num);
	reg_val &= ~(NBL_DVN_DESCREQ_NUM_CFG_AVRING_DESREQ_NUM_CFG_MASK |
		NBL_DVN_DESCREQ_NUM_CFG_PACKED_L1_NUM_MASK);
	reg_val |= num_cfg;
	nbl_hw_wr_regs(hw_mgt, NBL_DVN_DESCREQ_NUM_CFG, &reg_val,
		       sizeof(reg_val));
	spin_unlock(&hw_mgt->reg_lock);
}

/*
 * Relaxed ordering policy, shared by nbl_dvn_init() and nbl_uvn_init().
 *
 * NBL_DVN_DIF_REQ_RD_RO_FLAG and NBL_UVN_DIF_REQ_RO_FLAG are chip-wide DP
 * registers, but the bits in them only allow the RO attribute on the DMA
 * the block issues on behalf of a queue.  Which function a given request
 * belongs to is known to the datapath, not to these registers, so the
 * per-requester DEVCTL En RO bit is still applied on top of them - PCIe
 * requires it, a Function must not set the RO attribute while its own
 * En RO bit is clear.  A sibling PF that has RO disabled in its DEVCTL
 * therefore keeps getting non-RO requests even though these bits are set
 * chip-wide.
 *
 * That is also why the value is sampled from the control PF: it is the
 * only function this probe can be sure about, and siblings only bind
 * after func 0 has finished init_module().
 *
 * The bits are written once, here.  A later DEVCTL change on any function
 * - setpci, a guest taking the PF over through vfio-pci, an erratum
 * workaround - is not picked up; the hardware gate above is what keeps
 * such a change correct, not a re-read.
 */
static void nbl_dvn_init(struct nbl_hw_mgt *hw_mgt, u8 speed)
{
	u32 timeout = 0;
	u32 ro_flag = 0;

	spin_lock(&hw_mgt->reg_lock);
	nbl_hw_wr32(hw_mgt, NBL_DVN_ECPU_QUEUE_NUM, 0);
	spin_unlock(&hw_mgt->reg_lock);

	timeout = FIELD_PREP(NBL_DVN_DESC_WR_MERGE_TIMEOUT_CFG_CYCLE_MASK,
			     DEFAULT_DVN_DESC_WR_MERGE_TIMEOUT_MAX);
	nbl_hw_wr_regs_lock(hw_mgt, NBL_DVN_DESC_WR_MERGE_TIMEOUT, &timeout,
			    sizeof(timeout));
	spin_lock(&hw_mgt->reg_lock);
	nbl_hw_rd_regs(hw_mgt, NBL_DVN_DIF_REQ_RD_RO_FLAG, &ro_flag,
		       sizeof(ro_flag));
	if (pcie_relaxed_ordering_enabled(hw_mgt->common->pdev)) {
		ro_flag |=
			FIELD_PREP(NBL_DVN_DIF_REQ_RD_RO_FLAG_DESC_RO_EN_MASK,
				   1) |
			FIELD_PREP(NBL_DVN_DIF_REQ_RD_RO_FLAG_DATA_RO_EN_MASK,
				   1) |
			FIELD_PREP(NBL_DVN_DIF_REQ_RD_RO_FLAG_AVRING_RO_EN_MASK,
				   1);
	} else {
		ro_flag &=
			~(FIELD_PREP(NBL_DVN_DIF_REQ_RD_RO_FLAG_DESC_RO_EN_MASK,
				     1) |
			FIELD_PREP(NBL_DVN_DIF_REQ_RD_RO_FLAG_DATA_RO_EN_MASK,
				   1) |
			FIELD_PREP(NBL_DVN_DIF_REQ_RD_RO_FLAG_AVRING_RO_EN_MASK,
				   1));
	}
	nbl_hw_wr_regs(hw_mgt, NBL_DVN_DIF_REQ_RD_RO_FLAG, &ro_flag,
		       sizeof(ro_flag));
	spin_unlock(&hw_mgt->reg_lock);
	if (speed == NBL_FW_PORT_SPEED_100G)
		nbl_dvn_descreq_num_cfg(hw_mgt,
					DEFAULT_DVN_100G_DESCREQ_NUMCFG);
	else
		nbl_dvn_descreq_num_cfg(hw_mgt, DEFAULT_DVN_DESCREQ_NUMCFG);
}

static void nbl_uvn_init(struct nbl_hw_mgt *hw_mgt)
{
	u16 wr_timeout = NBL_UVN_DESC_WR_TIMEOUT_VAL;
	u32 timeout = NBL_UVN_DESC_RD_WAIT_TICKS;
	u32 prefetch_init = 0;
	bool ro_enabled;
	u32 flag = 0;
	u32 mask = 0;
	u32 quirks;
	u32 reg_val;

	spin_lock(&hw_mgt->reg_lock);
	nbl_hw_wr32(hw_mgt, NBL_UVN_ECPU_QUEUE_NUM, 0);
	nbl_hw_wr32(hw_mgt, NBL_UVN_DESC_RD_WAIT, timeout);
	nbl_hw_rd_regs(hw_mgt, NBL_UVN_DESC_WR_TIMEOUT,
		       &reg_val, sizeof(reg_val));
	reg_val &= ~NBL_UVN_DESC_WR_TIMEOUT_NUM_MASK;
	reg_val |= FIELD_PREP(NBL_UVN_DESC_WR_TIMEOUT_NUM_MASK, wr_timeout);
	nbl_hw_wr_regs(hw_mgt, NBL_UVN_DESC_WR_TIMEOUT, &reg_val,
		       sizeof(reg_val));
	/* See the relaxed ordering policy above nbl_dvn_init() */
	ro_enabled = pcie_relaxed_ordering_enabled(hw_mgt->common->pdev);

	nbl_hw_rd_regs(hw_mgt, NBL_UVN_DIF_REQ_RO_FLAG, &flag, sizeof(flag));
	if (ro_enabled) {
		flag |= FIELD_PREP(NBL_UVN_DIF_REQ_RO_FLAG_AVAIL_RD_MASK, 1) |
		FIELD_PREP(NBL_UVN_DIF_REQ_RO_FLAG_DESC_RD_MASK, 1) |
		FIELD_PREP(NBL_UVN_DIF_REQ_RO_FLAG_PKT_WR_MASK, 1);
		flag &= ~FIELD_PREP(NBL_UVN_DIF_REQ_RO_FLAG_DESC_WR_MASK, 1);
	} else {
		flag &= ~(FIELD_PREP(NBL_UVN_DIF_REQ_RO_FLAG_AVAIL_RD_MASK, 1) |
			  FIELD_PREP(NBL_UVN_DIF_REQ_RO_FLAG_DESC_RD_MASK, 1) |
			  FIELD_PREP(NBL_UVN_DIF_REQ_RO_FLAG_PKT_WR_MASK, 1) |
			  FIELD_PREP(NBL_UVN_DIF_REQ_RO_FLAG_DESC_WR_MASK, 1));
	}
	nbl_hw_wr_regs(hw_mgt, NBL_UVN_DIF_REQ_RO_FLAG, &flag, sizeof(flag));

	nbl_hw_rd_regs(hw_mgt, NBL_UVN_QUEUE_ERR_MASK, &mask, sizeof(mask));
	mask |= FIELD_PREP(NBL_UVN_QUEUE_ERR_MASK_DIF_ERR_MASK, 1);

	nbl_hw_wr_regs(hw_mgt, NBL_UVN_QUEUE_ERR_MASK, &mask, sizeof(mask));

	spin_unlock(&hw_mgt->reg_lock);
	quirks = nbl_hw_get_quirks(hw_mgt);
	/*
	 * sel=0: use configured num; sel=1: use internal calc (max 32)
	 * Default is sel=1, unless NBL_QUIRK_UVN_PREFETCH_ALIGN is set,
	 * in which case override to sel=0.
	 */
	spin_lock(&hw_mgt->reg_lock);
	nbl_hw_rd_regs(hw_mgt, NBL_UVN_DESC_PREFETCH_INIT, &reg_val,
		       sizeof(reg_val));
	prefetch_init =
		FIELD_PREP(NBL_UVN_DESC_PREFETCH_INIT_NUM_MASK,
			   NBL_UVN_DESC_PREFETCH_NUM) |
		FIELD_PREP(NBL_UVN_DESC_PREFETCH_INIT_SEL_MASK,
			   (quirks & NBL_QUIRK_UVN_PREFETCH_ALIGN) ? 0 : 1);
	reg_val &= ~(NBL_UVN_DESC_PREFETCH_INIT_NUM_MASK |
		NBL_UVN_DESC_PREFETCH_INIT_SEL_MASK);
	reg_val |= prefetch_init;
	nbl_hw_wr_regs(hw_mgt, NBL_UVN_DESC_PREFETCH_INIT, &reg_val,
		       sizeof(reg_val));
	spin_unlock(&hw_mgt->reg_lock);
}

static void nbl_uqm_init(struct nbl_hw_mgt *hw_mgt)
{
	u32 que_type = 0;
	u32 cnt = 0;
	int i;

	spin_lock(&hw_mgt->reg_lock);
	nbl_hw_wr_regs(hw_mgt, NBL_UQM_FWD_DROP_CNT, &cnt, sizeof(cnt));

	nbl_hw_wr_regs(hw_mgt, NBL_UQM_DROP_PKT_CNT, &cnt, sizeof(cnt));
	nbl_hw_wr_regs(hw_mgt, NBL_UQM_DROP_PKT_SLICE_CNT, &cnt, sizeof(cnt));
	nbl_hw_wr_regs(hw_mgt, NBL_UQM_DROP_PKT_LEN_ADD_CNT, &cnt, sizeof(cnt));
	nbl_hw_wr_regs(hw_mgt, NBL_UQM_DROP_HEAD_PNTR_ADD_CNT, &cnt,
		       sizeof(cnt));
	nbl_hw_wr_regs(hw_mgt, NBL_UQM_DROP_WEIGHT_ADD_CNT, &cnt, sizeof(cnt));

	for (i = 0; i < NBL_UQM_PORT_DROP_DEPTH; i++) {
		nbl_hw_wr_regs(hw_mgt,
			       NBL_UQM_PORT_DROP_PKT_CNT + (sizeof(cnt) * i),
			       &cnt, sizeof(cnt));
		nbl_hw_wr_regs(hw_mgt,
			       NBL_UQM_PORT_DROP_PKT_SLICE_CNT +
				       (sizeof(cnt) * i),
			       &cnt, sizeof(cnt));
		nbl_hw_wr_regs(hw_mgt,
			       NBL_UQM_PORT_DROP_PKT_LEN_ADD_CNT +
				       (sizeof(cnt) * i),
			       &cnt, sizeof(cnt));
		nbl_hw_wr_regs(hw_mgt,
			       NBL_UQM_PORT_DROP_HEAD_PNTR_ADD_CNT +
				       (sizeof(cnt) * i),
			       &cnt, sizeof(cnt));
		nbl_hw_wr_regs(hw_mgt,
			       NBL_UQM_PORT_DROP_WEIGHT_ADD_CNT +
				       (sizeof(cnt) * i),
			       &cnt, sizeof(cnt));
	}

	for (i = 0; i < NBL_UQM_DPORT_DROP_DEPTH; i++)
		nbl_hw_wr_regs(hw_mgt,
			       NBL_UQM_DPORT_DROP_CNT + (sizeof(cnt) * i), &cnt,
			       sizeof(cnt));
	/* bit0: 0=bp mode, 1=drop mode, resv bit1-31 */
	nbl_hw_wr_regs(hw_mgt, NBL_UQM_QUE_TYPE, &que_type, sizeof(que_type));
	spin_unlock(&hw_mgt->reg_lock);
}

static int nbl_dp_init(struct nbl_hw_mgt *hw_mgt, u8 speed, u8 eth_num)
{
	int ret;

	nbl_dped_init(hw_mgt);
	nbl_uped_init(hw_mgt);
	ret = nbl_shaping_init(hw_mgt, speed);
	if (ret)
		return ret;
	nbl_dsch_qid_max_init(hw_mgt);
	ret = nbl_ustore_init(hw_mgt, eth_num);
	if (ret)
		return ret;
	nbl_dstore_init(hw_mgt, speed);
	nbl_dvn_init(hw_mgt, speed);
	nbl_uvn_init(hw_mgt);
	nbl_uqm_init(hw_mgt);
	return 0;
}

static void nbl_host_padpt_init(struct nbl_hw_mgt *hw_mgt)
{
	/* padpt flow  control register */
	spin_lock(&hw_mgt->reg_lock);
	nbl_hw_wr32(hw_mgt, NBL_HOST_PADPT_HOST_CFG_FC_CPLH_UP,
		    NBL_HOST_PADPT_CFG_FC_CPLH_UP_VAL);
	nbl_hw_wr32(hw_mgt, NBL_HOST_PADPT_HOST_CFG_FC_PD_DN,
		    NBL_HOST_PADPT_CFG_FC_PD_DN_VAL);
	nbl_hw_wr32(hw_mgt, NBL_HOST_PADPT_HOST_CFG_FC_PH_DN,
		    NBL_HOST_PADPT_CFG_FC_PH_DN_VAL);
	nbl_hw_wr32(hw_mgt, NBL_HOST_PADPT_HOST_CFG_FC_NPH_DN,
		    NBL_HOST_PADPT_CFG_FC_NPH_DN_VAL);
	spin_unlock(&hw_mgt->reg_lock);
}

static void nbl_intf_init(struct nbl_hw_mgt *hw_mgt)
{
	nbl_host_padpt_init(hw_mgt);
}

/*
 * Read-modify-write under reg_lock: NBL_DRIVER_STATUS_BIT is the only
 * bit the driver owns, and the RMW writes back every other bit exactly
 * as it read it, so firmware state in those bits survives.
 *
 * That only holds against concurrent CPU writers.  reg_lock cannot
 * serialise against firmware, and the register has no documented
 * W1S/W1C form that would let the driver flip bit 16 without the
 * read-modify-write; see NBL_DRIVER_STATUS_REG.
 */
static void nbl_hw_set_driver_status(struct nbl_hw_mgt *hw_mgt, bool active)
{
	u32 status;

	spin_lock(&hw_mgt->reg_lock);
	status = nbl_hw_rd32(hw_mgt, NBL_DRIVER_STATUS_REG);

	status &= ~BIT(NBL_DRIVER_STATUS_BIT);
	status |= FIELD_PREP(BIT(NBL_DRIVER_STATUS_BIT), active);

	nbl_hw_wr32(hw_mgt, NBL_DRIVER_STATUS_REG, status);
	spin_unlock(&hw_mgt->reg_lock);
}

/*
 * Setting driver status to false notifies firmware to clean up per-PF
 * hardware state such as qinfo registers.
 *
 * Note: firmware does NOT automatically revert chip-wide registers
 * configured in this init flow. Those chip-wide settings remain valid
 * until chip reset or explicitly overwritten by driver.
 *
 * This deinit_module only clears driver active status and flush writes.
 * It does NOT reset or restore chip-wide datapath registers.
 *
 * Firmware cleanup is asynchronous with no completion status register.
 * The flush only guarantees the status write reached the device; the
 * bounded delay after it (NBL_FW_CLEANUP_SYNC_MIN_US) is best-effort and
 * does not guarantee that the firmware pass has finished.  The ordering
 * this relies on is the device-link one: the siblings are consumers of
 * the control PF, so they are unbound first, and that link is created
 * with DL_FLAG_AUTOPROBE_CONSUMER.  AUTOPROBE only re-probes consumers,
 * never the control PF itself, so a later init_module() needs an admin
 * (or a driver rebind) to bind this PF again, and only then does the
 * core re-probe the siblings.  Both steps are far slower than the
 * firmware pass, but there is no hard firmware handshake.
 *
 * Caller must ensure no new DMA is initiated after this point.
 * The mailbox channel is stopped by nbl_chan_teardown_queue()
 * before this function is called, so no in-flight mailbox DMA
 * remains.
 */
void nbl_hw_deinit_module(struct nbl_hw_mgt *hw_mgt)
{
	nbl_hw_set_driver_status(hw_mgt, false);
	/* ensure driver_status reaches the chip */
	nbl_hw_flush_writes(hw_mgt);
	/*
	 * Give the asynchronous firmware cleanup pass time to settle
	 * before returning; best-effort, see NBL_FW_CLEANUP_SYNC_MIN_US.
	 */
	usleep_range(NBL_FW_CLEANUP_SYNC_MIN_US, NBL_FW_CLEANUP_SYNC_MAX_US);
}

static bool nbl_hw_eth_speed_valid(u8 speed)
{
	switch (speed) {
	case NBL_FW_PORT_SPEED_10G:
	case NBL_FW_PORT_SPEED_25G:
	case NBL_FW_PORT_SPEED_50G:
	case NBL_FW_PORT_SPEED_100G:
		return true;
	default:
		return false;
	}
}

static bool nbl_hw_eth_num_valid(u8 eth_num)
{
	return eth_num == 1 || eth_num == 2 || eth_num == 4;
}

/*
 * Clear a stale driver_status active bit before this probe programs any
 * per-PF state.
 *
 * A previous kernel instance can leave the bit set (kexec, or an unload
 * that never reached deinit_module()) and firmware then never ran the
 * per-PF cleanup it drives off the 1 -> 0 transition.  That cleanup
 * reclaims the mailbox QINFO routing and the qinfo registers, which is
 * exactly what nbl_dev_setup_chan_qinfo() and nbl_chan_setup_queue()
 * write later in this probe.
 *
 * So the ordering this has to guarantee is: clear the bit before any of
 * that per-PF state is programmed, and before the mailbox queue is live
 * so the cleanup cannot reclaim routing under an in-flight transfer.
 * Clearing it later - once nbl_dev_init() has programmed the routing and
 * enabled the queue - wipes those registers and leaves the inter-PF
 * mailbox dead, so sibling PFs' RPCs time out in nbl_dev_start() and
 * their probes fail.  That is why init_module() must not do it.
 *
 * Only the control PF owns this chip-wide handshake.  The bounded wait
 * after the clear is best-effort, see NBL_FW_CLEANUP_SYNC_MIN_US.
 */
static void nbl_hw_clear_stale_status(struct nbl_hw_mgt *hw_mgt)
{
	u32 status;

	if (!hw_mgt->common->has_ctrl)
		return;

	/*
	 * Unlocked read: this runs only from the serialized control-PF probe,
	 * and the driver is the only writer of NBL_DRIVER_STATUS_BIT.  A stale
	 * sample at worst causes one redundant clear plus sleep; the
	 * authoritative update happens under reg_lock in
	 * nbl_hw_set_driver_status().
	 *
	 * A clear bit takes the early return instead of another sleep: it
	 * means there is no cleanup pass of ours to wait for, either because
	 * firmware is idle or because the previous unbind's deinit_module()
	 * started the pass and already waited it out after the transition,
	 * before this PF could be probed again.  Nothing here can poll for
	 * the end of the pass, so the unbind path is where the wait lives.
	 */
	status = nbl_hw_rd32(hw_mgt, NBL_DRIVER_STATUS_REG);
	if (!(status & BIT(NBL_DRIVER_STATUS_BIT)))
		return;

	dev_warn(hw_mgt->common->dev,
		 "driver_status already set, stale cleanup forced\n");
	nbl_hw_set_driver_status(hw_mgt, false);
	nbl_hw_flush_writes(hw_mgt);
	usleep_range(NBL_FW_CLEANUP_SYNC_MIN_US, NBL_FW_CLEANUP_SYNC_MAX_US);
}

/*
 * One more bounded wait for the same cleanup pass, as close as possible
 * to the registers it reclaims.  nbl_hw_clear_stale_status() waits only
 * from the probe that drives the driver_status 1 -> 0 transition, and a
 * probe can inherit that transition instead of performing it: a kexec
 * leaves the bit set but the board words valid, and an unbind runs the
 * transition and its wait itself.  The caller decides whether that is the
 * case - it knows whether the board words had to be re-read - so this
 * helper only owns the delay, and is not a duplicate of the wait above.
 */
void nbl_hw_sync_fw_cleanup(void)
{
	usleep_range(NBL_FW_CLEANUP_SYNC_MIN_US, NBL_FW_CLEANUP_SYNC_MAX_US);
}

/*
 * Firmware brings the chip up at power-up, but the chip-wide datapath
 * registers this programs (SHAPING, DSCH, USTORE/DSTORE, DVN/UVN, UQM,
 * PADPT) are not part of that: the driver owns them from here until chip
 * reset, and firmware does not revert them when driver_status goes low -
 * see nbl_hw_deinit_module().
 *
 * The driver_status handshake is entered from a known state: a stale
 * active bit is cleared earlier, in nbl_hw_init_leonis(), before this
 * probe programs any per-PF state.  It must not be cleared here, because
 * the mailbox QINFO routing and the mailbox queue registers are already
 * programmed by then and the cleanup the 1 -> 0 transition starts would
 * reclaim them; see nbl_hw_clear_stale_status().
 */
int nbl_hw_init_module(struct nbl_hw_mgt *hw_mgt, u8 eth_speed,
		       u8 eth_num)
{
	int ret;

	if (!nbl_hw_eth_speed_valid(eth_speed)) {
		dev_err(hw_mgt->common->dev, "Invalid eth_speed %u\n",
			eth_speed);
		return -EINVAL;
	}
	if (!nbl_hw_eth_num_valid(eth_num)) {
		dev_err(hw_mgt->common->dev, "Invalid eth_num %u\n", eth_num);
		return -EINVAL;
	}

	ret = nbl_dp_init(hw_mgt, eth_speed, eth_num);
	if (ret)
		return ret;
	nbl_intf_init(hw_mgt);
	nbl_hw_set_driver_status(hw_mgt, true);
	/* ensure registers written */
	nbl_hw_flush_writes(hw_mgt);

	return 0;
}

/*
 * nbl_hw_set_mailbox_irq - read-modify-write NBL_MAILBOX_QINFO_MAP_REG_ARR
 *
 * The full RMW sequence is wrapped by reg_lock, so concurrent register
 * access from different CPUs is already serialized safely.
 *
 * nbl_hw_cfg_mailbox_qinfo() clears MSIX_IDX/MSIX_IDX_VALID whenever it
 * programs an entry, and those bits survive kexec/forced unload without
 * FLR, so an entry is disarmed when this driver takes it over and is
 * armed only by an explicit en_msix=true call here.
 */
void nbl_hw_set_mailbox_irq(struct nbl_hw_mgt *hw_mgt, u16 func_id,
			    bool en_msix, u16 gvec)
{
	u32 data = 0;

	spin_lock(&hw_mgt->reg_lock);
	nbl_hw_rd_regs(hw_mgt, NBL_MAILBOX_QINFO_MAP_REG_ARR(func_id), &data,
		       sizeof(data));
	data &= ~(NBL_MAILBOX_QINFO_MAP_MSIX_IDX_MASK |
		  NBL_MAILBOX_QINFO_MAP_MSIX_IDX_VALID_MASK);
	if (en_msix)
		data |= FIELD_PREP(NBL_MAILBOX_QINFO_MAP_MSIX_IDX_MASK,
				   gvec) |
			FIELD_PREP(NBL_MAILBOX_QINFO_MAP_MSIX_IDX_VALID_MASK,
				   1);

	nbl_hw_wr_regs(hw_mgt, NBL_MAILBOX_QINFO_MAP_REG_ARR(func_id), &data,
		       sizeof(data));
	spin_unlock(&hw_mgt->reg_lock);
	nbl_hw_flush_writes(hw_mgt);
}

void nbl_hw_cfg_msix_map(struct nbl_hw_mgt *hw_mgt, u16 func_id,
			 bool valid, dma_addr_t dma_addr, u8 bus,
			 u8 devid, u8 function)
{
	struct nbl_function_msix_map function_msix_map;

	memset(&function_msix_map, 0, sizeof(function_msix_map));

	/*
	 * Clear VALID on its own first.  nbl_hw_wr_regs_lock() writes an
	 * entry in ascending dword order, so a single whole-entry write
	 * would publish the new (or zeroed) address in data[0]/data[1]
	 * while the old VALID bit in data[2] was still set, exposing a
	 * valid entry with a half-written address to the pcompleter's
	 * table fetch.  With VALID already zero only the address words
	 * change, and no fetch can be started from a torn entry.
	 */
	nbl_hw_wr_regs_lock(hw_mgt,
			    NBL_PCOMPLETER_FUNCTION_MSIX_MAP(func_id) +
			    NBL_FUNC_MSIX_MAP_VALID_DW * sizeof(u32),
			    &function_msix_map.data[NBL_FUNC_MSIX_MAP_VALID_DW],
			    sizeof(u32));

	if (valid) {
		/* program full entry and set VALID */
		function_msix_map.data[0] = lower_32_bits(dma_addr);
		function_msix_map.data[1] = upper_32_bits(dma_addr);
		function_msix_map.data[2] =
			FIELD_PREP(NBL_FUNCTION_MSIX_MAP_FUNCTION_MASK,
				   function) |
			FIELD_PREP(NBL_FUNCTION_MSIX_MAP_DEVID_MASK, devid) |
			FIELD_PREP(NBL_FUNCTION_MSIX_MAP_BUS_MASK, bus) |
			FIELD_PREP(NBL_FUNCTION_MSIX_MAP_VALID_MASK, 1);

		nbl_hw_wr_regs_lock(hw_mgt,
				    NBL_PCOMPLETER_FUNCTION_MSIX_MAP(func_id),
				    function_msix_map.data,
				    sizeof(function_msix_map));
	} else {
		/*
		 * reg_lock prevents concurrent CPU writes to the same
		 * function's MSIX entry, but cannot synchronize hardware DMA
		 * reads. Upper layer uses two-stage destruction + sync sleep
		 * to avoid torn hardware read of partial MSIX entry.
		 * VALID is already cleared above, so the address written
		 * here is either the still-live table (prepare) or zero
		 * (complete); data[2] stays zero, leaving the BDF fields
		 * unused because the entry cannot be fetched.
		 */
		function_msix_map.data[0] = lower_32_bits(dma_addr);
		function_msix_map.data[1] = upper_32_bits(dma_addr);

		nbl_hw_wr_regs_lock(hw_mgt,
				    NBL_PCOMPLETER_FUNCTION_MSIX_MAP(func_id),
				    function_msix_map.data,
				    sizeof(function_msix_map));
	}
}

void nbl_hw_cfg_msix_info(struct nbl_hw_mgt *hw_mgt, u16 func_id,
			  bool valid, u16 interrupt_id, u8 bus,
			  u8 devid, u8 function, bool msix_mask_en)
{
	u32 host_msix_fid = 0;
	struct nbl_host_msix_info msix_info;

	memset(&msix_info, 0, sizeof(msix_info));
	if (valid) {
		host_msix_fid =
			FIELD_PREP(NBL_PCOMPLETER_HOST_MSIX_FID_TABLE_FID_MASK,
				   func_id) |
			FIELD_PREP(NBL_PCOMPLETER_HOST_MSIX_FID_TABLE_VLD_MASK,
				   1);

		msix_info.data[1] =
			FIELD_PREP(NBL_HOST_MSIX_INFO_FUNCTION_MASK, function) |
			FIELD_PREP(NBL_HOST_MSIX_INFO_DEVID_MASK, devid) |
			FIELD_PREP(NBL_HOST_MSIX_INFO_BUS_MASK, bus) |
			FIELD_PREP(NBL_HOST_MSIX_INFO_VALID_MASK, 1);

		if (msix_mask_en)
			msix_info.data[1] |=
			FIELD_PREP(NBL_HOST_MSIX_INFO_MSIX_MASK_EN_MASK, 1);
	}
	spin_lock(&hw_mgt->reg_lock);
	/*
	 * Programming order rule:
	 * Enable: PADPT_HOST_MSIX_INFO -> PCOMPLETER_HOST_MSIX_FID_TABLE
	 * Teardown: reverse order, clear FID VLD first to avoid inconsistent
	 * state
	 */
	if (valid) {
		nbl_hw_wr_regs(hw_mgt,
			       NBL_PADPT_HOST_MSIX_INFO_REG_ARR(interrupt_id),
			       msix_info.data, sizeof(msix_info));
		nbl_hw_wr_regs(hw_mgt,
			       NBL_PCOMPLETER_HOST_MSIX_FID_TABLE(interrupt_id),
			       &host_msix_fid, sizeof(host_msix_fid));
	} else {
		nbl_hw_wr_regs(hw_mgt,
			       NBL_PCOMPLETER_HOST_MSIX_FID_TABLE(interrupt_id),
			       &host_msix_fid, sizeof(host_msix_fid));
		nbl_hw_wr_regs(hw_mgt,
			       NBL_PADPT_HOST_MSIX_INFO_REG_ARR(interrupt_id),
			       msix_info.data, sizeof(msix_info));
	}
	spin_unlock(&hw_mgt->reg_lock);
}

void nbl_hw_update_mailbox_queue_tail_ptr(struct nbl_hw_mgt *hw_mgt,
					  u16 tail_ptr, u8 txrx)
{
	/* local_qid 0 and 1 denote rx and tx queue respectively */
	u32 local_qid = txrx;
	u32 value = ((u32)tail_ptr << 16) | local_qid;

	/* wmb for doorbell */
	wmb();
	nbl_mbx_wr32(hw_mgt, NBL_MAILBOX_NOTIFY_ADDR, value);
}

/*
 * Assert QUEUE_RST on a QINFO cfg entry, in a write of its own.
 *
 * The entry is four dwords and the device may act on each one as it
 * lands, while data[3] carries QUEUE_RST/QUEUE_EN and data[0..2] carry
 * the ring base and size.  Writing a new base while QUEUE_EN is still
 * set from the previous configuration would have the queue fetch at a
 * half-updated address - IOVA 0, once data[0..2] have been cleared -
 * so the reset always goes in first, on its own, and the remaining
 * dwords are written afterwards.  This also covers a device that only
 * commits the entry when data[3] lands.
 */
static void nbl_hw_reset_mailbox_qinfo(struct nbl_hw_mgt *hw_mgt, u64 reg)
{
	u32 rst = FIELD_PREP(NBL_MAILBOX_QINFO_CFG_QUEUE_RST_MASK, 1);

	nbl_hw_write_mbx_regs(hw_mgt,
			      reg + (MAILBOX_QINFO_CFG_TABLE_DWLEN - 1) *
				    sizeof(u32),
			      &rst, sizeof(rst));
}

/*
 * Program one mailbox queue's QINFO cfg entry and verify that the write
 * stuck.
 *
 * The entry carries the ring base, the size and QUEUE_EN.  Firmware
 * reclaims it in the cleanup pass started by the 1 -> 0 transition of the
 * driver_status bit, and that pass is asynchronous: after a kexec the
 * probe-time clear can return before the pass has finished, so it may
 * zero entries this function has just programmed.  The hardware exposes
 * no cleanup-complete status, so a read-back is the only way to notice.
 *
 * Retrying is safe because the entry is a pure function of the arguments.
 * A mismatch that survives the retries means the queue would never fetch,
 * and nothing re-kicks the mailbox afterwards, so this fails the probe
 * instead of leaving a dead control plane that only shows up as RPC
 * timeouts on the sibling PFs.
 */
#define NBL_QINFO_CFG_VERIFY_RETRIES	3
#define NBL_QINFO_CFG_VERIFY_MIN_US	1000
#define NBL_QINFO_CFG_VERIFY_MAX_US	2000

static int nbl_hw_config_mailbox_queue(struct nbl_hw_mgt *hw_mgt, u64 reg,
				       dma_addr_t dma_addr, int size_bwid)
{
	/*
	 * Only the fields written below are compared: DIF_ERR/PTR_ERR in
	 * data[3] are hardware status, not something the driver programs.
	 */
	static const u32 verify_mask[MAILBOX_QINFO_CFG_TABLE_DWLEN] = {
		~0u, ~0u,
		NBL_MAILBOX_QINFO_CFG_QUEUE_SIZE_BWID_MASK,
		NBL_MAILBOX_QINFO_CFG_QUEUE_RST_MASK |
			NBL_MAILBOX_QINFO_CFG_QUEUE_EN_MASK,
	};
	struct nbl_mailbox_qinfo_cfg_table cfg_tbl;
	struct nbl_mailbox_qinfo_cfg_table got = { };
	u32 i, j;

	cfg_tbl.data[0] = lower_32_bits(dma_addr);
	cfg_tbl.data[1] = upper_32_bits(dma_addr);
	cfg_tbl.data[2] = FIELD_PREP(NBL_MAILBOX_QINFO_CFG_QUEUE_SIZE_BWID_MASK,
				     size_bwid);
	cfg_tbl.data[3] = FIELD_PREP(NBL_MAILBOX_QINFO_CFG_QUEUE_RST_MASK, 0) |
			  FIELD_PREP(NBL_MAILBOX_QINFO_CFG_QUEUE_EN_MASK, 1);

	for (i = 0; i < NBL_QINFO_CFG_VERIFY_RETRIES; i++) {
		/* Hold the queue in reset before base/size are reprogrammed */
		nbl_hw_reset_mailbox_qinfo(hw_mgt, reg);
		/*
		 * data[0..2] land while QUEUE_RST is still set from the write
		 * above; data[3] is written last and starts the queue on the
		 * new ring.
		 */
		nbl_hw_write_mbx_regs(hw_mgt, reg, cfg_tbl.data,
				      sizeof(cfg_tbl));
		nbl_hw_read_mbx_regs(hw_mgt, reg, got.data, sizeof(got));

		for (j = 0; j < MAILBOX_QINFO_CFG_TABLE_DWLEN; j++) {
			if ((got.data[j] ^ cfg_tbl.data[j]) & verify_mask[j])
				break;
		}
		if (j == MAILBOX_QINFO_CFG_TABLE_DWLEN)
			return 0;

		if (i + 1 < NBL_QINFO_CFG_VERIFY_RETRIES)
			usleep_range(NBL_QINFO_CFG_VERIFY_MIN_US,
				     NBL_QINFO_CFG_VERIFY_MAX_US);
	}

	dev_err(hw_mgt->common->dev,
		"mailbox qinfo reg 0x%llx lost its programming: wrote %08x %08x %08x %08x, read %08x %08x %08x %08x\n",
		reg, cfg_tbl.data[0], cfg_tbl.data[1], cfg_tbl.data[2],
		cfg_tbl.data[3], got.data[0], got.data[1], got.data[2],
		got.data[3]);

	return -EIO;
}

int nbl_hw_config_mailbox_rxq(struct nbl_hw_mgt *hw_mgt,
			      dma_addr_t dma_addr, int size_bwid)
{
	return nbl_hw_config_mailbox_queue(hw_mgt,
					   NBL_MAILBOX_QINFO_CFG_RX_TABLE_ADDR,
					   dma_addr, size_bwid);
}

int nbl_hw_config_mailbox_txq(struct nbl_hw_mgt *hw_mgt,
			      dma_addr_t dma_addr, int size_bwid)
{
	return nbl_hw_config_mailbox_queue(hw_mgt,
					   NBL_MAILBOX_QINFO_CFG_TX_TABLE_ADDR,
					   dma_addr, size_bwid);
}

void nbl_hw_stop_mailbox_rxq(struct nbl_hw_mgt *hw_mgt)
{
	struct nbl_mailbox_qinfo_cfg_table cfg_tbl;

	/*
	 * Assert QUEUE_RST before data[0..2] are cleared: writing the
	 * zeroed entry in one go would clear the ring base while QUEUE_EN
	 * is still set.  The reset also clears QUEUE_EN, so what follows
	 * lands on an already stopped queue.
	 */
	nbl_hw_reset_mailbox_qinfo(hw_mgt, NBL_MAILBOX_QINFO_CFG_RX_TABLE_ADDR);

	/* Now drop the stale base and size, keeping QUEUE_RST asserted */
	memset(&cfg_tbl, 0, sizeof(cfg_tbl));
	cfg_tbl.data[3] = FIELD_PREP(NBL_MAILBOX_QINFO_CFG_QUEUE_RST_MASK, 1);
	nbl_hw_write_mbx_regs(hw_mgt, NBL_MAILBOX_QINFO_CFG_RX_TABLE_ADDR,
			      cfg_tbl.data, sizeof(cfg_tbl));
	/* Ensure QUEUE_RST has reached the device before caller proceeds */
	nbl_hw_flush_mbx_write(hw_mgt,
			       NBL_MAILBOX_QINFO_CFG_RX_TABLE_ADDR);
}

void nbl_hw_stop_mailbox_txq(struct nbl_hw_mgt *hw_mgt)
{
	struct nbl_mailbox_qinfo_cfg_table cfg_tbl;

	/*
	 * Assert QUEUE_RST before data[0..2] are cleared: writing the
	 * zeroed entry in one go would clear the ring base while QUEUE_EN
	 * is still set.  The reset also clears QUEUE_EN, so what follows
	 * lands on an already stopped queue.
	 */
	nbl_hw_reset_mailbox_qinfo(hw_mgt, NBL_MAILBOX_QINFO_CFG_TX_TABLE_ADDR);

	/* Now drop the stale base and size, keeping QUEUE_RST asserted */
	memset(&cfg_tbl, 0, sizeof(cfg_tbl));
	cfg_tbl.data[3] = FIELD_PREP(NBL_MAILBOX_QINFO_CFG_QUEUE_RST_MASK, 1);
	nbl_hw_write_mbx_regs(hw_mgt, NBL_MAILBOX_QINFO_CFG_TX_TABLE_ADDR,
			      cfg_tbl.data, sizeof(cfg_tbl));
	/* Ensure QUEUE_RST has reached the device before caller proceeds */
	nbl_hw_flush_mbx_write(hw_mgt,
			       NBL_MAILBOX_QINFO_CFG_TX_TABLE_ADDR);
}

void nbl_hw_get_host_pf_mask(struct nbl_hw_mgt *hw_mgt, u32 *pf_mask)
{
	nbl_hw_rd_regs_lock(hw_mgt, NBL_PCIE_HOST_K_PF_MASK_REG, pf_mask,
			    sizeof(*pf_mask));
}

static void nbl_hw_get_real_bus(struct nbl_hw_mgt *hw_mgt, u8 *bus)
{
	u32 data = 0;

	nbl_hw_rd_regs_lock(hw_mgt, NBL_PCIE_HOST_TL_CFG_BUSDEV, &data,
			    sizeof(data));
	*bus = FIELD_GET(NBL_PCIE_BUS_MASK, data);
}

/*
 * Program one mailbox QINFO routing entry and verify that the write stuck.
 *
 * Firmware reclaims these entries on the 1 -> 0 transition of the
 * driver_status bit, and that pass is asynchronous: after a kexec the
 * probe-time clear can return before the pass has finished, so the pass
 * may zero the entry this function just wrote.  The hardware exposes no
 * cleanup-complete status, so the only way to notice is a read-back.
 *
 * The read-back happens inside the same locked read-modify-write as the
 * write, so another CPU writer cannot observe a half-programmed entry.
 * Retrying is safe because the entry is a pure function of the
 * arguments, and a pass that has already walked past this entry lets
 * the rewrite stick.  A mismatch that survives the retries means the
 * inter-PF mailbox would misroute, so report it and fail the probe
 * rather than leave the caller with a dead mailbox that only shows up
 * as RPC timeouts on the sibling PFs.
 */
#define NBL_QINFO_MAP_VERIFY_RETRIES	3
#define NBL_QINFO_MAP_VERIFY_MIN_US	1000
#define NBL_QINFO_MAP_VERIFY_MAX_US	2000

int nbl_hw_cfg_mailbox_qinfo(struct nbl_hw_mgt *hw_mgt, u16 func_id,
			     u8 bus, u8 devid, u8 function)
{
	u32 mask = NBL_MAILBOX_QINFO_MAP_FUNCTION_MASK |
		   NBL_MAILBOX_QINFO_MAP_DEVID_MASK |
		   NBL_MAILBOX_QINFO_MAP_BUS_MASK |
		   NBL_MAILBOX_QINFO_MAP_MSIX_IDX_MASK |
		   NBL_MAILBOX_QINFO_MAP_MSIX_IDX_VALID_MASK;
	u32 want = FIELD_PREP(NBL_MAILBOX_QINFO_MAP_FUNCTION_MASK, function) |
		   FIELD_PREP(NBL_MAILBOX_QINFO_MAP_DEVID_MASK, devid) |
		   FIELD_PREP(NBL_MAILBOX_QINFO_MAP_BUS_MASK, bus);
	u32 data = 0;
	u32 got = 0;
	int i;

	for (i = 0; i < NBL_QINFO_MAP_VERIFY_RETRIES; i++) {
		spin_lock(&hw_mgt->reg_lock);
		nbl_hw_rd_regs(hw_mgt, NBL_MAILBOX_QINFO_MAP_REG_ARR(func_id),
			       &data, sizeof(data));
		data = (data & ~mask) | want;
		nbl_hw_wr_regs(hw_mgt, NBL_MAILBOX_QINFO_MAP_REG_ARR(func_id),
			       &data, sizeof(data));
		nbl_hw_rd_regs(hw_mgt, NBL_MAILBOX_QINFO_MAP_REG_ARR(func_id),
			       &got, sizeof(got));
		spin_unlock(&hw_mgt->reg_lock);

		if ((got & mask) == want)
			return 0;

		if (i + 1 < NBL_QINFO_MAP_VERIFY_RETRIES)
			usleep_range(NBL_QINFO_MAP_VERIFY_MIN_US,
				     NBL_QINFO_MAP_VERIFY_MAX_US);
	}

	dev_err(hw_mgt->common->dev,
		"qinfo %u (bdf %u:%u.%u) mismatch, read 0x%08x\n",
		func_id, bus, devid, function, got);

	return -EIO;
}

/*
 * Same firmware-programmed board configuration as nbl_hw_get_fw_eth_map();
 * see the note there for why a zero read is not an invalid
 * configuration.  Initialize data=0 to guard against
 * nbl_hw_read_mbx_regs() early-return on bounds-check failure.
 */
static void nbl_hw_get_board_info(struct nbl_hw_mgt *hw_mgt,
				  struct nbl_board_port_info *board_info)
{
	u32 data = 0;

	nbl_hw_read_mbx_regs(hw_mgt, NBL_FW_BOARD_DW3_OFFSET, &data,
			     sizeof(data));
	board_info->eth_num = FIELD_GET(NBL_FW_BOARD_DW3_PORT_NUM_MASK, data);
	board_info->eth_speed =
		FIELD_GET(NBL_FW_BOARD_DW3_PORT_SPEED_MASK, data);
	board_info->p4_version =
		FIELD_GET(NBL_FW_BOARD_DW3_P4_VERSION_MASK, data);
}

/*
 * Read the firmware board words and the captured bus together, so the
 * four values are sampled back-to-back rather than across the allocations
 * and setup that separate them in the probe path.  They are still four
 * independent reads - firmware can update between them - which is why
 * nbl_res_board_words_ready() asks for a self-consistent set before any
 * table is built from them.
 */
void nbl_hw_read_board_words(struct nbl_hw_mgt *hw_mgt,
			     struct nbl_board_words *words)
{
	nbl_hw_get_host_pf_mask(hw_mgt, &words->pf_mask);
	nbl_hw_get_real_bus(hw_mgt, &words->hw_bus);
	nbl_hw_get_fw_eth_map(hw_mgt, &words->eth_bitmap);
	nbl_hw_get_board_info(hw_mgt, &words->board);
}

static struct nbl_hw_mgt *nbl_hw_setup_hw_mgt(struct nbl_common_info *common)
{
	struct device *dev = common->dev;
	struct nbl_hw_mgt *hw_mgt;

	hw_mgt = devm_kzalloc_obj(dev, *hw_mgt);
	if (!hw_mgt)
		return ERR_PTR(-ENOMEM);

	hw_mgt->common = common;

	return hw_mgt;
}

static int nbl_pcim_request_selected_bars(struct pci_dev *pdev, u32 mask,
					  const char *name)
{
	int bar;
	int ret;

	for (bar = 0; bar < PCI_STD_NUM_BARS; bar++) {
		if (!(mask & BIT(bar)))
			continue;
		ret = pcim_request_region(pdev, bar, name);
		if (ret)
			return ret;
	}
	return 0;
}

int nbl_hw_init_leonis(struct nbl_adapter *adapter)
{
	resource_size_t expect_sz = NBL_MEM_BAR_TOTAL_SIZE;
	struct nbl_common_info *common = &adapter->common;
	struct pci_dev *pdev = common->pdev;
	struct nbl_hw_mgt *hw_mgt = NULL;
	resource_size_t bar_len;
	resource_size_t hw_size;
	u32 bar_mask;
	int ret;

	hw_mgt = nbl_hw_setup_hw_mgt(common);
	if (IS_ERR(hw_mgt)) {
		ret = PTR_ERR(hw_mgt);
		return ret;
	}
	bar_mask = BIT(NBL_MEMORY_BAR) | BIT(NBL_MAILBOX_BAR);
	ret = nbl_pcim_request_selected_bars(pdev, bar_mask, NBL_DRIVER_NAME);
	if (ret) {
		dev_err(&pdev->dev,
			"Request memory bar failed, err = %d\n",
			ret);
		return ret;
	}

	bar_len = pci_resource_len(pdev, NBL_MEMORY_BAR);
	if (!(pci_resource_flags(pdev, NBL_MEMORY_BAR) & IORESOURCE_MEM)) {
		dev_err(&pdev->dev, "MEMORY BAR is not memory resource\n");
		ret = -EINVAL;
		return ret;
	}
	if (common->has_ctrl) {
		/*
		 * Hardware layout: MEMORY BAR total size is 64M.
		 * The tail NBL_RDMA_NOTIFY_LEN bytes of the 64M BAR are
		 * reserved exclusively for RDMA notify hardware.
		 * Ethernet driver must avoid mapping this reserved tail
		 * to prevent x86 PAT aliasing conflict between eth net
		 * mapping and RDMA driver WC mapping. Mapping starts
		 * at BAR offset 0.
		 *
		 * Skip trailing NBL_RDMA_NOTIFY_LEN bytes at BAR tail.
		 * Round size down to page boundary to avoid ioremap
		 * rounding up and accidentally including RDMA reserved
		 * region when PAGE_SIZE > 8KiB.
		 */
		if (bar_len < NBL_MEM_BAR_TOTAL_SIZE) {
			dev_err(&pdev->dev,
				"MEMORY BAR len %pa smaller than expected %pa\n",
				&bar_len, &expect_sz);
			ret = -EINVAL;
			return ret;
		}
		hw_size = PAGE_ALIGN_DOWN(NBL_MEM_BAR_TOTAL_SIZE -
					  NBL_RDMA_NOTIFY_LEN);
		hw_mgt->hw_addr =
			pcim_iomap(pdev, NBL_MEMORY_BAR,
				   hw_size);
	} else {
		if (bar_len < NBL_REG_NET_ONLY_LEN) {
			dev_err(&pdev->dev,
				"MEMORY BAR len %pa too small for net only reg space\n",
				&bar_len);
			ret = -EINVAL;
			return ret;
		}
		hw_size = NBL_REG_NET_ONLY_LEN;
		hw_mgt->hw_addr = pcim_iomap(pdev, NBL_MEMORY_BAR,
					     hw_size);
	}
	if (!hw_mgt->hw_addr) {
		dev_err(&pdev->dev, "MEMORY BAR pcim_iomap failed\n");
		ret = -EIO;
		return ret;
	}

	bar_len = pci_resource_len(pdev, NBL_MAILBOX_BAR);
	if (!(pci_resource_flags(pdev, NBL_MAILBOX_BAR) & IORESOURCE_MEM)) {
		dev_err(&pdev->dev, "MAILBOX BAR is not memory resource\n");
		ret = -EINVAL;
		return ret;
	}
	if (bar_len < NBL_BAR2_MAX_LEN) {
		dev_err(&pdev->dev, "MAILBOX BAR length %pa too small\n",
			&bar_len);
		ret = -EINVAL;
		return ret;
	}
	hw_mgt->mailbox_bar_hw_addr = pcim_iomap(pdev, NBL_MAILBOX_BAR,
						 bar_len);
	if (!hw_mgt->mailbox_bar_hw_addr) {
		dev_err(&pdev->dev, "MAILBOX BAR pcim_iomap failed\n");
		ret = -EIO;
		return ret;
	}

	hw_mgt->mailbox_bar_size = bar_len;
	spin_lock_init(&hw_mgt->reg_lock);

	/*
	 * The TX/RX QINFO entries carry a ring base, a size and QUEUE_EN, and
	 * they survive a kexec or an unload that never reached deinit_module()
	 * - there is no .shutdown callback.  Until nbl_dev_init() reprograms
	 * them, a stale entry still points at DMA memory this kernel may
	 * already have reallocated, and Bus Master Enable is the only thing
	 * keeping the device from walking it.  Quiesce both queues here,
	 * ahead of the pci_set_master() in nbl_core_init() and before the
	 * stale driver_status clear below starts an asynchronous firmware
	 * pass: this is MMIO only, so it does not need bus mastering.  The
	 * stop helpers assert QUEUE_RST first, then drop the ring base and
	 * flush the write with a read-back.
	 */
	nbl_hw_stop_mailbox_txq(hw_mgt);
	nbl_hw_stop_mailbox_rxq(hw_mgt);

	/*
	 * Clear a stale driver_status now, before nbl_dev_init() programs
	 * the QINFO routing: the firmware cleanup the 1 -> 0 transition
	 * starts reclaims that routing and the qinfo registers, so the
	 * clear must not be deferred to init_module().  This PF's own
	 * QINFO entries have already been quiesced above, so the pass
	 * cannot resume a stale queue while it runs; see
	 * nbl_hw_clear_stale_status().
	 */
	nbl_hw_clear_stale_status(hw_mgt);

	adapter->intf.hw_mgt = hw_mgt;
	adapter->core.hw_mgt = hw_mgt;

	return 0;
}

void nbl_hw_remove_leonis(struct nbl_adapter *adapter)
{
	/* All BAR mappings & PCI regions are managed by pcim/devres,
	 * no manual iounmap / release required
	 */
}
