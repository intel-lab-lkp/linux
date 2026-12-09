/* SPDX-License-Identifier: GPL-2.0+ WITH Linux-syscall-note */
/*
 * g_uvc.h  --  USB Video Class Gadget driver API
 *
 * Copyright (C) 2009-2010 Laurent Pinchart <laurent.pinchart@ideasonboard.com>
 */

#ifndef __LINUX_USB_G_UVC_H
#define __LINUX_USB_G_UVC_H

#include <linux/ioctl.h>
#include <linux/types.h>
#include <linux/usb/ch9.h>

#define UVC_EVENT_FIRST			(V4L2_EVENT_PRIVATE_START + 0)
#define UVC_EVENT_CONNECT		(V4L2_EVENT_PRIVATE_START + 0)
#define UVC_EVENT_DISCONNECT		(V4L2_EVENT_PRIVATE_START + 1)
#define UVC_EVENT_STREAMON		(V4L2_EVENT_PRIVATE_START + 2)
#define UVC_EVENT_STREAMOFF		(V4L2_EVENT_PRIVATE_START + 3)
#define UVC_EVENT_SETUP			(V4L2_EVENT_PRIVATE_START + 4)
#define UVC_EVENT_DATA			(V4L2_EVENT_PRIVATE_START + 5)
#define UVC_EVENT_STATUS_COMPLETE	(V4L2_EVENT_PRIVATE_START + 6)
#define UVC_EVENT_LAST			(V4L2_EVENT_PRIVATE_START + 6)

#define UVC_STRING_CONTROL_IDX			0
#define UVC_STRING_STREAMING_IDX		1

struct uvc_request_data {
	__s32 length;
	__u8 data[60];
};

struct uvc_status_request {
	__u32 length;
	__u32 flags;
	__u32 cookie;
	__u32 reserved[3];
	__u8 data[64];
};

struct uvc_status_event {
	__s32 status;
	__u32 actual;
	__u32 cookie;
	__u32 reserved;
};

struct uvc_event {
	union {
		enum usb_device_speed speed;
		struct usb_ctrlrequest req;
		struct uvc_request_data data;
		struct uvc_status_event status;
	};
};

#define UVCIOC_SEND_RESPONSE		_IOW('U', 1, struct uvc_request_data)
#define UVCIOC_SEND_STATUS		_IOW('U', 2, struct uvc_status_request)

#endif /* __LINUX_USB_G_UVC_H */
