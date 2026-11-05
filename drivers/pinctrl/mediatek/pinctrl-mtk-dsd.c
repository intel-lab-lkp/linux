// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2026 MediaTek Inc.
 *
 * ACPI _DSD reader for the MediaTek GPIO vendor UUID.
 *
 * This is not a Device Properties UUID, so device_property_read_*() cannot
 * read it. Evaluate _DSD and walk the package directly.
 */

#include <linux/acpi.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uuid.h>

#include "pinctrl-mtk-dsd.h"

static const guid_t mtk_gpio_dsd_uuid =
	GUID_INIT(0x351b4cc0, 0x67a7, 0x4e18,
		  0x83, 0x8c, 0x7f, 0x44, 0xd6, 0xb1, 0x69, 0xd6);

struct mtk_dsd_field {
	const char *name;
	u32 *out;
};

/* Parse a properties package of (name, integer) pairs. */
static bool mtk_dsd_props_from_package(const union acpi_object *props,
				       struct mtk_dsd_field *fields,
				       unsigned int nfields)
{
	unsigned int i, j;
	bool found_chip_id = false;

	if (props->type != ACPI_TYPE_PACKAGE)
		return false;

	for (i = 0; i < props->package.count; i++) {
		const union acpi_object *entry = &props->package.elements[i];
		const union acpi_object *key, *val;

		if (entry->type != ACPI_TYPE_PACKAGE ||
		    entry->package.count != 2)
			continue;

		key = &entry->package.elements[0];
		val = &entry->package.elements[1];

		if (key->type != ACPI_TYPE_STRING ||
		    val->type != ACPI_TYPE_INTEGER)
			continue;

		for (j = 0; j < nfields; j++) {
			if (strcmp(key->string.pointer, fields[j].name))
				continue;

			*fields[j].out = (u32)val->integer.value;
			if (!strcmp(fields[j].name, "ChipId"))
				found_chip_id = true;
			break;
		}
	}

	return found_chip_id;
}

/**
 * mtk_gpio_read_dsd_info - read the MediaTek vendor _DSD
 * @dev: the platform device
 * @info: output, zeroed and then filled in
 *
 * Return: 0 on success, with @info->chip_id valid. -ENODEV if there is no
 * ACPI companion or _DSD, -EINVAL if _DSD is malformed, -ENOENT if the
 * vendor UUID or ChipId is missing.
 */
int mtk_gpio_read_dsd_info(struct device *dev, struct mtk_gpio_dsd_info *info)
{
	acpi_handle handle = ACPI_HANDLE(dev);
	struct acpi_buffer buf = { ACPI_ALLOCATE_BUFFER, NULL };
	union acpi_object *top;
	acpi_status status;
	unsigned int i;
	int ret = -ENOENT;

	struct mtk_dsd_field fields[] = {
		{ "ChipId",              &info->chip_id },
		{ "RegLength",           &info->reg_length },
		{ "EintRegLength",       &info->eint_reg_length },
		{ "TotalGpios",          &info->total_gpios },
		{ "TotalEintPins",       &info->total_eint_pins },
		{ "IoBaseAddrMaxIdx",    &info->io_base_addr_max_idx },
		{ "EintBaseIdx",         &info->eint_base_idx },
		{ "NumberOfPinsPerBank", &info->number_of_pins_per_bank },
		{ "EintModuleIdx",       &info->eint_module_idx },
		{ "BankCount",           &info->bank_count },
	};

	memset(info, 0, sizeof(*info));

	if (!handle)
		return -ENODEV;

	status = acpi_evaluate_object_typed(handle, "_DSD", NULL, &buf,
					    ACPI_TYPE_PACKAGE);
	if (ACPI_FAILURE(status))
		return -ENODEV;

	top = buf.pointer;

	if (!top || top->type != ACPI_TYPE_PACKAGE) {
		ret = -EINVAL;
		goto out_free;
	}

	/* _DSD returns (UUID, properties package) pairs; find ours. */
	for (i = 0; i + 1 < top->package.count; i += 2) {
		const union acpi_object *uuid_obj = &top->package.elements[i];
		const union acpi_object *props_obj = &top->package.elements[i + 1];

		if (uuid_obj->type != ACPI_TYPE_BUFFER ||
		    uuid_obj->buffer.length != 16)
			continue;

		if (!guid_equal((const guid_t *)uuid_obj->buffer.pointer,
				&mtk_gpio_dsd_uuid))
			continue;

		ret = mtk_dsd_props_from_package(props_obj, fields,
						 ARRAY_SIZE(fields)) ?
		      0 : -ENOENT;
		break;
	}

out_free:
	ACPI_FREE(buf.pointer);
	return ret;
}
