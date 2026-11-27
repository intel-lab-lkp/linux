// SPDX-License-Identifier: GPL-2.0
/*
 * Altera SoCFPGA hardware random number generator driver
 *
 * Copyright (c) 2026 Altera Corporation
 *
 * Front-end for the FCS random number service. This driver contains no
 * session, locking or service-layer logic: the FCS core
 * (drivers/firmware/socfpga-fcs-core.c) is the sole owner of the SDM
 * crypto session and serializes every request. The RNG can only be
 * used while a session is open (e.g. via FCS_IOC_OPEN_SESSION on
 * /dev/socfpga-fcs); socfpga_fcs_core_engine() reports -ENOTCONN otherwise.
 * The error is passed through unchanged. The hwrng core's background
 * entropy thread treats it as a transient failure and retries after a
 * delay, while a read() on /dev/hwrng fails with it.
 */

#include <linux/err.h>
#include <linux/firmware/intel/socfpga-fcs.h>
#include <linux/hw_random.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/random.h>
#include <linux/slab.h>
#include <linux/unaligned.h>

/* Maximum bytes returned by one FCS_DEV_RANDOM_NUMBER_GEN_EXT request. */
#define FCS_RANDOM_EXT_MAX_BYTES	(1020 * 4)

/*
 * The Agilex family SDM prefixes the random data with a 12-byte response
 * header that consists of session ID (4), context ID (4), crypto parameter
 * size (2), DRNG output type (1), crypto process stage (1).
 */
#define FCS_AGILEX_RNG_RESP_HDR_SIZE	12

/* Offset of the context ID in the response header. */
#define FCS_AGILEX_RNG_CONTEXT_ID_OFFSET	4

struct socfpga_fcs_rng {
	struct socfpga_fcs_priv *fcs;
	struct hwrng rng;
};

static int socfpga_fcs_rng_read(struct hwrng *rng, void *buf, size_t max,
				bool wait)
{
	struct socfpga_fcs_rng *frng = container_of(rng, struct socfpga_fcs_rng,
						    rng);
	struct fcs_cmd_params params = { };
	size_t len;
	int ret;

	/* ATF requires a non-zero, 4-byte aligned request size. */
	len = min_t(size_t, max, FCS_RANDOM_EXT_MAX_BYTES) & ~3UL;
	if (!len)
		return -EINVAL;

	params.dst = buf;
	params.dst_len = len;
	/*
	 * SDM requires a non-zero context ID per request; this wrapper
	 * generates it.
	 */
	params.context_id = get_random_u32_above(0);

	/*
	 * No file owns this read. NULL is accepted only for the RNG
	 * command; the session must already be open.
	 */
	ret = socfpga_fcs_core_engine(frng->fcs, NULL,
				      FCS_DEV_RANDOM_NUMBER_GEN_EXT,
				      &params, wait);
	if (ret)
		return ret;

	if (params.status || params.dst_len <= FCS_AGILEX_RNG_RESP_HDR_SIZE)
		return -EIO;

	if (get_unaligned_le32(buf + FCS_AGILEX_RNG_CONTEXT_ID_OFFSET) !=
	    params.context_id)
		return -EIO;

	/* Pass random number data to the caller */
	params.dst_len -= FCS_AGILEX_RNG_RESP_HDR_SIZE;
	memmove(buf, buf + FCS_AGILEX_RNG_RESP_HDR_SIZE, params.dst_len);

	return params.dst_len;
}

static void socfpga_fcs_rng_put(void *data)
{
	socfpga_fcs_put(data);
}

static int socfpga_fcs_rng_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct socfpga_fcs_rng *frng;
	int ret;

	frng = devm_kzalloc(dev, sizeof(*frng), GFP_KERNEL);
	if (!frng)
		return -ENOMEM;

	/* The parent (stratix10-fcs) publishes its state as drvdata. */
	frng->fcs = dev_get_drvdata(dev->parent);
	if (!frng->fcs)
		return -EPROBE_DEFER;

	socfpga_fcs_get(frng->fcs);
	ret = devm_add_action_or_reset(dev, socfpga_fcs_rng_put, frng->fcs);
	if (ret)
		return ret;

	frng->rng.name = "socfpga-fcs-rng";
	frng->rng.read = socfpga_fcs_rng_read;

	return devm_hwrng_register(dev, &frng->rng);
}

static struct platform_driver socfpga_fcs_rng_driver = {
	.driver = {
		.name = "socfpga-fcs-rng",
	},
	.probe = socfpga_fcs_rng_probe,
};
module_platform_driver(socfpga_fcs_rng_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Hang Suan Wang <hang.suan.wang@altera.com>");
MODULE_DESCRIPTION("Altera SoCFPGA FCS Random Number Generator (RNG) driver");
MODULE_ALIAS("platform:socfpga-fcs-rng");
