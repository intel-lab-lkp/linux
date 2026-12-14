/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Interface between the PCI Live Update selftests and the luo_pci_test_driver
 * kernel module.
 *
 * Copyright (c) 2026, Google LLC.
 * David Matlack <dmatlack@google.com>
 */
#ifndef SELFTESTS_LIVEUPDATE_PCI_LUO_PCI_TEST_DRIVER_H
#define SELFTESTS_LIVEUPDATE_PCI_LUO_PCI_TEST_DRIVER_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define LUO_PCI_TEST_DRIVER	"luo_pci_test_driver"
#define LUO_PCI_TEST_DEVICE	"/dev/luo_pci_test_driver"
#define LUO_PCI_TEST_MODULE	"/luo_pci_test_driver.ko"

/* The device was incoming-preserved when the driver probed it. */
#define LUO_PCI_TEST_INCOMING_AT_PROBE	(1 << 0)
/* The device is currently incoming-preserved. */
#define LUO_PCI_TEST_INCOMING		(1 << 1)

/**
 * struct luo_pci_test_device - A PCI device and its status
 * @domain: PCI domain (segment) number
 * @bdf: PCI bus, device and function number
 * @flags: LUO_PCI_TEST_* flags, set by LUO_PCI_TEST_GET_STATUS
 */
struct luo_pci_test_device {
	__u32 domain;
	__u16 bdf;
	__u16 flags;
};

#define LUO_PCI_TEST_IOC_TYPE	0xB8

/*
 * Issued on LUO_PCI_TEST_DEVICE. Returns a new file descriptor for a
 * device bound to luo_pci_test_driver, which can be preserved in a Live
 * Update session.
 */
#define LUO_PCI_TEST_GET_DEVICE_FD \
	_IOW(LUO_PCI_TEST_IOC_TYPE, 0, struct luo_pci_test_device)

/*
 * Issued on a device file descriptor. Returns the device's domain, BDF and
 * LUO_PCI_TEST_* flags.
 */
#define LUO_PCI_TEST_GET_STATUS \
	_IOR(LUO_PCI_TEST_IOC_TYPE, 1, struct luo_pci_test_device)

#endif /* SELFTESTS_LIVEUPDATE_PCI_LUO_PCI_TEST_DRIVER_H */
