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
#include <linux/irqchip/irq-msi-lib.h>
#include <linux/irqdomain.h>
#include <linux/msi.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/slab.h>
#include <linux/spinlock.h>

/*
 * The vector number is in TLP address bits [4:3]: at most 4 vectors.
 */
#define EYEQ_MSI_MAX_VECTORS		4

/* Vector n doorbell is at base + n * 8. */
#define EYEQ_MSI_VECTOR_STRIDE		8

/* The 4 vectors fit in a 32-byte aligned window. */
#define EYEQ_MSI_VECTOR_WINDOW		(EYEQ_MSI_MAX_VECTORS * EYEQ_MSI_VECTOR_STRIDE)

/*
 * Stop after two passes over the vectors so a stuck device cannot hold the
 * CPU. Pending bits will re-trigger the level parent IRQ.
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
	lockdep_assert_held(&msi->lock);

	u16 value = READ_ONCE(msi->mask_cache);

	value &= ~FIELD_PREP(GCSR_IRQMASK_MASK, BIT(bit));
	WRITE_ONCE(msi->mask_cache, value);
	writew(value, msi->gcsr_base + GCSR_IRQMASK);
}

static void __eyeq_msi_unmask_irq(struct eyeq_msi *msi, unsigned int bit)
{
	lockdep_assert_held(&msi->lock);

	u16 value = READ_ONCE(msi->mask_cache);

	value |= FIELD_PREP(GCSR_IRQMASK_MASK, BIT(bit));
	WRITE_ONCE(msi->mask_cache, value);
	writew(value, msi->gcsr_base + GCSR_IRQMASK);
}

static void __eyeq_msi_ack_irq(struct eyeq_msi *msi, unsigned int bit)
{
	/* Write 1 to clear the status bit. */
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
 * eyeq_msi_pre_redirect() already acks the status on the source CPU, so the
 * flow handler has nothing to do.
 */
static void eyeq_msi_ack_irq(struct irq_data *data) { }

/*
 * Runs under desc->lock before the flow handler may move to another CPU.
 * Always ack the status so the level parent deasserts. If the vector is
 * disabled, handle_edge_irq() sets IRQS_PENDING and HARDIRQS_SW_RESEND
 * replays it on enable_irq().
 */
static void eyeq_msi_pre_redirect(struct irq_data *data)
{
	struct eyeq_msi *msi = irq_data_get_irq_chip_data(data);

	__eyeq_msi_ack_irq(msi, data->hwirq);
}
#else
/*
 * Always ack the status so the level parent deasserts. If the vector is
 * disabled, handle_edge_irq() sets IRQS_PENDING and HARDIRQS_SW_RESEND
 * replays it on enable_irq().
 */
static void eyeq_msi_ack_irq(struct irq_data *data)
{
	struct eyeq_msi *msi = irq_data_get_irq_chip_data(data);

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

static irqreturn_t eyeq_msi_isr(int irq, void *data)
{
	struct eyeq_msi *msi = data;
	void __iomem *status_reg = msi->gcsr_base + GCSR_IRQSTATUS;
	irqreturn_t ret = IRQ_NONE;

	for (int i = 0; i < EYEQ_MSI_MAX_DRAIN; i++) {
		unsigned long mask, pending;
		unsigned int bit;

		pending = FIELD_GET(GCSR_IRQSTATUS_MASK, readw(status_reg));
		if (!pending)
			break;

		ret = IRQ_HANDLED;

		/* Masked vectors stay latched; unmask re-asserts the parent IRQ. */
		mask = FIELD_GET(GCSR_IRQMASK_MASK, READ_ONCE(msi->mask_cache));
		pending &= mask;
		if (!pending)
			break;

		for_each_set_bit(bit, &pending, EYEQ_MSI_MAX_VECTORS) {
			if (generic_handle_demux_domain_irq(msi->msi_domain, bit))
				continue;

			/* Unmapped vector: mask and ack it, unless it was reallocated. */
			guard(raw_spinlock)(&msi->lock);
			if (test_bit(bit, msi->used))
				continue;
			__eyeq_msi_mask_irq(msi, bit);
			__eyeq_msi_ack_irq(msi, bit);
		}
	}

	return ret;
}

static int eyeq_msi_domain_init(struct irq_domain *domain)
{
	struct eyeq_msi *msi = domain->host_data;
	int ret;

	msi->msi_domain = domain;

	ret = request_irq(msi->irq, eyeq_msi_isr, IRQF_NO_THREAD,
			  "eyeq5-msi", msi);
	if (ret)
		msi->msi_domain = NULL;

	return ret;
}

static void eyeq_msi_domain_exit(struct irq_domain *domain)
{
	struct eyeq_msi *msi = domain->host_data;

	free_irq(msi->irq, msi);
	msi->msi_domain = NULL;
}

static int eyeq_msi_domain_alloc(struct irq_domain *domain, unsigned int virq,
				 unsigned int nr_irqs, void *args)
{
	struct eyeq_msi *msi = domain->host_data;
	unsigned long bit;

	if (WARN_ON_ONCE(nr_irqs != 1))
		return -EINVAL;

	{
		guard(raw_spinlock_irqsave)(&msi->lock);

		bit = find_first_zero_bit(msi->used, EYEQ_MSI_MAX_VECTORS);
		if (bit >= EYEQ_MSI_MAX_VECTORS)
			return -ENOSPC;

		set_bit(bit, msi->used);

		/* Clear a stale latch so the new owner gets no spurious MSI. */
		__eyeq_msi_ack_irq(msi, bit);
	}

	irq_domain_set_info(domain, virq, bit, &eyeq_msi_irq_chip, msi,
			    handle_edge_irq, NULL, NULL);

	/* Keep the vector masked while disabled to deassert the level parent. */
	irq_set_status_flags(virq, IRQ_DISABLE_UNLAZY);

	return 0;
}

static void eyeq_msi_domain_free(struct irq_domain *domain, unsigned int virq,
				 unsigned int nr_irqs)
{
	struct irq_data *data = irq_domain_get_irq_data(domain, virq);
	irq_hw_number_t hwirq;
	struct eyeq_msi *msi;
	bool found;

	if (WARN_ON_ONCE(nr_irqs != 1))
		return;

	if (WARN_ON_ONCE(!data))
		return;

	msi = irq_data_get_irq_chip_data(data);
	hwirq = data->hwirq;

	{
		guard(raw_spinlock_irqsave)(&msi->lock);

		found = test_and_clear_bit(hwirq, msi->used);
		if (found) {
			__eyeq_msi_mask_irq(msi, hwirq);
			__eyeq_msi_ack_irq(msi, hwirq);
		}
	}

	if (!found)
		pr_warn("attempt to free unused hwirq %lu\n", (unsigned long)hwirq);
}

/* Shared by the PCI (root complex) and platform (endpoint) MSI parents. */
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

	/*
	 * Mask on disable through the parent chip, because __free_irq() clears
	 * IRQ_DISABLE_UNLAZY and request_irq() does not restore it.
	 */
	info->chip->irq_disable = irq_chip_disable_parent;

#ifdef CONFIG_SMP
	/* Ack in the MSI parent chip before a redirect, not in the device chip. */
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

/* Endpoint mode: platform MSI parent so endpoint functions can get doorbells. */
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
		.init		= eyeq_msi_domain_init,
		.exit		= eyeq_msi_domain_exit,
		/* Doorbell address is affinity-independent (platform MSI requirement). */
		.domain_flags	= is_rc ? 0 : IRQ_DOMAIN_FLAG_MSI_IMMUTABLE,
	};

	return msi_create_parent_irq_domain(&info, parent_ops) ? 0 : -ENOMEM;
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

	/*
	 * Base holds address bits [36:5] and the vector uses [4:3]. So the base
	 * must be 32-byte aligned and below 2^37, and the region at least 32
	 * bytes.
	 */
	if (!IS_ALIGNED(resource.start, EYEQ_MSI_VECTOR_WINDOW)) {
		pr_err("MSI vector region base %pa is not 32-byte aligned\n",
		       &resource.start);
		return -EINVAL;
	}

	if (resource.start & ~(VECTOR_ADDR_LO | VECTOR_ADDR_HI)) {
		pr_err("MSI vector region base %pa is not representable\n",
		       &resource.start);
		return -EINVAL;
	}

	if (resource_size(&resource) < EYEQ_MSI_VECTOR_WINDOW) {
		pr_err("MSI vector region does not cover the four-vector window\n");
		return -EINVAL;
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

	/* The register holds address bits [36:5]. */
	writew(FIELD_GET(VECTOR_ADDR_LO, msi->vector_phys), msi->msi_base + MSI_BASE_LO);

	writew(FIELD_GET(VECTOR_ADDR_HI, msi->vector_phys), msi->msi_base + MSI_BASE_HI);

	/* RC mode uses BAR 2 (no translation), endpoint mode BAR 3 (MSI BAR). */
	match_bar = is_rc ? 2 : 3;

	/* Leave the address mask zero: bits [4:3] carry the vector number. */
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
		irq_dispose_mapping(msi->irq);
		return ret;
	}

	pr_info("%s: initialized in %s mode with %u vectors, parent IRQ %d\n",
		of_node_full_name(node), is_rc ? "root-complex" : "endpoint",
		EYEQ_MSI_MAX_VECTORS, msi->irq);

	return 0;
}

IRQCHIP_PLATFORM_DRIVER_BEGIN(eyeq5_msi)
IRQCHIP_MATCH("mobileye,eyeq5-msi", eyeq_msi_probe)
IRQCHIP_PLATFORM_DRIVER_END(eyeq5_msi)
