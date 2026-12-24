/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * Copyright (c) 2019 Corigine Inc.
 * Copyright (c) 2021-2026 Axiado Corporation.
 */

#ifndef CRG_UDC_H
#define CRG_UDC_H

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/scatterlist.h>
#include <linux/types.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include <linux/usb/ch9.h>
#include <linux/usb/gadget.h>

#define CRG_UCCR_OFFSET 0x2400
#define CRG_UICR_OFFSET 0x2500
#define CRG_UICR_STRIDE 0x20

/* Corigine USB 3.1 device core register layout. */
struct crg_uccr {
	u32 capability;
	u32 resv0[3];

	u32 config0;
	u32 config1;
	u32 resv1[2];

	u32 control;
	u32 status;
	u32 dcbaplo;
	u32 dcbaphi;
	u32 portsc;
	u32 u3portpmsc;
	u32 u2portpmsc;
	u32 u3portli;

	u32 doorbell;
	u32 mfindex;
	u32 ptmctrl;
	u32 resv3[5];

	u32 ep_enable;
	u32 ep_running;
	u32 resv4[2];

	u32 cmd_param0;
	u32 cmd_param1;
	u32 cmd_control;
	u32 resv5[1];

	u32 odb_capability;
	u32 resv6[3];
	u32 odb_config[8];

	u32 debug0;
};

struct crg_uicr {
	u32 iman;
	u32 imod;
	u32 erstsz;
	u32 resv0;

	u32 erstbalo;
	u32 erstbahi;
	u32 erdplo;
	u32 erdphi;
};

/* config0/config1 registers */
#define CRG_U3DC_CFG0_MAXSPEED_MASK GENMASK(3, 0)
#define CRG_U3DC_CFG0_MAXSPEED_FS 1
#define CRG_U3DC_CFG0_MAXSPEED_HS 3
#define CRG_U3DC_CFG0_MAXSPEED_SS 4

#define CRG_U3DC_CFG1_CSC_EVENT_EN BIT(0)
#define CRG_U3DC_CFG1_PEC_EVENT_EN BIT(1)
#define CRG_U3DC_CFG1_PPC_EVENT_EN BIT(3)
#define CRG_U3DC_CFG1_PRC_EVENT_EN BIT(4)
#define CRG_U3DC_CFG1_PLC_EVENT_EN BIT(5)
#define CRG_U3DC_CFG1_CEC_EVENT_EN BIT(6)

#define CRG_U3DC_CFG1_SETUP_EVENT_EN BIT(16)

/* control register */
#define CRG_U3DC_CTRL_RUN BIT(0)
#define CRG_U3DC_CTRL_SWRST BIT(1)
#define CRG_U3DC_CTRL_INT_EN BIT(2)
#define CRG_U3DC_CTRL_SYSERR_EN BIT(3)
#define CRG_U3DC_CTRL_IRQ_MASK (CRG_U3DC_CTRL_INT_EN | CRG_U3DC_CTRL_SYSERR_EN)

/* status register */
#define CRG_U3DC_STATUS_DEV_CTRL_HALT BIT(0)
#define CRG_U3DC_STATUS_SYS_ERR BIT(2)
#define CRG_U3DC_STATUS_EINT BIT(3)

/* portsc register */
#define CRG_U3DC_PORTSC_CCS BIT(0)
#define CRG_U3DC_PORTSC_PED BIT(1)
#define CRG_U3DC_PORTSC_PP BIT(3)
#define CRG_U3DC_PORTSC_PR BIT(4)
#define CRG_U3DC_PORTSC_PLS_MASK GENMASK(8, 5)
#define CRG_U3DC_PORTSC_PLS_U3 3

#define CRG_U3DC_PORTSC_SPEED_MASK GENMASK(13, 10)
#define CRG_U3DC_PORTSC_SPEED_FS 0x1
#define CRG_U3DC_PORTSC_SPEED_LS 0x2
#define CRG_U3DC_PORTSC_SPEED_HS 0x3
#define CRG_U3DC_PORTSC_SPEED_SS 0x4
#define CRG_U3DC_PORTSC_SPEED_SSP 0x5

#define CRG_U3DC_PORTSC_LWS BIT(16)
#define CRG_U3DC_PORTSC_CSC BIT(17)
#define CRG_U3DC_PORTSC_PEC BIT(18)
#define CRG_U3DC_PORTSC_PPC BIT(20)
#define CRG_U3DC_PORTSC_PRC BIT(21)
#define CRG_U3DC_PORTSC_PLC BIT(22)
#define CRG_U3DC_PORTSC_CEC BIT(23)

#define CRG_U3DC_PORTSC_W1C_MASK                                           \
	(CRG_U3DC_PORTSC_CSC | CRG_U3DC_PORTSC_PEC | CRG_U3DC_PORTSC_PPC | \
	 CRG_U3DC_PORTSC_PRC | CRG_U3DC_PORTSC_PLC | CRG_U3DC_PORTSC_CEC)

/* mfindex register */
#define CRG_U3DC_MFINDEX_FRAME_MASK GENMASK(17, 7)

/* ptmctrl register */
#define CRG_U3DC_PTMCTRL_ISOCH_DELAY_MASK GENMASK(13, 0)

/* u3portpmsc */
#define CRG_U3DC_U3PORTPM_U1TMOUT_MASK GENMASK(7, 0)
#define CRG_U3DC_U3PORTPM_U2TMOUT_MASK GENMASK(15, 8)
#define CRG_U3DC_U3PORTPM_U1IEN BIT(20)
#define CRG_U3DC_U3PORTPM_U2IEN BIT(21)

/* u2portpmsc */
#define CRG_U3DC_U2PORTPM_TM_MASK GENMASK(31, 28)

/* doorbell register */
#define CRG_U3DC_DB_TARGET_MASK GENMASK(4, 0)

/* command control register */
#define CRG_U3DC_CMD_CTRL_ACTIVE BIT(0)
#define CRG_U3DC_CMD_CTRL_TYPE_MASK GENMASK(7, 4)
#define CRG_U3DC_CMD_CTRL_STATUS_MASK GENMASK(19, 16)

/* interrupt register / IMAN bits */
#define CRG_U3DC_IMAN_INT_PEND BIT(0)
#define CRG_U3DC_IMAN_INT_EN BIT(1)

/* erdp bits */
#define CRG_U3DC_ERDPLO_EHB BIT(3)

/* command parameters: init EP0 */
#define CRG_CMD0_0_DQPTRLO_MASK GENMASK(31, 4)
#define CRG_CMD0_0_DCS_MASK BIT(0)

/* command parameters: update EP0 */
#define CRG_CMD1_0_MPS_MASK GENMASK(31, 16)

/* command parameters: set address */
#define CRG_CMD2_0_DEV_ADDR_MASK GENMASK(7, 0)

#define CRG_UDC_MODE_REG 0x20fc
#define CRG_UDC_ROLE_DEVICE 0x1

#define CRG_UDC_VENDOR_REG 0x210c
#define CRG_UDC_VBUS_DETECT BIT(26)

/*
 * Device-visible data structures. The controller reads and writes these
 * over DMA, so the layouts and field encodings below are fixed by the
 * hardware in the same way as the register definitions above.
 */

/* Transfer and event TRB types */
enum crg_trb_type {
	TRB_TYPE_RSVD = 0,
	TRB_TYPE_XFER_NORMAL,
	TRB_TYPE_RSVD2,
	TRB_TYPE_XFER_DATA_STAGE,
	TRB_TYPE_XFER_STATUS_STAGE,
	TRB_TYPE_XFER_DATA_ISOCH,
	TRB_TYPE_LINK,
	TRB_TYPE_RSVD7,
	TRB_TYPE_NO_OP,

	TRB_TYPE_EVT_TRANSFER = 32,
	TRB_TYPE_EVT_CMD_COMPLETION = 33,
	TRB_TYPE_EVT_PORT_STATUS_CHANGE = 34,
	TRB_TYPE_EVT_MFINDEX_WRAP = 39,
	TRB_TYPE_EVT_SETUP_PKT = 40,
};

/* Event TRB completion codes */
enum crg_trb_cmpl_code {
	CMPL_CODE_INVALID = 0,
	CMPL_CODE_SUCCESS,
	CMPL_CODE_DATA_BUFFER_ERR,
	CMPL_CODE_BABBLE_DETECTED_ERR,
	CMPL_CODE_USB_TRANS_ERR,
	CMPL_CODE_TRB_ERR,
	CMPL_CODE_TRB_STALL,
	CMPL_CODE_INVALID_STREAM_TYPE_ERR = 10,
	CMPL_CODE_SHORT_PKT = 13,
	CMPL_CODE_RING_UNDERRUN,
	CMPL_CODE_RING_OVERRUN,
	CMPL_CODE_EVENT_RING_FULL_ERR = 21,
	CMPL_CODE_MISSED_SERVICE_ERR = 23,
	CMPL_CODE_STOPPED = 26,
	CMPL_CODE_STOPPED_LENGTH_INVALID = 27,
	CMPL_CODE_ISOCH_BUFFER_OVERRUN = 31,

	CMPL_CODE_PROTOCOL_STALL = 192,
	CMPL_CODE_SETUP_TAG_MISMATCH = 193,
	CMPL_CODE_HALTED = 194,
	CMPL_CODE_HALTED_LENGTH_INVALID = 195,
	CMPL_CODE_DISABLED = 196,
	CMPL_CODE_DISABLED_LENGTH_INVALID = 197,
};

/* Endpoint type encoding in the endpoint context */
enum crg_ep_type {
	EP_TYPE_INVALID = 0,
	EP_TYPE_ISOCH_OUTBOUND,
	EP_TYPE_BULK_OUTBOUND,
	EP_TYPE_INTR_OUTBOUND,
	EP_TYPE_INVALID2,
	EP_TYPE_ISOCH_INBOUND,
	EP_TYPE_BULK_INBOUND,
	EP_TYPE_INTR_INBOUND,
};

/* crg_transfer_trb dw2 fields */
#define TRB_TRANSFER_LEN_MASK GENMASK(16, 0)
#define TRB_TD_SIZE_MASK GENMASK(21, 17)

/* crg_transfer_trb dw3 fields */
#define TRB_CYCLE_BIT_MASK BIT(0)
#define TRB_LINK_TOGGLE_CYCLE_MASK BIT(1)
#define TRB_INTR_ON_SHORT_PKT_MASK BIT(2)
#define TRB_CHAIN_BIT_MASK BIT(4)
#define TRB_INTR_ON_COMPLETION_MASK BIT(5)
#define TRB_APPEND_ZLP_MASK BIT(7)
#define TRB_TYPE_MASK GENMASK(15, 10)
#define DATA_STAGE_TRB_DIR_MASK BIT(16)
#define TRB_SETUP_TAG_MASK GENMASK(18, 17)
#define STATUS_STAGE_TRB_STALL_MASK BIT(19)
#define STATUS_STAGE_TRB_SET_ADDR_MASK BIT(20)
#define ISOC_TRB_SIA_MASK BIT(31)

struct crg_transfer_trb {
	__le32 dw0;
	__le32 dw1;
	__le32 dw2;
	__le32 dw3;
};

/* crg_event_trb dw2 fields */
#define EVE_TRB_TRAN_LEN_MASK GENMASK(16, 0)
#define EVE_TRB_COMPL_CODE_MASK GENMASK(31, 24)

/* crg_event_trb dw3 fields */
#define EVE_TRB_CYCLE_BIT_MASK BIT(0)
#define EVE_TRB_TYPE_MASK GENMASK(15, 10)
#define EVE_TRB_ENDPOINT_ID_MASK GENMASK(20, 16)
#define EVE_TRB_SETUP_TAG_MASK GENMASK(22, 21)

struct crg_event_trb {
	__le32 dw0;
	__le32 dw1;
	__le32 dw2;
	__le32 dw3;
};

/* crg_ep_cx dw0 fields */
#define EP_CX_LOGICAL_EP_NUM_MASK GENMASK(6, 3)
#define EP_CX_INTERVAL_MASK GENMASK(23, 16)

/* crg_ep_cx dw1 fields */
#define EP_CX_EP_TYPE_MASK GENMASK(5, 3)
#define EP_CX_MAX_BURST_SIZE_MASK GENMASK(15, 8)
#define EP_CX_MAX_PACKET_SIZE_MASK GENMASK(31, 16)

/* crg_ep_cx dw2 fields */
#define EP_CX_DEQ_CYC_STATE_MASK BIT(0)
#define EP_CX_TR_DQPT_LO_MASK GENMASK(31, 4)

struct crg_ep_cx {
	__le32 dw0;
	__le32 dw1;
	__le32 dw2;
	__le32 dw3;
};

struct crg_erst {
	/* 64-bit event ring segment address */
	__le32 seg_addr_lo;
	__le32 seg_addr_hi;
	__le32 seg_size;
	/* Set to zero */
	__le32 rsvd;
};

/* command type */
enum crg_cmd_type {
	CRG_CMD_INIT_EP0 = 0,
	CRG_CMD_UPDATE_EP0_CFG = 1,
	CRG_CMD_SET_ADDR = 2,
	CRG_CMD_SEND_DEV_NOTIFICATION = 3,
	CRG_CMD_CONFIG_EP = 4,
	CRG_CMD_SET_HALT = 5,
	CRG_CMD_CLEAR_HALT = 6,
	CRG_CMD_RESET_SEQNUM = 7,
	CRG_CMD_STOP_EP = 8,
	CRG_CMD_SET_TR_DQPTR = 9,
	CRG_CMD_FORCE_FLOW_CONTROL = 10,
	CRG_CMD_REQ_LDM_EXCHANGE = 11,
};

#define CRG_MAX_PACKET_SIZE 1024

#define CRG_ERST_SIZE 1
#define CRG_EVENT_RING_SIZE 256
#define CRG_NUM_EP_CX 32

/*
 * Cap on events drained per udc_lock acquisition in crg_udc_process_event_ring().
 * Event handlers may poll commands with udc_lock held. Limit the time
 * spent with local IRQs disabled when events keep arriving.
 */
#define CRG_EVENT_RING_BATCH 32

#define CRG_UDC_TRB_MAX_BUFFER_SIZE 65536
#define CRG_UDC_CONTROL_EP_TD_RING_SIZE 16
#define CRG_UDC_BULK_EP_TD_RING_SIZE 1024
/* Leave room for a 32-TRB isochronous TD, the Link TRB and an empty slot. */
#define CRG_UDC_ISOC_EP_TD_RING_SIZE 64
#define CRG_UDC_INT_EP_TD_RING_SIZE 8

#define CRG_UDC_U1_TIMEOUT_VAL 0x70
#define CRG_UDC_U2_TIMEOUT_VAL 0x70

enum crg_ep_state {
	EP_STATE_DISABLED = 0,
	EP_STATE_RUNNING = 1,
	EP_STATE_HALTED = 2,
	EP_STATE_STOPPED = 3
};

/* control-transfer setup state machine */
enum crg_setup_status {
	WAIT_FOR_SETUP = 0,
	SETUP_PKT_PROCESS_IN_PROGRESS,
	DATA_STAGE_XFER,
	DATA_STAGE_RECV,
	STATUS_STAGE_XFER,
	STATUS_STAGE_RECV,
};

struct crg_buffer_info {
	void *cpu_addr;
	dma_addr_t dma_addr;
	u32 len;
};

/* Reuse a coherent buffer across controller reinitialization. */
static inline int crg_udc_get_buffer(struct device *dev,
				     struct crg_buffer_info *buf, u32 len)
{
	dma_addr_t dma;

	if (!buf->cpu_addr) {
		buf->cpu_addr = dma_alloc_coherent(dev, len, &dma, GFP_ATOMIC);
		if (!buf->cpu_addr)
			return -ENOMEM;
		buf->dma_addr = dma;
	}
	buf->len = len;
	return 0;
}

/* The caller must have stopped DMA or not yet published this buffer. */
static inline void crg_udc_put_buffer(struct device *dev,
				      struct crg_buffer_info *buf)
{
	dma_free_coherent(dev, buf->len, buf->cpu_addr, buf->dma_addr);
	*buf = (struct crg_buffer_info){ .dma_addr = DMA_MAPPING_ERROR };
}

struct crg_sel_value {
	u16 u2_pel_value;
	u16 u2_sel_value;
	u8 u1_pel_value;
	u8 u1_sel_value;
};

/* May outlive the request if hardware still owns its DMA addresses. */
struct crg_udc_bounce {
	struct list_head quarantine;
	struct list_head pages;
	struct sg_table sgt;
	void *buf;
	dma_addr_t dma;
	size_t len;
	enum dma_data_direction dir;
	bool mapped;
};

struct crg_udc_request {
	struct usb_request usb_req;
	/* Protected by udc_lock, including nested completions after requeue. */
	unsigned int givebacks;
	bool free_pending;
	bool mapping;
	struct list_head queue;
	struct crg_udc_bounce *bounce;
	struct scatterlist *sg;
	unsigned int sg_index;
	u32 sg_offset;
	u64 buff_len_left;
	u32 trbs_needed;
	struct crg_transfer_trb *first_trb;
	struct crg_transfer_trb *last_trb;
	/* Bytes queued in TDs that completed before the current TD. */
	u32 td_start_offset;
	bool all_trbs_queued;
	/* A TD has been published and its completion event is outstanding. */
	bool td_pending;
	/* A missed service event awaits the final IOC of this TD. */
	bool missed_service;
	/* Hardware passed this TD, but its completion is still pending. */
	bool cancel_pending;
};

struct crg_udc_ep {
	struct usb_ep usb_ep;

	struct crg_buffer_info tran_ring_alloc;
	struct crg_buffer_info tran_ring_info;
	struct crg_transfer_trb *first_trb;
	struct crg_transfer_trb *last_trb;

	struct crg_transfer_trb *enq_pt;
	struct crg_transfer_trb *deq_pt;
	u8 pcs;

	char name[10];
	u8 dci;
	struct list_head queue;
	const struct usb_endpoint_descriptor *desc;
	const struct usb_ss_ep_comp_descriptor *comp_desc;
	bool tran_ring_full;
	/* HALT/STOP did not confirm DMA stopped; keep requests mapped. */
	bool halt_failed;
	/* Old data-endpoint DMA stop is unconfirmed; no enable or unhalt. */
	bool disable_failed;
	/* A reported DMA-stop error still needs a successful public disable. */
	bool disable_error_pending;
	/* STOP_EP completed; giveback callbacks may queue without publishing
	 * TRBs until the owner of the pause resumes the endpoint.
	 */
	bool dequeue_paused;
	/* Active drains, including nested disable, protected by udc_lock. */
	unsigned int nuking;
	/* Retire internal drains only on successful new configuration. */
	u32 drain_epoch;
	/* Public disables in progress, including their unlocked givebacks. */
	unsigned int disable_depth;
	/* Earliest data request that may need more TRBs, under udc_lock. */
	struct crg_udc_request *pending;
	u32 generation;
	/* Event dequeue counter that must be reached before reusing TRBs. */
	u32 trb_reuse_after;
	struct crg_gadget_dev *crg_udc;

	/* Hardware state under udc_lock; usb_ep.enabled belongs to the core. */
	enum crg_ep_state ep_state;

	bool wedge;
};

#define CRG_RING_NUM 1

struct crg_udc_event {
	struct crg_buffer_info erst;
	struct crg_buffer_info event_ring;
	struct crg_event_trb *evt_dq_pt;
	/* Changed on every ring reinitialization under udc_lock. */
	u32 generation;
	u32 dequeued;
	u8 ccs;
	struct crg_event_trb *evt_seg0_last_trb;
};

enum crg_ep0_state {
	EP0_STATE_IDLE = 0,
	EP0_STATE_ABORTING,
	EP0_STATE_ERROR,
};

struct crg_gadget_dev {
	void __iomem *mmio_virt_base;
	struct crg_uccr __iomem *uccr;
	struct crg_uicr __iomem *uicr[CRG_RING_NUM];

	/* udc_lock device lock */
	spinlock_t udc_lock;
	/* Serialize hard IRQ register reads with masking and controller reset. */
	raw_spinlock_t irq_lock;
	/* Desired sources, temporarily masked while the IRQ thread runs. */
	u32 irq_mask;
	bool irq_thread_active;

	struct device *dev;
	struct clk *clk;
	struct phy *phy;
	struct reset_control *rst;
	bool hw_reset_asserted;
	bool dma_quiesce_failed;
	bool external_reset_pending;
	/* Endpoint command failure needs SWRST and giveback in process context. */
	bool endpoint_recovery_pending;
	/* Set RUN after composite drops the pre-reset configuration. */
	bool restart_after_reset;
	/* Keep the retry limit across resets until the link starts or stops. */
	bool link_restart_retried;
	/* INIT_EP0 was staged with RUN clear and its status is unverified. */
	bool init_ep0_pending;
	/* Set when DMA addresses are programmed; cleared by a confirmed reset. */
	bool hw_dma_armed;
	bool transfer_ring_bank;
	bool transfer_rings_live;
	/* A failed reset/reconstruction prevents all new controller activity. */
	bool controller_faulted;
	bool gadget_stopping;
	bool gadget_stop_active;
	wait_queue_head_t teardown_wait;
	unsigned int queueing;
	/* EP0 buffer preparation outside udc_lock, a subset of queueing. */
	unsigned int ep0_queueing;
	struct list_head dma_quarantine;

	struct usb_gadget gadget;
	struct usb_gadget_driver *gadget_driver;
	/* Speed selected for the currently bound gadget driver. */
	enum usb_device_speed max_speed;

	int irq;

	struct usb_endpoint_descriptor ep0_desc;

	struct crg_udc_ep udc_ep[CRG_NUM_EP_CX];
	/* Do not reuse cancelled TD slots while their events can still be read. */
	unsigned long deferred_trb_retries;
	struct crg_buffer_info ep_cx;

	struct crg_udc_event udc_event[CRG_RING_NUM];

	struct crg_udc_request *status_req;
	/* Protected by udc_lock, remains set during a data-stage giveback. */
	bool status_req_callback_pending;
	struct crg_sel_value sel_value;
	void (*setup_fn_call_back)(struct crg_gadget_dev *a);

	enum crg_setup_status setup_status;
	/* EP0 rejects new requests while the previous control transfer is
	 * being aborted and its completion callbacks are being given back.
	 */
	enum crg_ep0_state ep0_state;

	u8 device_state;
	u16 dev_addr;
	u8 setup_tag;
	u8 set_tm;
	/* Latest SETUP event received before post-reset EP0 initialization. */
	struct usb_ctrlrequest pending_setup;
	u8 pending_setup_tag;
	bool pending_setup_valid;

	bool connected;
	bool pullup_on;
	bool async_callbacks;
	/*
	 * Set while crg_udc_reset() has udc_lock dropped and is polling for
	 * SWRST to clear. Checked by crg_udc_ep_queue() so a request queued
	 * on another endpoint during that window is rejected instead of
	 * being built into a ring and doorbell-rung while the controller is
	 * still mid-reset.
	 */
	bool resetting;
	/* Device lifecycle gates held across IRQ and reset-work callbacks. */
	bool suspended;
	/* The suspend path has quiesced hardware and returned requests. */
	bool suspend_complete;
	bool shutting_down;
	/* Result of endpoint recovery while suspend drains active callbacks. */
	int suspend_recovery_result;
	/* RUN was stopped while an endpoint still had DMA-visible TRBs. */
	bool stopped_needs_reset;
	/* Covers SWRST, callback giveback, and context/EP0 reconstruction. */
	bool controller_recovering;
	/* Advances only after SWRST confirms the old DMA session is stopped. */
	u32 dma_reset_generation;
	/* Serialize port work with the IRQ thread across batch lock drops. */
	bool draining_events;
	bool reset_work_deferred;
	/* Quiesced hardware; composite still needs to disable its endpoints. */
	bool bus_reset_pending;
	/* Invalidates an older reset worker after a newer reset/disconnect. */
	u32 bus_reset_generation;
	/* Serialize the gadget reset callback against new port recovery. */
	bool reset_callback_active;
	bool disconnect_callback_active;
	/* External gadget callbacks may drop udc_lock and invoke ep_disable(). */
	unsigned int gadget_callbacks_active;
	/* Keep the failed session blocked until recovery takes ownership. */
	bool deferred_system_error;
	/* A recovered or failed session still owes the gadget a disconnect. */
	bool disconnect_pending;
	/* W1C port events acknowledged while that callback was running. */
	u32 deferred_port_events;
	/* PRC was acknowledged before the port had a valid enabled link. */
	bool port_reset_pending;
	/* Retry acknowledged PRC when no further port change IRQ arrives. */
	struct delayed_work port_retry_work;
	u8 port_reset_retry_count;

	bool u2_rwe;
	bool feature_u1_enable;
	bool feature_u2_enable;

	bool portsc_on_reconnecting;
	bool u12_forbidden;
	bool u12_initiate_forbidden;
	bool reinit_ep0_on_bus_reset;

	/* Deliver reset notifications and resume deferred EP0 reconnects. */
	struct work_struct udc_reset_work;
	/* Controller recovery may need to drain the IRQ before asserting reset. */
	struct work_struct recovery_work;
};

/* Invalidate endpoint state under udc_lock, before any giveback. */
static inline void crg_udc_invalidate_ep(struct crg_udc_ep *ep)
{
	ep->generation++;
	ep->ep_state = EP_STATE_DISABLED;
	ep->halt_failed = false;
	ep->dequeue_paused = false;
	ep->tran_ring_full = false;
}

/*
 * Caller must hold udc_lock. These helpers describe the current USB session;
 * they do not replace endpoint, SETUP-tag, or generation validation.
 */
static inline bool crg_udc_session_ready(const struct crg_gadget_dev *udc)
{
	return !udc->controller_faulted && !udc->resetting &&
	       !udc->controller_recovering && !udc->endpoint_recovery_pending &&
	       !udc->deferred_system_error && !udc->disconnect_pending &&
	       !udc->shutting_down && !udc->gadget_stopping && !udc->suspended &&
	       udc->pullup_on && !udc->stopped_needs_reset;
}

static inline bool crg_udc_gadget_ready(const struct crg_gadget_dev *udc)
{
	return crg_udc_session_ready(udc) && udc->gadget_driver &&
	       udc->async_callbacks;
}

/* A hardware fence does not acknowledge an earlier failed public disable. */
static inline bool crg_udc_disable_error_pending(const struct crg_gadget_dev *udc)
{
	int i;

	for (i = 2; i < CRG_NUM_EP_CX; i++) {
		const struct crg_udc_ep *ep = &udc->udc_ep[i];

		if (ep->disable_error_pending && READ_ONCE(ep->usb_ep.enabled))
			return true;
	}
	return false;
}

static inline void crg_udc_advance_pending(struct crg_udc_ep *ep,
					   struct crg_udc_request *req)
{
	if (ep->pending == req)
		ep->pending = list_is_last(&req->queue, &ep->queue) ?
			      NULL : list_next_entry(req, queue);
}

/*
 * TD Size is the number of USB packets remaining in this TD after this TRB,
 * not the number of TRBs left. See Corigine USB 3.1 device spec, 8.2.2.
 * A partially consumed packet is counted until the last TRB of the TD.
 */
static inline u32 crg_udc_td_size(u32 td_bytes, u32 bytes_through_trb,
				  u32 maxpacket, bool last_trb)
{
	u32 packets;

	if (last_trb || !td_bytes)
		return 0;

	packets = DIV_ROUND_UP(td_bytes, maxpacket) -
		  bytes_through_trb / maxpacket;
	return min(packets, 31U);
}

/*
 * Controller recovery and bus-reset reinitialization use the same gate.
 * Call these with udc_lock held at the outermost operation.
 */
static inline void crg_udc_recovery_begin(struct crg_gadget_dev *udc)
{
	udc->controller_recovering = true;
}

/*
 * Called under udc_lock. Never run composite reset concurrently with
 * ->setup(), ->disconnect() or a request completion callback.
 * A callback can also defer reconnect before a SETUP event arrives.
 */
static inline bool crg_udc_work_blocked(const struct crg_gadget_dev *udc)
{
	return udc->gadget_callbacks_active || udc->reset_callback_active ||
	       udc->queueing || udc->controller_recovering || udc->shutting_down ||
	       udc->gadget_stopping || udc->suspended;
}

static inline void crg_udc_kick_reset_work(struct crg_gadget_dev *udc)
{
	if (crg_udc_work_blocked(udc))
		return;

	if (udc->endpoint_recovery_pending || udc->external_reset_pending)
		schedule_work(&udc->recovery_work);
	else if (udc->async_callbacks && udc->gadget_driver &&
		 (udc->disconnect_pending ||
		  (!udc->resetting &&
		   (udc->bus_reset_pending || udc->deferred_system_error ||
		    (udc->restart_after_reset && crg_udc_gadget_ready(udc)) ||
		    udc->deferred_port_events || udc->portsc_on_reconnecting ||
		    (udc->connected && !udc->port_reset_pending &&
		     (udc->device_state == USB_STATE_RECONNECTING ||
		      udc->pending_setup_valid))))))
		schedule_work(&udc->udc_reset_work);
}

static inline void crg_udc_recovery_end(struct crg_gadget_dev *udc)
{
	udc->controller_recovering = false;
	if (udc->gadget_stopping || udc->shutting_down || udc->suspended)
		wake_up(&udc->teardown_wait);
	if (udc->endpoint_recovery_pending || udc->external_reset_pending ||
	    udc->disconnect_pending)
		crg_udc_kick_reset_work(udc);
}

/* Called with udc_lock held. Leave DMA-visible memory owned by the worker. */
static inline void crg_udc_schedule_endpoint_recovery(struct crg_gadget_dev *udc)
{
	udc->endpoint_recovery_pending = true;
	crg_udc_kick_reset_work(udc);
}

static inline void crg_udc_callback_enter(struct crg_gadget_dev *udc)
{
	udc->gadget_callbacks_active++;
}

static inline void crg_udc_callback_exit(struct crg_gadget_dev *udc)
{
	udc->gadget_callbacks_active--;
	if ((udc->gadget_stopping || udc->suspended || udc->shutting_down) &&
	    !udc->gadget_callbacks_active)
		wake_up(&udc->teardown_wait);
	crg_udc_kick_reset_work(udc);
}

/* Shared prototypes */
int crg_udc_build_ep0_status(struct crg_udc_ep *udc_ep_ptr, bool default_value,
			      u32 status, struct crg_udc_request *udc_req_ptr,
			      u8 set_addr, u8 stall);
/*
 * Abort the current EP0 control transfer when a new SETUP packet arrives.
 *
 * A SETUP packet is allowed to abort any in-progress control transfer. Do
 * not defer the new SETUP until the old transfer completes: doing so leaves
 * the old request on the EP0 software queue and subsequent gadget requests
 * are rejected as "queue not empty".
 *
 * The controller's EP0 ring is reinitialized at the ring start, making all
 * TRBs belonging to the aborted control transfer stale. The new SETUP is
 * then handled immediately with a fresh setup tag.
 */
int crg_udc_abort_ep0_for_setup(struct crg_gadget_dev *crg_udc);
void crg_udc_enable_setup(struct crg_gadget_dev *crg_udc);
void crg_udc_ep0_req_complete(struct crg_udc_ep *udc_ep_ptr);
int crg_udc_prepare_for_setup(struct crg_gadget_dev *crg_udc);
int crg_udc_set_ep0_halt(struct crg_gadget_dev *crg_udc);
int crg_udc_update_ep0_maxpacketsize(struct crg_gadget_dev *crg_udc);
void crg_udc_handle_setup_pkt(struct crg_gadget_dev *crg_udc,
			      struct usb_ctrlrequest *setup_pkt, u8 setup_tag,
			      unsigned long *flags);
int crg_udc_init_ep0(struct crg_gadget_dev *crg_udc);
int crg_udc_queue_ctrl(struct crg_udc_ep *udc_ep_ptr,
		       struct crg_udc_request *udc_req_ptr,
		       u32 num_of_trbs_needed);
void crg_udc_advance_dequeue_pt(struct crg_udc_ep *udc_ep);
unsigned int crg_udc_count_trbs_linear(dma_addr_t addr, u64 len);
unsigned int crg_udc_count_trbs_sg(struct crg_udc_request *udc_req);
int crg_udc_init_event_ring(struct crg_gadget_dev *crg_udc, int index);
bool crg_udc_is_event_rings_empty(struct crg_gadget_dev *crg_udc);
u32 crg_udc_pending_event_count(struct crg_udc_event *udc_event);
bool crg_udc_is_pointer_less_than(struct crg_transfer_trb *a,
				  struct crg_transfer_trb *b,
				  struct crg_udc_ep *udc_ep);
int crg_udc_process_event_ring(struct crg_gadget_dev *crg_udc, int index,
			       unsigned long *flags);
/* This function will go through the list of the USB requests for the
 * given endpoint and schedule any unscheduled trb's to the xfer ring
 */
int crg_udc_queue_pending_trbs(struct crg_udc_ep *udc_ep_ptr);
void crg_udc_retry_deferred_trbs(struct crg_gadget_dev *udc);
/* num_trbs here is the size of the ring. */
u32 crg_udc_room_on_ring(u32 num_trbs,
			 struct crg_transfer_trb *p_ring,
			 struct crg_transfer_trb *enq_pt,
			 struct crg_transfer_trb *dq_pt);
void crg_udc_setup_datastage_trb(struct crg_transfer_trb *p_trb, dma_addr_t dma,
				 u8 pcs, u32 transfer_length, u32 td_size,
				 bool ioc, bool chain, bool azp, u8 dir, u8 setup_tag);
void crg_udc_setup_link_trb(struct crg_transfer_trb *link_trb,
			    dma_addr_t next_trb);
void crg_udc_setup_status_trb(struct crg_gadget_dev *crg_udc,
			      struct crg_transfer_trb *p_trb,
			      u8 pcs, u8 set_addr,
			      u8 stall);
void crg_udc_setup_trb(struct crg_transfer_trb *p_trb, u32 xfer_len,
		       dma_addr_t xfer_buf_addr, u8 td_size, u8 pcs,
		       u8 trb_type, bool short_pkt, bool chain_bit,
		       bool intr_on_compl, bool azp);
void crg_udc_squeeze_xfer_ring(struct crg_udc_ep *udc_ep_ptr,
			       struct crg_udc_request *udc_req_ptr);
struct crg_transfer_trb *crg_udc_tran_trb_dma_to_virt(struct crg_udc_ep *udc_ep,
						    dma_addr_t address);
dma_addr_t crg_udc_tran_trb_virt_to_dma(struct crg_udc_ep *udc_ep,
					struct crg_transfer_trb *trb);
void crg_udc_update_dequeue_pt(struct crg_event_trb *event,
			       struct crg_udc_ep *udc_ep);
u32 crg_udc_trb_chunk_len(dma_addr_t dma, u64 remaining);
u32 crg_udc_actual_before(struct crg_udc_ep *udc_ep,
			  struct crg_udc_request *udc_req,
			  struct crg_transfer_trb *pause);
/*
 * command related ops
 */
int crg_udc_issue_command(struct crg_gadget_dev *crg_udc,
			  enum crg_cmd_type type, u32 param0, u32 param1);
int crg_udc_finish_staged_ep0(struct crg_gadget_dev *crg_udc);
int crg_udc_stop_gadget(struct crg_gadget_dev *crg_udc);
int crg_udc_restart_gadget(struct crg_gadget_dev *crg_udc,
			   unsigned long *flags);
void crg_udc_release_quarantine(struct crg_gadget_dev *crg_udc);
int crg_udc_program_speed(struct crg_gadget_dev *crg_udc);
int crg_udc_recover(struct crg_gadget_dev *crg_udc, unsigned long *flags);
int crg_udc_recover_link(struct crg_gadget_dev *crg_udc, unsigned long *flags,
			 bool notify_reset);
int crg_udc_recover_endpoints(struct crg_gadget_dev *crg_udc,
			      unsigned long *flags);
struct usb_request *crg_udc_alloc_request(struct usb_ep *_ep, gfp_t gfp_flags);
int crg_udc_build_td(struct crg_udc_ep *udc_ep_ptr,
		     struct crg_udc_request *udc_req_ptr);
void crg_udc_clear_portpm(struct crg_gadget_dev *crg_udc);
void crg_udc_ep_nuke(struct crg_udc_ep *udc_ep, int status);
void crg_udc_free_request(struct usb_ep *_ep, struct usb_request *_req);
u32 crg_udc_set_irq_mask(struct crg_gadget_dev *crg_udc, u32 mask);
int crg_udc_set_pullup(struct crg_gadget_dev *crg_udc, bool is_on);
void crg_udc_reset_work(struct work_struct *work);
void crg_udc_port_retry_work(struct work_struct *work);
void crg_udc_set_vbus_detect(struct crg_gadget_dev *crg_udc, bool enable);
int crg_udc_bounce_map_request(struct crg_udc_ep *udc_ep,
			       struct crg_udc_request *udc_req,
			       enum dma_data_direction dir, gfp_t gfp);
/* Unmap and free the private bounce buffer after hardware DMA stops. */
void crg_udc_unmap_request(struct crg_udc_ep *udc_ep,
			   struct crg_udc_request *udc_req, size_t received);
int crg_udc_handle_port_status(struct crg_gadget_dev *crg_udc,
			       unsigned long *flags);
void crg_udc_finish_reconnect(struct crg_gadget_dev *crg_udc,
			      unsigned long *flags);
void crg_udc_handle_system_error(struct crg_gadget_dev *crg_udc,
				 unsigned long *flags);
int crg_udc_restart_if_pending(struct crg_gadget_dev *crg_udc);
int crg_udc_handle_event(struct crg_gadget_dev *crg_udc,
			 struct crg_event_trb *event, unsigned long *flags);
/*
 * Invoke the bound gadget driver's ->disconnect() callback, if any.
 *
 * The gadget disconnect callback may be called in interrupt context.
 * Release only udc_lock while keeping local IRQs disabled.
 */
void crg_udc_notify_disconnect(struct crg_gadget_dev *crg_udc,
			       unsigned long *flags);
int crg_udc_ep_halt(struct crg_udc_ep *udc_ep_ptr, int halt, bool from_gadget);
enum crg_ep_state crg_udc_get_ep_state(struct crg_gadget_dev *crg_udc, int dci);
u32 crg_udc_index2dci(u16 index);
int crg_udc_init_device_context(struct crg_gadget_dev *crg_udc);
void crg_udc_init_ep_info(struct crg_gadget_dev *crg_udc);
void crg_udc_knock_doorbell(struct crg_gadget_dev *crg_udc, int dci);
/*
 * Complete a request and give it back to the gadget layer via the
 * standard usb_gadget_giveback_request() helper.
 *
 * Must be called with udc_lock held and interrupts disabled.
 *
 * The request's ->complete() callback must not sleep. crg_udc_req_done() drops
 * udc_lock before the giveback and re-acquires it before returning.
 * Callers therefore cannot assume state protected by udc_lock is
 * unchanged across this call.
 */
void crg_udc_req_done(struct crg_udc_ep *udc_ep,
		      struct crg_udc_request *udc_req, int status);
void crg_udc_clear_req_container(struct crg_udc_request *udc_req_ptr);

#define CRG_QUIRK_DIS_U1U2_ENTRY BIT(0)
#define CRG_QUIRK_DIS_U1U2_INITIATION BIT(1)
#define CRG_QUIRK_REINIT_EP0_ON_RESET BIT(2)

#define CRG_UDC_QUIRKS_DEFAULT                                      \
	(CRG_QUIRK_DIS_U1U2_ENTRY | CRG_QUIRK_DIS_U1U2_INITIATION | \
	 CRG_QUIRK_REINIT_EP0_ON_RESET)

struct crg_udc_priv {
	u32 quirks;
};

extern const struct usb_gadget_ops crg_gadget_ops;
extern const struct usb_ep_ops crg_udc_ep_ops;
#define gadget_to_udc(g) (container_of(g, struct crg_gadget_dev, gadget))

#endif /* CRG_UDC_H */

