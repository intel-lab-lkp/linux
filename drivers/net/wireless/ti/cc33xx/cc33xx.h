/* SPDX-License-Identifier: GPL-2.0-only
 *
 * Copyright (C) 2022-2026 Texas Instruments Incorporated - https://www.ti.com/
 */

#ifndef __CC33XX_H__
#define __CC33XX_H__

#include "cc33xx_i.h"
#include "rx.h"

/* The maximum number of Tx descriptors in all chip families */
#define CC33XX_MAX_TX_DESCRIPTORS 32

#define CC33XX_CMD_MAX_SIZE          (896)
#define CC33XX_INI_PARAM_COMMAND_SIZE (16UL)
#define CC33XX_INI_CMD_MAX_SIZE      (CC33X_CONF_SIZE + CC33XX_INI_PARAM_COMMAND_SIZE + sizeof(int))

#define CC33XX_CMD_BUFFER_SIZE ((CC33XX_INI_CMD_MAX_SIZE > CC33XX_CMD_MAX_SIZE)\
				? CC33XX_INI_CMD_MAX_SIZE : CC33XX_CMD_MAX_SIZE)

#define CC33XX_NUM_MAC_ADDRESSES 3

#define CC33XX_AGGR_BUFFER_SIZE		(8 * PAGE_SIZE)

#define CC33XX_NUM_TX_DESCRIPTORS 32
#define CC33XX_NUM_RX_DESCRIPTORS 32

#define CC33XX_RX_BA_MAX_SESSIONS 13

#define CC33XX_MAX_AP_STATIONS 16

struct partial_rx_frame;
struct core_status;

struct cc33xx_stats {
	/* raw stats dump from FW. Covers power mgmt stats  */
	void *fw_stats;
	unsigned long fw_stats_update;
	unsigned int retry_count;
	unsigned int excessive_retries;
};

struct cc33xx_ant_diversity {
	u8 diversity_enable;
	s8 rssi_threshold;
	u8 default_antenna;
	u8 padding;
};

struct cc33xx_fw_versions {
	u16 major_version;
	u16 minor_version;
	u16 api_version;
	u16 build_version;
	u8 phy_version[6];
};

struct cc33xx {
	bool initialized;
	struct ieee80211_hw *hw;
	bool mac80211_registered;

	struct device *dev;
	struct platform_device *pdev;

	const struct cc33xx_if_operations *if_ops;

	int wakeirq;

	/* Protects parts of Rx, Tx and IRQ handling.
	 * All functions postfixed with "_locked"
	 * assume this lock is held by caller.
	 */
	struct mutex mutex;
	/*
	 * Protects parts of cmd send function.
	 */
	struct mutex cmd_lock;

	/* Used independently from above mutex to protect short critical sections.
	 * Though many of these sections may theoretically execute in parallel, a
	 * single lock will be used for simplicity.
	 */
	spinlock_t cc_lock;

	enum cc33xx_state state;
	bool plt;
	enum plt_mode plt_mode;
	u8 plt_role_id;
	u8 fem_manuf;
	u8 last_vif_count;

	struct core_status *core_status;
	u8 last_fw_rls_idx;
	u8 command_result[CC33XX_CMD_MAX_SIZE];
	u16 result_length;
	struct partial_rx_frame partial_rx;

	unsigned long flags;

	struct cc33xx_fw_download *fw_download;

	struct mac_address addresses[CC33XX_NUM_MAC_ADDRESSES];

	unsigned long links_map[BITS_TO_LONGS(CC33XX_MAX_LINKS)];
	unsigned long roles_map[BITS_TO_LONGS(CC33XX_MAX_ROLES)];
	unsigned long roc_map[BITS_TO_LONGS(CC33XX_MAX_ROLES)];
	unsigned long rate_policies_map[BITS_TO_LONGS(CC33XX_MAX_RATE_POLICIES)];

	u8 session_ids[CC33XX_MAX_LINKS];

	struct list_head wlvif_list;

	u8 sta_count;
	u8 ap_count;

	struct cc33xx_acx_mem_map *target_mem_map;

	/* Accounting for allocated / available TX blocks on HW */
	u32 tx_blocks_available;
	u32 tx_allocated_blocks;

	/* Accounting for allocated / available Tx packets in HW */
	u32 tx_allocated_pkts[NUM_TX_QUEUES];

	/* Frames scheduled for transmission, not handled yet */
	unsigned long queue_stop_reasons[NUM_TX_QUEUES * CC33XX_NUM_MAC_ADDRESSES];

	/* Frames received, not handled yet by mac80211 */
	struct sk_buff_head deferred_rx_queue;

	/* Frames sent, not returned yet to mac80211 */
	struct sk_buff_head deferred_tx_queue;

	struct work_struct tx_work;
	struct workqueue_struct *freezable_wq;

	/*freezable wq for netstack_work*/
	struct workqueue_struct *freezable_netstack_wq;

	/* Pending TX frames */
	unsigned long tx_frames_map[BITS_TO_LONGS(CC33XX_MAX_TX_DESCRIPTORS)];
	struct sk_buff *tx_frames[CC33XX_MAX_TX_DESCRIPTORS];
	int tx_frames_cnt;

	/* FW Rx counter */
	u32 rx_counter;

	/* Intermediate buffer, used for packet aggregation */
	u8 *aggr_buf;
	u32 aggr_buf_size;
	size_t max_transaction_len;

	/* Network stack work  */
	struct work_struct netstack_work;

	/* Hardware recovery work */
	struct work_struct recovery_work;

	struct work_struct irq_deferred_work;

	/* Lock-less list for deferred event handling */
	struct llist_head event_list;
	/* The mbox event mask */
	u32 event_mask;
	/* events to unmask only when ap interface is up */
	u32 ap_event_mask;

	/* vif for which the scan is running */
	struct cc33xx_vif *scan_wlvif;
	struct cc33xx_scan scan;
	struct wiphy_delayed_work scan_complete_work;

	struct ieee80211_vif *roc_vif;
	struct wiphy_delayed_work roc_complete_work;

	struct cc33xx_vif *sched_vif;

	struct cc33xx_stats stats;

	/* Current chipset configuration */
	struct cc33xx_conf_file conf;

	bool enable_11a;

	/* bands supported by this instance of cc33xx */
	struct ieee80211_supported_band bands[CC33XX_NUM_BANDS];

	/* wowlan trigger was configured during suspend.
	 * (currently, only "ANY" and "PATTERN" trigger is supported)
	 */

	bool keep_device_power;

	/* AP-mode - links indexed by HLID. The global and broadcast links
	 * are always active.
	 */
	struct cc33xx_link links[CC33XX_MAX_LINKS];

	/* number of currently active links */
	int active_link_count;

	/* Quirks of specific hardware revisions */
	unsigned int quirks;

	/* number of currently active RX BA sessions */
	int ba_rx_session_count;

	/* AP-mode - number of currently connected stations */
	int active_sta_count;

	/* HW HT (11n) capabilities */
	struct ieee80211_sta_ht_cap ht_cap[CC33XX_NUM_BANDS];

	/* RX Data filter rule state - enabled/disabled */
	/* used in CONFIG PM AND W8 Code */
	unsigned long rx_filter_enabled[BITS_TO_LONGS(CC33XX_MAX_RX_FILTERS)];

	/* sleep auth value currently configured to FW */
	int sleep_auth;

	/*ble_enable value - 1=enabled, 0=disabled. */
	int ble_enable;

	/* parameters for joining a TWT agreement */
	int min_wake_duration_usec;
	int min_wake_interval_mantissa;
	int min_wake_interval_exponent;
	int max_wake_interval_mantissa;
	int max_wake_interval_exponent;

	/* the number of allocated MAC addresses in this chip */
	int num_mac_addr;

	/* sta role index - if 0 - wlan0 primary station interface,
	 * if 1 - wlan2 - secondary station interface
	 */
	u8 sta_role_idx;

	u16 max_cmd_size;

	struct completion command_complete;
	struct completion peer_remove_complete;

	/* dynamic fw traces */
	u32 dynamic_fw_traces;

	/* buffer for sending commands to FW */
	u8 cmd_buf[CC33XX_CMD_BUFFER_SIZE];

	/* number of keys requiring extra spare mem-blocks */
	int extra_spare_key_count;

	u8 efuse_mac_address[ETH_ALEN];

	u32 fuse_rom_structure_version;
	u32 device_part_number;
	u32 pg_version;
	u8 disable_5g;
	u8 disable_6g;

	struct cc33xx_fw_versions fw_ver;

	u8 antenna_selection;

	/* burst mode cfg */
	u8 burst_disable;

	struct cc33xx_ant_diversity diversity;
};

void cc33xx_update_inconn_sta(struct cc33xx *cc, struct cc33xx_vif *wlvif,
			      struct cc33xx_station *wl_sta, bool in_conn);

void cc33xx_irq(void *cookie);

/* Quirks */

/* wl127x and SPI don't support SDIO block size alignment */
#define CC33XX_QUIRK_TX_BLOCKSIZE_ALIGN		BIT(2)

/* means aggregated Rx packets are aligned to a SDIO block */
#define CC33XX_QUIRK_RX_BLOCKSIZE_ALIGN		BIT(3)

/* pad only the last frame in the aggregate buffer */
#define CC33XX_QUIRK_TX_PAD_LAST_FRAME		BIT(7)

/* extra header space is required for TKIP */
#define CC33XX_QUIRK_TKIP_HEADER_SPACE		BIT(8)

/* Some firmwares not support sched scans while connected */
#define CC33XX_QUIRK_NO_SCHED_SCAN_WHILE_CONN	BIT(9)

/* separate probe response templates for one-shot and sched scans */
#define CC33XX_QUIRK_DUAL_PROBE_TMPL		BIT(10)

/* The FW only support a zero session id for AP */
#define CC33XX_QUIRK_AP_ZERO_SESSION_ID		BIT(12)

#define CC33XX_HW_ACCESS_ELP_CTRL_REG		0x1FFFC

enum CC33XX_FRAME_FORMAT {
	CC33XX_B_SHORT = 0,
	CC33XX_B_LONG,
	CC33XX_LEGACY_OFDM,
	CC33XX_HT_MF,
	CC33XX_HT_GF,
	CC33XX_HE_SU,
	CC33XX_HE_MU,
	CC33XX_HE_SU_ER,
	CC33XX_HE_TB,
	CC33XX_HE_TB_NDP_FB,
	CC33XX_VHT
};

/* CC33xx HW Common Definitions */

#define CC33XX_HOST_SYNC_PATTERN	0x5C5C5C5C
#define CC33XX_DEVICE_SYNC_PATTERN	0xABCDDCBA
#define CC33XX_NAB_DATA_ADDR		0x0000BFF0
#define CC33XX_NAB_CONTROL_ADDR	0x0000BFF8
#define CC33XX_NAB_STATUS_ADDR		0x0000BFFC

#define CC33XX_NAB_SEND_CMD			0x940d
#define CC33XX_NAB_SEND_FLAGS			0x08
#define CC33XX_INTERNAL_DESC_SIZE	200
#define CC33XX_NAB_EXTRA_BYTES			4

#define CC33XX_TX_RESULT_QUEUE_SIZE  108

struct control_info_descriptor {
	__le16 type_and_length;
};

enum control_message_type {
	CTRL_MSG_NONE = 0,
	CTRL_MSG_EVENT = 1,
	CTRL_MSG_COMMND_COMPLETE = 2
};

struct core_fw_status {
	u8	tx_result_queue_index;
	u8	reserved1[3];
	u8	tx_result_queue[CC33XX_TX_RESULT_QUEUE_SIZE];

	/* A bitmap (where each bit represents a single HLID)
	 * to indicate PS/Active mode of the link
	 */
	__le32	link_ps_bitmap;

	/* A bitmap (where each bit represents a single HLID)
	 * to indicate if the station is in Fast mode
	 */
	__le32	link_fast_bitmap;

	/* A bitmap (where each bit represents a single HLID)
	 * to indicate if a links is suspended/about to be suspended
	 */
	__le32	link_suspend_bitmap;

	/* packet threshold for an "almost empty" AC,
	 * for Tx schedulng purposes
	 */
	u8      tx_flow_control_ac_threshold;

	/* number of packets to queue up for a link in PS */
	u8      tx_ps_threshold;

	/* number of packet to queue up for a suspended link */
	u8      tx_suspend_threshold;

	/* Should have less than this number of packets in queue of a slow
	 * link to qualify as high priority link
	 */
	u8      tx_slow_link_prio_threshold;

	/* Should have less than this number of packets in queue of a fast
	 * link to qualify as high priority link
	 */
	u8      tx_fast_link_prio_threshold;

	/* Should have less than this number of packets in queue of a slow
	 * link before we stop queuing up packets for it.
	 */
	u8      tx_slow_stop_threshold;

	/* Should have less than this number of packets in queue of a fast
	 * link before we stop queuing up packets for it.
	 */
	u8      tx_fast_stop_threshold;

	u8      reserved2;
	/* Additional information can be added here */
} __packed;

struct core_status {
	__le32 block_pad[28];
	__le32 host_interrupt_status;
	__le32 rx_status;
	struct core_fw_status fw_info;
	__le32 tsf;
} __packed;

struct nab_header {
	__le32 sync_pattern;
	__le16 opcode;
	__le16 len;
} __packed;

/* rx_status lower bytes hold the rx byte count */
#define RX_BYTE_COUNT_MASK 0xFFFF

#define HINT_NEW_TX_RESULT			0x1
#define HINT_COMMAND_COMPLETE			0x2
#define HINT_ROM_LOADER_INIT_COMPLETE		0x8
#define HINT_SECOND_LOADER_INIT_COMPLETE	0x10
#define HINT_FW_WAKEUP_COMPLETE			0x20
#define HINT_FW_INIT_COMPLETE			0x40
#define HINT_GENERAL_ERROR			0x80000000

#define BOOT_TIME_INTERRUPTS (\
	HINT_ROM_LOADER_INIT_COMPLETE    | \
	HINT_SECOND_LOADER_INIT_COMPLETE | \
	HINT_FW_WAKEUP_COMPLETE | \
	HINT_FW_INIT_COMPLETE)

struct nab_tx_header {
	__le32 sync;
	__le16 opcode;
	__le16 len;
	__le16 desc_length;
	u8     sd;
	u8     flags;
} __packed;

struct nab_rx_header {
	__le32 cnys;
	__le16 opcode;
	__le16 len;
	__le32 rx_desc;
	__le32 reserved;
} __packed;

#endif /* __CC33XX_H__ */
