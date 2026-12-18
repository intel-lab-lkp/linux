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

void nbl_hw_cfg_mailbox_qinfo(struct nbl_hw_mgt *hw_mgt, u16 func_id,
			      u8 bus, u8 devid, u8 function)
{
	u32 data = 0;

	spin_lock(&hw_mgt->reg_lock);
	nbl_hw_rd_regs(hw_mgt, NBL_MAILBOX_QINFO_MAP_REG_ARR(func_id),
		       &data, sizeof(data));
	data &= ~(NBL_MAILBOX_QINFO_MAP_FUNCTION_MASK |
		  NBL_MAILBOX_QINFO_MAP_DEVID_MASK |
		  NBL_MAILBOX_QINFO_MAP_BUS_MASK |
		  NBL_MAILBOX_QINFO_MAP_MSIX_IDX_MASK |
		  NBL_MAILBOX_QINFO_MAP_MSIX_IDX_VALID_MASK);
	data |= FIELD_PREP(NBL_MAILBOX_QINFO_MAP_FUNCTION_MASK, function) |
	       FIELD_PREP(NBL_MAILBOX_QINFO_MAP_DEVID_MASK, devid) |
	       FIELD_PREP(NBL_MAILBOX_QINFO_MAP_BUS_MASK, bus);
	nbl_hw_wr_regs(hw_mgt, NBL_MAILBOX_QINFO_MAP_REG_ARR(func_id),
		       &data, sizeof(data));
	spin_unlock(&hw_mgt->reg_lock);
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
