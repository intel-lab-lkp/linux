/* SPDX-License-Identifier: GPL-2.0 */
/*
 * ACPI Time and Alarm Device (TAD) definitions (ACPI 6.6, Section 9.17)
 */
#ifndef __ACPI_TAD_H
#define __ACPI_TAD_H

#include <linux/acpi.h>
#include <linux/bits.h>
#include <linux/platform_device.h>
#include <linux/types.h>

#define ACPI_TAD_HID		"ACPI000E"

/* ACPI TAD capability flags (ACPI 6.6, Section 9.17.2) */
#define ACPI_TAD_AC_WAKE	BIT(0)
#define ACPI_TAD_DC_WAKE	BIT(1)
#define ACPI_TAD_RT		BIT(2)
#define ACPI_TAD_RT_IN_MS	BIT(3)
#define ACPI_TAD_S4_S5__GWS	BIT(4)
#define ACPI_TAD_AC_S4_WAKE	BIT(5)
#define ACPI_TAD_AC_S5_WAKE	BIT(6)
#define ACPI_TAD_DC_S4_WAKE	BIT(7)
#define ACPI_TAD_DC_S5_WAKE	BIT(8)

#if IS_ENABLED(CONFIG_ACPI_TAD) && IS_ENABLED(CONFIG_RTC_CLASS)
/**
 * acpi_tad_rtc_available - Check if the RTC can be driven via the ACPI TAD
 *
 * Check if there is a TAD that the acpi-tad driver will register an RTC class
 * device for.
 *
 * Context: Process context, after the ACPI namespace has been scanned.
 *
 * Return: %true if acpi-tad will provide an RTC, %false otherwise.
 */
static inline bool acpi_tad_rtc_available(void)
{
	struct acpi_device *adev;
	unsigned long long caps;
	struct device *dev;
	acpi_status status;

	adev = acpi_dev_get_first_match_dev(ACPI_TAD_HID, NULL, -1);
	if (!adev)
		return false;

	dev = bus_find_device_by_acpi_dev(&platform_bus_type, adev);
	if (!dev) {
		acpi_dev_put(adev);
		return false;
	}
	put_device(dev);

	status = acpi_evaluate_integer(adev->handle, "_GCP", NULL, &caps);
	acpi_dev_put(adev);

	return ACPI_SUCCESS(status) && (caps & ACPI_TAD_RT);
}
#else
static inline bool acpi_tad_rtc_available(void)
{
	return false;
}
#endif /* CONFIG_ACPI_TAD && CONFIG_RTC_CLASS */

#endif /* __ACPI_TAD_H */
