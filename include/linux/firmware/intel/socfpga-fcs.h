/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Altera Corporation
 *
 * SDOS-only subset of the SoCFPGA FCS (FPGA Crypto Service) interface,
 * shared between the driver front-end (socfpga-fcs.c) and the command
 * engine (socfpga-fcs-core.c).
 *
 * The command engine deals in kernel pointers only: front-ends own every
 * transfer to and from user space. In-kernel consumers can therefore drive
 * the same engine directly.
 */
#ifndef __SOCFPGA_FCS_H
#define __SOCFPGA_FCS_H

#include <linux/completion.h>
#include <linux/miscdevice.h>
#include <linux/firmware/intel/stratix10-svc-client.h>

#define SDOS_HEADER_SZ		40
#define SDOS_HMAC_SZ		48
#define SDOS_PLAINDATA_MIN_SZ	32
#define SDOS_PLAINDATA_MAX_SZ	32672
#define SDOS_DECRYPTED_MIN_SZ	(SDOS_PLAINDATA_MIN_SZ + SDOS_HEADER_SZ)
#define SDOS_DECRYPTED_MAX_SZ	(SDOS_PLAINDATA_MAX_SZ + SDOS_HEADER_SZ)
#define SDOS_ENCRYPTED_MIN_SZ	(SDOS_PLAINDATA_MIN_SZ + SDOS_HEADER_SZ + SDOS_HMAC_SZ)
#define SDOS_ENCRYPTED_MAX_SZ	(SDOS_PLAINDATA_MAX_SZ + SDOS_HEADER_SZ + SDOS_HMAC_SZ)

/**
 * struct fcs_sdos_req - parameters for one SDOS encrypt/decrypt operation
 * @op_mode: non-zero to encrypt, zero to decrypt
 * @src: input buffer, any kernel address
 * @src_len: number of valid bytes in @src
 * @dst: output buffer, any kernel address
 * @dst_len: on entry the capacity of @dst, on return the number of bytes the
 *           SDM produced
 * @status: SDM mailbox status, valid only when @status_valid is set
 * @status_valid: set by the engine once the mailbox transaction completed,
 *                whether it succeeded or reported a firmware error. Clear
 *                after a transport failure, where no firmware status exists.
 *
 * Every pointer is a kernel address, so the engine never touches user memory.
 */
struct fcs_sdos_req {
	u32		op_mode;
	const void	*src;
	u32		src_len;
	void		*dst;
	u32		dst_len;
	s32		status;
	bool		status_valid;
};

/**
 * Private driver state for the SoCFPGA FCS that holds the SDM/ATF service
 * channel, the lock serialising command submission, and the latest mailbox
 * status/response.
 */
struct socfpga_fcs_priv {
	/* Communication channel */
	struct stratix10_svc_chan *chan;
	struct stratix10_svc_client client;
	struct miscdevice miscdev;
	/*
	 * Held by the driver and by every open file. An fd may outlive driver
	 * detach, so this state is not devm-managed: the firmware channel and
	 * the allocation are released only when the last reference goes.
	 */
	struct kref refcount;
	/* Set on remove(); further operations fail with -ENODEV. */
	bool removed;
	struct completion completion;
	/*
	 * Serializes FCS command submission: guards the session state and the
	 * single in-flight mailbox transaction (completion/status/resp) so only
	 * one SDM request is outstanding at a time. It also covers the whole
	 * lifetime of the service-layer pool buffers, so they cannot outlive
	 * @chan; user-space copying happens outside it.
	 */
	struct mutex lock;
	int status;
	u32 resp;
	u32 session_id;
	/*
	 * True while an SDM session is open. Guarded by @lock. Commands that
	 * need a session check this flag, not session_id: the SDM may return
	 * session id 0, which looks the same as "no session".
	 */
	bool session_opened;
	/*
	 * Opaque token of whoever opened the session (the struct file for
	 * the ioctl front end); guarded by @lock. Only the owner may run
	 * commands on the session or close it. Compared, never dereferenced.
	 */
	const void *session_owner;
	/*
	 * Context ID of the most recent command on this session, generated
	 * fresh per command (see fcs_sdos_crypt()). Non-zero once the first
	 * command has run; it is not an "active context" flag and is not
	 * cleared between commands, only when the session closes.
	 */
	u32 context_id;
	u32 atf_version[3];
	bool atf_version_valid;
};

enum fcs_command_code {
	FCS_DEV_CRYPTO_OPEN_SESSION,
	FCS_DEV_CRYPTO_CLOSE_SESSION,
	FCS_DEV_SDOS_DATA_EXT,
	FCS_DEV_ATF_VERSION,
};

int fcs_sdos_output_size(u32 op_mode, u32 src_len, u32 *out_len);

/*
 * Allocate the per-device FCS state and set up the service channel; reads the
 * ATF version. The state is reference counted; release the driver's reference
 * with fcs_put(). Returns an ERR_PTR on failure.
 */
struct socfpga_fcs_priv *fcs_init(struct device *dev);

/* Take/drop a reference; the last put closes the session and frees the state. */
void fcs_get(struct socfpga_fcs_priv *priv);
void fcs_put(struct socfpga_fcs_priv *priv);

/* Refuse further operations with -ENODEV; call from the remove path. */
void fcs_mark_removed(struct socfpga_fcs_priv *priv);

int fcs_get_atf_version(struct socfpga_fcs_priv *priv, u32 *version);

/*
 * fcs_ctx_begin() opens the session and records @owner as its owner.
 * fcs_ctx_end() closes it. They are separate calls, not one combined
 * operation. Each takes @priv->lock itself; the caller must not hold it.
 * Only one session may be open, and only its owner may use or close it.
 */
int fcs_ctx_begin(struct socfpga_fcs_priv *priv, const void *owner);
int fcs_ctx_end(struct socfpga_fcs_priv *priv, const void *owner);

/*
 * Perform an SDOS (Secure Data Object Service) encrypt/decrypt operation on
 * the session opened by @owner.
 */
int fcs_sdos_crypt(struct socfpga_fcs_priv *priv, const void *owner,
		   struct fcs_sdos_req *req);

#endif /* SOCFPGA_FCS_H */
