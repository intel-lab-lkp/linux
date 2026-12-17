// SPDX-License-Identifier: GPL-2.0
/* pci-pf-stub - simple stub driver for PCI SR-IOV PF device
 *
 * This driver is meant to act as a "whitelist" for devices that provide
 * SR-IOV functionality while at the same time not actually needing a
 * driver of their own.
 */

#include <linux/module.h>
#include <linux/pci.h>

/*
 * pci_pf_stub_whitelist - White list of devices to bind pci-pf-stub onto
 *
 * This table provides the list of IDs this driver is supposed to bind
 * onto.  You could think of this as a list of "quirked" devices where we
 * are adding support for SR-IOV here since there are no other drivers
 * that they would be running under.
 */
static const struct pci_device_id pci_pf_stub_whitelist[] = {
	{ PCI_VDEVICE(AMAZON, 0x0053) },
	/* required last entry */
	{ 0 }
};
MODULE_DEVICE_TABLE(pci, pci_pf_stub_whitelist);

static int pci_pf_stub_probe(struct pci_dev *dev,
			     const struct pci_device_id *id)
{
	int ret;

	ret = pci_save_state(dev);
	if (ret)
		return ret;

	pci_info(dev, "claimed by pci-pf-stub\n");
	return 0;
}

static pci_ers_result_t pci_pf_stub_error_detected(struct pci_dev *dev,
						   pci_channel_state_t state)
{
	switch (state) {
	case pci_channel_io_normal:
		return PCI_ERS_RESULT_CAN_RECOVER;
	case pci_channel_io_frozen:
		return PCI_ERS_RESULT_NEED_RESET;
	default:
		return PCI_ERS_RESULT_DISCONNECT;
	}
}

static pci_ers_result_t pci_pf_stub_slot_reset(struct pci_dev *dev)
{
	if (!pci_device_is_present(dev))
		return PCI_ERS_RESULT_DISCONNECT;

	/* Restores config space and SR-IOV state, including VF Enable */
	pci_restore_state(dev);

	return PCI_ERS_RESULT_RECOVERED;
}

static void pci_pf_stub_resume(struct pci_dev *dev)
{
}

static const struct pci_error_handlers pci_pf_stub_err_handler = {
	.error_detected	= pci_pf_stub_error_detected,
	.slot_reset	= pci_pf_stub_slot_reset,
	.resume		= pci_pf_stub_resume,
};

static struct pci_driver pf_stub_driver = {
	.name			= "pci-pf-stub",
	.id_table		= pci_pf_stub_whitelist,
	.probe			= pci_pf_stub_probe,
	.sriov_configure	= pci_sriov_configure_simple,
	.err_handler		= &pci_pf_stub_err_handler,
};
module_pci_driver(pf_stub_driver);

MODULE_DESCRIPTION("SR-IOV PF stub driver with no functionality");
MODULE_LICENSE("GPL");
