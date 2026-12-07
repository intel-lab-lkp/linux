// SPDX-License-Identifier: GPL-2.0
/*
 * Mobileye EyeQ5 MSI interrupt controller
 *
 * Copyright Mobileye (2026)
 */

#define pr_fmt(fmt) "eyeq5-msi: " fmt

#include <linux/bitfield.h>
#include <linux/bitmap.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/irqchip.h>
#include <linux/irqchip/chained_irq.h>
#include <linux/irqchip/irq-msi-lib.h>
#include <linux/irqdomain.h>
#include <linux/msi.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/slab.h>
#include <linux/spinlock.h>

/*
 * The snooper decodes the vector number from TLP address bits [4:3], so a
 * port can serve at most 4 vectors.
 */
#define EYEQ_MSI_MAX_VECTORS		4

/*
 * Vector n is raised by a write to the doorbell base + n * 8.
 */
#define EYEQ_MSI_VECTOR_STRIDE		8

/*
 * Maximum number of loops in the ISR: each vector may be handled twice, then
 * we stop. A device that keeps setting a vector that is still active must not
 * hold the CPU in the ISR. The level-triggered parent IRQ calls the handler
 * again for any status bits still pending.
 */
#define EYEQ_MSI_MAX_DRAIN		(EYEQ_MSI_MAX_VECTORS * 2)

#define GCSR_CONFIG			0x00
#define GCSR_CONFIG_RC			BIT(0)

#define GCSR_IRQSTATUS			0x0a
#define GCSR_IRQSTATUS_MASK		GENMASK(15, 12)

#define GCSR_IRQMASK			0x0c
#define GCSR_IRQMASK_MASK		GENMASK(15, 12)

#define MSI_BASE_LO			0x00
#define MSI_BASE_HI			0x02

#define MSI_CTRL			0x04
#define MSI_CTRL_EN_OVERRIDE		BIT(15)
#define MSI_CTRL_BAR_MATCH_MODE		BIT(10)
#define MSI_CTRL_BAR_COMPARE		GENMASK(9, 7)

#define VECTOR_ADDR_LO			GENMASK_ULL(20, 5)
#define VECTOR_ADDR_HI			GENMASK_ULL(36, 21)

struct eyeq_msi {
	raw_spinlock_t			lock;
	struct irq_domain		*msi_domain;
	DECLARE_BITMAP(used, EYEQ_MSI_MAX_VECTORS);

	void __iomem			*gcsr_base;
	void __iomem			*msi_base;

	phys_addr_t			vector_phys;

	u16				mask_cache;

	int				irq;
};

static void __eyeq_msi_mask_irq(struct eyeq_msi *msi, unsigned int bit)
{
	u16 value;

	lockdep_assert_held(&msi->lock);

	value = READ_ONCE(msi->mask_cache);
	value &= ~FIELD_PREP(GCSR_IRQMASK_MASK, BIT(bit));
	WRITE_ONCE(msi->mask_cache, value);
	writew(value, msi->gcsr_base + GCSR_IRQMASK);
}

static void __eyeq_msi_unmask_irq(struct eyeq_msi *msi, unsigned int bit)
{
	u16 value;

	lockdep_assert_held(&msi->lock);

	value = READ_ONCE(msi->mask_cache);
	value |= FIELD_PREP(GCSR_IRQMASK_MASK, BIT(bit));
	WRITE_ONCE(msi->mask_cache, value);
	writew(value, msi->gcsr_base + GCSR_IRQMASK);
}

static void __eyeq_msi_ack_irq(struct eyeq_msi *msi, unsigned int bit)
{
	/* Write-one-to-clear the status bit. */
	writew(FIELD_PREP(GCSR_IRQSTATUS_MASK, BIT(bit)),
	       msi->gcsr_base + GCSR_IRQSTATUS);
}

static void eyeq_msi_mask_irq(struct irq_data *data)
{
	struct eyeq_msi *msi = irq_data_get_irq_chip_data(data);

	guard(raw_spinlock)(&msi->lock);
	__eyeq_msi_mask_irq(msi, data->hwirq);
}

static void eyeq_msi_unmask_irq(struct irq_data *data)
{
	struct eyeq_msi *msi = irq_data_get_irq_chip_data(data);

	guard(raw_spinlock)(&msi->lock);
	__eyeq_msi_unmask_irq(msi, data->hwirq);
}

static void eyeq_msi_compose_msg(struct irq_data *data, struct msi_msg *msg)
{
	struct eyeq_msi *msi = irq_data_get_irq_chip_data(data);
	phys_addr_t address;

	memset(msg, 0, sizeof(*msg));

	address = msi->vector_phys + data->hwirq * EYEQ_MSI_VECTOR_STRIDE;

	msg->address_lo = lower_32_bits(address);
	msg->address_hi = upper_32_bits(address);
	msg->data = data->hwirq;
}

#ifdef CONFIG_SMP
/*
 * The status is acked in eyeq_msi_pre_redirect() before a deferred flow
 * handler runs, so the flow-handler ack is a no-op.
 */
static void eyeq_msi_ack_irq(struct irq_data *data) { }

/*
 * Runs with desc->lock held on every dispatch, before the flow handler may
 * be deferred to another CPU. Ack the status so the level parent deasserts.
 * A disabled vector is already masked by IRQ_DISABLE_UNLAZY; keep its status
 * latched so unmask retriggers it.
 */
static void eyeq_msi_pre_redirect(struct irq_data *data)
{
	struct eyeq_msi *msi = irq_data_get_irq_chip_data(data);

	if (irqd_irq_disabled(data))
		return;

	__eyeq_msi_ack_irq(msi, data->hwirq);
}
#else
/*
 * Runs under desc->lock, which serializes with irq_disable(). Leave the
 * status bit latched while disabled so unmask retriggers it.
 */
static void eyeq_msi_ack_irq(struct irq_data *data)
{
	struct eyeq_msi *msi = irq_data_get_irq_chip_data(data);

	if (irqd_irq_disabled(data))
		return;

	__eyeq_msi_ack_irq(msi, data->hwirq);
}
#endif

static struct irq_chip eyeq_msi_irq_chip = {
	.name			= "EyeQ5-MSI",
	.irq_mask		= eyeq_msi_mask_irq,
	.irq_unmask		= eyeq_msi_unmask_irq,
	.irq_ack		= eyeq_msi_ack_irq,
	.irq_compose_msi_msg	= eyeq_msi_compose_msg,
#ifdef CONFIG_SMP
	.irq_set_affinity	= irq_chip_redirect_set_affinity,
	.irq_pre_redirect	= eyeq_msi_pre_redirect,
#endif
};

static void eyeq_msi_isr(struct irq_desc *desc)
{
	struct irq_chip *parent_chip = irq_desc_get_chip(desc);
	struct eyeq_msi *msi = irq_desc_get_handler_data(desc);
	void __iomem *status_reg = msi->gcsr_base + GCSR_IRQSTATUS;

	guard_chained_irq(parent_chip, desc);

	for (int i = 0; i < EYEQ_MSI_MAX_DRAIN; i++) {
		unsigned long mask, pending;
		unsigned int bit;

		pending = FIELD_GET(GCSR_IRQSTATUS_MASK, readw(status_reg));
		if (!pending)
			break;

		/*
		 * Masked vectors stay latched so that unmask re-asserts the
		 * parent interrupt.
		 */
		mask = FIELD_GET(GCSR_IRQMASK_MASK, READ_ONCE(msi->mask_cache));
		pending &= mask;
		if (!pending)
			break;

		for_each_set_bit(bit, &pending, EYEQ_MSI_MAX_VECTORS) {
			if (generic_handle_demux_domain_irq(msi->msi_domain, bit))
				continue;

			/*
			 * Unmapped vector: mask and ack it, unless it was
			 * reallocated in the meantime.
			 */
			guard(raw_spinlock)(&msi->lock);
			if (test_bit(bit, msi->used))
				continue;
			__eyeq_msi_mask_irq(msi, bit);
			__eyeq_msi_ack_irq(msi, bit);
		}
	}
}

static int eyeq_msi_domain_alloc(struct irq_domain *domain, unsigned int virq,
				 unsigned int nr_irqs, void *args)
{
	struct eyeq_msi *msi = domain->host_data;
	unsigned long bit;

	if (WARN_ON_ONCE(nr_irqs != 1))
		return -EINVAL;

	scoped_guard(raw_spinlock_irqsave, &msi->lock) {
		bit = find_first_zero_bit(msi->used, EYEQ_MSI_MAX_VECTORS);
		if (bit >= EYEQ_MSI_MAX_VECTORS)
			return -ENOSPC;

		set_bit(bit, msi->used);

		/*
		 * Drop a stale latch left by a previous owner so the new
		 * owner does not receive a spurious MSI on unmask.
		 */
		__eyeq_msi_ack_irq(msi, bit);
	}

	irq_domain_set_info(domain, virq, bit, &eyeq_msi_irq_chip, msi,
			    handle_edge_irq, NULL, NULL);

	/* Mask on the first disabled edge; the state-aware ack keeps it latched. */
	irq_set_status_flags(virq, IRQ_DISABLE_UNLAZY);

	return 0;
}

static void eyeq_msi_domain_free(struct irq_domain *domain, unsigned int virq,
				 unsigned int nr_irqs)
{
	struct irq_data *data = irq_domain_get_irq_data(domain, virq);
	irq_hw_number_t hwirq;
	struct eyeq_msi *msi;

	if (WARN_ON_ONCE(nr_irqs != 1))
		return;

	if (WARN_ON_ONCE(!data))
		return;

	msi = irq_data_get_irq_chip_data(data);
	hwirq = data->hwirq;

	guard(raw_spinlock_irqsave)(&msi->lock);

	if (!test_and_clear_bit(hwirq, msi->used)) {
		pr_warn("attempt to free unused hwirq %lu\n", (unsigned long)hwirq);
		return;
	}

	__eyeq_msi_mask_irq(msi, hwirq);
	__eyeq_msi_ack_irq(msi, hwirq);
}

/*
 * The same callbacks serve the PCI MSI parent (root complex mode) and the
 * platform MSI parent (endpoint mode).
 */
static const struct irq_domain_ops eyeq_msi_domain_ops = {
	.alloc	= eyeq_msi_domain_alloc,
	.free	= eyeq_msi_domain_free,
	.select	= msi_lib_irq_domain_select,
};

#define EYEQ_MSI_FLAGS_REQUIRED		(MSI_FLAG_USE_DEF_DOM_OPS |	\
					 MSI_FLAG_USE_DEF_CHIP_OPS |	\
					 MSI_FLAG_PCI_MSI_MASK_PARENT)

#define EYEQ_MSI_FLAGS_SUPPORTED		(MSI_FLAG_PCI_MSIX |		\
					 MSI_GENERIC_FLAGS_MASK)

static bool eyeq_msi_init_dev_msi_info(struct device *dev, struct irq_domain *domain,
				       struct irq_domain *real_parent,
				       struct msi_domain_info *info)
{
	if (!msi_lib_init_dev_msi_info(dev, domain, real_parent, info))
		return false;

#ifdef CONFIG_SMP
	/*
	 * Ack in the parent irq_data before a redirect, and make the device
	 * chip ack a no-op so it is not acked twice.
	 */
	info->chip->irq_ack = eyeq_msi_ack_irq;
	info->chip->irq_pre_redirect = irq_chip_pre_redirect_parent;
#endif

	return true;
}

static const struct msi_parent_ops eyeq_msi_parent_ops = {
	.required_flags		= EYEQ_MSI_FLAGS_REQUIRED,
	.supported_flags	= EYEQ_MSI_FLAGS_SUPPORTED,
	.chip_flags		= MSI_CHIP_FLAG_SET_ACK,
	.bus_select_token	= DOMAIN_BUS_NEXUS,
	.bus_select_mask	= MATCH_PCI_MSI,
	.prefix			= "EYEQ-",
	.init_dev_msi_info	= eyeq_msi_init_dev_msi_info,
};

/*
 * In endpoint mode the snooper is a platform MSI controller: the host writes
 * the doorbell and the snooper raises a local interrupt. Expose it as a
 * platform MSI parent so endpoint functions can allocate doorbells.
 */
static const struct msi_parent_ops eyeq_msi_platform_parent_ops = {
	.required_flags		= EYEQ_MSI_FLAGS_REQUIRED,
	.supported_flags	= EYEQ_MSI_FLAGS_SUPPORTED,
	.chip_flags		= MSI_CHIP_FLAG_SET_ACK,
	.bus_select_token	= DOMAIN_BUS_NEXUS,
	.bus_select_mask	= MATCH_PLATFORM_MSI,
	.prefix			= "EYEQ-P-",
	.init_dev_msi_info	= eyeq_msi_init_dev_msi_info,
};

static int eyeq_msi_create_domain(struct eyeq_msi *msi, struct device_node *node, bool is_rc)
{
	const struct msi_parent_ops *parent_ops = is_rc ?
		&eyeq_msi_parent_ops : &eyeq_msi_platform_parent_ops;
	struct irq_domain_info info = {
		.fwnode		= of_fwnode_handle(node),
		.ops		= &eyeq_msi_domain_ops,
		.host_data	= msi,
		.size		= EYEQ_MSI_MAX_VECTORS,
		/*
		 * The composed doorbell address does not depend on affinity,
		 * as required by platform MSI doorbell consumers.
		 */
		.domain_flags	= is_rc ? 0 : IRQ_DOMAIN_FLAG_MSI_IMMUTABLE,
	};

	msi->msi_domain = msi_create_parent_irq_domain(&info, parent_ops);
	if (!msi->msi_domain)
		return -ENOMEM;

	return 0;
}

static int eyeq_msi_parse_vector_region(struct eyeq_msi *msi, struct device_node *node)
{
	struct device_node *memory_node;
	struct resource resource;
	int ret;

	memory_node = of_parse_phandle(node, "memory-region", 0);
	if (!memory_node) {
		pr_err("missing memory-region property\n");
		return -EINVAL;
	}

	ret = of_address_to_resource(memory_node, 0, &resource);
	of_node_put(memory_node);

	if (ret) {
		pr_err("failed to parse MSI vector memory region: %d\n", ret);
		return ret;
	}

	msi->vector_phys = resource.start;

	return 0;
}

static void eyeq_msi_program_hardware(struct eyeq_msi *msi, bool is_rc)
{
	u16 control, value;
	u32 match_bar;

	guard(raw_spinlock_irqsave)(&msi->lock);
	value = readw(msi->gcsr_base + GCSR_IRQMASK);
	value &= ~GCSR_IRQMASK_MASK;
	WRITE_ONCE(msi->mask_cache, value);
	writew(value, msi->gcsr_base + GCSR_IRQMASK);
	writew(GCSR_IRQSTATUS_MASK, msi->gcsr_base + GCSR_IRQSTATUS);

	/*
	 * The register holds address bits 5..36.
	 */
	writew(FIELD_GET(VECTOR_ADDR_LO, msi->vector_phys), msi->msi_base + MSI_BASE_LO);

	writew(FIELD_GET(VECTOR_ADDR_HI, msi->vector_phys), msi->msi_base + MSI_BASE_HI);

	/*
	 * RC mode uses BAR 2 as the no-translation BAR, endpoint mode uses
	 * BAR 3 as the MSI BAR.
	 */
	match_bar = is_rc ? 2 : 3;

	/*
	 * MSI_ADDR_MASK is left to zero: the vector region only differs from
	 * its base on address bits [4:3], which hardware excludes from the
	 * comparison since they hold the vector number.
	 */
	control = MSI_CTRL_EN_OVERRIDE | MSI_CTRL_BAR_MATCH_MODE |
		FIELD_PREP(MSI_CTRL_BAR_COMPARE, match_bar);

	writew(control, msi->msi_base + MSI_CTRL);
}

static int eyeq_msi_probe(struct platform_device *pdev, struct device_node *parent)
{
	struct device_node *node = pdev->dev.of_node;
	struct eyeq_msi *msi;
	bool is_rc;
	int ret;

	msi = devm_kzalloc(&pdev->dev, sizeof(*msi), GFP_KERNEL);
	if (!msi)
		return -ENOMEM;

	raw_spin_lock_init(&msi->lock);
	bitmap_zero(msi->used, EYEQ_MSI_MAX_VECTORS);
	msi->irq = -1;

	msi->gcsr_base = devm_of_iomap(&pdev->dev, node, 0, NULL);
	if (IS_ERR(msi->gcsr_base)) {
		pr_err("failed to map GCSR registers\n");
		return PTR_ERR(msi->gcsr_base);
	}

	msi->msi_base = devm_of_iomap(&pdev->dev, node, 1, NULL);
	if (IS_ERR(msi->msi_base)) {
		pr_err("failed to map MSI registers\n");
		return PTR_ERR(msi->msi_base);
	}

	ret = eyeq_msi_parse_vector_region(msi, node);
	if (ret)
		return ret;

	msi->irq = of_irq_get(node, 0);
	if (msi->irq <= 0) {
		ret = msi->irq ?: -EINVAL;
		pr_err("failed to obtain parent IRQ: %d\n", ret);
		return ret;
	}

	is_rc = FIELD_GET(GCSR_CONFIG_RC, readw(msi->gcsr_base + GCSR_CONFIG));

	eyeq_msi_program_hardware(msi, is_rc);

	ret = eyeq_msi_create_domain(msi, node, is_rc);
	if (ret) {
		pr_err("failed to create IRQ domain: %d\n", ret);
		goto err_dispose_irq;
	}

	/*
	 * Install the chained handler only once the domain and hardware are
	 * ready, otherwise an interrupt could arrive unhandled.
	 */
	irq_set_chained_handler_and_data(msi->irq, eyeq_msi_isr, msi);

	pr_info("%s: initialized in %s mode with %u vectors, parent IRQ %d\n",
		of_node_full_name(node), is_rc ? "root-complex" : "endpoint",
		EYEQ_MSI_MAX_VECTORS, msi->irq);

	return 0;

err_dispose_irq:
	irq_dispose_mapping(msi->irq);
	return ret;
}

IRQCHIP_PLATFORM_DRIVER_BEGIN(eyeq5_msi)
IRQCHIP_MATCH("mobileye,eyeq5-msi", eyeq_msi_probe)
IRQCHIP_PLATFORM_DRIVER_END(eyeq5_msi)
