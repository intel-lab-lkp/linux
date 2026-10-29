// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: Copyright Red Hat
/*
 * KVM PCI MSI domain driver
 *
 * Provides physical MSI address/data to PCI devices in KVM guests that
 * need them for firmware-managed interrupts (e.g., Qualcomm WiFi devices
 * where firmware programs MSI addresses directly).
 *
 * Modeled on pci-hyperv.c MSI domain. Instead of VMbus messages, uses
 * KVM hypercalls to request physical MSI addresses from the host.
 */

#include <linux/init.h>
#include <linux/module.h>
#include <linux/delay.h>
#include <linux/pci.h>
#include <linux/pci-kvm-msi.h>
#include <linux/pci_ids.h>
#include <linux/msi.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/kvm_para.h>
#include <linux/irqchip/irq-msi-lib.h>
#include <asm/hw_irq.h>
#include <asm/pgtable_types.h>

struct kvm_msi_response {
	u32 address_lo;
	u32 address_hi;
	u32 data;
	u32 reserved;
};

struct kvm_msi_irq_data {
	struct msi_msg msg;
	u32 devid;
	unsigned int vector;
	bool cached;
};

#define KVM_MSI_POLL_INTERVAL_MS	10

static struct irq_domain *kvm_msi_domain;

struct kvm_msi_ctx {
	struct pci_dev *pdev;
	struct irq_domain *domain;
	u32 devid;
	unsigned int first_virq;
	unsigned int nr_irqs;
};

static struct kvm_msi_ctx kvm_msi_ctx;

int kvm_pci_msi_wait_ready(struct pci_dev *pdev, unsigned long timeout_ms)
{
	struct kvm_msi_response resp = {};
	struct kvm_msi_irq_data *kvm_data;
	unsigned int max_retries;
	struct irq_data *irqd;
	struct msi_desc *desc;
	unsigned int retries;
	long hret;
	int i;

	if (!kvm_para_available())
		return 0;

	if (!kvm_msi_domain)
		return 0;

	if (!pdev || !kvm_msi_ctx.pdev || kvm_msi_ctx.pdev != pdev)
		return 0;

	max_retries = timeout_ms / KVM_MSI_POLL_INTERVAL_MS;
	if (!max_retries)
		max_retries = 1;

	for (retries = 0; retries < max_retries; retries++) {
		memset(&resp, 0, sizeof(resp));
		hret = kvm_hypercall3(KVM_HC_PCI_MSI_ALLOC,
				      kvm_msi_ctx.devid, 0,
				      slow_virt_to_phys(&resp));

		if (hret == 0 && resp.address_lo != 0)
			goto ready;

		msleep(KVM_MSI_POLL_INTERVAL_MS);
	}

	pr_err("kvm-pci-msi: %s wait timed out after %lu ms\n",
	       pci_name(pdev), timeout_ms);
	return -ETIMEDOUT;

ready:
	pr_info("kvm-pci-msi: %s host addr=%08x:%08x data=%08x\n",
		pci_name(pdev), resp.address_hi, resp.address_lo,
		resp.data);

	for (i = 0; i < kvm_msi_ctx.nr_irqs; i++) {
		irqd = irq_domain_get_irq_data(kvm_msi_ctx.domain,
						kvm_msi_ctx.first_virq + i);
		if (!irqd)
			continue;
		kvm_data = irqd->chip_data;
		if (!kvm_data)
			continue;

		kvm_data->msg.address_lo = resp.address_lo;
		kvm_data->msg.address_hi = resp.address_hi;
		kvm_data->msg.data = resp.data + i;
		kvm_data->cached = true;
	}

	desc = irq_get_msi_desc(pdev->irq);
	if (desc) {
		desc->msg.address_lo = resp.address_lo;
		desc->msg.address_hi = resp.address_hi;
		desc->msg.data = resp.data;
	}

	return 1;
}
EXPORT_SYMBOL_GPL(kvm_pci_msi_wait_ready);

int kvm_pci_msi_get_address(struct pci_dev *pdev, u32 *addr_lo, u32 *addr_hi,
			     u32 *data)
{
	struct kvm_msi_irq_data *kvm_data;
	struct irq_data *irqd;

	if (!kvm_msi_domain)
		return 0;

	if (!pdev || !kvm_msi_ctx.pdev || kvm_msi_ctx.pdev != pdev)
		return 0;

	irqd = irq_domain_get_irq_data(kvm_msi_ctx.domain,
					kvm_msi_ctx.first_virq);
	if (!irqd)
		return 0;

	kvm_data = irqd->chip_data;
	if (!kvm_data || !kvm_data->cached)
		return 0;

	*addr_lo = kvm_data->msg.address_lo;
	*addr_hi = kvm_data->msg.address_hi;
	if (data)
		*data = kvm_data->msg.data;

	return 1;
}
EXPORT_SYMBOL_GPL(kvm_pci_msi_get_address);

static void kvm_parent_compose_msi_msg(struct irq_data *data,
				       struct msi_msg *msg)
{
	struct irq_data *pos;

	for (pos = data->parent_data; pos; pos = pos->parent_data) {
		if (pos->chip && pos->chip->irq_compose_msi_msg) {
			pos->chip->irq_compose_msi_msg(pos, msg);
			return;
		}
	}
	memset(msg, 0, sizeof(*msg));
}

static void kvm_compose_msi_msg(struct irq_data *data, struct msi_msg *msg)
{
	struct kvm_msi_irq_data *kvm_data = data->chip_data;

	if (kvm_data && kvm_data->cached) {
		*msg = kvm_data->msg;
		return;
	}

	kvm_parent_compose_msi_msg(data, msg);
}

static struct irq_chip kvm_msi_irq_chip = {
	.name			= "KVM-MSI",
	.irq_compose_msi_msg	= kvm_compose_msi_msg,
	.irq_set_affinity	= irq_chip_set_affinity_parent,
	.irq_ack		= irq_chip_ack_parent,
};

static int kvm_pcie_domain_alloc(struct irq_domain *d, unsigned int virq,
				 unsigned int nr_irqs, void *arg)
{
	struct irq_alloc_info *info = arg;
	struct kvm_msi_irq_data *kvm_data;
	struct msi_desc *desc;
	struct pci_dev *pdev;
	u32 devid;
	int ret;
	int i;

	ret = irq_domain_alloc_irqs_parent(d, virq, nr_irqs, arg);
	if (ret < 0)
		return ret;

	desc = info->desc;
	if (!desc || !desc->dev || !dev_is_pci(desc->dev)) {
		ret = -EINVAL;
		goto err_free_parent;
	}

	pdev = to_pci_dev(desc->dev);
	devid = ((u32)pdev->vendor << 16) | pdev->device;

	for (i = 0; i < nr_irqs; i++) {
		kvm_data = kzalloc_obj(*kvm_data);
		if (!kvm_data) {
			ret = -ENOMEM;
			goto err_free_data;
		}

		kvm_data->devid = devid;
		kvm_data->vector = desc->msi_index + i;

		irq_domain_set_info(d, virq + i, virq + i,
				    &kvm_msi_irq_chip, kvm_data,
				    handle_edge_irq, NULL, "KVM-MSI");
	}

	kvm_msi_ctx.pdev = pdev;
	kvm_msi_ctx.devid = devid;
	kvm_msi_ctx.first_virq = virq;
	kvm_msi_ctx.nr_irqs = nr_irqs;
	kvm_msi_ctx.domain = d;

	return 0;

err_free_data:
	for (i--; i >= 0; i--) {
		kvm_data = irq_data_get_irq_chip_data(
				irq_domain_get_irq_data(d, virq + i));
		kfree(kvm_data);
	}
err_free_parent:
	irq_domain_free_irqs_parent(d, virq, nr_irqs);
	return ret;
}

static void kvm_pcie_domain_free(struct irq_domain *d, unsigned int virq,
				 unsigned int nr_irqs)
{
	struct kvm_msi_irq_data *kvm_data;
	int i;

	if (kvm_msi_ctx.first_virq == virq) {
		kvm_msi_ctx.pdev = NULL;
		kvm_msi_ctx.nr_irqs = 0;
	}

	for (i = 0; i < nr_irqs; i++) {
		kvm_data = irq_data_get_irq_chip_data(
				irq_domain_get_irq_data(d, virq + i));
		kfree(kvm_data);
	}
	irq_domain_free_irqs_top(d, virq, nr_irqs);
}

static const struct irq_domain_ops kvm_pcie_domain_ops = {
	.alloc	= kvm_pcie_domain_alloc,
	.free	= kvm_pcie_domain_free,
};

static bool kvm_pcie_init_dev_msi_info(struct device *dev,
				       struct irq_domain *domain,
				       struct irq_domain *real_parent,
				       struct msi_domain_info *info)
{
	struct irq_chip *chip = info->chip;

	if (!msi_lib_init_dev_msi_info(dev, domain, real_parent, info)) {
		pr_err("kvm-pci-msi: msi_lib_init_dev_msi_info failed for %s\n",
		       dev_name(dev));
		return false;
	}

	info->ops->msi_prepare = pci_msi_prepare;

	chip->irq_set_affinity = irq_chip_set_affinity_parent;
	chip->irq_retrigger = irq_chip_retrigger_hierarchy;
	chip->flags |= IRQCHIP_MOVE_DEFERRED;

	return true;
}

static const struct msi_parent_ops kvm_pcie_msi_parent_ops = {
	.required_flags		= MSI_FLAG_USE_DEF_DOM_OPS |
				  MSI_FLAG_USE_DEF_CHIP_OPS,
	.supported_flags	= MSI_GENERIC_FLAGS_MASK |
				  MSI_FLAG_PCI_MSIX,
	.bus_select_token	= DOMAIN_BUS_PCI_MSI,
	.chip_flags		= MSI_CHIP_FLAG_SET_ACK,
	.init_dev_msi_info	= kvm_pcie_init_dev_msi_info,
};

static int kvm_msi_create_domain(struct pci_dev *ref_dev)
{
	struct irq_domain *parent;
	struct irq_domain_info info = {
		.ops		= &kvm_pcie_domain_ops,
	};

	parent = dev_get_msi_domain(&ref_dev->dev);
	if (!parent)
		parent = dev_get_msi_domain(&ref_dev->bus->dev);
	if (!parent) {
		dev_err(&ref_dev->dev, "no MSI domain found for parent\n");
		return -ENODEV;
	}

	info.parent = parent;
	info.fwnode = irq_domain_alloc_named_fwnode("KVM-PCI-MSI");
	if (!info.fwnode)
		return -ENOMEM;

	kvm_msi_domain = msi_create_parent_irq_domain(&info,
						       &kvm_pcie_msi_parent_ops);
	if (!kvm_msi_domain) {
		pr_err("kvm-pci-msi: failed to create MSI domain\n");
		irq_domain_free_fwnode(info.fwnode);
		return -ENODEV;
	}

	return 0;
}

static const struct pci_device_id kvm_msi_devids[] = {
	{ PCI_DEVICE(PCI_VENDOR_ID_QCOM, 0x1103) },	/* WCN6855 */
	{ PCI_DEVICE(PCI_VENDOR_ID_QCOM, 0x1107) },	/* WCN7850 */
	{ PCI_DEVICE(PCI_VENDOR_ID_QCOM, 0x1109) },	/* QCN9274 */
	{ }
};

static void kvm_msi_attach_device(struct pci_dev *pdev)
{
	if (pdev->driver) {
		dev_warn(&pdev->dev,
			 "kvm-pci-msi: driver already bound (%s), unbind/rebind needed\n",
			 pdev->driver->name);
		return;
	}

	dev_info(&pdev->dev,
		 "kvm-pci-msi: attaching KVM MSI domain [%04x:%04x]\n",
		 pdev->vendor, pdev->device);
	dev_set_msi_domain(&pdev->dev, kvm_msi_domain);
}

static int kvm_msi_bus_notify(struct notifier_block *nb, unsigned long action,
			      void *data)
{
	struct pci_dev *pdev;

	if (action != BUS_NOTIFY_ADD_DEVICE)
		return NOTIFY_DONE;

	pdev = to_pci_dev(data);
	if (!pci_match_id(kvm_msi_devids, pdev))
		return NOTIFY_DONE;

	if (!kvm_msi_domain)
		return NOTIFY_DONE;

	kvm_msi_attach_device(pdev);
	return NOTIFY_OK;
}

static struct notifier_block kvm_msi_nb = {
	.notifier_call = kvm_msi_bus_notify,
};

static int __init kvm_pci_msi_init(void)
{
	struct pci_dev *pdev = NULL;
	struct pci_dev *first = NULL;
	int ret;

	if (!kvm_para_available())
		return -ENODEV;

	for_each_pci_dev(pdev) {
		if (pci_match_id(kvm_msi_devids, pdev)) {
			first = pdev;
			break;
		}
	}

	if (!first) {
		pr_info("kvm-pci-msi: no matching devices found\n");
		return -ENODEV;
	}

	ret = kvm_msi_create_domain(first);
	pci_dev_put(first);
	if (ret)
		return ret;

	pdev = NULL;
	for_each_pci_dev(pdev) {
		if (pci_match_id(kvm_msi_devids, pdev))
			kvm_msi_attach_device(pdev);
	}

	bus_register_notifier(&pci_bus_type, &kvm_msi_nb);

	pr_info("kvm-pci-msi: ready, domain created for %zu device types\n",
		ARRAY_SIZE(kvm_msi_devids) - 1);
	return 0;
}

static void __exit kvm_pci_msi_exit(void)
{
	struct fwnode_handle *fwnode;

	bus_unregister_notifier(&pci_bus_type, &kvm_msi_nb);

	if (kvm_msi_domain) {
		fwnode = kvm_msi_domain->fwnode;
		irq_domain_remove(kvm_msi_domain);
		irq_domain_free_fwnode(fwnode);
		kvm_msi_domain = NULL;
	}
}

module_init(kvm_pci_msi_init);
module_exit(kvm_pci_msi_exit);

MODULE_DESCRIPTION("KVM PCI MSI passthrough domain driver");
MODULE_LICENSE("GPL");
MODULE_AUTHOR("Jose Ignacio Tornos Martinez <jtornosm@redhat.com>");
