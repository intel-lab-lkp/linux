/* SPDX-License-Identifier: GPL-2.0-or-later WITH Linux-syscall-note */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef _UAPI_LINUX_VIRTIO_USB_H
#define _UAPI_LINUX_VIRTIO_USB_H

#include <linux/virtio_types.h>

/*****************************************************************************
 * FEATURE BITS
 */
/* Host controller is supported */
#define VIRTIO_USB_F_HOST 0
/* Device controller is supported */
#define VIRTIO_USB_F_DEVICE 1
/* Role switching is supported */
#define VIRTIO_USB_F_SWITCH_ROLE 2

/*****************************************************************************
 * CONFIGURATION SPACE
 */
struct virtio_usb_config {
	/* # of available ports */
	__le32 ports;
};

/*****************************************************************************
 * COMMON DEFINITIONS
 */
#define VIRTIO_USB_VQ_HOST_COMMAND 0
#define VIRTIO_USB_VQ_HOST_EVENT 1
#define VIRTIO_USB_VQ_HOST_DATA 2
#define VIRTIO_USB_VQ_DEV_COMMAND 3
#define VIRTIO_USB_VQ_DEV_EVENT 4
#define VIRTIO_USB_VQ_DEV_DATA 5
#define VIRTIO_USB_VQ_ROLE_COMMAND 6
#define VIRTIO_USB_VQ_ROLE_EVENT 7
#define VIRTIO_USB_VQ_MAX 8

#define VIRTIO_USB_EP_CONTROL 0
#define VIRTIO_USB_EP_INTERRUPT 1
#define VIRTIO_USB_EP_BULK 2
#define VIRTIO_USB_EP_ISOCHRONOUS 3

#define VIRTIO_USB_S_OK 0
#define VIRTIO_USB_S_ERR_BAD_MSG 1
#define VIRTIO_USB_S_ERR_INTERNAL 2
#define VIRTIO_USB_S_ERR_NO_DEVICE 3
#define VIRTIO_USB_S_ERR_ISO_XFER 4
#define VIRTIO_USB_S_ERR_ISO_BIG 5
#define VIRTIO_USB_S_ERR_DATA_IN 6
#define VIRTIO_USB_S_ERR_DATA_OUT 7
#define VIRTIO_USB_S_ERR_MSG_SIZE 8
#define VIRTIO_USB_S_ERR_OVERFLOW 9
#define VIRTIO_USB_S_ERR_STALL 10
#define VIRTIO_USB_S_ERR_SHORT_PKT 11
#define VIRTIO_USB_S_ERR_CANCELLED 12

struct virtio_usb_cmd_status {
	__le32 code; /* VIRTIO_USB_S_XXX */
} __packed;

/*****************************************************************************
 * HOST COMMAND MESSAGES
 */
#define VIRTIO_USB_CMD_HOST_CANCEL 0
#define VIRTIO_USB_CMD_HOST_STREAMS_ALLOC 1
#define VIRTIO_USB_CMD_HOST_STREAMS_FREE 2

struct virtio_usb_host_cmd_hdr {
	__le32 code; /* VIRTIO_USB_CMD_HOST_XXX */
	__le32 port; /* Port ID */
};

/* VIRTIO_USB_CMD_HOST_CANCEL */
struct virtio_usb_host_cmd_cancel {
	struct virtio_usb_host_cmd_hdr hdr;
	__le64 tag;
};

/* VIRTIO_USB_CMD_HOST_STREAMS_ALLOC/FREE */
struct virtio_usb_host_cmd_streams {
	struct virtio_usb_host_cmd_hdr hdr;
	__le32 number_of_streams;
	__le32 number_of_eps;
};

/*****************************************************************************
 * HOST EVENT MESSAGES
 */
#define VIRTIO_USB_EVT_HOST_PORT_CONNECTED 0
#define VIRTIO_USB_EVT_HOST_PORT_DISCONNECTED 1

/* Maximum number of leaf-device slots per virtual port (physical socket).
 * Each VP's root hub advertises exactly this many ports to the guest hub
 * driver. Leaf devices (direct or behind a physical hub) are flattened
 * into slots 0..VIRTIO_USB_VP_MAX_PORTS-1 of their VP's root hub.
 * Must be <= USB_MAXCHILDREN (31) and <= USB_SS_MAXPORTS (15).
 */
#define VIRTIO_USB_VP_MAX_PORTS 8

/* VIRTIO_USB_EVT_HOST_PORT_CONNECTED/DISCONNECTED */
#define VIRTIO_USB_SPEED_UNKNOWN 0
#define VIRTIO_USB_SPEED_LOW 1
#define VIRTIO_USB_SPEED_FULL 2 /* usb 1.1 */
#define VIRTIO_USB_SPEED_HIGH 3 /* usb 2.0 */
#define VIRTIO_USB_SPEED_SUPER 5 /* usb 3.0 */
#define VIRTIO_USB_SPEED_SUPER_PLUS 6 /* usb 3.1 */

struct virtio_usb_host_port_event {
	__le32 code; /* VIRTIO_USB_EVT_HOST_PORT_XXX */
	__le32 vp_idx; /* virtual port (physical socket) index, 0..nports-1 */
	__le32 port; /* leaf slot within VP, 0..VIRTIO_USB_VP_MAX_PORTS-1 */
	__le32 speed; /* VIRTIO_USB_SPEED_XXX */
};

/*****************************************************************************
 * DEVICE COMMAND MESSAGES
 */
#define VIRTIO_USB_CMD_DEV_GET_ENDPOINT_COUNT 0
#define VIRTIO_USB_CMD_DEV_GET_ENDPOINT_INFO 1
#define VIRTIO_USB_CMD_DEV_PULLUP 2
#define VIRTIO_USB_CMD_DEV_VBUS_DRAW 3
#define VIRTIO_USB_CMD_DEV_EP_ENABLE 4
#define VIRTIO_USB_CMD_DEV_EP_DISABLE 5
#define VIRTIO_USB_CMD_DEV_EP_SET_HALT 6
#define VIRTIO_USB_CMD_DEV_EP_SET_WEDGE 7
#define VIRTIO_USB_CMD_DEV_CANCEL 8
#define VIRTIO_USB_CMD_DEV_GET_FRAME_NUMBER 9
#define VIRTIO_USB_CMD_DEV_SET_SELF_POWERED 10

struct virtio_usb_dev_cmd_hdr {
	__le32 code; /* VIRTIO_USB_CMD_DEV_XXX */
	__le16 port; /* Port ID */
	__le16 endpoint; /* Endpoint ID */
};

/* VIRTIO_USB_CMD_DEV_CANCEL */
struct virtio_usb_dev_cmd_cancel {
	struct virtio_usb_dev_cmd_hdr hdr;
	__le64 tag;
};

/* VIRTIO_USB_CMD_DEV_GET_ENDPOINT_COUNT */
struct virtio_usb_dev_ep_count {
	struct virtio_usb_cmd_status status;
	__le32 count; /* # of supported endpoints */
};

struct virtio_usb_dev_cmd_set_value {
	struct virtio_usb_dev_cmd_hdr hdr;
	__le32 value;
	__le32 padding;
};

/* VIRTIO_USB_CMD_DEV_GET_FRAME_NUMBER */
struct virtio_usb_dev_frame_number {
	struct virtio_usb_cmd_status status;
	__le32 frame_number;
};

#define VIRTIO_USB_DIR_OUT 0
#define VIRTIO_USB_DIR_IN 1

#define VIRTIO_USB_EP_DIR_OUT 0
#define VIRTIO_USB_EP_DIR_IN 0x80

/*
 * VIRTIO_USB_CMD_DEV_GET_ENDPOINT_INFO
 *
 * Response:
 *     struct virtio_usb_cmd_status
 *     struct virtio_usb_dev_ep_info [count]
 */
struct virtio_usb_dev_ep_info {
	__le16 types; /* supported type bit map (1 << VIRTIO_USB_EP_XXX) */
	__le16 directions; /* supported direction bit map (1 << VIRTIO_USB_DIR_XXX) */
	__le16 maxpacket_limit;
	__le16 max_streams;
	__u8 name[16];
};

/*******************************************************************************
 * DEVICE EVENT MESSAGES
 */
#define VIRTIO_USB_EVT_DEV_BIND 0
#define VIRTIO_USB_EVT_DEV_DISCONNECTED 1
#define VIRTIO_USB_EVT_DEV_SETUP 2
#define VIRTIO_USB_EVT_DEV_RESET 3
#define VIRTIO_USB_EVT_DEV_SUSPEND 4
#define VIRTIO_USB_EVT_DEV_RESUME 5
#define VIRTIO_USB_EVT_DEV_UNBIND 6

#define VIRTIO_USB_UDC_NAME_PREFIX_MAX 64

struct virtio_usb_dev_event {
	__le32 code; /* VIRTIO_USB_EVT_DEV_XXX */
	__le16 port; /* Device ID */
	__u8 padding[10];
};

/* VIRTIO_USB_EVT_DEV_BIND */
struct virtio_usb_dev_bind_event {
	__le32 code; /* VIRTIO_USB_EVT_DEV_BIND */
	__le16 port; /* Device ID */
	__u8 max_speed; /* enum usb_device_speed */
	__u8 udc_name_prefix[VIRTIO_USB_UDC_NAME_PREFIX_MAX];
};

/* VIRTIO_USB_EVT_DEV_SETUP */
struct virtio_usb_dev_setup_event {
	__le32 code; /* VIRTIO_USB_EVT_DEV_SETUP */
	__le16 port; /* Device ID */
	__u8 setup[8]; /* setup packet contents */
	__u8 padding[2];
};

/*******************************************************************************
 * HOST/DEVICE DATA MESSAGES
 */
#define VIRTIO_USB_FLAG_SHORT_NOT_OK (1 << 0)
#define VIRTIO_USB_FLAG_ISO_ASAP (1 << 1)
#define VIRTIO_USB_FLAG_ZERO_PACKET (1 << 2)

struct virtio_usb_request {
	__le64 tag;
	__le16 vp_idx; /* virtual port (physical socket) index, host role only */
	__le16 port; /* Port ID (leaf slot within vp_idx for host role) */
	__le16 endpoint; /* Endpoint ID */
	__le16 transfer_type; /* VIRTIO_USB_EP_XXX */
	__le16 transfer_flags; /* VIRTIO_USB_FLAG_XXX */
	__le16 padding;
	union {
		/* transfer_type = VIRTIO_USB_EP_CONTROL */
		struct {
			__u8 setup[8];
		} control;
		/* transfer_type = VIRTIO_USB_EP_INTERRUPT */
		struct {
			__le32 interval;
		} interrupt;
		/* transfer_type = VIRTIO_USB_EP_BULK */
		struct {
			__le32 stream_id;
		} bulk;
		/* transfer_type = VIRTIO_USB_EP_ISOCHRONOUS */
		struct {
			__le32 interval;
			__le32 start_frame;
			__le32 number_of_packets;
			__le32 padding;
		} iso;
	};
};

struct virtio_usb_response {
	__le32 status; /* VIRTIO_USB_S_XXX */
	__le32 actual_length;
	__le32 interval; /* type = VIRTIO_USB_EP_INTERRUPT/ISOCHRONOUS */
	__le32 start_frame; /* type = VIRTIO_USB_EP_ISOCHRONOUS */
};

/*
 * ISO request:
 *     struct virtio_usb_request
 *     struct virtio_usb_iso_packet [number_of_packets]
 * ISO response:
 *     struct virtio_usb_response
 *     struct virtio_usb_iso_status [number_of_packets]
 */
struct virtio_usb_iso_packet {
	__le32 offset;
	__le32 length;
};

struct virtio_usb_iso_status {
	__le32 status; /* VIRTIO_USB_S_XXX */
	__le32 actual_length;
};

/*****************************************************************************
 * ROLE COMMAND MESSAGES
 */
#define VIRTIO_USB_CMD_ROLE_GET 0
/* If VIRTIO_USB_F_SWITCH_ROLE is negotiated */
#define VIRTIO_USB_CMD_ROLE_SET 1

struct virtio_usb_role_cmd_hdr {
	__le32 code; /* VIRTIO_USB_CMD_ROLE_XXX */
	__le32 port; /* Port ID */
};

/* VIRTIO_USB_CMD_ROLE_SET */
struct virtio_usb_role_set {
	struct virtio_usb_role_cmd_hdr hdr;
	__le32 role; /* VIRTIO_USB_ROLE_XXX */
};

/* VIRTIO_USB_CMD_ROLE_GET */
#define VIRTIO_USB_ROLE_HOST 0
#define VIRTIO_USB_ROLE_DEVICE 1

struct virtio_usb_role_info {
	struct virtio_usb_cmd_status status;
	__le32 role; /* VIRTIO_USB_ROLE_XXX */
	__le32 supported_role; /* VIRTIO_USB_F_[HOST|DEVICE|SWITCH_ROLE] */
};

/*****************************************************************************
 * ROLE EVENT MESSAGES
 */
#define VIRTIO_USB_EVT_ROLE_CHANGE 0

struct virtio_usb_role_event {
	__le32 code; /* VIRTIO_USB_EVT_ROLE_XXX */
	__le32 port; /* Port ID */
};

#endif /* _UAPI_LINUX_VIRTIO_USB_H */
