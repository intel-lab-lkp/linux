// SPDX-License-Identifier: GPL-2.0-only
/*
 * NVIDIA GHES vendor record handler
 *
 * Copyright (c) 2026, NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 */

#include <linux/acpi.h>
#include <linux/build_bug.h>
#include <linux/cper.h>
#include <linux/module.h>
#include <linux/overflow.h>
#include <linux/platform_device.h>
#include <linux/ratelimit.h>
#include <linux/types.h>
#include <linux/unaligned.h>
#include <linux/uuid.h>
#include <acpi/ghes.h>

enum nvidia_ghes_format {
	NVIDIA_GHES_FORMAT_UNKNOWN,
	NVIDIA_GHES_FORMAT_GRACE,
};

struct nvidia_ghes_grace_reg {
	__le64 addr;
	__le64 val;
} __packed;

struct nvidia_ghes_decoded {
	enum nvidia_ghes_format format;
	char signature[17];
	u16 error_type;
	u16 error_instance;
	u8 severity;
	u8 socket;
	u8 number_regs;
	u64 instance_base;
	const struct nvidia_ghes_grace_reg *grace_regs;
};

/* Bound the notifier stack frame. */
static_assert(sizeof(struct nvidia_ghes_decoded) <= 128);

static const guid_t nvidia_grace_sec_guid =
	GUID_INIT(0x6d5244f2, 0x2712, 0x11ec,
		  0xbe, 0xa7, 0xcb, 0x3f, 0xdb, 0x95, 0xc7, 0x86);

/* Grace CPER section wire layout (header without flexible register array). */
struct cper_sec_nvidia {
	char	signature[16];
	__le16	error_type;
	__le16	error_instance;
	u8	severity;
	u8	socket;
	u8	number_regs;
	u8	reserved;
	__le64	instance_base;
	struct nvidia_ghes_grace_reg regs[] __counted_by(number_regs);
} __packed;

static_assert(sizeof(struct cper_sec_nvidia) == 32);

struct nvidia_ghes_private {
	struct notifier_block	nb;
	struct device		*dev;
};

static int nvidia_ghes_decode_grace(const void *buf, size_t len,
				    struct nvidia_ghes_decoded *decoded)
{
	const struct cper_sec_nvidia *nvidia_err = buf;

	if (!buf || !decoded)
		return -EINVAL;
	if (len < sizeof(*nvidia_err))
		return -ENODATA;

	memset(decoded, 0, sizeof(*decoded));
	decoded->format = NVIDIA_GHES_FORMAT_GRACE;
	memcpy(decoded->signature, nvidia_err->signature, sizeof(nvidia_err->signature));
	decoded->signature[sizeof(nvidia_err->signature)] = '\0';
	decoded->error_type = get_unaligned_le16(&nvidia_err->error_type);
	decoded->error_instance = get_unaligned_le16(&nvidia_err->error_instance);
	decoded->severity = nvidia_err->severity;
	decoded->socket = nvidia_err->socket;
	decoded->number_regs = nvidia_err->number_regs;
	decoded->instance_base = get_unaligned_le64(&nvidia_err->instance_base);

	if (len < struct_size(nvidia_err, regs, decoded->number_regs))
		return -ENODATA;
	if (decoded->number_regs)
		decoded->grace_regs = nvidia_err->regs;

	return 0;
}

static int nvidia_ghes_grace_reg_pair(const struct nvidia_ghes_decoded *decoded,
				      unsigned int index, u64 *addr, u64 *val)
{
	const struct nvidia_ghes_grace_reg *regs;

	if (!decoded || decoded->format != NVIDIA_GHES_FORMAT_GRACE || !addr || !val)
		return -EINVAL;
	if (decoded->number_regs && !decoded->grace_regs)
		return -EINVAL;
	if (index >= decoded->number_regs)
		return -ERANGE;

	regs = decoded->grace_regs;
	*addr = get_unaligned_le64(&regs[index].addr);
	*val = get_unaligned_le64(&regs[index].val);

	return 0;
}

static enum nvidia_ghes_format nvidia_ghes_format_from_guid(const guid_t *guid)
{
	if (guid_equal(guid, &nvidia_grace_sec_guid))
		return NVIDIA_GHES_FORMAT_GRACE;
	return NVIDIA_GHES_FORMAT_UNKNOWN;
}

static void nvidia_ghes_print_grace(struct device *dev,
				    const struct nvidia_ghes_decoded *decoded,
				    bool recoverable)
{
	const char *level = recoverable ? KERN_ERR : KERN_INFO;
	u64 addr, val;

	dev_printk(level, dev, "signature: %*pE\n",
		   (int)strnlen(decoded->signature, sizeof(decoded->signature)),
		   decoded->signature);
	dev_printk(level, dev, "error_type: %u\n", decoded->error_type);
	dev_printk(level, dev, "error_instance: %u\n", decoded->error_instance);
	dev_printk(level, dev, "severity: %u\n", decoded->severity);
	dev_printk(level, dev, "socket: %u\n", decoded->socket);
	dev_printk(level, dev, "number_regs: %u\n", decoded->number_regs);
	dev_printk(level, dev, "instance_base: 0x%016llx\n",
		   decoded->instance_base);

	for (int i = 0; i < decoded->number_regs; i++) {
		if (nvidia_ghes_grace_reg_pair(decoded, i, &addr, &val))
			break;
		dev_printk(level, dev, "register[%d]: address=0x%016llx value=0x%016llx\n",
			   i, addr, val);
	}
}

static bool nvidia_ghes_low_severity(u32 severity)
{
	return severity == CPER_SEV_CORRECTED || severity == CPER_SEV_INFORMATIONAL;
}

static int nvidia_ghes_notify_grace(struct device *dev,
				    struct acpi_hest_generic_data *gdata,
				    bool recoverable,
				    struct nvidia_ghes_decoded *decoded)
{
	static DEFINE_RATELIMIT_STATE(failure_rs, DEFAULT_RATELIMIT_INTERVAL,
				     DEFAULT_RATELIMIT_BURST);
	u32 len = acpi_hest_get_error_length(gdata);
	int ret;

	ret = nvidia_ghes_decode_grace(acpi_hest_get_payload(gdata), len, decoded);
	if (ret && nvidia_ghes_low_severity(gdata->error_severity) &&
	    !__ratelimit(&failure_rs))
		return NOTIFY_OK;

	if (decoded->format != NVIDIA_GHES_FORMAT_GRACE) {
		dev_err(dev, "Section too small (%u < %zu)\n",
			len, sizeof(struct cper_sec_nvidia));
		return NOTIFY_OK;
	}

	dev_printk(recoverable ? KERN_ERR : KERN_INFO, dev,
		   "NVIDIA CPER section, error_data_length: %u\n", len);
	nvidia_ghes_print_grace(dev, decoded, recoverable);
	if (ret) {
		size_t min_size = struct_size_t(struct cper_sec_nvidia, regs,
					       decoded->number_regs);

		dev_err(dev, "Invalid number_regs %u (section size %u, need %zu)\n",
			decoded->number_regs, len, min_size);
	}

	return NOTIFY_OK;
}

static int nvidia_ghes_notify(struct notifier_block *nb,
			      unsigned long event, void *data)
{
	struct acpi_hest_generic_data *gdata = data;
	struct nvidia_ghes_decoded decoded = {};
	struct nvidia_ghes_private *priv;
	guid_t sec_guid;

	import_guid(&sec_guid, gdata->section_type);
	if (nvidia_ghes_format_from_guid(&sec_guid) == NVIDIA_GHES_FORMAT_UNKNOWN)
		return NOTIFY_DONE;

	priv = container_of(nb, struct nvidia_ghes_private, nb);

	return nvidia_ghes_notify_grace(priv->dev, gdata,
				       event >= GHES_SEV_RECOVERABLE,
				       &decoded);
}

static int nvidia_ghes_probe(struct platform_device *pdev)
{
	struct nvidia_ghes_private *priv;
	int ret;

	priv = devm_kmalloc_obj(&pdev->dev, *priv);
	if (!priv)
		return -ENOMEM;

	*priv = (struct nvidia_ghes_private) {
		.nb.notifier_call = nvidia_ghes_notify,
		.dev = &pdev->dev,
	};

	ret = devm_ghes_register_vendor_record_notifier(&pdev->dev, &priv->nb);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "Failed to register NVIDIA GHES vendor record notifier\n");

	return 0;
}

static const struct acpi_device_id nvidia_ghes_acpi_match[] = {
	{ .id = "NVDA2012" },
	{ }
};
MODULE_DEVICE_TABLE(acpi, nvidia_ghes_acpi_match);

static struct platform_driver nvidia_ghes_driver = {
	.driver = {
		.name = "nvidia-ghes",
		.acpi_match_table = nvidia_ghes_acpi_match,
	},
	.probe = nvidia_ghes_probe,
};
module_platform_driver(nvidia_ghes_driver);

MODULE_AUTHOR("Kai-Heng Feng <kaihengf@nvidia.com>");
MODULE_DESCRIPTION("NVIDIA GHES vendor CPER record handler");
MODULE_LICENSE("GPL");
