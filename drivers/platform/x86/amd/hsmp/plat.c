// SPDX-License-Identifier: GPL-2.0
/*
 * AMD HSMP Platform Driver
 * Copyright (c) 2024, AMD.
 * All Rights Reserved.
 *
 * This file provides platform device implementations.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <asm/amd/hsmp.h>

#include <linux/acpi.h>
#include <linux/cleanup.h>
#include <linux/device.h>
#include <linux/dev_printk.h>
#include <linux/kconfig.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/platform_device.h>
#include <linux/rwsem.h>
#include <linux/sysfs.h>

#include <asm/amd/node.h>

#include "hsmp.h"

#define DRIVER_NAME		"amd_hsmp"

/*
 * To access specific HSMP mailbox register, s/w writes the SMN address of HSMP mailbox
 * register into the SMN_INDEX register, and reads/writes the SMN_DATA reg.
 * Below are required SMN address for HSMP Mailbox register offsets in SMU address space
 */
#define SMN_HSMP_BASE		0x3B00000
#define SMN_HSMP_MSG_ID		0x0010534
#define SMN_HSMP_MSG_ID_F1A_M0H	0x0010934
#define SMN_HSMP_MSG_RESP	0x0010980
#define SMN_HSMP_MSG_DATA	0x00109E0

static struct hsmp_plat_device *hsmp_pdev;

static int amd_hsmp_pci_rdwr(struct hsmp_socket *sock, u32 offset,
			     u32 *value, bool write)
{
	return amd_smn_hsmp_rdwr(sock->sock_ind, sock->mbinfo.base_addr + offset, value, write);
}

static inline bool is_f1a_m0h(void)
{
	if (boot_cpu_data.x86 == 0x1A && boot_cpu_data.x86_model <= 0x0F)
		return true;

	return false;
}

static int init_platform_device(struct device *dev)
{
	struct hsmp_socket *sock;
	int ret, i;

	for (i = 0; i < hsmp_pdev->num_sockets; i++) {
		sock = &hsmp_pdev->sock[i];
		sock->sock_ind			= i;
		sock->dev			= dev;
		sock->mbinfo.base_addr		= SMN_HSMP_BASE;
		sock->amd_hsmp_rdwr		= amd_hsmp_pci_rdwr;

		/*
		 * This is a transitional change from non-ACPI to ACPI, only
		 * family 0x1A, model 0x00 platform is supported for both ACPI and non-ACPI.
		 */
		if (is_f1a_m0h())
			sock->mbinfo.msg_id_off	= SMN_HSMP_MSG_ID_F1A_M0H;
		else
			sock->mbinfo.msg_id_off	= SMN_HSMP_MSG_ID;

		sock->mbinfo.msg_resp_off	= SMN_HSMP_MSG_RESP;
		sock->mbinfo.msg_arg_off	= SMN_HSMP_MSG_DATA;
		sema_init(&sock->hsmp_sem, 1);

		/* Test the hsmp interface on each socket */
		ret = hsmp_test(i, 0xDEADBEEF);
		if (ret) {
			dev_err(dev, "HSMP test message failed on Fam:%x model:%x\n",
				boot_cpu_data.x86, boot_cpu_data.x86_model);
			dev_err(dev, "Is HSMP disabled in BIOS ?\n");
			return ret;
		}

		ret = hsmp_cache_proto_ver(i);
		if (ret) {
			dev_err(dev, "Failed to read HSMP protocol version\n");
			return ret;
		}

		if (hsmp_pdev->proto_ver == HSMP_PROTO_VER6) {
			ret = hsmp_get_tbl_dram_base(i);
			if (ret)
				dev_info(dev, "Failed to init metric table\n");
		}

		/* Register with hwmon interface for reporting power */
		ret = hsmp_create_sensor(dev, i);
		if (ret)
			dev_info(dev, "Failed to register HSMP sensors with hwmon\n");
	}

	return 0;
}

/*
 * The socket array is devm-managed and freed by the driver core, but the
 * metric-table DRAM regions are mapped with plain ioremap() during probe and
 * the per-socket mutexes need an explicit mutex_destroy(), neither of which
 * devres covers.
 *
 * Take the data-plane rwsem for write to drain any in-flight
 * hsmp_send_message(), unmap the metric tables, destroy the mutexes and drop
 * the global socket pointer, all before devres frees the array. Registered as
 * a devres action so it runs on both remove and probe failure.
 */
static void hsmp_pltdrv_release(void *data)
{
	guard(rwsem_write)(&hsmp_sock_rwsem);
	hsmp_unmap_metric_tbls(hsmp_pdev);
	hsmp_destroy_metric_read_locks(hsmp_pdev);
	hsmp_pdev->sock = NULL;
}

/*
 * The amd_hsmp class devices live in an amd_hsmp glue directory below the
 * platform device, i.e. /sys/devices/platform/amd_hsmp/amd_hsmp/socket%u.
 * /sys/devices/platform/amd_hsmp/socket%u used to be a plain attribute group
 * holding metrics_bin, so keep that path working with a symlink to the socket
 * device.
 */
static int hsmp_pltdrv_sock_dev_register(struct device *dev, struct hsmp_socket *sock)
{
	int ret;

	ret = hsmp_sock_dev_register(dev, sock);
	if (ret)
		return ret;

	ret = sysfs_create_link(&dev->kobj, &sock->sysfs_dev->kobj,
				dev_name(sock->sysfs_dev));
	if (ret)
		hsmp_sock_dev_unregister(sock);

	return ret;
}

static void hsmp_pltdrv_sock_devs_release(void *data)
{
	struct device *dev = data;
	struct hsmp_socket *sock;
	u16 i;

	for (i = 0; i < hsmp_pdev->num_sockets; i++) {
		sock = &hsmp_pdev->sock[i];
		if (!sock->sysfs_dev)
			continue;

		sysfs_remove_link(&dev->kobj, dev_name(sock->sysfs_dev));
		hsmp_sock_dev_unregister(sock);
	}
}

static int hsmp_pltdrv_probe(struct platform_device *pdev)
{
	int ret;
	u16 i;

	hsmp_pdev->sock = devm_kzalloc_objs(&pdev->dev, *hsmp_pdev->sock,
					    hsmp_pdev->num_sockets);
	if (!hsmp_pdev->sock)
		return -ENOMEM;

	hsmp_init_metric_read_locks(hsmp_pdev);

	ret = devm_add_action_or_reset(&pdev->dev, hsmp_pltdrv_release, NULL);
	if (ret)
		return ret;

	/*
	 * init_platform_device() runs the mailbox handshake via the probe-only
	 * senders, which issue messages through hsmp_send_message_locked() and
	 * so require hsmp_sock_rwsem held. Hold it for write, matching probe's
	 * role as a socket bring-up path. The lock is not held across
	 * devm_add_action_or_reset() above so the release action, which also
	 * takes it for write, does not deadlock if that registration fails.
	 */
	scoped_guard(rwsem_write, &hsmp_sock_rwsem)
		ret = init_platform_device(&pdev->dev);
	if (ret) {
		dev_err(&pdev->dev, "Failed to init HSMP mailbox\n");
		return ret;
	}

	/*
	 * Added after hsmp_pltdrv_release() so that devres removes the socket
	 * devices before the socket array they reference is released.
	 */
	ret = devm_add_action_or_reset(&pdev->dev, hsmp_pltdrv_sock_devs_release, &pdev->dev);
	if (ret)
		return ret;

	/*
	 * The socket devices and their symlinks are the only way this driver
	 * exposes metrics_bin, so failing to create one fails the probe.
	 */
	for (i = 0; i < hsmp_pdev->num_sockets; i++) {
		ret = hsmp_pltdrv_sock_dev_register(&pdev->dev, &hsmp_pdev->sock[i]);
		if (ret) {
			dev_err(&pdev->dev, "Failed to register HSMP socket%u device: %d\n",
				i, ret);
			return ret;
		}
	}

	ret = hsmp_misc_register(&pdev->dev);
	if (ret) {
		dev_err(&pdev->dev, "Failed to register misc device\n");
		return ret;
	}

	dev_dbg(&pdev->dev, "AMD HSMP is probed successfully\n");
	return 0;
}

static void hsmp_pltdrv_remove(struct platform_device *pdev)
{
	hsmp_misc_deregister();
}

static struct platform_driver amd_hsmp_driver = {
	.probe		= hsmp_pltdrv_probe,
	.remove		= hsmp_pltdrv_remove,
	.driver		= {
		.name	= DRIVER_NAME,
	},
};

static struct platform_device *amd_hsmp_platdev;

static int hsmp_plat_dev_register(void)
{
	int ret;

	amd_hsmp_platdev = platform_device_alloc(DRIVER_NAME, PLATFORM_DEVID_NONE);
	if (!amd_hsmp_platdev)
		return -ENOMEM;

	ret = platform_device_add(amd_hsmp_platdev);
	if (ret)
		platform_device_put(amd_hsmp_platdev);

	return ret;
}

/*
 * This check is only needed for backward compatibility of previous platforms.
 * All new platforms are expected to support ACPI based probing.
 */
static bool legacy_hsmp_support(void)
{
	if (boot_cpu_data.x86_vendor != X86_VENDOR_AMD)
		return false;

	switch (boot_cpu_data.x86) {
	case 0x19:
		switch (boot_cpu_data.x86_model) {
		case 0x00 ... 0x1F:
		case 0x30 ... 0x3F:
		case 0x90 ... 0x9F:
		case 0xA0 ... 0xAF:
			return true;
		default:
			return false;
		}
	case 0x1A:
		switch (boot_cpu_data.x86_model) {
		case 0x00 ... 0x0F:
			return true;
		default:
			return false;
		}
	default:
		return false;
	}

	return false;
}

static int __init hsmp_plt_init(void)
{
	int ret = -ENODEV;

	if (acpi_dev_present(ACPI_HSMP_DEVICE_HID, NULL, -1)) {
		if (IS_ENABLED(CONFIG_AMD_HSMP_ACPI))
			pr_debug("HSMP is supported through ACPI on this platform, please use hsmp_acpi.ko\n");
		else
			pr_info("HSMP is supported through ACPI on this platform, please enable AMD_HSMP_ACPI config\n");
		return -ENODEV;
	}

	if (!legacy_hsmp_support()) {
		pr_info("HSMP interface is either disabled or not supported on family:%x model:%x\n",
			boot_cpu_data.x86, boot_cpu_data.x86_model);
		return ret;
	}

	hsmp_pdev = get_hsmp_pdev();
	if (!hsmp_pdev)
		return -ENOMEM;

	/*
	 * amd_num_nodes() returns number of SMN/DF interfaces present in the system
	 * if we have N SMN/DF interfaces that ideally means N sockets
	 */
	hsmp_pdev->num_sockets = amd_num_nodes();
	if (hsmp_pdev->num_sockets == 0 || hsmp_pdev->num_sockets > MAX_AMD_NUM_NODES) {
		pr_err("Wrong number of sockets\n");
		return ret;
	}

	ret = platform_driver_register(&amd_hsmp_driver);
	if (ret)
		return ret;

	ret = hsmp_plat_dev_register();
	if (ret)
		platform_driver_unregister(&amd_hsmp_driver);

	return ret;
}

static void __exit hsmp_plt_exit(void)
{
	platform_device_unregister(amd_hsmp_platdev);
	platform_driver_unregister(&amd_hsmp_driver);
}

device_initcall(hsmp_plt_init);
module_exit(hsmp_plt_exit);

MODULE_IMPORT_NS("AMD_HSMP");
MODULE_DESCRIPTION("AMD HSMP Platform Interface Driver");
MODULE_VERSION(DRIVER_VERSION);
MODULE_LICENSE("GPL");
