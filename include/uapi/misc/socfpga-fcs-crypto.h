/* SPDX-License-Identifier: GPL-2.0-only WITH Linux-syscall-note */
/*
 * Description:
 * This driver is developed for the SDM SoCFPGA Crypto Service (FCS). The
 * caller must call FCS_IOC_OPEN_SESSION and close it with
 * FCS_IOC_CLOSE_SESSION (also done automatically on fd close) in order to
 * use the SDM crypto services. The caller owns the crypto session lifecycle
 * once it opens it.
 * Only one session may be open at a time across the whole device. The
 * per-request context ID is managed by the kernel internally and is not
 * part of the user ABI.
 * The driver also provides an ioctl interface for the SDOS
 * (Secure Data Object Service) for encrypt/decrypt operation using SDOS
 * service root key certificate.
 */
#ifndef __SOCFPGA_FCS_CRYPTO_H
#define __SOCFPGA_FCS_CRYPTO_H

/**
 * struct fcs_ioc_sdos - argument for FCS_IOC_SDOS
 * @error_code: address of a ``__s32`` that receives the SDM status. Written
 *		whenever the request reached the SDM, including when the SDM
 *		reported a failure, and left unchanged otherwise. Initialise
 *		it to 0 before the call.
 * @src: address of the input buffer
 * @dst: address of the output buffer. Must be non-NULL.
 * @dst_size: address of a ``__u32``. On entry it holds the capacity of @dst
 *	      in bytes; on success the kernel overwrites it with the number of
 *	      bytes the SDM produced. Must be non-NULL.
 * @op_mode: non-zero to encrypt, zero to decrypt
 * @src_size: number of bytes at @src. For encrypt the input is a 40-byte
 *	      header followed by 32..32672 bytes of plaintext; for decrypt it
 *	      additionally carries a trailing 48-byte HMAC.
 *
 * The four ``__u64`` members carry user-space addresses as fixed-width
 * values, so the structure has the same layout for 32-bit and 64-bit callers.
 *
 * For an encrypt request the owner ID is read from the caller-supplied header
 * as a little-endian 64-bit value at offset 12 and is passed to the SDM with
 * the request.
 */
struct fcs_ioc_sdos {
	__u64 error_code;	/* __user ptr to __s32 (out)              */
	__u64 src;		/* __user ptr to input buffer (in)        */
	__u64 dst;		/* __user ptr to output buffer (out)      */
	__u64 dst_size;		/* __user ptr to __u32 capacity/len (in/out) */
	__u32 op_mode;		/* (in)  */
	__u32 src_size;		/* (in)  */
};

#define FCS_IOC_MAGIC		0xA6

/*
 * DOC: FCS_IOC_OPEN_SESSION
 *
 * Open a crypto session on the SDM. Only one session may be open at a time
 * for the whole device, and it belongs to the file description that opened
 * it: only that file may run commands on it or close it. A second open fails
 * with ``EBUSY`` until the first is closed.
 *
 * Return: 0 on success, -1 on failure with ``errno`` set.
 *
 * ===========  =======================================================
 * Error        Description
 * ===========  =======================================================
 * EBUSY        A session is already open.
 * ENODEV       The device was unbound while the file descriptor was
 *              open.
 * EIO          The SDM reported a fatal error opening the session.
 * ERESTARTSYS  A signal arrived while waiting for another request.
 * ===========  =======================================================
 */
#define FCS_IOC_OPEN_SESSION		_IO(FCS_IOC_MAGIC, 1)

/*
 * DOC: FCS_IOC_CLOSE_SESSION
 *
 * Close the crypto session on the SDM. A no-op, returning 0, if no session
 * is open. Also performed automatically when the owning file is closed.
 *
 * Return: 0 on success, -1 on failure with ``errno`` set.
 *
 * ======  ============================================================
 * Error   Description
 * ======  ============================================================
 * EPERM   The session was opened through a different file.
 * EIO     The SDM reported a fatal error closing the session. The local
 *         session state is dropped regardless, so a future open is not
 *         blocked.
 * ======  ============================================================
 */
#define FCS_IOC_CLOSE_SESSION		_IO(FCS_IOC_MAGIC, 2)

/**
 * DOC: FCS_IOC_SDOS
 *
 * Encrypt or decrypt one SDOS object. Takes a pointer to a
 * &struct fcs_ioc_sdos. Requires a crypto session opened beforehand with
 * FCS_IOC_OPEN_SESSION on the same file; fails with ``ENOTCONN`` if no
 * session is open and ``EPERM`` if another file owns it.
 *
 * The SDM derives the working key from a device-unique SDOS root key that
 * never leaves the secure boundary, so the host never handles raw key
 * material. Only one SDM transaction is in flight at a time.
 *
 * A failed request, for any reason, never closes the session: it is left
 * open for the caller to retry or to close explicitly with
 * FCS_IOC_CLOSE_SESSION.
 *
 * Return: 0 on success, -1 on failure with ``errno`` set. The SDM status for
 * the request is written to the ``__s32`` addressed by ``error_code``; some
 * non-zero statuses indicate success with a warning. See
 * Documentation/misc-devices/socfpga-fcs.rst for the error codes and the SDM
 * status values.
 */
#define FCS_IOC_SDOS		_IOWR(FCS_IOC_MAGIC, 3, struct fcs_ioc_sdos)

#endif /* __SOCFPGA_FCS_CRYPTO_H */
