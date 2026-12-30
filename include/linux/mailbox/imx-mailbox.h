/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Helpers for passing 32-bit messages by value through the generic i.MX MU
 * mailbox channels.
 */

#ifndef __LINUX_MAILBOX_IMX_MAILBOX_H
#define __LINUX_MAILBOX_IMX_MAILBOX_H

#include <linux/types.h>

/**
 * imx_mu_to_message - encode a 32-bit payload for mbox_send_message()
 * @data: 32-bit message value to transmit
 *
 * NOTE: On 32-bit platforms, the value 0xFFFFFFFF collides with MBOX_NO_MSG
 * ((void *)-1) and will be rejected with -EINVAL by mbox_send_message().
 *
 * Return: @data encoded as a void * pointer for the generic i.MX MU channel.
 */
static inline void *imx_mu_to_message(u32 data)
{
	return (void *)(uintptr_t)data;
}

/**
 * imx_mu_from_message - decode a 32-bit payload from a mailbox callback
 * @data: void * message pointer passed by the generic i.MX MU channel
 *
 * Return: The decoded 32-bit message value.
 */
static inline u32 imx_mu_from_message(void *data)
{
	return (u32)(uintptr_t)data;
}

#endif /* __LINUX_MAILBOX_IMX_MAILBOX_H */
