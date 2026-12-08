/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * Copyright (c) 2020 Synopsys, Inc. and/or its affiliates.
 * Copyright (c) 2026 Google LLC
 *
 * Author: Vitor Soares <vitor.soares@synopsys.com>
 */

#ifndef _UAPI_I3C_DEV_H_
#define _UAPI_I3C_DEV_H_

#include <linux/const.h>
#include <linux/ioctl.h>
#include <linux/types.h>

/* IOCTL commands */
#define I3C_DEV_IOC_MAGIC	0x07

#define I3C_DEV_DIR_WRITE	0
#define I3C_DEV_DIR_READ	1

/**
 * enum i3c_xfer_mode - I3C xfer mode ids
 * @I3C_HDR_DDR: DDR mode
 * @I3C_HDR_TSP: TSP mode
 * @I3C_HDR_TSL: TSL mode
 * @I3C_SDR: SDR mode (NOT HDR mode)
 */
enum i3c_xfer_mode {
	/* HDR modes are numbered by their bit position in GETCAPS byte 1 */
	I3C_HDR_DDR = 0,
	I3C_HDR_TSP = 1,
	I3C_HDR_TSL = 2,
	/* SDR uses a bit no HDR mode can take */
	I3C_SDR = 31,
};

/**
 * struct i3c_ioc_xfer - I3C ioctl transfer
 * @data: Pointer to the userspace buffer with transmit or receive data.
 * @len: Length of the data buffer, in bytes.
 * @actual_len: Number of bytes actually received on a read (output).
 * @direction: Transfer direction in SDR mode (I3C_DEV_DIR_WRITE or
 *	       I3C_DEV_DIR_READ).
 * @cmd: Command code in HDR modes (0x00-0x7f write, 0x80-0xff read).
 * @mode: Transfer mode (enum i3c_xfer_mode). All transfers passed to one
 *	  I3C_IOC_XFER call must use the same mode.
 * @pad: Reserved for future extensions; must be zeroed.
 */
struct i3c_ioc_xfer {
	__u64 data;
	__u16 len;
	__u16 actual_len;
	union {
		__u8 direction;
		__u8 cmd;
	};
	__u8 mode;
	__u8 pad[2];
};

/* Features reported in struct i3c_ioc_caps.features */
#define I3C_CAP_XFER		_BITULL(0)	/* I3C_IOC_XFER is supported */

/* Size of the first published version of struct i3c_ioc_caps */
#define I3C_IOC_CAPS_SIZE_VER0	32

/**
 * struct i3c_ioc_caps - i3cdev capabilities
 * @size: Size of this structure, in bytes. Userspace sets it before calling
 *	  I3C_IOC_GET_CAPS; the kernel fills in at most @size bytes and sets
 *	  @size to the number of bytes it filled in.
 * @xfer_modes: Bit N is set if I3C_IOC_XFER can use transfer mode N
 *		(enum i3c_xfer_mode) with this target. (1U << I3C_SDR) is
 *		always set.
 * @features: Bitmask of I3C_CAP_* features supported by the kernel.
 * @max_xfers: Maximum number of transfers in one I3C_IOC_XFER call.
 * @max_total_len: Maximum total length, in bytes, of the data buffers of
 *		   all transfers in one I3C_IOC_XFER call.
 * @max_write_len: Maximum length, in bytes, of one SDR write: the smaller of
 *		   the target's maximum write length (MWL) and the
 *		   controller's limit, or 0 if neither reports one. Longer
 *		   SDR writes are rejected.
 * @max_read_len: Maximum length, in bytes, of one SDR read: the smaller of
 *		  the target's maximum read length (MRL) and the controller's
 *		  limit, or 0 if neither reports one. Longer SDR reads in
 *		  I3C_IOC_XFER are rejected, and read() asks for at most this
 *		  many bytes. The target may still end a read early.
 */
struct i3c_ioc_caps {
	__u32 size;
	__u32 xfer_modes;
	__u64 features;
	__u32 max_xfers;
	__u32 max_total_len;
	__u32 max_write_len;
	__u32 max_read_len;
};

#define __I3C_XFER_SIZE(type)	\
	((((sizeof(struct i3c_ioc_xfer)) * (type)) < (1 << _IOC_SIZEBITS)) \
	? ((sizeof(struct i3c_ioc_xfer)) * (type)) : 0)

#define I3C_XFER_SIZE(N)	__I3C_XFER_SIZE(N)

#define I3C_IOC_XFER(N)	\
	_IOC(_IOC_READ | _IOC_WRITE, I3C_DEV_IOC_MAGIC, 0x40, I3C_XFER_SIZE(N))

#define I3C_IOC_GET_CAPS	\
	_IOWR(I3C_DEV_IOC_MAGIC, 0x41, struct i3c_ioc_caps)

#endif
