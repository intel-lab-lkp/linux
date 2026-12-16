// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Altera Corporation
 */

#include <linux/math.h>
#include <linux/minmax.h>
#include <linux/random.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/unaligned.h>
#include <linux/firmware/intel/socfpga-fcs.h>
#include <uapi/misc/socfpga-fcs-crypto.h>

/* Largest request ATF accepts, in bytes include header. */
#define FCS_RANDOM_MAX_SZ			4080U

/*
 * The SDM puts a 12-byte header before the random bytes, inside the
 * request size: session ID (4), context ID (4), crypto parameter size (2),
 * DRNG output type (1) and process stage (1).
 */
#define RNG_RESP_HDR_SZ				12
#define RNG_CONTEXT_ID_OFFSET			4

/**
 * fcs_random_gen() - request random bytes from the SDM
 * @priv: FCS device state
 * @owner: file that opened the session
 * @params: request; the caller sets dst and dst_len
 *
 * Sets a new context ID, sends the request and checks the reply header.
 * @params->status is valid whenever @params->status_valid is set, even if
 * this function fails.
 *
 * Return: number of random bytes, starting RNG_RESP_HDR_SZ bytes into
 * @params->dst, or a negative errno.
 */
static int fcs_random_gen(struct socfpga_fcs_priv *priv, const void *owner,
			  struct fcs_cmd_params *params)
{
	const u8 *buf = params->dst;
	int ret;

	params->context_id = get_random_u32_above(0);

	ret = socfpga_fcs_core_engine(priv, owner, FCS_DEV_RANDOM_NUMBER_GEN_EXT,
				      params, true);
	if (ret)
		return ret;

	if (params->status)
		return -EIO;

	/* The reply must be longer than the header and carry our context ID. */
	if (params->dst_len <= RNG_RESP_HDR_SZ ||
	    get_unaligned_le32(buf + RNG_CONTEXT_ID_OFFSET) != params->context_id)
		return -EIO;

	return params->dst_len - RNG_RESP_HDR_SZ;
}

/**
 * fcs_random() - handle FCS_IOC_RANDOM
 * @priv: FCS device state
 * @file: open file; it must own the session
 * @uarg: user pointer to a struct fcs_ioc_random
 *
 * On success, copies the random bytes to dst and their count to size.
 * Writes the SDM status to error_code whenever the SDM replied.
 *
 * Return: 0 on success, negative errno on failure.
 */
long fcs_random(struct socfpga_fcs_priv *priv, struct file *file,
		void __user *uarg)
{
	struct fcs_ioc_random __user *uioc = uarg;
	struct fcs_cmd_params params = { };
	struct fcs_ioc_random u;
	u8 *buf;
	long ret;

	if (copy_from_user(&u, uarg, sizeof(u)))
		return -EFAULT;

	/* flags and reserved are kept for future use and must be 0. */
	if (u.flags || u.reserved || !u.dst)
		return -EINVAL;

	/* ATF accepts only whole 32-bit words, header included. */
	params.dst_len = round_down(min(u.size, FCS_RANDOM_MAX_SZ), 4);
	if (!params.dst_len)
		return -EINVAL;

	buf = kmalloc(params.dst_len, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	params.dst = buf;

	ret = fcs_random_gen(priv, file, &params);
	if (ret >= 0) {
		u32 len = ret;

		ret = 0;
		if (copy_to_user(u64_to_user_ptr(u.dst), buf + RNG_RESP_HDR_SZ, len) ||
		    put_user(len, &uioc->size))
			ret = -EFAULT;
	}

	/* If an earlier step already failed, keep that error. */
	if (params.status_valid && put_user(params.status, &uioc->error_code) &&
	    !ret)
		ret = -EFAULT;

	kfree_sensitive(buf);

	return ret;
}
