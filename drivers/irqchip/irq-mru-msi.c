// SPDX-License-Identifier: GPL-2.0 OR BSD-3-Clause
/*
 * Copyright 2025-2026 NXP
 *
 * A set of Message Receive Units (MRUs) used as one MSI controller. Each MRU has three channels,
 * and the first mailbox of every channel is an MSI vector. A write to that mailbox sets its status
 * bit and raises the channel interrupt. The channel interrupts of an MRU are ORed into a single
 * SPI, and the handler of that SPI demultiplexes the channels.
 *
 * The mailboxes of a channel sit in one 64 KiB page, so the IOMMU cannot keep a device from writing
 * to the other mailboxes of a channel it may write to. Every vector therefore gets a channel of its
 * own.
 *
 * The channels of all the MRUs are numbered channel index first. With four MRUs:
 *
 *                ----------------||---------------||-----------------
 * hwirq          | 0 | 1 | 2 | 3 || 4 | 5 | 6 | 7 || 8 | 9 | 10 | 11 |
 *                ----------------||---------------||-----------------
 * MRU index        0   1   2   3 || 0   1   2   3 || 0   1    2    3
 * Channel index    0   0   0   0 || 1   1   1   1 || 2   2    2    2
 *
 * The vectors are handed out lowest free hwirq first, so consecutive vectors land on different MRUs
 * and therefore on different SPIs. The redirection only moves the vector handler to a CPU in its
 * affinity mask: the SPI is still taken and demultiplexed on the CPU it is routed to. Spreading the
 * vectors over the SPIs keeps that work from piling up on a single CPU.
 */

#include <linux/bitmap.h>
#include <linux/bits.h>
#include <linux/clk.h>
#include <linux/cpuhplock.h>
#include <linux/cpumask.h>
#include <linux/device.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iommu.h>
#include <linux/irq.h>
#include <linux/irqchip/irq-msi-lib.h>
#include <linux/irqdesc.h>
#include <linux/irqdomain.h>
#include <linux/lockdep.h>
#include <linux/msi.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/platform_device.h>
#include <linux/sizes.h>
#include <linux/spinlock.h>

#define MRU_NUM_CHANS		3

/* Each channel has a 16 byte block of control registers in the first page. */
#define MRU_CH_CFG0(ch)		((ch) * 0x10)
#define MRU_CH_MBSTAT(ch)	((ch) * 0x10 + 0x8)

#define MRU_CFG0_CHE		BIT(0)
#define MRU_CFG0_CHR		BIT(1)
#define MRU_CFG0_IE		BIT(2)
#define MRU_CFG0_MBE0		BIT(16)

#define MRU_MBSTAT_MBS0		BIT(16)

/* The mailboxes of channel n start at the page n + 1. */
#define MRU_PAGE_SIZE		SZ_64K
#define MRU_CH_MB(ch)		(((ch) + 1) * MRU_PAGE_SIZE)

/* The region ends after the mailbox page of the last channel. */
#define MRU_REGION_SIZE		MRU_CH_MB(MRU_NUM_CHANS)

struct mru_msi;

struct mru_frame {
	struct mru_msi		*msi;
	void __iomem		*base;
	phys_addr_t		phys;
	const char		*name;
	unsigned int		index;
	int			irq;
	/* Protects @cfg0 and the CFG0 registers */
	raw_spinlock_t		lock;
	u32			cfg0[MRU_NUM_CHANS];
};

struct mru_msi {
	struct irq_domain	*domain;
	struct device		*dev;
	unsigned long		*used;
	unsigned int		nvectors;
	unsigned int		nframes;
	struct mru_frame	frames[] __counted_by(nframes);
};

/* The hwirq numbering shown at the top of the file. */
static inline struct mru_frame *mru_hwirq_frame(struct mru_msi *msi, irq_hw_number_t hwirq)
{
	return &msi->frames[hwirq % msi->nframes];
}

static inline unsigned int mru_hwirq_chan(const struct mru_msi *msi, irq_hw_number_t hwirq)
{
	return hwirq / msi->nframes;
}

static inline irq_hw_number_t mru_hwirq(const struct mru_frame *frame, unsigned int chan)
{
	return chan * frame->msi->nframes + frame->index;
}

static inline phys_addr_t mru_mailbox_phys(struct mru_msi *msi, irq_hw_number_t hwirq)
{
	struct mru_frame *frame = mru_hwirq_frame(msi, hwirq);

	return frame->phys + MRU_CH_MB(mru_hwirq_chan(msi, hwirq));
}

static void mru_msi_clear(struct mru_frame *frame, unsigned int chan)
{
	writel(MRU_MBSTAT_MBS0, frame->base + MRU_CH_MBSTAT(chan));
	/*
	 * The clear is a posted write. Read back so that it reaches the MRU before the vector is
	 * handled, otherwise it can drop a message that the device sent after its handler re-armed
	 * it.
	 */
	readl(frame->base + MRU_CH_MBSTAT(chan));
}

static void mru_msi_update_cfg0(struct mru_msi *msi, irq_hw_number_t hwirq, u32 clear, u32 set)
{
	struct mru_frame *frame = mru_hwirq_frame(msi, hwirq);
	unsigned int chan = mru_hwirq_chan(msi, hwirq);
	u32 cfg0;

	guard(raw_spinlock_irqsave)(&frame->lock);

	cfg0 = (frame->cfg0[chan] & ~clear) | set;
	WRITE_ONCE(frame->cfg0[chan], cfg0);
	writel(cfg0, frame->base + MRU_CH_CFG0(chan));
}

/*
 * Masks the MRU channel, not the MSI/MSI-X entry of the device: the mask clears the interrupt
 * enable bit (IE) of the channel. A message that comes in while masked is still stored and raises
 * the interrupt when IE is set again.
 */
static void mru_msi_mask(struct irq_data *d)
{
	mru_msi_update_cfg0(irq_data_get_irq_chip_data(d), d->hwirq, MRU_CFG0_IE, 0);
}

static void mru_msi_unmask(struct irq_data *d)
{
	mru_msi_update_cfg0(irq_data_get_irq_chip_data(d), d->hwirq, 0, MRU_CFG0_IE);
}

static void mru_msi_ack(struct irq_data *d)
{
	struct mru_msi *msi = irq_data_get_irq_chip_data(d);

	mru_msi_clear(mru_hwirq_frame(msi, d->hwirq), mru_hwirq_chan(msi, d->hwirq));
}

#ifdef CONFIG_SMP
/* The ack is done by irq_pre_redirect(), before the handler can move to another CPU. */
static void mru_msi_noop(struct irq_data *d) { }
#endif

static void mru_msi_compose_msg(struct irq_data *d, struct msi_msg *msg)
{
	struct mru_msi *msi = irq_data_get_irq_chip_data(d);

	msi_msg_set_addr(irq_data_get_msi_desc(d), msg, mru_mailbox_phys(msi, d->hwirq));
	msg->data = 0;
}

static const struct irq_chip mru_msi_parent_chip = {
	.name			= "MRU",
	.irq_mask		= mru_msi_mask,
	.irq_unmask		= mru_msi_unmask,
	.irq_compose_msi_msg	= mru_msi_compose_msg,
#ifdef CONFIG_SMP
	.irq_pre_redirect	= mru_msi_ack,
	.irq_set_affinity	= irq_chip_redirect_set_affinity,
#else
	.irq_ack		= mru_msi_ack,
#endif
};

static int mru_msi_domain_alloc(struct irq_domain *domain, unsigned int virq,
				unsigned int nr_irqs, void *args)
{
	struct mru_msi *msi = domain->host_data;
	msi_alloc_info_t *info = args;
	unsigned int hwirq;
	int ret;

	lockdep_assert_held(&domain->root->mutex);

	if (WARN_ON_ONCE(nr_irqs != 1))
		return -EINVAL;

	hwirq = find_first_zero_bit(msi->used, msi->nvectors);
	if (hwirq >= msi->nvectors)
		return -ENOSPC;

	ret = iommu_dma_prepare_msi(info->desc, mru_mailbox_phys(msi, hwirq));
	if (ret)
		return ret;

	__set_bit(hwirq, msi->used);

	/* The mailbox stores messages from now on, the vector stays masked. */
	mru_msi_update_cfg0(msi, hwirq, 0, MRU_CFG0_MBE0);

	irq_domain_set_info(domain, virq, hwirq, &mru_msi_parent_chip, msi,
			    handle_edge_irq, NULL, NULL);

	return 0;
}

static void mru_msi_domain_free(struct irq_domain *domain, unsigned int virq, unsigned int nr_irqs)
{
	struct irq_data *d = irq_domain_get_irq_data(domain, virq);
	struct mru_msi *msi = domain->host_data;

	lockdep_assert_held(&domain->root->mutex);

	/*
	 * Stop storing messages, and drop one that came in before the shutdown, so that the next
	 * user of the channel does not see it.
	 */
	mru_msi_update_cfg0(msi, d->hwirq, MRU_CFG0_MBE0 | MRU_CFG0_IE, 0);
	mru_msi_clear(mru_hwirq_frame(msi, d->hwirq), mru_hwirq_chan(msi, d->hwirq));
	__clear_bit(d->hwirq, msi->used);
}

static const struct irq_domain_ops mru_msi_domain_ops = {
	.select	= msi_lib_irq_domain_select,
	.alloc	= mru_msi_domain_alloc,
	.free	= mru_msi_domain_free,
};

static bool mru_msi_init_dev_msi_info(struct device *dev, struct irq_domain *domain,
				      struct irq_domain *real_parent, struct msi_domain_info *info)
{
	if (!msi_lib_init_dev_msi_info(dev, domain, real_parent, info))
		return false;

	/* A message is redirected to the target CPU, which must be set before the unmask. */
	info->chip->flags |= IRQCHIP_AFFINITY_PRE_STARTUP;

#ifdef CONFIG_SMP
	info->chip->irq_ack = mru_msi_noop;
	info->chip->irq_pre_redirect = irq_chip_pre_redirect_parent;
#else
	info->chip->irq_ack = irq_chip_ack_parent;
#endif

	return true;
}

#define MRU_MSI_FLAGS_REQUIRED	(MSI_FLAG_USE_DEF_DOM_OPS |	\
				 MSI_FLAG_USE_DEF_CHIP_OPS |	\
				 MSI_FLAG_PCI_MSI_MASK_PARENT)

#define MRU_MSI_FLAGS_SUPPORTED	(MSI_GENERIC_FLAGS_MASK |	\
				 MSI_FLAG_PCI_MSIX)

static const struct msi_parent_ops mru_msi_parent_ops = {
	.required_flags		= MRU_MSI_FLAGS_REQUIRED,
	.supported_flags	= MRU_MSI_FLAGS_SUPPORTED,
	.bus_select_token	= DOMAIN_BUS_NEXUS,
	.bus_select_mask	= MATCH_PCI_MSI,
	.prefix			= "MRU-",
	.init_dev_msi_info	= mru_msi_init_dev_msi_info,
};

static irqreturn_t mru_msi_handler(int irq, void *data)
{
	struct mru_frame *frame = data;
	irqreturn_t ret = IRQ_NONE;
	unsigned int chan;

	for (chan = 0; chan < MRU_NUM_CHANS; chan++) {
		u32 stat = readl(frame->base + MRU_CH_MBSTAT(chan));

		/*
		 * IE is set only while a vector is unmasked. A masked vector keeps its message
		 * until it is unmasked, and a channel without a vector has IE and MBE0 clear.
		 */
		if (!(stat & MRU_MBSTAT_MBS0) || !(READ_ONCE(frame->cfg0[chan]) & MRU_CFG0_IE))
			continue;

		/* Clear a message without a mapping, so that it does not keep the SPI asserted. */
		if (generic_handle_demux_domain_irq(frame->msi->domain, mru_hwirq(frame, chan)))
			ret = IRQ_HANDLED;
		else
			mru_msi_clear(frame, chan);
	}

	return ret;
}

static void mru_msi_clk_disable(void *clk)
{
	clk_disable_unprepare(clk);
}

static void mru_msi_dispose_irq(void *data)
{
	struct mru_frame *frame = data;

	irq_dispose_mapping(frame->irq);
}

static int mru_msi_init_frame(struct mru_msi *msi, struct mru_frame *frame, struct device_node *np)
{
	struct device *dev = msi->dev;
	struct resource res;
	void __iomem *base;
	unsigned int chan;
	struct clk *clk;
	int ret;

	frame->irq = of_irq_get(np, 0);
	if (frame->irq <= 0)
		return dev_err_probe(dev, frame->irq ?: -ENXIO, "%pOF: no interrupt\n", np);

	ret = devm_add_action_or_reset(dev, mru_msi_dispose_irq, frame);
	if (ret)
		return ret;

	ret = of_address_to_resource(np, 0, &res);
	if (ret)
		return dev_err_probe(dev, ret, "%pOF: no register space\n", np);

	if (resource_size(&res) < MRU_REGION_SIZE)
		return dev_err_probe(dev, -EINVAL, "%pOF: register space too small\n", np);

	base = devm_ioremap_resource(dev, &res);
	if (IS_ERR(base))
		return PTR_ERR(base);

	clk = devm_get_clk_from_child(dev, np, "ipg");
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk), "%pOF: cannot get the clock\n", np);

	ret = clk_prepare_enable(clk);
	if (ret)
		return dev_err_probe(dev, ret, "%pOF: cannot enable the clock\n", np);

	ret = devm_add_action_or_reset(dev, mru_msi_clk_disable, clk);
	if (ret)
		return ret;

	frame->name = devm_kasprintf(dev, GFP_KERNEL, "%s-mru%u", dev_name(dev), frame->index);
	if (!frame->name)
		return -ENOMEM;

	frame->msi = msi;
	frame->base = base;
	frame->phys = res.start;
	raw_spin_lock_init(&frame->lock);

	/*
	 * Reset the channels, in case they were left enabled.
	 *
	 * CHE has to be set by a write of its own, and has to stay set, because the other channel
	 * registers, the status included, are locked while it is clear. The mailboxes stay disabled
	 * and the interrupts masked until the channels get a vector.
	 */
	for (chan = 0; chan < MRU_NUM_CHANS; chan++) {
		writel(MRU_CFG0_CHR, base + MRU_CH_CFG0(chan));
		frame->cfg0[chan] = MRU_CFG0_CHE;
		writel(frame->cfg0[chan], base + MRU_CH_CFG0(chan));
	}

	return 0;
}

static int mru_msi_request_irqs(struct mru_msi *msi)
{
	unsigned int i;
	int ret;

	for (i = 0; i < msi->nframes; i++) {
		struct mru_frame *frame = &msi->frames[i];

		/* The vectors are handled from here, so the handler must not be force threaded. */
		ret = request_irq(frame->irq, mru_msi_handler, IRQF_NO_THREAD, frame->name, frame);
		if (ret)
			goto err_free;
	}

	return 0;

err_free:
	dev_err(msi->dev, "MRU%u: cannot request the SPI: %d\n", i, ret);
	while (i--)
		free_irq(msi->frames[i].irq, &msi->frames[i]);

	return ret;
}

#ifdef CONFIG_SMP
/*
 * The SPIs of all the MRUs would otherwise go to the same CPU, which then reads the status of every
 * channel, and acks and redirects every vector. Spread them over the online CPUs of the default
 * interrupt affinity instead.
 */
static void mru_msi_spread_irqs(struct mru_msi *msi)
{
	unsigned int i, ncpus;

	/* Keep the online mask stable while the SPIs are spread. */
	guard(cpus_read_lock)();

	ncpus = cpumask_weight_and(irq_default_affinity, cpu_online_mask);
	if (!ncpus)
		return;

	for (i = 0; i < msi->nframes; i++) {
		unsigned int cpu;
		int ret;

		cpu = cpumask_nth_and(i % ncpus, irq_default_affinity, cpu_online_mask);
		/* The default affinity can be changed from user space while the SPIs are spread. */
		if (cpu >= nr_cpu_ids)
			break;

		ret = irq_set_affinity(msi->frames[i].irq, cpumask_of(cpu));
		if (ret)
			dev_warn(msi->dev, "MRU%u: SPI affinity not set: %d\n", i, ret);
	}
}
#else
static inline void mru_msi_spread_irqs(struct mru_msi *msi) { }
#endif

/*
 * Called by the core before the domain is published, so the SPI handlers are in place before a
 * vector can be allocated and unmasked. If a request fails, the domain is never published.
 */
static int mru_msi_domain_init(struct irq_domain *domain)
{
	struct mru_msi *msi = domain->host_data;
	int ret;

	msi->domain = domain;

	ret = mru_msi_request_irqs(msi);
	if (ret)
		return ret;

	mru_msi_spread_irqs(msi);

	return 0;
}

static int mru_msi_create_domain(struct mru_msi *msi)
{
	struct irq_domain_info info = {
		.fwnode		= dev_fwnode(msi->dev),
		.size		= msi->nvectors,
		.ops		= &mru_msi_domain_ops,
		.host_data	= msi,
		.init		= mru_msi_domain_init,
	};

	msi->domain = msi_create_parent_irq_domain(&info, &mru_msi_parent_ops);
	if (!msi->domain)
		return dev_err_probe(msi->dev, -ENOMEM, "failed to create the MSI parent domain\n");

	return 0;
}

static int mru_msi_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	unsigned int nframes, i = 0;
	struct mru_msi *msi;
	int ret;

	nframes = of_get_available_child_count(dev->of_node);
	if (!nframes)
		return dev_err_probe(dev, -ENODEV, "no MRU instance\n");

	msi = devm_kzalloc_flex(dev, *msi, frames, nframes);
	if (!msi)
		return -ENOMEM;

	msi->dev = dev;
	msi->nframes = nframes;
	msi->nvectors = nframes * MRU_NUM_CHANS;

	msi->used = devm_bitmap_zalloc(dev, msi->nvectors, GFP_KERNEL);
	if (!msi->used)
		return -ENOMEM;

	for_each_available_child_of_node_scoped(dev->of_node, child) {
		msi->frames[i].index = i;
		ret = mru_msi_init_frame(msi, &msi->frames[i], child);
		if (ret)
			return ret;

		i++;
	}

	return mru_msi_create_domain(msi);
}

static const struct of_device_id mru_msi_of_match[] = {
	{ .compatible = "nxp,s32n79-mru-msi" },
	{ }
};

static struct platform_driver mru_msi_driver = {
	.probe	= mru_msi_probe,
	.driver	= {
		.name			= "nxp-mru-msi",
		.of_match_table		= mru_msi_of_match,
		/* The MSI parent domain cannot be removed once it is in use. */
		.suppress_bind_attrs	= true,
	},
};
builtin_platform_driver(mru_msi_driver);
