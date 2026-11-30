// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2026 MediaTek Inc.
 *
 * ACPI probe helper for MediaTek Paris pin controllers.
 *
 * Several SoCs describe their pin controller with the same _HID. Each SoC
 * driver matches that _HID and calls mtk_pinctrl_acpi_probe() with its own
 * SoC data and ChipId. The ChipId is read from a vendor _DSD; the device is
 * left to the next driver when it does not match.
 *
 * The _DSD uses a MediaTek UUID rather than the Device Properties UUID, so
 * device_property_read_*() cannot read it. Evaluate _DSD and walk the
 * package directly instead.
 */

#include <linux/acpi.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/string.h>
#include <linux/uuid.h>

#include "mtk-eint.h"
#include "pinctrl-mtk-acpi.h"
#include "pinctrl-mtk-common-v2.h"
#include "pinctrl-paris.h"

static const guid_t mtk_acpi_dsd_guid =
	GUID_INIT(0x351b4cc0, 0x67a7, 0x4e18,
		  0x83, 0x8c, 0x7f, 0x44, 0xd6, 0xb1, 0x69, 0xd6);

struct mtk_acpi_dsd {
	u32 chip_id;
	u32 total_gpios;
	u32 total_eint_pins;
};

/* Parse a package of (name, integer) pairs. */
static int mtk_acpi_dsd_parse(const union acpi_object *props,
			      struct mtk_acpi_dsd *dsd)
{
	bool have_chip_id = false;
	unsigned int i;

	if (props->type != ACPI_TYPE_PACKAGE)
		return -EINVAL;

	for (i = 0; i < props->package.count; i++) {
		const union acpi_object *prop = &props->package.elements[i];
		const union acpi_object *key, *val;

		if (prop->type != ACPI_TYPE_PACKAGE || prop->package.count != 2)
			continue;

		key = &prop->package.elements[0];
		val = &prop->package.elements[1];
		if (key->type != ACPI_TYPE_STRING ||
		    val->type != ACPI_TYPE_INTEGER)
			continue;

		if (!strcmp(key->string.pointer, "ChipId")) {
			dsd->chip_id = val->integer.value;
			have_chip_id = true;
		} else if (!strcmp(key->string.pointer, "TotalGpios")) {
			dsd->total_gpios = val->integer.value;
		} else if (!strcmp(key->string.pointer, "TotalEintPins")) {
			dsd->total_eint_pins = val->integer.value;
		}
	}

	return have_chip_id ? 0 : -ENOENT;
}

static int mtk_acpi_dsd_read(struct device *dev, struct mtk_acpi_dsd *dsd)
{
	struct acpi_buffer buf = { ACPI_ALLOCATE_BUFFER, NULL };
	acpi_handle handle = ACPI_HANDLE(dev);
	const union acpi_object *pkg;
	acpi_status status;
	unsigned int i;
	int ret = -ENOENT;

	if (!handle)
		return -ENODEV;

	status = acpi_evaluate_object_typed(handle, "_DSD", NULL, &buf,
					    ACPI_TYPE_PACKAGE);
	if (ACPI_FAILURE(status))
		return -ENODEV;

	/* _DSD is a list of (UUID, package) pairs. */
	pkg = buf.pointer;
	for (i = 0; i + 1 < pkg->package.count; i += 2) {
		const union acpi_object *uuid = &pkg->package.elements[i];

		if (uuid->type != ACPI_TYPE_BUFFER ||
		    uuid->buffer.length != sizeof(guid_t) ||
		    !guid_equal((const guid_t *)uuid->buffer.pointer,
				&mtk_acpi_dsd_guid))
			continue;

		ret = mtk_acpi_dsd_parse(&pkg->package.elements[i + 1], dsd);
		break;
	}

	ACPI_FREE(buf.pointer);
	return ret;
}

/**
 * mtk_pinctrl_acpi_probe() - probe a MediaTek pin controller on ACPI
 * @pdev: platform device
 * @soc: SoC data of the calling driver
 * @chip_id: _DSD ChipId value that identifies the calling driver's SoC
 *
 * Return: 0 on success, -ENODEV if the device belongs to another SoC,
 * or a negative error code on failure.
 */
int mtk_pinctrl_acpi_probe(struct platform_device *pdev,
			   const struct mtk_pin_soc *soc, u32 chip_id)
{
	struct device *dev = &pdev->dev;
	struct mtk_acpi_dsd dsd = { };
	int ret;

	ret = mtk_acpi_dsd_read(dev, &dsd);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to read ChipId from _DSD\n");

	/* The _HID is shared between SoCs, let the matching driver bind. */
	if (dsd.chip_id != chip_id) {
		dev_dbg(dev, "ChipId %u, expected %u\n", dsd.chip_id, chip_id);
		return -ENODEV;
	}

	if (dsd.total_gpios && dsd.total_gpios != soc->npins)
		dev_warn(dev, "_DSD reports %u GPIOs, driver has %u\n",
			 dsd.total_gpios, soc->npins);

	if (dsd.total_eint_pins && soc->eint_hw &&
	    dsd.total_eint_pins != soc->eint_hw->ap_num)
		dev_warn(dev, "_DSD reports %u EINTs, driver has %u\n",
			 dsd.total_eint_pins, soc->eint_hw->ap_num);

	return mtk_paris_pinctrl_probe_soc(pdev, soc);
}
EXPORT_SYMBOL_GPL(mtk_pinctrl_acpi_probe);

MODULE_DESCRIPTION("MediaTek ACPI pinctrl probe helper");
MODULE_LICENSE("GPL");
