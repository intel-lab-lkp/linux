/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef __AV1E_CORE_H__
#define __AV1E_CORE_H__

#include <linux/dma-mapping.h>
#include <linux/idr.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/reset.h>
#include <linux/spinlock.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <media/v4l2-device.h>

#include "av1e_hfi_defines.h"

struct dentry;
struct dev_pm_domain_list;
struct device;
struct icc_bulk_data;
struct iommu_domain;
struct qcom_pas_context;
struct v4l2_m2m_dev;

/* Size of the HFI scratch buffers */
#define AV1E_HFI_SCRATCH_SIZE			4096

/*
 * More resets than AV1E_MAX_RESETS within AV1E_RESET_WINDOW_MS leave the core
 * off until the next probe.
 */
#define AV1E_MAX_RESETS				5
#define AV1E_RESET_WINDOW_MS			60000

/* Bits of av1e_core.irq_events */
#define AV1E_IRQ_EVT_CMD_DONE			0
#define AV1E_IRQ_EVT_EXCEPTION			1

/* enum av1e_core_state - core life cycle */
enum av1e_core_state {
	AV1E_CORE_DEINIT,
	AV1E_CORE_INIT,
	AV1E_CORE_ERROR,
};

/* SysInit progress, drives av1e_hfi_process_sys_init_resp() */
enum av1e_hwl_state {
	AV1E_HWL_STATE_UNINIT,
	AV1E_HWL_STATE_INTF_VER,
	AV1E_HWL_STATE_CODEC_CAPS,
	AV1E_HWL_STATE_INIT,
};

/*
 * One HFI queue: header, firmware address, kernel mapping and the size the
 * host allocated. The firmware can write the shared header, so the indexes
 * are bounded by q_size, not by qheader_q_size.
 */
struct av1e_iface_q_info {
	struct av1e_hfi_queue_header *qhdr;
	u32 engine_addr;
	u8 *kva;
	u32 q_size;
};

/* A buffer in the HFI allocation, after the queues */
struct av1e_hfi_buf {
	u32 buffer_size;
	u32 engine_addr;
	u8 *kva;
};

/* Layout of the HFI allocation */
struct av1e_hfi_queue_info {
	u32 sfr_offset;
	u32 num_queues;
	u32 qtable_size;
	u32 sfr_buffer_size;
	u32 max_pkt_size_per_cmd;
	u32 max_dma_queue_entries;
	u32 sync_buffer_size;
};

/*
 * struct av1e_hfi_data - HFI state
 *
 * @alloc_kva/@alloc_daddr/@alloc_size: one DMA buffer, laid out as drawn in
 *	av1e_hfi_queue.c.
 * @cmd_scratch: CmdQ packet build buffer.
 * @msg_scratch: MsgQ read buffer.
 * @dbg_scratch: DbgQ read buffer.
 */
struct av1e_hfi_data {
	struct av1e_hfi_queue_info queue_info;
	void *alloc_kva;
	dma_addr_t alloc_daddr;
	size_t alloc_size;
	struct av1e_iface_q_info queue[AV1E_IFACEQ_NUMQ];
	struct av1e_hfi_buf sfr_buffer;
	struct av1e_hfi_buf sync_buffer;
	u8 *cmd_scratch;
	u8 *msg_scratch;
	u8 *dbg_scratch;
	u32 curr_header_id;
	u32 curr_packet_id;
};

/* HFI interface versions of the host and the firmware */
struct av1e_intf_ver {
	u32 host_intf_ver;
	u32 engine_intf_ver;
};

/*
 * struct av1e_codec_caps - firmware codec caps
 * Filled by av1e_hfi_process_prop_caps_resp() from HFI_PROP_CODEC_CAPS.
 */
struct av1e_codec_caps {
	u32 codec;
	u32 min_width;
	u32 max_width;
	u32 min_height;
	u32 max_height;
	u32 max_frame_rate;
	u32 max_bit_rate;
	u32 max_peak_bit_rate;
	u32 max_level;
	u32 min_qp;
	u32 max_qp;
};

/* struct av1e_vpu_info - VPU identification read at boot, kept for logging */
struct av1e_vpu_info {
	u32 hw_version;
	u32 fw_version;
	u32 product_name;
	u32 product_version;
	u32 conf_feature;
	u32 conf_date;
	u32 conf_revision;
	u32 conf_type;
	u32 product_id;
	u32 customer_id;
};

/* Clocks, named in av1e_clk_names[] */
#define AV1E_NUM_CLKS				10

/* Block resets, named in av1e_reset_names[] */
#define AV1E_NUM_RESETS				5

/* core->icc_tbl[] index */
enum av1e_icc_path {
	AV1E_ICC_CPU_CFG,
	AV1E_ICC_VIDEO_MEM,
	AV1E_NUM_ICC,
};

/*
 * struct av1e_soc_data - per-SoC data, from the DT match
 *
 * @fw_name: firmware image, unless DT has "firmware-name"
 * @max_core_clk: core clock at the top OPP
 * @ddr_max_kbps: peak DDR bandwidth vote
 * @max_mbps: load at which the core clock and the DDR vote reach their
 *	maximum, in macroblocks per second
 */
struct av1e_soc_data {
	const char *fw_name;
	unsigned long max_core_clk;
	u32 ddr_max_kbps;
	u32 max_mbps;
};

/*
 * struct av1e_core - AV1E core
 *
 * @reg_base: wrapper TOP + NOC registers (DT "top-noc", wrapper offset 0)
 * @ubwc_base: UBWC_RD block (DT "ubwc-rd", wrapper offset 0x40000)
 * @ps_base: Wave6 PS block (DT "ps", wrapper offset 0x100000). The register
 *	offsets are all relative to the wrapper.
 * @soc: per-SoC data
 * @icc_tbl: interconnect paths, indexed by enum av1e_icc_path
 * @clock_tbl/@clk_count: clocks named in av1e_clk_names[]
 * @resets: block resets named in av1e_reset_names[]
 * @pmdomain_tbl/@pd_dev: AV1ECC core GDSC, switched by hand.
 * @fw_dev: "video-firmware" child device on its own SID, used for the TZ
 *	carveout mapping when Linux owns the SMMU (EL2). NULL otherwise.
 * @fw_iommu_domain: @fw_dev IOMMU domain, carveout mapped at IOVA 0
 * @pas_ctx: TZ PAS context for the firmware image
 * @lock: serialises core init/deinit.
 *	CmdQ writes are made under it too.
 *	So are the runtime PM callbacks, runtime PM references are taken
 *	before it.
 * @state: written under @lock.
 *	av1e_core_fatal() is the exception, it only moves AV1E_CORE_INIT to
 *	AV1E_CORE_ERROR.
 * @boot_id: counts the cold boots, under @lock. A session started on an
 *	earlier boot is gone from the FW.
 * @removed: the platform device is gone, under @lock. The core itself lives
 *	until the last file is closed (@v4l2_dev release), but the hardware
 *	must not be touched again.
 * @powered: av1e_vpu_power_on() is in effect, under @lock.
 *	The device can be runtime active with the block off (cold boot not
 *	done yet, or the core failed and was collapsed), so this is tracked
 *	apart from runtime PM.
 * @irq_on: core->irq is enabled, under @lock.
 * @load_mbps: sum of the session loads, under @lock. The clock
 *	and the bandwidth are scaled from it.
 * @hwl_state: SysInit progress.
 * @irq_events: AV1E_IRQ_EVT_* bits set by the hard IRQ handler and consumed
 *	by the IRQ thread.
 * @fw_dbg_msg_mask_req/@fw_dbg_config: requested firmware log level mask,
 *	firmware debug config. Set through debugfs, sent at each core boot.
 * @debugfs: the "av1e" debugfs directory.
 * @m2m_dev: shared by all encoder instances, the VPU runs one job at a time.
 * @sess_lock: protects @sessions and every session state. Taken by the
 *	IRQ thread, which never takes @lock.
 * @sessions: sessions that hold a session id.
 * @sess_ida: session ids 1..AV1E_MAX_SESSIONS.
 * @last_fence_id: last fence handed to the FW, under @lock.
 * @completed_fence_id: last fence the FW wrote to the
 *	sync buffer. Written by the IRQ thread.
 * @curr_sync_id: sync table index of the last submission, under @lock.
 * @fence_wq: woken whenever @completed_fence_id moves.
 * @dead_bufs: buffers of sessions stopped while the FW had failed, it may
 *	still write to them. Freed once the core is reset, under @lock.
 * @reset_work: resets a core in AV1E_CORE_ERROR, queued by av1e_core_fatal().
 * @hang_work: fails the core when no fence completes for the HW timeout
 *	while submissions are outstanding.
 * @reset_window/@reset_count: resets in the current AV1E_RESET_WINDOW_MS,
 *	under @lock.
 * @gave_up: too many resets, the core is left off until the next probe.
 */
struct av1e_core {
	struct device *dev;
	void __iomem *reg_base;
	void __iomem *ubwc_base;
	void __iomem *ps_base;
	int irq;
	struct v4l2_device v4l2_dev;
	struct video_device *vdev_enc;
	const struct av1e_soc_data *soc;
	struct icc_bulk_data *icc_tbl;
	struct clk_bulk_data *clock_tbl;
	u32 clk_count;
	struct reset_control_bulk_data *resets;
	struct dev_pm_domain_list *pmdomain_tbl;
	struct device *pd_dev;
	struct device *fw_dev;
	struct iommu_domain *fw_iommu_domain;
	struct qcom_pas_context *pas_ctx;
	struct mutex lock;		/* see @lock */
	enum av1e_core_state state;
	bool removed;
	bool powered;
	bool irq_on;
	u32 load_mbps;
	enum av1e_hwl_state hwl_state;
	struct av1e_hfi_data hfi;
	struct av1e_intf_ver intf_ver;
	struct av1e_codec_caps caps;
	struct av1e_vpu_info vpu_info;
	unsigned long irq_events;
	u32 fw_dbg_msg_mask_req;
	u32 fw_dbg_config;
	struct dentry *debugfs;
	struct v4l2_m2m_dev *m2m_dev;
	spinlock_t sess_lock;		/* @sessions, session states */
	struct list_head sessions;
	struct ida sess_ida;
	u32 last_fence_id;
	u32 completed_fence_id;
	u32 curr_sync_id;
	wait_queue_head_t fence_wq;
	struct list_head dead_bufs;
	u32 boot_id;
	struct work_struct reset_work;
	struct delayed_work hang_work;
	unsigned long reset_window;
	u32 reset_count;
	bool gave_up;
};

int av1e_core_init(struct av1e_core *core);
void av1e_core_deinit(struct av1e_core *core);
void av1e_core_fatal(struct av1e_core *core, const char *reason);
void av1e_core_reset_failed(struct av1e_core *core);
int av1e_core_runtime_suspend(struct av1e_core *core);
int av1e_core_runtime_resume(struct av1e_core *core);
int av1e_core_system_suspend(struct av1e_core *core);
int av1e_core_system_resume(struct av1e_core *core);
int av1e_core_system_restore(struct av1e_core *core);
void av1e_core_update_load(struct av1e_core *core);
void av1e_core_init_recovery(struct av1e_core *core);
void av1e_core_kick_hang_check(struct av1e_core *core, bool progress);

#endif
