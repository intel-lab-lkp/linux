// SPDX-License-Identifier: GPL-2.0-only
/*
 * cpm_d3cold.c - Work around AMD CPM D3cold tables that notify a missing dGPU
 *
 * The AMD CPM D3cold SSDT (OEM table ID "CPMD3CLD") handles the dGPU hotplug
 * GPE with:
 *
 *	Scope (\_GPE) { Method (_L05) { Notify (\_SB.PCI0.GPP0.VGA, 0x81) } }
 *
 * On boards where the dGPU sits behind an on-package PCIe switch the device is
 * \_SB.PCI0.GPP0.SWUS.SWDS.VGA and \_SB.PCI0.GPP0.VGA does not exist.  The
 * interpreter correctly aborts _L05 with AE_NOT_FOUND, the Notify is lost and
 * a dGPU in D3cold is never woken for the hotplug.  Other tables from the same
 * firmware (e.g. the _L00 handler) already guard both paths with CondRefOf().
 *
 * Aliasing the missing name is not an option: those other tables would then
 * see both paths and dispatch to the dGPU twice.  Instead, on boards known to
 * be affected, load a small SSDT that notifies the real node and run it from a
 * GPE handler that replaces _L05.
 *
 * The built-in SSDT is the following, compiled with iasl:
 *
 *	DefinitionBlock ("", "SSDT", 2, "LINUX", "CPML05FX", 1)
 *	{
 *	    External (\_GPE, DeviceObj)
 *	    External (\_SB.PCI0.GPP0.SWUS.SWDS.VGA, DeviceObj)
 *
 *	    Scope (\_GPE)
 *	    {
 *	        Method (FX05, 0, NotSerialized)
 *	        {
 *	            Notify (\_SB.PCI0.GPP0.SWUS.SWDS.VGA, 0x81)
 *	        }
 *	    }
 *	}
 */

#define pr_fmt(fmt) "ACPI: CPM: " fmt

#include <linux/acpi.h>
#include <linux/dmi.h>
#include <linux/init.h>
#include <linux/printk.h>
#include <linux/slab.h>

#define CPM_D3COLD_GPE		0x05

#define CPM_L05_PATH		"\\_GPE._L05"
#define CPM_FIX_PATH		"\\_GPE.FX05"
#define CPM_MISSING_PATH	"\\_SB.PCI0.GPP0.VGA"
#define CPM_DGPU_PATH		"\\_SB.PCI0.GPP0.SWUS.SWDS.VGA"

static const u8 cpm_l05_ssdt[] __initconst = {
	0x53, 0x53, 0x44, 0x54, 0x79, 0x00, 0x00, 0x00, 0x02, 0x7e, 0x4c, 0x49,
	0x4e, 0x55, 0x58, 0x00, 0x43, 0x50, 0x4d, 0x4c, 0x30, 0x35, 0x46, 0x58,
	0x01, 0x00, 0x00, 0x00, 0x49, 0x4e, 0x54, 0x4c, 0x28, 0x06, 0x23, 0x20,
	0xa0, 0x28, 0x00, 0x15, 0x5c, 0x5f, 0x47, 0x50, 0x45, 0x06, 0x00, 0x15,
	0x5c, 0x2f, 0x06, 0x5f, 0x53, 0x42, 0x5f, 0x50, 0x43, 0x49, 0x30, 0x47,
	0x50, 0x50, 0x30, 0x53, 0x57, 0x55, 0x53, 0x53, 0x57, 0x44, 0x53, 0x56,
	0x47, 0x41, 0x5f, 0x06, 0x00, 0x10, 0x2b, 0x5c, 0x5f, 0x47, 0x50, 0x45,
	0x14, 0x24, 0x46, 0x58, 0x30, 0x35, 0x00, 0x86, 0x5c, 0x2f, 0x06, 0x5f,
	0x53, 0x42, 0x5f, 0x50, 0x43, 0x49, 0x30, 0x47, 0x50, 0x50, 0x30, 0x53,
	0x57, 0x55, 0x53, 0x53, 0x57, 0x44, 0x53, 0x56, 0x47, 0x41, 0x5f, 0x0a,
	0x81
};

static const struct dmi_system_id cpm_l05_dmi_table[] __initconst = {
	{
		.ident = "ASUS ROG Strix G513QY",
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "ASUSTeK COMPUTER INC."),
			DMI_MATCH(DMI_BOARD_NAME, "G513QY"),
		},
	},
	{}
};

static acpi_handle cpm_fix_handle;

static void cpm_l05_rearm(void *unused)
{
	acpi_finish_gpe(NULL, CPM_D3COLD_GPE);
}

static void cpm_l05_work(void *unused)
{
	acpi_status status;

	status = acpi_evaluate_object(cpm_fix_handle, NULL, NULL, NULL);
	if (ACPI_FAILURE(status))
		pr_err("%s failed: %s\n", CPM_FIX_PATH,
		       acpi_format_exception(status));

	/*
	 * Notify() handlers run from the notify workqueue.  As for a firmware
	 * _Lxx method, only clear and re-enable the level-triggered GPE once
	 * they have been dispatched so it can't storm while the dGPU resumes.
	 */
	if (ACPI_FAILURE(acpi_os_execute(OSL_NOTIFY_HANDLER, cpm_l05_rearm,
					 NULL)))
		cpm_l05_rearm(NULL);
}

static u32 cpm_l05_gpe_handler(acpi_handle gpe_device, u32 gpe_number,
			       void *context)
{
	/*
	 * Interrupt context, AML can't run here.  Don't return
	 * ACPI_REENABLE_GPE: the GPE stays disabled until cpm_l05_rearm().
	 */
	if (ACPI_FAILURE(acpi_os_execute(OSL_GPE_HANDLER, cpm_l05_work, NULL)))
		pr_err("unable to queue GPE %02X handler\n", gpe_number);

	return ACPI_INTERRUPT_HANDLED;
}

static int __init cpm_d3cold_l05_init(void)
{
	struct acpi_table_header *ssdt;
	acpi_status status;

	if (!dmi_check_system(cpm_l05_dmi_table))
		return 0;

	/* ACPICA keeps using the table, so it must never be freed */
	ssdt = kmemdup(cpm_l05_ssdt, sizeof(cpm_l05_ssdt), GFP_KERNEL);
	if (!ssdt)
		return -ENOMEM;

	status = acpi_load_table(ssdt, NULL);
	if (ACPI_FAILURE(status)) {
		pr_err("unable to load fixup table: %s\n",
		       acpi_format_exception(status));
		kfree(ssdt);
		return -ENODEV;
	}

	status = acpi_get_handle(NULL, CPM_FIX_PATH, &cpm_fix_handle);
	if (ACPI_FAILURE(status))
		return -ENODEV;

	status = acpi_install_gpe_handler(NULL, CPM_D3COLD_GPE,
					  ACPI_GPE_LEVEL_TRIGGERED,
					  cpm_l05_gpe_handler, NULL);
	if (ACPI_FAILURE(status)) {
		pr_err("unable to install GPE %02X handler: %s\n",
		       CPM_D3COLD_GPE, acpi_format_exception(status));
		return -ENODEV;
	}

	/* Installing the handler dropped the reference taken for _L05 */
	status = acpi_enable_gpe(NULL, CPM_D3COLD_GPE);
	if (ACPI_FAILURE(status))
		pr_err("unable to enable GPE %02X: %s\n", CPM_D3COLD_GPE,
		       acpi_format_exception(status));

	pr_info("%s notifies missing %s, using %s instead\n", CPM_L05_PATH,
		CPM_MISSING_PATH, CPM_DGPU_PATH);
	return 0;
}
subsys_initcall_sync(cpm_d3cold_l05_init);
