/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * The following copyright information comes from <linux/tpm.h>,
 * where these definitions originally appeared:
 *
 * Copyright (C) 2004,2007,2008 IBM Corporation
 *
 * Authors:
 * Leendert van Doorn <leendert@watson.ibm.com>
 * Dave Safford <safford@watson.ibm.com>
 * Reiner Sailer <sailer@watson.ibm.com>
 * Kylene Hall <kjhall@us.ibm.com>
 * Debora Velarde <dvelarde@us.ibm.com>
 *
 * Maintained by: <tpmdd_devel@lists.sourceforge.net>
 *
 * Device driver for TCG/TCPA TPM (trusted platform module).
 * Specifications at www.trustedcomputinggroup.org
 */

#ifndef __LINUX_TPM_BUF_H__
#define __LINUX_TPM_BUF_H__

#include <linux/bits.h>
#include <linux/build_bug.h>
#include <linux/stddef.h>
#include <linux/tpm_command.h>
#include <linux/types.h>

enum tpm_buf_flags {
	/* TPM2B format: */
	TPM_BUF_TPM2B		= BIT(0),
	/* The buffer is in invalid and unusable state: */
	TPM_BUF_INVALID		= BIT(1),
};

/*
 * A buffer for constructing and parsing TPM commands, responses and sized
 * (TPM2B) buffers.
 */
struct tpm_buf {
	u8 flags;
	u8 handles;
	u16 length;
	u16 capacity;
	u8 data[TPM_BUFSIZE - 2 * sizeof(u8) - 2 * sizeof(u16)];
} __aligned(4);

static_assert(sizeof(struct tpm_buf) == TPM_BUFSIZE);
/* The first handle follows the 10-byte TPM header. */
static_assert((offsetof(struct tpm_buf, data) + TPM_HEADER_SIZE) % sizeof(u32) == 0);

void tpm_buf_init(struct tpm_buf *buf, u16 tag, u32 ordinal);
void tpm_buf_reset(struct tpm_buf *buf, u16 tag, u32 ordinal);
u16 tpm_buf_length(const struct tpm_buf *buf);
void tpm_buf_append(struct tpm_buf *buf, const void *new_data, u16 new_length);
void tpm_buf_append_u8(struct tpm_buf *buf, const u8 value);
void tpm_buf_append_u16(struct tpm_buf *buf, const u16 value);
void tpm_buf_append_u32(struct tpm_buf *buf, const u32 value);
u8 tpm_buf_read_u8(struct tpm_buf *buf, off_t *offset);
u16 tpm_buf_read_u16(struct tpm_buf *buf, off_t *offset);
u32 tpm_buf_read_u32(struct tpm_buf *buf, off_t *offset);
void tpm_buf_append_handle(struct tpm_buf *buf, u32 handle);

#endif
