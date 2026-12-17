// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

/* AV1E wrapper and Wave6 VPU register programming */

#include <linux/bitfield.h>
#include <linux/io.h>
#include <linux/iopoll.h>

#include "av1e_core.h"
#include "av1e_resources.h"
#include "av1e_vpu_common.h"
#include "av1e_vpu_register_defines.h"

#define AV1E_REG_POLL_TIMEOUT_US	(AV1E_REG_READ_SLEEP_US * AV1E_REG_READ_MAX_TRIES)

static void __iomem *av1e_reg(struct av1e_core *core, u32 offset)
{
	if (offset >= AV1E_WRAPPER_TOP_PS_AV1E_BASE)
		return core->ps_base + offset - AV1E_WRAPPER_TOP_PS_AV1E_BASE;
	if (offset >= AV1E_WRAPPER_TOP_AV1E_UBWC_RD_BASE)
		return core->ubwc_base + offset - AV1E_WRAPPER_TOP_AV1E_UBWC_RD_BASE;

	return core->reg_base + offset;
}

/*
 * Checks if VCPU is busy or free to accept a command, not VPU status.
 */
static bool av1e_vpu_is_vcpu_cmd_status_free(struct av1e_core *core)
{
	u32 val;
	int ret;

	ret = readl_poll_timeout(av1e_reg(core, AV1E_CONTROL_REG_VCPU_CMD_BUSY_STATUS), val,
				 !(val & AV1E_CONTROL_REG_VCPU_CMD_BUSY_STATUS_BMSK),
				 AV1E_REG_READ_SLEEP_US, AV1E_REG_POLL_TIMEOUT_US);
	if (ret) {
		dev_err(core->dev, "VCPU CMD status busy (0x%x)\n", val);
		return false;
	}

	return true;
}

/*
 * Checks if the command written executed successfully, returns the failure
 * reason otherwise.
 */
static bool av1e_vpu_is_cmd_succeeded(struct av1e_core *core, u32 *fail_reason)
{
	u32 val;

	val = readl(av1e_reg(core, AV1E_CMD_COMMON_RET_SUCCESS));
	if (!(val & AV1E_CMD_COMMON_RET_SUCCESS_RUN_CMD_STATUS_BMSK)) {
		*fail_reason = readl(av1e_reg(core, AV1E_CMD_COMMON_RET_FAIL_REASON));
		return false;
	}

	return true;
}

static bool av1e_vpu_is_vpu_idle(struct av1e_core *core)
{
	u32 val;

	val = readl(av1e_reg(core, AV1E_CONTROL_REG_VPU_BUSY_STATUS));
	if (val & AV1E_CONTROL_REG_VPU_BUSY_STATUS_BMSK) {
		dev_err(core->dev, "VPU not idle (0x%x)\n", val);
		return false;
	}

	return true;
}

static void av1e_vpu_int_enable(struct av1e_core *core)
{
	u32 val;

	val = readl(av1e_reg(core, AV1E_CONTROL_REG_VPU_VINT_ENABLE));
	val |= AV1E_CONTROL_REG_VPU_VINT_ENABLE_CMD_DONE_BMSK;
	writel(val, av1e_reg(core, AV1E_CONTROL_REG_VPU_VINT_ENABLE));
}

static void av1e_vpu_int_disable(struct av1e_core *core)
{
	u32 val;

	val = readl(av1e_reg(core, AV1E_CONTROL_REG_VPU_VINT_ENABLE));
	val &= ~AV1E_CONTROL_REG_VPU_VINT_ENABLE_CMD_DONE_BMSK;
	writel(val, av1e_reg(core, AV1E_CONTROL_REG_VPU_VINT_ENABLE));
}

static void av1e_vpu_int_mask(struct av1e_core *core)
{
	u32 val;

	val = readl(av1e_reg(core, AV1E_TOP_AV1E_IRQ_MASK));
	val &= ~AV1E_TOP_AV1E_IRQ_MASK_WAVE6VPU_MASK_BMSK;
	writel(val, av1e_reg(core, AV1E_TOP_AV1E_IRQ_MASK));
}

static void av1e_vpu_int_unmask(struct av1e_core *core)
{
	u32 val;

	val = readl(av1e_reg(core, AV1E_TOP_AV1E_IRQ_MASK));
	val |= AV1E_TOP_AV1E_IRQ_MASK_WAVE6VPU_MASK_BMSK;
	writel(val, av1e_reg(core, AV1E_TOP_AV1E_IRQ_MASK));
}

static void av1e_vpu_int_clear(struct av1e_core *core)
{
	u32 val;

	writel(AV1E_TOP_AV1E_IRQ_CLR_WAVE6VPU_CLR_BMSK, av1e_reg(core, AV1E_TOP_AV1E_IRQ_CLR));
	writel(AV1E_TOP_AV1E_IRQ_CMD_CLR_BMSK, av1e_reg(core, AV1E_TOP_AV1E_IRQ_CMD));
	writel(0, av1e_reg(core, AV1E_TOP_AV1E_IRQ_CLR));

	val = readl(av1e_reg(core, AV1E_CONTROL_REG_VPU_VINT_REASON_CLR));
	val |= AV1E_CONTROL_REG_VPU_VINT_REASON_CLR_CMD_DONE_BMSK;
	writel(val, av1e_reg(core, AV1E_CONTROL_REG_VPU_VINT_REASON_CLR));

	writel(AV1E_CONTROL_REG_VPU_VINT_CLEAR_VINTCLR_BMSK,
	       av1e_reg(core, AV1E_CONTROL_REG_VPU_VINT_CLEAR));
}

/*
 * Soft reset of VPU and V-CPU through the AON NOC reset handshake, before the
 * block is powered down.
 */
static int av1e_vpu_soft_reset(struct av1e_core *core)
{
	u32 ack_sel = AV1E_NOC_AV1E_AON_NOC_RESET_REQ_LOW_AV1E_ACKSEL_BMSK;
	u32 rst_req = AV1E_NOC_AV1E_AON_NOC_RESET_REQ_LOW_AV1E_RSTREQ_BMSK;
	u32 val;
	int ret;

	writel(ack_sel, av1e_reg(core, AV1E_NOC_AV1E_AON_NOC_RESET_REQ_LOW));
	writel(rst_req | ack_sel, av1e_reg(core, AV1E_NOC_AV1E_AON_NOC_RESET_REQ_LOW));

	ret = readl_poll_timeout(av1e_reg(core, AV1E_NOC_AV1E_AON_NOC_RESET_ACK_LOW), val,
				 val & AV1E_NOC_AV1E_AON_NOC_RESET_ACK_LOW_AV1E_RSTACK_BMSK,
				 AV1E_REG_READ_SLEEP_US, AV1E_REG_POLL_TIMEOUT_US);
	if (ret)
		dev_err(core->dev, "failed to get reset ack for soft reset\n");

	writel(ack_sel, av1e_reg(core, AV1E_NOC_AV1E_AON_NOC_RESET_REQ_LOW));
	writel(0, av1e_reg(core, AV1E_NOC_AV1E_AON_NOC_RESET_REQ_LOW));

	return ret;
}

/* Poll the FIO READY bit */
static int av1e_vpu_wait_fio_ready(struct av1e_core *core)
{
	u32 val;

	return readl_poll_timeout(av1e_reg(core, AV1E_CONTROL_REG_VPU_FIO_ADDR), val,
				  FIELD_GET(AV1E_CONTROL_REG_VPU_FIO_ADDR_READY_BMSK, val),
				  AV1E_REG_READ_SLEEP_US, AV1E_REG_POLL_TIMEOUT_US);
}

/*
 * Request to stop initiation of new AXI traffic and acknowledge abort of any
 * ongoing AXI traffic.
 */
static int av1e_vpu_stop_axi_traffic(struct av1e_core *core)
{
	u32 fio_data, count = 0;
	int ret;

	writel(AV1E_VCORE_BUS_CTRL_FORCE_TERM,
	       av1e_reg(core, AV1E_CONTROL_REG_VPU_FIO_DATA));
	writel(AV1E_CONTROL_REG_VPU_FIO_ADDR_RW_FLAG_BMSK |
	       (AV1E_VCORE_BUS_CTRL & AV1E_CONTROL_REG_VPU_FIO_ADDR_FIO_ADDR_BMSK),
	       av1e_reg(core, AV1E_CONTROL_REG_VPU_FIO_ADDR));

	ret = av1e_vpu_wait_fio_ready(core);
	if (ret) {
		dev_err(core->dev, "failed to force termination of current AXI traffic\n");
		return ret;
	}

	while (true) {
		writel(AV1E_VCORE_BUS_STATUS &
		       AV1E_CONTROL_REG_VPU_FIO_ADDR_FIO_ADDR_BMSK,
		       av1e_reg(core, AV1E_CONTROL_REG_VPU_FIO_ADDR));
		ret = av1e_vpu_wait_fio_ready(core);
		if (ret) {
			dev_err(core->dev, "read access of indirect FIO failed\n");
			return ret;
		}

		fio_data = readl(av1e_reg(core, AV1E_CONTROL_REG_VPU_FIO_DATA));
		if (!fio_data)
			break;

		if (count >= AV1E_REG_READ_010_TRIES) {
			/* Not fatal, the PAS shutdown and the ARES pulse reset the core */
			dev_warn(core->dev, "AXI transactions did not stop (0x%x)\n", fio_data);
			break;
		}
		usleep_range(AV1E_REG_READ_SLEEP_US, AV1E_REG_READ_SLEEP_US * 2);
		count++;
	}

	return 0;
}

void av1e_vpu_host_int_req(struct av1e_core *core)
{
	writel(0x1, av1e_reg(core, AV1E_CONTROL_REG_VPU_HOST_INT_REQ));
}

void av1e_vpu_init_top_regs(struct av1e_core *core)
{
	struct av1e_vpu_info *info = &core->vpu_info;
	u32 val;

	val = readl(av1e_reg(core, AV1E_TOP_AV1E_HW_VERSION));
	info->hw_version = val;
	dev_dbg(core->dev, "HW version %u.%u step %u\n",
		(u32)FIELD_GET(AV1E_TOP_AV1E_HW_VERSION_MAJOR_BMSK, val),
		(u32)FIELD_GET(AV1E_TOP_AV1E_HW_VERSION_MINOR_BMSK, val),
		(u32)FIELD_GET(AV1E_TOP_AV1E_HW_VERSION_STEP_BMSK, val));

	val = readl(av1e_reg(core, AV1E_TOP_WAVE6_VPU_STATUS));
	dev_dbg(core->dev, "WAVE6_VPU_STATUS 0x%x\n", val);

	val = readl(av1e_reg(core, AV1E_TOP_AV1E_ERR_INFO));
	dev_dbg(core->dev, "AV1E_ERR_INFO 0x%x\n", val);

	val = readl(av1e_reg(core, AV1E_TOP_AV1E_DEBUG_CTRL));
	val |= AV1E_TOP_AV1E_DEBUG_CTRL_DEBUG_EN_BMSK;
	writel(val, av1e_reg(core, AV1E_TOP_AV1E_DEBUG_CTRL));

	/* Only WAVE6VPU is serviced, av1e_vpu_int_unmask() turns it on */
	writel(0x3ff, av1e_reg(core, AV1E_TOP_AV1E_IRQ_CLR));
	writel(0, av1e_reg(core, AV1E_TOP_AV1E_IRQ_MASK));

	dev_dbg(core->dev, "IRQ_STATUS 0x%x BURST_BREAKUP 0x%x NOC_CFG 0x%x\n",
		readl(av1e_reg(core, AV1E_TOP_AV1E_IRQ_STATUS)),
		readl(av1e_reg(core, AV1E_TOP_AV1E_AXI_BURST_BREAKUP)),
		readl(av1e_reg(core, AV1E_TOP_AV1E_NOC_CFG)));
}

/*
 * Initialize command IO space (0x200 - 0x5ff of the VPU register space).
 */
void av1e_vpu_init_cmd_io_space(struct av1e_core *core)
{
	static const u32 regs[] = {
		AV1E_CMD_COMMON_COMMAND,
		AV1E_CMD_COMMON_CMD_OPTION,
		AV1E_CMD_COMMON_RET_SUCCESS,
		AV1E_CMD_COMMON_RET_FAIL_REASON,
		AV1E_CMD_COMMON_CMD_INSTANCE_INFO,
		AV1E_INIT_VPU_CMD_INIT_HW_OPTION,
		AV1E_INIT_VPU_CMD_INIT_QTABLE_BASE,
		AV1E_INIT_VPU_CMD_INIT_SFR_BASE,
		AV1E_GET_VPU_INFO_RET_FW_VERSION,
		AV1E_GET_VPU_INFO_RET_PRODUCT_NAME,
		AV1E_GET_VPU_INFO_RET_PRODUCT_VERSION,
		AV1E_GET_VPU_INFO_RET_STD_DEF0,
		AV1E_GET_VPU_INFO_RET_STD_DEF1,
		AV1E_GET_VPU_INFO_RET_CONF_FEATURE,
		AV1E_GET_VPU_INFO_RET_CONF_DATE,
		AV1E_GET_VPU_INFO_RET_CONF_REVISION,
		AV1E_GET_VPU_INFO_RET_CONF_TYPE,
		AV1E_GET_VPU_INFO_RET_PRODUCT_ID,
		AV1E_GET_VPU_INFO_RET_CUSTOMER_ID,
	};
	u32 i;

	for (i = 0; i < ARRAY_SIZE(regs); i++)
		writel(0x0, av1e_reg(core, regs[i]));
}

/* Program the queue table and SFR base of the boot commands */
static void av1e_vpu_set_qtable_sfr_base(struct av1e_core *core)
{
	writel(0x0, av1e_reg(core, AV1E_CONTROL_REG_VPU_REMAP_CTRL));
	writel(0x0, av1e_reg(core, AV1E_INIT_VPU_CMD_INIT_HW_OPTION));
	writel(core->hfi.alloc_daddr, av1e_reg(core, AV1E_INIT_VPU_CMD_INIT_QTABLE_BASE));
	writel(core->hfi.sfr_buffer.engine_addr, av1e_reg(core, AV1E_INIT_VPU_CMD_INIT_SFR_BASE));
}

/*
 * Common tail of the register commands: wait for the VCPU to consume the
 * command, then check RET_SUCCESS.
 */
static int av1e_vpu_wait_cmd_done(struct av1e_core *core, const char *name)
{
	u32 fail_reason = 0;

	if (!av1e_vpu_is_vcpu_cmd_status_free(core)) {
		dev_err(core->dev, "VCPU didn't consume %s cmd\n", name);
		return -EBUSY;
	}

	if (!av1e_vpu_is_cmd_succeeded(core, &fail_reason)) {
		dev_err(core->dev, "%s failed, fail reason 0x%x\n", name, fail_reason);
		return -EIO;
	}

	return 0;
}

/* INIT_VPU boots the VCPU after the PIL load */
int av1e_vpu_init_vpu(struct av1e_core *core)
{
	int ret;

	av1e_vpu_set_qtable_sfr_base(core);
	av1e_vpu_int_unmask(core);
	av1e_vpu_int_enable(core);

	if (!av1e_vpu_is_vcpu_cmd_status_free(core)) {
		dev_err(core->dev, "VCPU not free to accept INIT_VPU cmd\n");
		return -EBUSY;
	}

	writel(0x1, av1e_reg(core, AV1E_CONTROL_REG_VCPU_CMD_BUSY_STATUS));
	writel(AV1E_HWIO_INIT_VPU_CMD, av1e_reg(core, AV1E_CMD_COMMON_COMMAND));
	/* Cleared again right before the core start */
	writel(0x0, av1e_reg(core, AV1E_CONTROL_REG_VPU_REMAP_CTRL));
	writel(0x1, av1e_reg(core, AV1E_CONTROL_REG_VPU_REMAP_CORE_START));

	ret = av1e_vpu_wait_cmd_done(core, "INIT_VPU");
	if (ret)
		return ret;

	/* core->vpu_info is filled from GET_VPU_INFO, these are only logged */
	dev_dbg(core->dev, "INIT_VPU product 0x%x/0x%x conf date 0x%x rev 0x%x type 0x%x\n",
		readl(av1e_reg(core, AV1E_CONTROL_REG_RET_PRODUCT_NAME)) &
		AV1E_CONTROL_REG_RET_PRODUCT_NAME_BMSK,
		readl(av1e_reg(core, AV1E_CONTROL_REG_RET_PRODUCT_VERSION)) &
		AV1E_CONTROL_REG_RET_PRODUCT_VERSION_BMSK,
		readl(av1e_reg(core, AV1E_CONTROL_REG_RET_CONF_DATE)),
		readl(av1e_reg(core, AV1E_CONTROL_REG_RET_CONF_REVISION)),
		readl(av1e_reg(core, AV1E_CONTROL_REG_RET_CONF_TYPE)));
	dev_dbg(core->dev, "VCORE0_CFG 0x%x VCORE_PRESENT 0x%x UART status 0x%x tx 0x%x\n",
		readl(av1e_reg(core, AV1E_CONTROL_REG_RET_VCORE0_CFG)),
		readl(av1e_reg(core, AV1E_CONTROL_REG_VPU_RET_VCORE_PRESENT)),
		readl(av1e_reg(core, AV1E_CONTROL_REG_VPU_DBG_SW_UART_STATUS)),
		readl(av1e_reg(core, AV1E_CONTROL_REG_VPU_DBG_SW_UART_TX)));

	return 0;
}

int av1e_vpu_deinit_vpu(struct av1e_core *core)
{
	av1e_vpu_int_clear(core);
	av1e_vpu_int_disable(core);
	av1e_vpu_int_mask(core);

	return av1e_vpu_soft_reset(core);
}

/* Abort the VPU on hang/error */
int av1e_vpu_abort_vpu(struct av1e_core *core)
{
	/* A failure to stop AXI traffic is only logged */
	av1e_vpu_stop_axi_traffic(core);

	return av1e_vpu_deinit_vpu(core);
}

int av1e_vpu_get_vpu_info(struct av1e_core *core)
{
	struct av1e_vpu_info *info = &core->vpu_info;
	int ret;

	if (!av1e_vpu_is_vcpu_cmd_status_free(core)) {
		dev_err(core->dev, "VCPU not free to send GET_VPU_INFO cmd\n");
		return -EBUSY;
	}

	writel(0x1, av1e_reg(core, AV1E_CONTROL_REG_VCPU_CMD_BUSY_STATUS));
	writel(0x0, av1e_reg(core, AV1E_CMD_COMMON_CMD_INSTANCE_INFO));
	writel(0x0, av1e_reg(core, AV1E_CMD_COMMON_CMD_OPTION));
	writel(AV1E_HWIO_GET_VPU_INFO_CMD, av1e_reg(core, AV1E_CMD_COMMON_COMMAND));
	av1e_vpu_host_int_req(core);

	ret = av1e_vpu_wait_cmd_done(core, "GET_VPU_INFO");
	if (ret)
		return ret;

	info->fw_version = readl(av1e_reg(core, AV1E_GET_VPU_INFO_RET_FW_VERSION));
	info->product_name = readl(av1e_reg(core, AV1E_GET_VPU_INFO_RET_PRODUCT_NAME)) &
			     AV1E_GET_VPU_INFO_RET_PRODUCT_NAME_BMSK;
	info->product_version = readl(av1e_reg(core, AV1E_GET_VPU_INFO_RET_PRODUCT_VERSION)) &
				AV1E_GET_VPU_INFO_RET_PRODUCT_VERSION_BMSK;
	info->conf_feature = readl(av1e_reg(core, AV1E_GET_VPU_INFO_RET_CONF_FEATURE));
	info->conf_date = readl(av1e_reg(core, AV1E_GET_VPU_INFO_RET_CONF_DATE));
	info->conf_revision = readl(av1e_reg(core, AV1E_GET_VPU_INFO_RET_CONF_REVISION));
	info->conf_type = readl(av1e_reg(core, AV1E_GET_VPU_INFO_RET_CONF_TYPE));
	info->product_id = readl(av1e_reg(core, AV1E_GET_VPU_INFO_RET_PRODUCT_ID));
	info->customer_id = readl(av1e_reg(core, AV1E_GET_VPU_INFO_RET_CUSTOMER_ID));

	dev_info(core->dev,
		 "fw version 0x%x product 0x%x/0x%x conf feature 0x%x date 0x%x rev 0x%x type 0x%x\n",
		 info->fw_version, info->product_name, info->product_version,
		 info->conf_feature, info->conf_date, info->conf_revision, info->conf_type);

	return 0;
}

int av1e_vpu_wakeup_vpu(struct av1e_core *core)
{
	/* Reprogram the TOP wrapper, its state after the collapse is not relied on */
	av1e_vpu_init_top_regs(core);
	av1e_vpu_int_clear(core);
	av1e_vpu_int_unmask(core);

	av1e_vpu_int_enable(core);
	av1e_vpu_set_qtable_sfr_base(core);

	if (!av1e_vpu_is_vcpu_cmd_status_free(core)) {
		dev_err(core->dev, "VCPU not free to send WAKEUP_VPU cmd\n");
		return -EBUSY;
	}

	writel(0x1, av1e_reg(core, AV1E_CONTROL_REG_VCPU_CMD_BUSY_STATUS));
	writel(AV1E_HWIO_WAKEUP_VPU_CMD, av1e_reg(core, AV1E_CMD_COMMON_COMMAND));
	writel(0x0, av1e_reg(core, AV1E_CONTROL_REG_VPU_REMAP_CTRL));
	writel(0x1, av1e_reg(core, AV1E_CONTROL_REG_VPU_REMAP_CORE_START));
	av1e_vpu_host_int_req(core);

	return av1e_vpu_wait_cmd_done(core, "WAKEUP_VPU");
}

/*
 * Prepare and send the SLEEP_VPU command, then soft reset so the block can be
 * power collapsed.
 */
int av1e_vpu_sleep_vpu(struct av1e_core *core)
{
	int ret;

	av1e_vpu_int_clear(core);
	av1e_vpu_int_disable(core);
	av1e_vpu_int_mask(core);

	if (!av1e_vpu_is_vcpu_cmd_status_free(core)) {
		dev_err(core->dev, "VCPU not free to send SLEEP_VPU cmd\n");
		return -EBUSY;
	}

	writel(0x1, av1e_reg(core, AV1E_CONTROL_REG_VCPU_CMD_BUSY_STATUS));
	writel(AV1E_HWIO_SLEEP_VPU_CMD, av1e_reg(core, AV1E_CMD_COMMON_COMMAND));
	av1e_vpu_host_int_req(core);

	ret = av1e_vpu_wait_cmd_done(core, "SLEEP_VPU");
	if (ret)
		return ret;

	if (!av1e_vpu_is_vpu_idle(core)) {
		dev_err(core->dev, "VPU not halted, cannot be power collapsed\n");
		return -EBUSY;
	}

	return av1e_vpu_soft_reset(core);
}

/*
 * Read interrupt status, clear the interrupt if raised. Called from the hard
 * IRQ handler. Exceptions return AV1E_VPU_IRQ_EXCEPTION so that the SFR is
 * dumped from the IRQ thread.
 */
u32 av1e_vpu_process_interrupt(struct av1e_core *core)
{
	u32 int_mask, int_status, int_reason, int_reason_cmd, int_reason_sfr;
	u32 irq = 0;

	int_mask = readl(av1e_reg(core, AV1E_TOP_AV1E_IRQ_MASK));
	int_status = readl(av1e_reg(core, AV1E_TOP_AV1E_IRQ_STATUS));
	int_reason = readl(av1e_reg(core, AV1E_CONTROL_REG_VPU_VINT_REASON));

	int_mask &= AV1E_TOP_AV1E_IRQ_MASK_WAVE6VPU_MASK_BMSK;
	int_status &= AV1E_TOP_AV1E_IRQ_STATUS_WAVE6VPU_IRQ_BMSK;
	int_reason_cmd = FIELD_GET(AV1E_CONTROL_REG_VPU_VINT_REASON_CMD_DONE_BMSK, int_reason);
	int_reason_sfr = FIELD_GET(AV1E_CONTROL_REG_VPU_VINT_REASON_VPU_INTR_EXCEPTION_BMSK,
				   int_reason);

	if (int_status & int_mask) {
		if (int_reason_cmd)
			irq |= AV1E_VPU_IRQ_CMD_DONE;
		if (int_reason_sfr)
			irq |= AV1E_VPU_IRQ_EXCEPTION;
		/* No reason: ack it so the line drops, and read the queues anyway */
		if (!irq) {
			dev_warn_ratelimited(core->dev, "VPU int with no reason\n");
			irq = AV1E_VPU_IRQ_CMD_DONE;
		}
	}

	if (irq) {
		/* VINT_REASON_CLR has the VINT_REASON layout */
		if (irq & AV1E_VPU_IRQ_EXCEPTION)
			writel(AV1E_CONTROL_REG_VPU_VINT_REASON_CLR_VPU_INTR_EXCEPTION_BMSK,
			       av1e_reg(core, AV1E_CONTROL_REG_VPU_VINT_REASON_CLR));
		av1e_vpu_int_clear(core);
		return irq;
	}

	if (!int_reason_cmd && !int_reason_sfr)
		return 0;

	/* Not raised by the VPU, a pending reason is kept for its own interrupt */
	dev_err_ratelimited(core->dev,
			    "unexpected TOP vs VPU int status 0x%x mask 0x%x reason 0x%x\n",
			    int_status, int_mask, int_reason);

	return 0;
}

/* Dump the SFR written by the firmware on an exception */
void av1e_vpu_handle_sfr(struct av1e_core *core)
{
	struct av1e_sfr_buffer_info *sfr = (void *)core->hfi.sfr_buffer.kva;

	if (!sfr)
		return;

	if (READ_ONCE(sfr->num_errors) > 0) {
		dev_err(core->dev, "firmware exception: error_type=%u PC=0x%x LR=0x%x\n",
			sfr->sfr_info[0].error_type, sfr->sfr_info[0].pc,
			sfr->sfr_info[0].lr);
	}

	/* Clear num_errors in the shared buffer */
	WRITE_ONCE(sfr->num_errors, 0);
}

/* Print n words, n a multiple of 8, eight to a line */
static void av1e_vpu_dump_words(struct av1e_core *core, const char *name,
				const u32 *v, u32 n)
{
	u32 i;

	for (i = 0; i < n; i += 8)
		dev_err(core->dev, "%s %02x: %08x %08x %08x %08x %08x %08x %08x %08x\n",
			name, i, v[i], v[i + 1], v[i + 2], v[i + 3],
			v[i + 4], v[i + 5], v[i + 6], v[i + 7]);
}

/*
 * Read a VCPU register through the processor debug window. The VCPU is not
 * halted for it.
 */
static u32 av1e_vpu_read_pdbg(struct av1e_core *core, u32 idx)
{
	writel(AV1E_CONTROL_REG_VPU_PDBG_IDX_READ_BMSK |
	       FIELD_PREP(AV1E_CONTROL_REG_VPU_PDBG_IDX_IDX_BMSK, idx),
	       av1e_reg(core, AV1E_CONTROL_REG_VPU_PDBG_IDX));

	return readl(av1e_reg(core, AV1E_CONTROL_REG_VPU_PDBG_RDATA));
}

/*
 * The host control block (it holds the current PC and LR at 0x4 and 0x8),
 * then the VCPU GPRs and control registers from the processor debug window.
 */
static void av1e_vpu_dump_vcpu(struct av1e_core *core)
{
	u32 regs[64], i;

	for (i = 0; i < ARRAY_SIZE(regs); i++)
		regs[i] = readl(av1e_reg(core, AV1E_WRAPPER_TOP_PS_AV1E_BASE + i * 4));
	av1e_vpu_dump_words(core, "host ctrl", regs, ARRAY_SIZE(regs));

	for (i = 0; i < AV1E_PDBG_NUM_GPRS; i++)
		regs[i] = av1e_vpu_read_pdbg(core, i);
	av1e_vpu_dump_words(core, "VCPU GPR", regs, AV1E_PDBG_NUM_GPRS);

	dev_err(core->dev,
		"VCPU CR0 %08x CR1 %08x ML %08x MH %08x LR %08x PC %08x SR %08x SSP %08x\n",
		av1e_vpu_read_pdbg(core, AV1E_PDBG_CR0), av1e_vpu_read_pdbg(core, AV1E_PDBG_CR1),
		av1e_vpu_read_pdbg(core, AV1E_PDBG_ML), av1e_vpu_read_pdbg(core, AV1E_PDBG_MH),
		av1e_vpu_read_pdbg(core, AV1E_PDBG_LR), av1e_vpu_read_pdbg(core, AV1E_PDBG_PC),
		av1e_vpu_read_pdbg(core, AV1E_PDBG_SR), av1e_vpu_read_pdbg(core, AV1E_PDBG_SSP));
}

/*
 * Indirect read of a VCORE register through the FIO window.
 */
static int av1e_vpu_read_fio_data(struct av1e_core *core, u32 addr, u32 *data)
{
	int ret;

	/* RW_FLAG clear for a read, FIO takes the VCORE-local offset */
	writel(addr & AV1E_CONTROL_REG_VPU_FIO_ADDR_FIO_ADDR_BMSK,
	       av1e_reg(core, AV1E_CONTROL_REG_VPU_FIO_ADDR));

	ret = av1e_vpu_wait_fio_ready(core);
	if (ret)
		return ret;

	*data = readl(av1e_reg(core, AV1E_CONTROL_REG_VPU_FIO_DATA));

	return 0;
}

/* VCORE entropy and VCE status, the raw register values are printed */
static void av1e_vpu_dump_vcore(struct av1e_core *core)
{
	static const u32 addrs[] = {
		AV1E_VCORE_ENTROPY_DBG_INFO_0,
		AV1E_VCORE_ENTROPY_DBG_INFO_1,
		AV1E_VCORE_VCE_CTL_STATUS,
		AV1E_VCORE_VCE_CTL_ERR_WARNING,
	};
	u32 data[ARRAY_SIZE(addrs)], i;

	/* A hung FIO bridge times out every read, give up at the first one */
	for (i = 0; i < ARRAY_SIZE(addrs); i++) {
		if (av1e_vpu_read_fio_data(core, addrs[i], &data[i])) {
			dev_err(core->dev, "FIO read of 0x%x timed out\n", addrs[i]);
			return;
		}
	}

	dev_err(core->dev, "VCORE ENTROPY_DBG_INFO %08x %08x VCE_CTL_STATUS %08x ERR_WARNING %08x\n",
		data[0], data[1], data[2], data[3]);
}

/* Dump the VCPU and VCORE state on a boot failure or a firmware fatal error */
void av1e_vpu_dump_status(struct av1e_core *core)
{
	av1e_vpu_dump_vcpu(core);
	av1e_vpu_dump_vcore(core);
}

/*
 * Bus vote, MMCX/MXC rails, OPP, AV1ECC core GDSC, then clocks. The block
 * registers are only accessible once all of these are on.
 */
int av1e_vpu_power_on(struct av1e_core *core)
{
	int ret;

	/* icc_bulk_set_bw() does not undo the paths it already set */
	ret = av1e_set_icc_bw(core);
	if (ret)
		goto err_unvote_icc;

	ret = av1e_enable_power_domains(core);
	if (ret)
		goto err_unvote_icc;

	ret = av1e_prepare_enable_clocks(core);
	if (ret)
		goto err_disable_power_domains;

	return 0;

err_disable_power_domains:
	av1e_disable_power_domains(core);
err_unvote_icc:
	av1e_unset_icc_bw(core);

	return ret;
}

/*
 * The ARES resets are pulsed with the clocks off so the next cold boot starts
 * clean.
 *
 * Without @reset, for a power collapse (runtime suspend), the block stays out
 * of reset: only the clocks and the GDSC are switched around SLEEP_VPU and the
 * warm boot.
 */
void av1e_vpu_power_off(struct av1e_core *core, bool reset)
{
	int ret;

	av1e_disable_unprepare_clocks(core);

	av1e_disable_power_domains(core);

	if (reset) {
		ret = av1e_reset_controller(core);
		if (ret)
			dev_err(core->dev, "reset on power off failed %d\n", ret);
	}

	av1e_unset_icc_bw(core);
}
