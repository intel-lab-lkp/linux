/* SPDX-License-Identifier: GPL-2.0-or-later */

#include <linux/ptp_clock_kernel.h>

#ifndef __LINUX_USBNET_AX88179A_PTP_H
#define __LINUX_USBNET_AX88179A_PTP_H

#define AX88179A_BASE_ADDEND		0xCCCCCCCC
#define AX88179A_PTP_TIMER_ADDEND_VAL	0x1030

#define AX_PTP_CMD			0x09
#define AX_PTP_OP			0x0E
#define AX_SET_LOCAL_CLOCK		0x01
#define AX_SET_LOCAL_CLOCK_SIZE		0x0A
#define AX_GET_LOCAL_CLOCK		0x02
#define AX_GET_LOCAL_CLOCK_SIZE		0x0A
#define AX_SET_ADDEND			0x03
#define AX_SET_ADDEND_SIZE		0x04

#define AX88179A_PTP_TIMER_PERIOD	0x0A
#define AX_PTP_PERIOD			0x0A
#define AX88179A_PTP_TIMER_PERIOD_VAL	0x1034

#define AX88179A_PTP_GET_80B_LCK	0x1014
#define AX88179A_PTP_SET_80B_LCK	0x1008
#define AX_PTP_DATA_LEN			0x000C

#define AX_PTP_CLK_EN			0x010000
#define AX_PTP_CLK_SELECT_DIVIDE	0x040000

#define AX88179A_PBUS_REG		0x10
#define AX_PTP_CLK			0x13

#define AX88279_PTP_LCK_CTRL0		0x1000
#define AX_PTP_LCK_CTRL0_EN		0x0001
#define AX_PTP_LCK_CTRL0_80B_NS_EN	0x0002
#define AX_PTP_LCK_CTRL0_80B_S_E	0x0004
#define AX_PTP_LCK_CTRL0_48B_EN		0x0008
#define AX_PTP_LCK_CTRL0_PPS_EN	        0x0010
#define AX_PTP_LCK_CTRL0_TX_DEL_VEC	0x0040

#define AX88279_PTP_RX_CTRL0		0x2000
#define AX88279_PTP_TX_CTRL0		0x3000

#define AX88179A_PTP_CTRL_1		0x00
#define AX_PTP_CTRL_EN			0x01
#define AX_PTP_CTRL_L3_EN		0x02
#define AX_PTP_TX_FILTER_GENERAL_MSG    0x08
#define AX_PTP_RX_FILTER_GENERAL_MSG    0x10
#define AX_PTP_TX_PLUS_DELAY		0x20
#define AX88179A_PTP_MEM_SEG_SIZE	0x21

#define AX88179A_PTP_CTRL_2		0x01
#define AX_PTP_CTRL_SET_PERIOD		0x08

#define AX88179A_PTP_MEM_SEG_SIZE	0x21
#define AX88179A_PTP_MEM_SEG_SET	0x22
#define AX88179A_PTP_MEM_SEG_STATUS	0x23
#define AX_PTP_MEM_SEG_MASK		0x01
#define AX_PTP_MEM_SEG_0		0

#define AX_SET_ACTIVE_TIME		0x06
#define AX_SET_ACTIVE_TIME_SIZE		0x04

#define AX_SET_TX_PHY_DELAY		0x07
#define AX_SET_TX_PHY_DELAY_SIZE	0x05
#define AX_SET_RX_PHY_DELAY		0x08
#define AX_SET_RX_PHY_DELAY_SIZE	AX_SET_TX_PHY_DELAY_SIZE

#define AX_MAC_BFM_CTRL			0xC1
#define AX_CS_TRAIL_UDPV4_EN		0x40
#define AX_CS_TRAIL_UDPV6_EN		0x80

#define AX_PTP_TIMESTAMP_REQ		0x0A

/* PBUS registers/settings for AX88279 */

#define AX88279_PBUS_A32		0x11
#define AX88279_PBUS_REG_BASE_ADDR_HI	0x0013
#define AX88279_PTP_REG_BASE_ADDR_HI	0x0012

#define AX_PTP_TX_MEM_SETTING		0x0000
#define AX_PTP_PTP_CPU_EN		0x0001
#define AX_PTP_MEM_SEG_SIZE_279		0x41
#define AX_PTP_MEM_START_ADDR		0x800

#define AX_PTP_LCK_CTRL0		0x1000
#define AX_PTP_LCK_CTRL0_EN		0x0001
#define AX_PTP_LCK_CTRL0_80B_NS_EN	0x0002
#define AX_PTP_LCK_CTRL0_80B_S_EN	0x0004
#define AX_PTP_LCK_CTRL0_48B_EN		0x0008
#define AX_PTP_LCK_CTRL0_PPS_EN		0x0010
#define AX_PTP_LCK_CTRL0_TX_DEL_VEC	0x0040

#define AX_PTP_PPS_ACTIVE_TIME		0x1040
#define AX_PPS_ACTIVE_DEFAULT_TIME	0x1DCD6500
#define AX88179A_PTP_RX_DELAY		0x103C
#define AX88179A_PTP_TX_DELAY		0x1038

#define AX_TX_READY_CTRL		0x1008

#define AX_MAC_CLK_CTRL			0x3004

#define AX_PTP_CLK_EN			0x010000
#define AX_AES_CLK_EN			0x020000
#define AX_AES_CLK_SELECT_DIVIDE	0x080000
#define AX_XGMAC_TX_CLK_EN		0x100000
#define AX_XGMAC_RX_CLK_EN		0x200000

#define AX_PTP_TOD_CTRL			0x15
#define AX_PTP_TS_INT			0x02
#define AX_EXT_INT			0x04
#define AX_EXT_INT_ON			0x10
#define AX_PTP_TX_TX_INT_EN		0x40

#define AX_IPG_COUNTER_100M		0x28
#define AX_SOF_DELAY_COUNTER_100M	0x1C
#define AX_VAILD_DELAY_COUNTER_100M	0x0F

#define AX_IPG_COUNTER_1G		0x22
#define AX_SOF_DELAY_COUNTER_1G		0x06
#define AX_VAILD_DELAY_COUNTER_1G	0x07

#define AX_PTP_RX_CTRL0					0x2000
	#define AX_PTP_RXC0_EN				0x0001
	#define AX_PTP_RXC0_XGMII_EN			0x0002
	#define AX_RXC0_PARSER_L2_EN			0x0010
	#define AX_RXC0_PARSER_L2_PTP_EN		0x0020
	#define AX_RXC0_PARSER_IPV4_EN			0x0040
	#define AX_RXC0_PARSER_IPV6_EN			0x0080
	#define AX_RXC0_PARSER_VLAN_EN			0x0100
	#define AX_RXC0_PARSER_PPPOE_EN			0x0200
	#define AX_RXC0_PARSER_SNAP_EN			0x0400
	#define AX_RXC0_PARSER_UDP_EN			0x0800
	#define AX_RXC0_PARSER_UDPV6_EN			0x1000
	#define AX_RXC0_PARSER_UDP_PTP_EN		0x2000
	#define AX_RXC0_PARSER_UDPV6_PTP_EN		0x4000
	#define AX_RXC0_PARSER_EVENT_PORT_EN		0x00010000
	#define AX_RXC0_VAL_DELAY_CNT_SHIFT		24

#define AX_PTP_TX_CTRL0					0x3000
	#define AX_PTP_TXC0_EN				0x0001
	#define AX_PTP_TXC0_XGMII_EN			0x0002
	#define AX_TXC0_PARSER_L2_EN			0x0010
	#define AX_TXC0_PARSER_L2_PTP_EN		0x0020
	#define AX_TXC0_PARSER_IPV4_EN			0x0040
	#define AX_TXC0_PARSER_IPV6_EN			0x0080
	#define AX_TXC0_PARSER_VLAN_EN			0x0100
	#define AX_TXC0_PARSER_PPPOE_EN			0x0200
	#define AX_TXC0_PARSER_SNAP_EN			0x0400
	#define AX_TXC0_PARSER_UDP_EN			0x0800
	#define AX_TXC0_PARSER_UDPV6_EN			0x1000
	#define AX_TXC0_PARSER_UDP_PTP_EN		0x2000
	#define AX_TXC0_PARSER_UDPV6_PTP_EN		0x4000
	#define AX_TXC0_PARSER_EVENT_PORT_EN		0x00010000
	#define AX_TXC0_VAL_DELAY_CNT_SHIFT		24

#define AX_PTP_RX_CTRL0_DEFAULT \
	(AX_PTP_RXC0_EN | AX_RXC0_PARSER_L2_EN | AX_RXC0_PARSER_L2_PTP_EN	| \
	 AX_RXC0_PARSER_IPV4_EN | AX_RXC0_PARSER_IPV6_EN			| \
	 AX_RXC0_PARSER_VLAN_EN | AX_RXC0_PARSER_PPPOE_EN			| \
	 AX_RXC0_PARSER_SNAP_EN | AX_RXC0_PARSER_UDP_EN				| \
	 AX_RXC0_PARSER_UDPV6_EN | AX_RXC0_PARSER_UDP_PTP_EN			| \
	 AX_RXC0_PARSER_UDPV6_PTP_EN | AX_RXC0_PARSER_EVENT_PORT_EN)

#define AX_PTP_TX_CTRL0_DEFAULT \
	(AX_PTP_TXC0_EN | AX_TXC0_PARSER_L2_EN | AX_TXC0_PARSER_L2_PTP_EN	| \
	 AX_TXC0_PARSER_IPV4_EN | AX_TXC0_PARSER_IPV6_EN			| \
	 AX_TXC0_PARSER_VLAN_EN | AX_TXC0_PARSER_PPPOE_EN			| \
	 AX_TXC0_PARSER_SNAP_EN | AX_TXC0_PARSER_UDP_EN				| \
	 AX_TXC0_PARSER_UDPV6_EN | AX_TXC0_PARSER_UDP_PTP_EN			| \
	 AX_TXC0_PARSER_UDPV6_PTP_EN | AX_TXC0_PARSER_EVENT_PORT_EN)

#define AX_DIVIDE_PTP_CLK_SHIFT		0
#define AX_DIVIDE_AES_CLK_SHIFT		8

#define AX_TS_SEG_1			1

#define AX_TX_TIMESTAMPS		BIT(1)

// PTP TX information returned by AX87279-NIC in proprietary URB
struct ptp_info_279 {
	u8	reserved	:3,
		status		:1,
		msg_type	:4;
	__le16	sequence_id;
	__le32	nsec;
	__le32	sec_l;
	__le16	sec_h;
} __packed;

// PTP TX information returned by AX88179A-NIC in proprietary URB
struct ptp_info_179a {
	u8	reserved	:3,
		status		:1,
		msg_type	:4;
	u8	sequence_id;
	__le32	nsec;
	__le32	sec_l;
	__le16	sec_h;
} __packed;

// Generic PTP TX information for matching with PTP frame
struct ptp_info {
	u8	msg_type;
	u16	sequence_id;
	u32	nsec;
	u64	sec;
};

// Size of the TS request structure
#define AX88179A_PTP_QUEUE_SIZE	5
#define AX88279_PTP_EP4_SIZE ((2 * sizeof(struct ptp_info_279) * AX88179A_PTP_QUEUE_SIZE) + 1)

struct ax88179a_ptp {
	struct usbnet *dev;
	struct ax88179_data *ax179_data;
	struct ax_ptp_func *ptp_func;
	struct ptp_clock_info ptp_ci;
	struct ptp_clock *ptp_clock;
	unsigned int phc_index;
	bool tx_tstamp;
	bool rx_tstamp;
	struct urb *urb;
	struct usb_ctrlrequest *ctrlreq;
	unsigned char ep4_buf[AX88279_PTP_EP4_SIZE];
	struct ptp_info ptp_info_buf[AX88179A_PTP_QUEUE_SIZE];
	struct sk_buff_head tx_skbs;
	int ptp_info_buf_head;
	int ptp_info_buf_tail;
	int (*pps_ctrl)(struct usbnet *dev, bool enable);
	int (*ptp_config)(struct usbnet *dev, int speed);
	int (*ptp_read_ts)(struct usbnet *dev);
	struct work_struct process_ptp_info_buf;
	struct work_struct req_tx_timestamp;
};

void ax88179a_ptp_kill_urbs(struct usbnet *dev);
int ax88179a_ptp_register(struct usbnet *dev);
void ax88179a_ptp_unregister(struct usbnet *dev);
void ax88179a_process_rx_ts(struct sk_buff *skb, u64 timestamp_l, u64 timestamp_h);
int ax88179a_hwtstamp_set(struct net_device *netdev,
			  struct kernel_hwtstamp_config *config,
			  struct netlink_ext_ack *extack);

int ax88179a_hwtstamp_get(struct net_device *net,
			  struct kernel_hwtstamp_config *config);

#endif
