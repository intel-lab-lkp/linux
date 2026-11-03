/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * Copyright 2015-2020 Amazon.com, Inc. or its affiliates. All rights reserved.
 */

#ifndef ENA_PCI_ID_TBL_H_
#define ENA_PCI_ID_TBL_H_

#include <linux/device-id/pci.h>
#include <linux/pci_ids.h>

#define PCI_DEV_ID_ENA_PF	0x0ec2
#define PCI_DEV_ID_ENA_LLQ_PF	0x1ec2
#define PCI_DEV_ID_ENA_VF	0xec20
#define PCI_DEV_ID_ENA_LLQ_VF	0xec21
#define PCI_DEV_ID_ENA_RESRV0	0x0051

#define ENA_PCI_ID_TABLE_ENTRY(devid) \
	{ PCI_DEVICE(PCI_VENDOR_ID_AMAZON, devid) }

static const struct pci_device_id ena_pci_tbl[] = {
	ENA_PCI_ID_TABLE_ENTRY(PCI_DEV_ID_ENA_RESRV0),
	ENA_PCI_ID_TABLE_ENTRY(PCI_DEV_ID_ENA_PF),
	ENA_PCI_ID_TABLE_ENTRY(PCI_DEV_ID_ENA_LLQ_PF),
	ENA_PCI_ID_TABLE_ENTRY(PCI_DEV_ID_ENA_VF),
	ENA_PCI_ID_TABLE_ENTRY(PCI_DEV_ID_ENA_LLQ_VF),
	{ }
};

#endif /* ENA_PCI_ID_TBL_H_ */
