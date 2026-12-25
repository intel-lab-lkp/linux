// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/wait.h>

#include <soc/qcom/crm.h>

#define CREATE_TRACE_POINTS
#include "trace-crm.h"

#define MAX_NAME_LENGTH			20

/* Applicable for SW DRVs BW Registers */
#define PERF_OL_VALUE_BITS		0x7

/* Applicable for SW DRVs BW Registers */
#define BW_VOTE_VALID			BIT(29)
/* Applicable only for SW DRVs BW PT Registers */
#define BW_PT_VOTE_VALID		BIT(29)
#define BW_PT_VOTE_TRIGGER		BIT(0)
/* Applicable only for SW DRVs BW Registers */
#define BW_VOTE_RESP_REQ		BIT(31)

/* Set 1 to Enable IRQ for each VCD */
#define IRQ_ENABLE_BIT			BIT(0)
#define IRQ_CLEAR_BIT			BIT(0)

/* SW DRV has ACTIVE, SLEEP and WAKE PWR STATES */

#define MAX_SW_DRV_PWR_STATES		3
/* Time out for ACTIVE Only PWR STATE completion IRQ */
#define CRM_TIMEOUT_MS			msecs_to_jiffies(10000)

/*
 * Here's a high level overview of CESTA - Client State Aggregation
 *
 * - CESTA resource manager (CRM) is used for client side resource management.
 *   These local resources can be clocks or NoCs. A vote can be placed by DRVs
 *   (Direct Resource Voters) which can be either SW DRV or HW DRV.
 *
 * - Current driver supports placing votes via SW DRVs.
 *
 * - A resource vote can be placed by voting to VCD (Virtual Clock Domain) or
 *   Node (ND).
 *   Vote can be in the form of
 *   (1) performance operating level votes - Local clocks scaling
 *   (2) bandwidth votes - Local NoCs scaling (Camera / Display NoC)
 *   (3) bandwidth pass through votes - Global resource scaling (DDR)
 *   Not all CRM can vote via all three forms
 *
 * - The base crm address is the DRV register space used to place votes.
 *   Each VCD/ND/PT_ND has IRQ Status/Clear/Enable registers.
 *
 * - The config crm address provides the hardware configuration, including
 *   version, num_perf_ol_vcds, num_nds, num_nds_pt and the number of SW DRVs.
 *
 * Here's a picture:
 *
 *  +--------------------------------------------------------+
 *  | CRM                                                    |
 *  |                                                        |
 *  | +----------------------------------------------------+ |
 *  | | SW DRV0                                            | |
 *  | |                                                    | |
 *  | | +--------------------------------------------- --+ | |
 *  | | | PERF OL VCDs                                   | | |
 *  | | | +--------------------------------------------+ | | |
 *  | | | |VCD 0      |VCD 1      |....num_perf_ol_vcds| | | |
 *  | | | |-----------|--------------------------------| | | |
 *  | | | |IRQ STATUS |IRQ STATUS |... IRQ_STATUS      | | | |
 *  | | | |IRQ CLEAR  |IRQ CLEAR  |... IRQ CLEAR       | | | |
 *  | | | |IRQ ENABLE |IRQ ENABLE |... IRQ ENABLE      | | | |
 *  | | | +--------------------------------------------+ | | |
 *  | | |                                                | | |
 *  | | +------------------------------------------------+ | |
 *  | | | BW VOTE Nodes                                  | | |
 *  | | | +--------------------------------------------+ | | |
 *  | | | |Node 0     |Node 1     |....num_nds         | | | |
 *  | | | |-----------|--------------------------------| | | |
 *  | | | |IRQ STATUS |IRQ STATUS |... IRQ_STATUS      | | | |
 *  | | | |IRQ CLEAR  |IRQ CLEAR  |... IRQ CLEAR       | | | |
 *  | | | |IRQ ENABLE |IRQ ENABLE |... IRQ ENABLE      | | | |
 *  | | | +--------------------------------------------+ | | |
 *  | | |                                                | | |
 *  | | +------------------------------------------------+ | |
 *  | | | BW PT VOTE Nodes                               | | |
 *  | | | +--------------------------------------------+ | | |
 *  | | | |PT Node 0  |PT Node 1  |....num_nds_pt      | | | |
 *  | | | |-----------|--------------------------------| | | |
 *  | | | |IRQ STATUS                                  | | | |
 *  | | | |IRQ CLEAR                                   | | | |
 *  | | | |IRQ ENABLE                                  | | | |
 *  | | | +--------------------------------------------+ | | |
 *  | | |                                              | | | |
 *  | | +------------------------------------------------+ | |
 *  | |                       ......                       | |
 *  | +----------------------------------------------------+ |
 *  | |                                                    | |
 *  | +----------------------------------------------------+ |
 *  | | SW DRV1                                            | |
 *  | | (same as DRV0)                                     | |
 *  | +----------------------------------------------------+ |
 *  |                         ......                         |
 *  | +----------------------------------------------------+ |
 *  | |Configuration                                       | |
 *  | | +------------------------------------------------+ | |
 *  | | | |VERSION  | CFG 1            |CFG 2          | | | |
 *  | | | |---------|------------------|---------------| | | |
 *  | | | |Major    | num_perf_ol_vcds |num_nds        | | | |
 *  | | | |Minor    | num_nds_pt       |               | | | |
 *  | | | |         | num_sw_drvs      |               | | | |
 *  | | | +--------------------------------------------+ | | |
 *  | | +------------------------------------------------+ | |
 *  | +----------------------------------------------------+ |
 *  +--------------------------------------------------------+
 *
 */

 /**
  * enum crm_cfg - Configuration registers space description for CRM
  *
  * This enumeration is used for three registers (CRM_VERSION, CRM_CFG_PARAM_1
  * and CRM_CFG_PARAM_2) which are read only along with their bit meanings.
  * The CRM_ENABLE indicates if the CRM is setup and enabled by firmware to be
  * used. These are used during probe to setup DRVs.
  *
  * @CRM_VERSION:               Overall CRM version identifier.
  * @MAJOR_VERSION:             Major version number of the CRM module.
  * @MINOR_VERSION:             Minor version number of the CRM module.
  * @CRM_CFG_PARAM_1:           Configuration parameter 1.
  * @NUM_OF_NODES_PT:           Number of pass-through nodes.
  * @NUM_VCD_VOTED_BY_BW:       Number of VCDs voted by bandwidth.
  * @NUM_SW_DRVS:               Number of software drivers interacting with CRM.
  * @NUM_OF_RAILS:              Number of power rails managed by CRM.
  * @NUM_VCD_VOTED_BY_PERF_OL:   Number of VCDs voted by performance level.
  * @CRM_CFG_PARAM_2:           Configuration parameter 2.
  * @NUM_OF_NODES:              Total number of nodes managed by CRM.
  * @NUM_OF_PERF_LVL_PER_VCD:   Number of performance levels per VCD.
  * @CRM_ENABLE:                Flag to enable or disable CRM functionality.
  * @CFG_REG_MAX:               Maximum number of configuration registers.
  *                             Used as a boundary marker for array sizing.
  */
enum crm_cfg {
	CRM_VERSION,
	MAJOR_VERSION,
	MINOR_VERSION,
	CRM_CFG_PARAM_1,
	NUM_OF_NODES_PT,
	NUM_VCD_VOTED_BY_BW,
	NUM_SW_DRVS,
	NUM_OF_RAILS,
	NUM_VCD_VOTED_BY_PERF_OL,
	CRM_CFG_PARAM_2,
	NUM_OF_NODES,
	NUM_OF_PERF_LVL_PER_VCD,
	CRM_ENABLE,
	CFG_REG_MAX,
};

/**
 * enum crm_vcd_type - Types of VCD (Voltage/Clock Domain) requests
 *
 * This enumeration defines the various types of VCD (Voltage/Clock Domain)
 * requests that can be made by the CRM (Clock and Resource Manager) DRVs.
 * These types are used to categorize and handle different performance and
 * bandwidth-related requests.
 *
 * @PERF_OL_VCD:       Votes are placed interms of Performance operating levels.
 * @BW_VOTE_VCD:       Bandwidth votes for local resources.
 * @BW_PT_VOTE_VCD:    Bandwidth votes for global resources.
 * @MAX_VCD_TYPE:      Maximum number of VCD types. Not a valid type itself,
 *                     but used for bounds checking and array sizing.
 */
enum crm_vcd_type {
	PERF_OL_VCD,
	BW_VOTE_VCD,
	BW_PT_VOTE_VCD,
	MAX_VCD_TYPE,
};

/**
 * enum crm_client - CRM (Clock and Resource Manager) client register space
 *
 * This enumeration defines the various registers used by CRM clients.
 * They are used for managing driver base addresses, updating power state,
 * interrupt handling and other CRM-related operations.
 *
 * @DRV_BASE:              Base address register for the driver.
 * @DRV_DISTANCE:          Offset from the base to DRV registers.
 * @DRV_RESOURCE_DISTANCE: Distance between each VCD or ND resources.
 *
 * @PWR_ST0:               Power state register 0 for the driver.
 * @PWR_ST1:               Power state register 1 for the driver.
 * @PWR_ST2:               Power state register 2 for the driver.
 * @PWR_ST3:               Power state register 3 for the driver.
 * @PWR_ST4:               Power state register 4 for the driver.
 *
 * @IRQ_STATUS:            Interrupt status register for a VCD or ND.
 * @IRQ_CLEAR:             Interrupt clear register for a VCD or ND.
 * @IRQ_ENABLE:            Interrupt enable register for a VCD or ND.
 *
 * @CRMB_PT_TRIGGER:       Trigger register for CRM bandwidth/performance point.
 *
 * @CRM_CLIENT_REG_MAX:    Maximum number of CRM client register types. Used for
 *                         bounds checking and array sizing.
 */

enum crm_client {
	DRV_BASE,
	DRV_DISTANCE,
	DRV_RESOURCE_DISTANCE,
	ACTIVE_VOTE,
	SLEEP_VOTE,
	WAKE_VOTE,
	IRQ_STATUS,
	IRQ_CLEAR,
	IRQ_ENABLE,
	CRMB_PT_TRIGGER,
	CRM_CLIENT_REG_MAX,
};

/**
 * enum crm_capability - CRM capability types
 * @PERF_OL_VOTING_CAPABLE: Supports performance operating level (OL) voting
 * @BW_VOTING_CAPABLE: Indicates support for bandwidth (BW) voting
 * @BW_PT_VOTING_CAPABLE: Supports bandwidth pass-through (PT) voting
 *
 * These capabilities determine the types of resource management operations
 * that a CESTA Resource Manager instance can perform.
 */
enum crm_capability {
	PERF_OL_VOTING_CAPABLE,
	BW_VOTING_CAPABLE,
	BW_PT_VOTING_CAPABLE,
};

/**
 * enum crm_crmc - CRMC lookup table register layout
 * @CFG_RCGR_LUT: First CFG_RCGR entry, indexed by the public LUT selector
 * @PLL_L_VAL_LUT: First PLL L entry, indexed by the public LUT selector
 * @VCD_LUT_DISTANCE: Distance between VCD lookup tables
 * @PERF_LEVEL_LUT_DISTANCE: Distance between performance-level entries
 * @NUM_VCD_LUTS: Number of VCD lookup tables
 * @CRMC_REG_MAX: Number of CRMC register layout entries
 */
enum crm_crmc {
	CFG_RCGR_LUT = CRM_LUT_CFG_RCGR,
	PLL_L_VAL_LUT = CRM_LUT_PLL_L_VAL,
	VCD_LUT_DISTANCE = CRM_LUT_MAX_REGS,
	PERF_LEVEL_LUT_DISTANCE,
	NUM_VCD_LUTS,
	CRMC_REG_MAX,
};

/**
 * struct crm_desc: CRM register and capability description
 *
 * @crm_capability:		Supported performance-level and bandwidth votes
 * @cfg_regs:			Configuration registers, memory mapped.
 * @crmc_regs:			Clock lookup table register layout
 * @sw_drv_perf_ol_vcd_regs:	PERF_OL voting registers
 * @sw_drv_bw_vote_vcd_regs:	BW_VOTE voting registers
 * @sw_drv_bw_pt_vote_vcd_regs: BW_PT_VOTE voting registers
 */
struct crm_desc {
	u32 crm_capability;
	const u32 *cfg_regs;
	u32 crmc_regs[CRMC_REG_MAX];
	u32 sw_drv_perf_ol_vcd_regs[CRM_CLIENT_REG_MAX];
	u32 sw_drv_bw_vote_vcd_regs[CRM_CLIENT_REG_MAX];
	u32 sw_drv_bw_pt_vote_vcd_regs[CRM_CLIENT_REG_MAX];
};

/**
 * struct crm_soc_data - SoC-specific CRM configuration
 * @desc: Shared register and capability description
 * @sw_drv_ids: Software voter IDs managed by this driver
 * @num_sw_drvs: Number of entries in sw_drv_ids
 */
struct crm_soc_data {
	const struct crm_desc *desc;
	const u32 *sw_drv_ids;
	unsigned int num_sw_drvs;
};

/**
 * struct crm_sw_votes: SW DRV's ACTIVE_VOTEs in progress.
 * One per VCD.
 *
 * @cmd:                The ACTIVE_VOTE being sent to CRM.
 * @compl:              Wait for completion if the cmd->wait is set.
 *                      Applicable only for ACTIVE_VOTEs.
 * @in_progress:        Indicates if the cmd is in flight.
 * @wait:               Wait queue used to wait for @in_progress to be false.
 *                      This is needed because HW do not keep a record of new
 *                      requests issued until current one is completed.
 */
struct crm_sw_votes {
	struct crm_cmd cmd;
	struct completion compl;
	bool in_progress;
	wait_queue_head_t wait;
};

/**
 * struct crm_vcd: The Virtual Clock Domain's (VCDs) of the CRM.
 * One instance per VCD type (PERF_OL/ BW_VOTE/ BW_PT_VOTE).
 *
 * @num_pwr_states:     Number of pwr state that DRV VCD can vote for
 * @num_resources:      Number of VCD resources (for PERF_OL votes) OR
 *                      Number of Node resoureces (for BW votes)
 * @offsets:            Register offsets for DRV controller
 * @sw_votes:           Cache of SW DRV's ACTIVE_VOTEs
 */
struct crm_vcd {
	u32 num_pwr_states;
	u32 num_resources;
	const u32 *offsets;
	struct crm_sw_votes *sw_votes;
};

/**
 * struct crm_drv: The Direct Resource Voter (DRV) of the
 * CESTA Resource manager (CRM).
 *
 * @name:               Controller name
 * @base:               Base address of the CRM device
 * @drv_id:             DRV (Direct Resource Voter) number
 * @vcd:                VCDs in this DRV.
 * @lock:               Used to synchronize SW DRV's vote placement. Must
 *                      be acquired before modifying ACTIVE/SLEEP/WAKE votes
 * @irq:                Completion IRQ, Received for ACTIVE votes which gets
 *                      instant applied.
 * @initialized:        Whether DRV is initialized
 */
struct crm_drv {
	char name[MAX_NAME_LENGTH];
	void __iomem *base;
	u32 drv_id;
	struct crm_vcd vcd[MAX_VCD_TYPE];
	spinlock_t lock;
	int irq;
	bool initialized;
};

/**
 * struct crm_drv_top: Our representation of the top CRM device.
 *
 * @name:               CRM device name
 * @crm_enabled:        Indicates if CRM is enabled
 * @cfg:                Configuration address of the CRM device
 *                      Includes version and VCDs information
 * @base:               Base address of the CRM device
 * @crmc:               Clock lookup table registers
 * @crmc_size:          Size of the CRMC register region
 * @num_perf_levels:    Number of performance levels per VCD, including level zero
 * @sw_drvs:            Controller for each SW DRV
 * @num_sw_drvs:        Number of SW DRV controllers managed by this driver
 * @max_sw_drv:         Number of SW DRV controllers supported by hardware
 * @list:               CRM device added in crm_dev_list.
 * @desc:               CRM description
 * @dev:                CRM dev
 * @pdev:               CRM platform device
 */
struct crm_drv_top {
	char name[MAX_NAME_LENGTH];
	bool crm_enabled;
	void __iomem *cfg;
	void __iomem *base;
	void __iomem *crmc;
	resource_size_t crmc_size;
	u32 num_perf_levels;
	struct crm_drv *sw_drvs;
	int num_sw_drvs;
	int max_sw_drv;
	struct list_head list;
	const struct crm_desc *desc;
	struct device *dev;
	struct platform_device *pdev;
};

static inline void __iomem *crm_get_offset(const struct crm_drv *drv, u32 reg,
					   u32 ch, u32 vcd_type,
					   u32 resource_idx)
{
	const struct crm_vcd *vcd = &drv->vcd[vcd_type];
	u32 offset;

	offset = vcd->offsets[DRV_BASE] +
		 drv->drv_id * vcd->offsets[DRV_DISTANCE];
	offset += vcd->offsets[reg];
	offset += resource_idx * vcd->offsets[DRV_RESOURCE_DISTANCE];

	return drv->base + offset;
}

static struct crm_drv *get_crm_drv(const struct device *dev, u32 drv_id,
				   u32 capability)
{
	struct crm_drv_top *crm = NULL;
	int i;

	if (!dev)
		goto exit;

	crm = dev_get_drvdata(dev);
	if (IS_ERR_OR_NULL(crm) || !crm->crm_enabled)
		goto exit;

	if (!(crm->desc->crm_capability & BIT(capability)))
		goto exit;

	for (i = 0; i < crm->num_sw_drvs; i++) {
		if (drv_id == crm->sw_drvs[i].drv_id)
			return &crm->sw_drvs[i];
	}

exit:
	return ERR_PTR(-ENODEV);
}

static void crm_vote_completion(struct crm_sw_votes *votes)
{
	struct completion *compl = &votes->compl;

	votes->in_progress = false;
	complete(compl);
}

/**
 * crm_vote_complete_irq() - Vote completion interrupt handler for SW DRVs.
 * @irq: The IRQ number.
 * @p:   Pointer to "struct crm_drv".
 *
 * Called for ACTIVE_VOTE transfers (those are the only ones we enable the
 * IRQ for) when a transfer is done.
 *
 * Return: IRQ_HANDLED
 */
static irqreturn_t crm_vote_complete_irq(int irq, void *p)
{
	struct crm_drv_top *crm = p;
	struct crm_drv *drv;
	struct crm_vcd *vcd;
	struct crm_sw_votes *votes;
	unsigned long irq_status;
	int i, j, k, num_irq;
	void __iomem *addr;

	for (i = 0; i < crm->num_sw_drvs; i++) {
		drv = &crm->sw_drvs[i];
		if (!drv->initialized || drv->irq != irq)
			continue;

		spin_lock(&drv->lock);
		for (j = 0; j < MAX_VCD_TYPE; j++) {
			if (!(crm->desc->crm_capability & BIT(j)))
				continue;
			vcd = &drv->vcd[j];

			num_irq = j == BW_PT_VOTE_VCD ? 1 : vcd->num_resources;

			for (k = 0; k < num_irq; k++) {
				addr = crm_get_offset(drv, IRQ_STATUS, 0, j, k);
				irq_status = readl_relaxed(addr);
				if (!irq_status)
					continue;

				addr = crm_get_offset(drv, IRQ_CLEAR, 0, j, k);
				writel_relaxed(IRQ_CLEAR_BIT, addr);
				trace_crm_irq(drv->name, j, k, irq_status);

				votes = &vcd->sw_votes[k];
				if (WARN_ON_ONCE(!votes->in_progress))
					continue;

				if (votes->cmd.wait)
					crm_vote_completion(votes);
			}
		}
		spin_unlock(&drv->lock);
	}

	return IRQ_HANDLED;
}

/**
 * crm_send_cmd - Send a command to the CRM hardware
 * @drv: Pointer to the CRM driver structure
 * @vcd_type: Type of VCD (PERF_OL_VCD, BW_VOTE_VCD or BW_PT_VOTE_VCD)
 * @cmd: Pointer to the CRM structure containing command parameters
 * @pt_trigger: Boolean flag indicating whether this is a pass through command
 *
 * This function sends a command to the CRM hardware for the specified VCD type.
 * It assumes that the command has already been validated
 * (e.g., using crm_is_invalid_cmd()).
 *
 * May sleep.
 *
 * Return: 0 on success, negative error code on failure.
 */
static int crm_send_cmd(struct crm_drv *drv, u32 vcd_type,
			const struct crm_cmd *cmd, bool pt_trigger)
{
	struct crm_vcd *vcd = &drv->vcd[vcd_type];
	struct completion *compl = NULL;
	u32 time_left = CRM_TIMEOUT_MS;
	u32 data = cmd->data, irq_idx;
	void __iomem *addr;

	spin_lock_irq(&drv->lock);

	/* Note: Set BIT(31) for RESP_REQ */
	if (vcd_type == BW_VOTE_VCD && cmd->wait)
		data |= BW_VOTE_RESP_REQ;

	irq_idx = vcd_type == BW_PT_VOTE_VCD ? 0 : cmd->resource_idx;

	switch (cmd->pwr_state) {
	case CRM_ACTIVE_STATE:
		/* Wait forever for a previous request to complete */
		wait_event_lock_irq(vcd->sw_votes[irq_idx].wait,
				    !vcd->sw_votes[irq_idx].in_progress,
				    drv->lock);

		compl = &vcd->sw_votes[irq_idx].compl;
		init_completion(compl);
		memcpy(&vcd->sw_votes[irq_idx], cmd, sizeof(struct crm_cmd));
		vcd->sw_votes[irq_idx].in_progress = true;
		addr = crm_get_offset(drv, ACTIVE_VOTE, 0, vcd_type,
				      cmd->resource_idx);
		writel_relaxed(data, addr);
		break;
	case CRM_SLEEP_STATE:
		addr = crm_get_offset(drv, SLEEP_VOTE, 0, vcd_type,
				      cmd->resource_idx);
		writel_relaxed(data, addr);
		break;
	case CRM_WAKE_STATE:
		addr = crm_get_offset(drv, WAKE_VOTE, 0, vcd_type,
				      cmd->resource_idx);
		writel_relaxed(data, addr);
		break;
	}

	/* Set COMMIT to start aggregating votes */
	if (pt_trigger) {
		addr = crm_get_offset(drv, CRMB_PT_TRIGGER, 0, vcd_type, 0);
		writel_relaxed(BW_PT_VOTE_TRIGGER, addr);

		udelay(1);

		addr = crm_get_offset(drv, CRMB_PT_TRIGGER, 0, vcd_type, 0);
		writel_relaxed(0, addr);
	}

	spin_unlock_irq(&drv->lock);
	trace_crm_write_vcd_votes(drv->name, vcd_type, cmd->resource_idx,
				  cmd->pwr_state, data);

	if (compl && cmd->wait) {
		time_left = wait_for_completion_timeout(compl, CRM_TIMEOUT_MS);
		WARN_ON(!time_left);
		/* Unblock new requests for same VCD */
		wake_up(&vcd->sw_votes[irq_idx].wait);
	}

	return (time_left > 0) ? 0 : -ETIMEDOUT;
}

/**
 * crm_is_invalid_cmd - Validate a CRM command structure
 * @drv: Pointer to the CRM driver structure
 * @vcd_type: Type of VCD (Voltage/Clock Domain)
 * @cmd: Pointer to the CRM command structure
 *
 * This function checks whether the given CRM command is valid for the
 * specified VCD type. It performs the following validations:
 * - Ensures that the driver and command pointers are not NULL or erroneous.
 * - Checks that the power state index is within the valid range.
 * - Checks that the resource index is within the valid range.
 * - For BW_VOTE_VCD, ensures the BW_VOTE_VALID bit is set in the data field.
 * - For BW_PT_VOTE_VCD, ensures the BW_PT_VOTE_VALID data bit is set.
 * - For PERF_OL_VCD, ensures only valid bits are set in the data field.
 *
 * Return: true if the command is invalid, false otherwise.
 */
static bool crm_is_invalid_cmd(struct crm_drv *drv, u32 vcd_type,
			       const struct crm_cmd *cmd)
{
	struct crm_vcd *vcd;

	if (IS_ERR_OR_NULL(drv) || IS_ERR_OR_NULL(cmd))
		return true;

	vcd = &drv->vcd[vcd_type];

	if (cmd->pwr_state >= vcd->num_pwr_states)
		return true;
	else if (cmd->resource_idx >= vcd->num_resources)
		return true;
	else if (vcd_type == BW_VOTE_VCD && !(cmd->data & BW_VOTE_VALID))
		return true;
	else if (vcd_type == BW_PT_VOTE_VCD && !(cmd->data & BW_PT_VOTE_VALID))
		return true;
	else if (vcd_type == PERF_OL_VCD && (cmd->data & ~PERF_OL_VALUE_BITS))
		return true;

	return false;
}

/**
 * crm_write_perf_ol() - Write a perf ol vote for a resource
 * @dev:       The device making the request, dev->parent must be CRM device
 * @drv_id:    DRV ID for which the votes are sent
 * @cmd:       The CRM CMD
 *
 * Caches the votes for logging and immediately sends the votes for SW DRVs
 * if the @cmd have .wait set and is for ACTIVE_VOTE then waits for completion
 * IRQ before return. for SLEEP_VOTE and WAKE_VOTE no completion IRQ is sent
 * and they are triggered within HW during idle/awake scenarios.
 *
 * Return:
 * * 0			- Success
 * * -Error             - Error code
 */
int crm_write_perf_ol(const struct device *dev, u32 drv_id,
		      const struct crm_cmd *cmd)
{
	struct crm_drv *drv = get_crm_drv(dev, drv_id, PERF_OL_VOTING_CAPABLE);
	int ret;

	ret = crm_is_invalid_cmd(drv, PERF_OL_VCD, cmd);
	if (ret)
		return -EINVAL;

	return crm_send_cmd(drv, PERF_OL_VCD, cmd, false);
}
EXPORT_SYMBOL_GPL(crm_write_perf_ol);

/**
 * crm_write_bw_vote() - Write a bw vote for a resource
 * @dev:       The device making the request, dev->parent must be CRM device
 * @drv_id:    DRV ID for which the votes are sent
 * @cmd:       The CRM CMD
 *
 * Caches the votes for logging and immediately sends the votes for SW DRVs
 * if the @cmd have .wait set and is for ACTIVE_VOTE then waits for completion
 * IRQ before return. for SLEEP_VOTE and WAKE_VOTE no completion IRQ is sent
 * and they are triggered within HW during idle/awake scenarios.
 *
 * Return:
 * * 0			- Success
 * * -Error             - Error code
 */
int crm_write_bw_vote(const struct device *dev, u32 drv_id,
		      const struct crm_cmd *cmd)
{
	struct crm_drv *drv = get_crm_drv(dev, drv_id, BW_VOTING_CAPABLE);
	int ret;

	ret = crm_is_invalid_cmd(drv, BW_VOTE_VCD, cmd);
	if (ret)
		return -EINVAL;

	return crm_send_cmd(drv, BW_VOTE_VCD, cmd, false);
}
EXPORT_SYMBOL_GPL(crm_write_bw_vote);

/**
 * crm_write_bw_pt_vote() - Write a bw vote for a resource
 * @dev:       The device making the request, dev->parent must be CRM device
 * @drv_id:    DRV ID for which the votes are sent
 * @cmd:       The CRM CMD
 *
 * Caches the votes for logging and immediately sends the votes for SW DRVs
 * if the @cmd have .wait set and is for ACTIVE_VOTE then waits for completion
 * IRQ before return. For SLEEP_VOTE and WAKE_VOTE no completion IRQ is sent
 * and they are triggered within HW during idle/awake scenarios.
 *
 * Return:
 * * 0			- Success
 * * -Error             - Error code
 */
int crm_write_bw_pt_vote(const struct device *dev, u32 drv_id,
			 const struct crm_cmd *cmd)
{
	struct crm_drv *drv = get_crm_drv(dev, drv_id, BW_PT_VOTING_CAPABLE);
	int ret;

	ret = crm_is_invalid_cmd(drv, BW_PT_VOTE_VCD, cmd);
	if (ret)
		return -EINVAL;

	return crm_send_cmd(drv, BW_PT_VOTE_VCD, cmd, true);
}
EXPORT_SYMBOL_GPL(crm_write_bw_pt_vote);

/**
 * crm_get() - Get a crm handle from a device
 * @dev: Client device pointer
 *
 * Return: Handle to crm device on success, ERR_PTR() on failure
 */
struct device *crm_get(const struct device *dev)
{
	struct platform_device *pdev;
	struct crm_drv_top *crm;
	struct device_node *np;

	if (!dev || !dev->of_node)
		return ERR_PTR(-EINVAL);

	np = of_parse_phandle(dev->of_node, "qcom,crm", 0);
	if (!np)
		return ERR_PTR(-ENODEV);

	pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!pdev)
		return ERR_PTR(-EINVAL);

	crm = platform_get_drvdata(pdev);
	put_device(&pdev->dev);
	if (!crm)
		return ERR_PTR(-ENODEV);

	return crm->dev;
}
EXPORT_SYMBOL_GPL(crm_get);

/**
 * crm_read_lut() - Read a CRMC clock lookup table entry
 * @dev: CRM device returned by crm_get()
 * @vcd: Zero-based Virtual Clock Domain index
 * @level: Zero-based performance-level index
 * @reg: Register value to read from the entry
 *
 * The caller must keep the CRM device powered while reading the table.
 * The PLL register contains both the integer L and fractional alpha values.
 *
 * Return: Raw register value, or zero if the CRM is unavailable or the
 * arguments are invalid. Zero may also be a valid register value.
 */
u32 crm_read_lut(const struct device *dev, u32 vcd, u32 level,
		 enum crm_lut_reg reg)
{
	const u32 *crmc_regs;
	struct crm_drv_top *crm;
	u64 offset;

	if (IS_ERR_OR_NULL(dev))
		return 0;

	crm = dev_get_drvdata(dev);
	if (!crm || !crm->crm_enabled)
		return 0;

	crmc_regs = crm->desc->crmc_regs;
	if (vcd >= crmc_regs[NUM_VCD_LUTS] || level >= crm->num_perf_levels ||
	    (unsigned int)reg >= CRM_LUT_MAX_REGS)
		return 0;

	offset = (u64)vcd * crmc_regs[VCD_LUT_DISTANCE] +
		 (u64)level * crmc_regs[PERF_LEVEL_LUT_DISTANCE] + crmc_regs[reg];
	if (offset + sizeof(u32) > crm->crmc_size)
		return 0;

	return readl_relaxed(crm->crmc + offset);
}
EXPORT_SYMBOL_GPL(crm_read_lut);

static int crm_probe_get_irqs(struct crm_drv_top *crm)
{
	struct crm_drv *drvs = crm->sw_drvs;
	struct crm_vcd *vcd;
	int i, j, k, irq, ret;
	void __iomem *addr;
	char irq_name[MAX_NAME_LENGTH];

	/* Only SW DRVs have associated vote completion IRQ */
	for (i = 0; i < crm->num_sw_drvs; i++) {
		if (!crm->sw_drvs[i].initialized)
			continue;

		snprintf(irq_name, sizeof(irq_name), "drv-%u", drvs[i].drv_id);
		irq = platform_get_irq_byname(crm->pdev, irq_name);
		if (irq < 0)
			return irq;

		ret = devm_request_irq(crm->dev, irq, crm_vote_complete_irq,
				       IRQF_TRIGGER_RISING, drvs[i].name, crm);
		if (ret)
			return ret;

		drvs[i].irq = irq;

		/* Additionally allocate memory for sw_votes */
		for (j = 0; j < MAX_VCD_TYPE; j++) {
			if (!(crm->desc->crm_capability & BIT(j)))
				continue;

			vcd = &drvs[i].vcd[j];
			vcd->sw_votes = devm_kcalloc(crm->dev,
						     vcd->num_resources,
						     sizeof(*vcd->sw_votes),
						     GFP_KERNEL);
			if (!vcd->sw_votes)
				return -ENOMEM;

			/* Enable IRQs for all VCDs */
			for (k = 0; k < vcd->num_resources; k++) {
				init_waitqueue_head(&vcd->sw_votes[k].wait);
				addr = crm_get_offset(&drvs[i], IRQ_ENABLE,
						      0, j, k);
				writel_relaxed(IRQ_ENABLE_BIT, addr);
			}
		}
	}

	return 0;
}

static int crm_probe_set_vcd_caches(struct crm_drv_top *crm, u32 crm_cfg,
				    u32 crm_cfg_2)
{
	const struct crm_desc *desc = crm->desc;
	struct crm_vcd *vcd;
	struct crm_drv *drv;
	u32 num_perf_ol_vcds, num_nds, num_nds_pt;
	int i, j;

	num_perf_ol_vcds = field_get(desc->cfg_regs[NUM_VCD_VOTED_BY_PERF_OL],
				     crm_cfg);
	num_nds = field_get(desc->cfg_regs[NUM_OF_NODES], crm_cfg_2);
	num_nds_pt = field_get(desc->cfg_regs[NUM_OF_NODES_PT], crm_cfg);

	for (i = 0; i < crm->num_sw_drvs; i++) {
		drv = &crm->sw_drvs[i];

		if (!drv->initialized)
			continue;

		for (j = 0; j < MAX_VCD_TYPE; j++) {
			if (!(crm->desc->crm_capability & BIT(j)))
				continue;
			vcd = &drv->vcd[j];

			if (j == PERF_OL_VCD) {
				vcd->offsets = desc->sw_drv_perf_ol_vcd_regs;
				vcd->num_resources = num_perf_ol_vcds;
			} else if (j == BW_VOTE_VCD) {
				vcd->offsets = desc->sw_drv_bw_vote_vcd_regs;
				/* Each BW_VOTE_VCD can contain multiple NDs. */
				vcd->num_resources = num_nds;
			} else {
				vcd->offsets = desc->sw_drv_bw_pt_vote_vcd_regs;
				vcd->num_resources = num_nds_pt;
			}
			vcd->num_pwr_states = MAX_SW_DRV_PWR_STATES;
		}
	}

	return 0;
}

static struct crm_drv *crm_probe_get_drvs(struct crm_drv_top *crm,
					const u32 *sw_drv_ids)
{
	struct crm_drv *drvs;
	u32 id;
	int i;

	drvs = devm_kcalloc(crm->dev, crm->num_sw_drvs, sizeof(*drvs),
			    GFP_KERNEL);
	if (!drvs)
		return ERR_PTR(-ENOMEM);

	for (i = 0; i < crm->num_sw_drvs; i++) {
		id = sw_drv_ids[i];
		if (id >= crm->max_sw_drv) {
			dev_err(crm->dev, "Invalid software voter ID %u\n", id);
			return ERR_PTR(-EINVAL);
		}

		scnprintf(drvs[i].name, sizeof(drvs[i].name), "%s_sw_drv_%u",
			  crm->name, id);
		spin_lock_init(&drvs[i].lock);
		drvs[i].drv_id = id;
		drvs[i].base = crm->base;
		drvs[i].initialized = true;
	}

	return drvs;
}

static int crm_probe_drvs(struct crm_drv_top *crm,
			  const struct crm_soc_data *data)
{
	const u32 *cfg_regs = crm->desc->cfg_regs;
	u32 crm_ver, major_ver, minor_ver;
	u32 crm_cfg, crm_cfg_2;

	crm_ver = readl_relaxed(crm->cfg + cfg_regs[CRM_VERSION]);
	major_ver = field_get(cfg_regs[MAJOR_VERSION], crm_ver);
	minor_ver = field_get(cfg_regs[MINOR_VERSION], crm_ver);
	dev_info(crm->dev, "CRM %s version major=%u minor=%u\n", crm->name,
		 major_ver, minor_ver);

	crm_cfg = readl_relaxed(crm->cfg + cfg_regs[CRM_CFG_PARAM_1]);
	crm->max_sw_drv = field_get(cfg_regs[NUM_SW_DRVS], crm_cfg);

	crm->num_sw_drvs = data->num_sw_drvs;
	if (!crm->num_sw_drvs || crm->num_sw_drvs > crm->max_sw_drv)
		return -EINVAL;

	crm->sw_drvs = crm_probe_get_drvs(crm, data->sw_drv_ids);
	if (IS_ERR(crm->sw_drvs))
		return PTR_ERR(crm->sw_drvs);

	crm_cfg_2 = readl_relaxed(crm->cfg + cfg_regs[CRM_CFG_PARAM_2]);
	crm->num_perf_levels = field_get(cfg_regs[NUM_OF_PERF_LVL_PER_VCD],
					crm_cfg_2);

	return crm_probe_set_vcd_caches(crm, crm_cfg, crm_cfg_2);
}

static const u32 crm_v2_cfg[] = {
	[CRM_VERSION]			= 0x0,
	[MAJOR_VERSION]			= GENMASK(23, 16),
	[MINOR_VERSION]			= GENMASK(15, 8),
	[CRM_CFG_PARAM_1]		= 0x4,
	[NUM_OF_NODES_PT]		= GENMASK(31, 27),
	[NUM_VCD_VOTED_BY_BW]		= GENMASK(26, 24),
	[NUM_SW_DRVS]			= GENMASK(23, 20),
	[NUM_OF_RAILS]			= GENMASK(15, 12),
	[NUM_VCD_VOTED_BY_PERF_OL]	= GENMASK(11, 8),
	[CRM_CFG_PARAM_2]		= 0x8,
	[NUM_OF_NODES]			= GENMASK(30, 26),
	[NUM_OF_PERF_LVL_PER_VCD]	= GENMASK(3, 0),
	[CRM_ENABLE]			= 0xc,
};

static const struct crm_desc disp_crm_desc_v2 = {
	.crm_capability = BIT(PERF_OL_VOTING_CAPABLE) | BIT(BW_VOTING_CAPABLE) |
			  BIT(BW_PT_VOTING_CAPABLE),
	.cfg_regs = crm_v2_cfg,
	.crmc_regs = {
		[CFG_RCGR_LUT]			 = 0xd8,
		[PLL_L_VAL_LUT]			 = 0xdc,
		[VCD_LUT_DISTANCE]		 = 0x268,
		[PERF_LEVEL_LUT_DISTANCE]	 = 0x28,
		[NUM_VCD_LUTS]			 = 2,
	},
	.sw_drv_perf_ol_vcd_regs = {
		[DRV_BASE]			 = 0xe0,
		[DRV_DISTANCE]			 = 0x1000,
		[DRV_RESOURCE_DISTANCE]		 = 0x20,
		[ACTIVE_VOTE]			 = 0x0,
		[SLEEP_VOTE]			 = 0x4,
		[WAKE_VOTE]			 = 0x8,
		[IRQ_STATUS]			 = 0x10,
		[IRQ_CLEAR]			 = 0x14,
		[IRQ_ENABLE]			 = 0x18,
	},
	.sw_drv_bw_vote_vcd_regs = {
		[DRV_BASE]			 = 0xe0,
		[DRV_DISTANCE]			 = 0x1000,
		[DRV_RESOURCE_DISTANCE]		 = 0x10,
		[ACTIVE_VOTE]			 = 0x20,
		[SLEEP_VOTE]			 = 0x24,
		[WAKE_VOTE]			 = 0x28,
		[IRQ_STATUS]			 = 0x90,
		[IRQ_CLEAR]			 = 0x94,
		[IRQ_ENABLE]			 = 0x98,
	},
	.sw_drv_bw_pt_vote_vcd_regs = {
		[DRV_BASE]			 = 0xe0,
		[DRV_DISTANCE]			 = 0x1000,
		[DRV_RESOURCE_DISTANCE]		 = 0x10,
		[ACTIVE_VOTE]			 = 0x30,
		[SLEEP_VOTE]			 = 0x34,
		[WAKE_VOTE]			 = 0x38,
		[IRQ_STATUS]			 = 0xa0,
		[IRQ_CLEAR]			 = 0xa4,
		[IRQ_ENABLE]			 = 0xa8,
		[CRMB_PT_TRIGGER]		 = 0x100,
	},
};

static const u32 sm8750_disp_crm_sw_drv_ids[] = { 0, 2, 3 };

static const struct crm_soc_data sm8750_disp_crm_data = {
	.desc = &disp_crm_desc_v2,
	.sw_drv_ids = sm8750_disp_crm_sw_drv_ids,
	.num_sw_drvs = ARRAY_SIZE(sm8750_disp_crm_sw_drv_ids),
};

static const struct of_device_id crm_target_match[] = {
	{ .compatible = "qcom,sm8750-disp-crm", .data = &sm8750_disp_crm_data },
	{ }
};

static int crm_probe(struct platform_device *pdev)
{
	const struct of_device_id *match;
	const struct crm_soc_data *data;
	struct crm_drv_top *crm;
	struct resource *res;
	int ret;

	match = of_match_device(crm_target_match, &pdev->dev);
	if (!match)
		return -ENODEV;
	data = match->data;

	crm = devm_kzalloc(&pdev->dev, sizeof(*crm), GFP_KERNEL);
	if (!crm)
		return -ENOMEM;

	crm->desc = data->desc;

	crm->pdev = pdev;
	crm->dev = &pdev->dev;
	scnprintf(crm->name, sizeof(crm->name), "%s", dev_name(&pdev->dev));

	crm->base = devm_platform_get_and_ioremap_resource(pdev, 0, NULL);
	if (IS_ERR(crm->base))
		return PTR_ERR(crm->base);

	crm->crmc = devm_platform_get_and_ioremap_resource(pdev, 1, &res);
	if (IS_ERR(crm->crmc))
		return PTR_ERR(crm->crmc);
	crm->crmc_size = resource_size(res);

	crm->cfg = devm_platform_get_and_ioremap_resource(pdev, 2, NULL);
	if (IS_ERR(crm->cfg))
		return PTR_ERR(crm->cfg);

	if (pdev->dev.pm_domain) {
		ret = devm_pm_runtime_enable(&pdev->dev);
		if (ret)
			return ret;

		ret = pm_runtime_resume_and_get(&pdev->dev);
		if (ret)
			return ret;
	}

	crm->crm_enabled = readl_relaxed(crm->cfg +
					crm->desc->cfg_regs[CRM_ENABLE]);
	if (!crm->crm_enabled) {
		dev_dbg(crm->dev, "CRM disabled by firmware\n");
		ret = -ENODEV;
		goto exit;
	}

	ret = crm_probe_drvs(crm, data);
	if (ret)
		goto exit;

	ret = crm_probe_get_irqs(crm);
	if (ret)
		goto exit;

	dev_set_drvdata(&pdev->dev, crm);
exit:
	if (pdev->dev.pm_domain)
		pm_runtime_put(&pdev->dev);

	return ret;
}

static const struct of_device_id crm_drv_match[] = {
	{ .compatible = "qcom,crm" },
	{ }
};
MODULE_DEVICE_TABLE(of, crm_drv_match);

static struct platform_driver crm_driver = {
	.probe = crm_probe,
	.driver = {
		  .name = "crm",
		  .of_match_table = crm_drv_match,
		  .suppress_bind_attrs = true,
	},
};
module_platform_driver(crm_driver);

MODULE_DESCRIPTION("QTI CRM driver");
MODULE_LICENSE("GPL");
