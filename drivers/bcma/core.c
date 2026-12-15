/*
 * Broadcom specific AMBA
 * Core ops
 *
 * Licensed under the GNU/GPL. See COPYING for details.
 */

#include "bcma_private.h"
#include <linux/export.h>
#include <linux/bcma/bcma.h>

static u32 bcma_wrap_read32(struct bcma_device *core, bool second, u16 offset)
{
	if (second)
		return readl(core->io_wrap2 + offset);
	return bcma_aread32(core, offset);
}

static void bcma_wrap_write32(struct bcma_device *core, bool second,
			      u16 offset, u32 value)
{
	if (second)
		writel(value, core->io_wrap2 + offset);
	else
		bcma_awrite32(core, offset, value);
}

static bool bcma_core_wait_value(struct bcma_device *core, bool second,
				 u16 reg, u32 mask, u32 value, int timeout)
{
	unsigned long deadline = jiffies + timeout;
	u32 val;

	do {
		val = bcma_wrap_read32(core, second, reg);
		if ((val & mask) == value)
			return true;
		cpu_relax();
		udelay(10);
	} while (!time_after_eq(jiffies, deadline));

	bcma_warn(core->bus, "Timeout waiting for register 0x%04X!\n", reg);

	return false;
}

static bool bcma_core_is_enabled_wrap(struct bcma_device *core, bool second)
{
	if ((bcma_wrap_read32(core, second, BCMA_IOCTL) &
	     (BCMA_IOCTL_CLK | BCMA_IOCTL_FGC)) != BCMA_IOCTL_CLK)
		return false;
	if (bcma_wrap_read32(core, second, BCMA_RESET_CTL) &
	    BCMA_RESET_CTL_RESET)
		return false;
	return true;
}

bool bcma_core_is_enabled(struct bcma_device *core)
{
	if (core->io_wrap2 && !bcma_core_is_enabled_wrap(core, true))
		return false;
	return bcma_core_is_enabled_wrap(core, false);
}
EXPORT_SYMBOL_GPL(bcma_core_is_enabled);

static void bcma_core_disable_wrap(struct bcma_device *core, bool second,
				   u32 flags)
{
	if (bcma_wrap_read32(core, second, BCMA_RESET_CTL) & BCMA_RESET_CTL_RESET)
		return;

	bcma_core_wait_value(core, second, BCMA_RESET_ST, ~0, 0, 300);

	bcma_wrap_write32(core, second, BCMA_RESET_CTL, BCMA_RESET_CTL_RESET);
	bcma_wrap_read32(core, second, BCMA_RESET_CTL);
	udelay(1);

	bcma_wrap_write32(core, second, BCMA_IOCTL, flags);
	bcma_wrap_read32(core, second, BCMA_IOCTL);
	udelay(10);
}

void bcma_core_disable(struct bcma_device *core, u32 flags)
{
	if (core->io_wrap2)
		bcma_core_disable_wrap(core, true, flags);
	bcma_core_disable_wrap(core, false, flags);
}
EXPORT_SYMBOL_GPL(bcma_core_disable);

/* d11 rev 128 to 132 need a short FGC pulse around the reset release */
static bool bcma_core_needs_fgc_pulse(struct bcma_device *core)
{
	return core->id.id == BCMA_CORE_80211 &&
	       core->id.rev >= 128 && core->id.rev <= 132;
}

static void bcma_core_enable_wrap(struct bcma_device *core, bool second,
				  u32 flags)
{
	bool fgc_pulse = bcma_core_needs_fgc_pulse(core);

	bcma_core_disable_wrap(core, second, flags);

	bcma_wrap_write32(core, second, BCMA_IOCTL,
			  BCMA_IOCTL_CLK | BCMA_IOCTL_FGC | flags);
	bcma_wrap_read32(core, second, BCMA_IOCTL);
	if (fgc_pulse) {
		udelay(1);
		bcma_wrap_write32(core, second, BCMA_IOCTL,
				  BCMA_IOCTL_CLK | flags);
		bcma_wrap_read32(core, second, BCMA_IOCTL);
	}

	bcma_wrap_write32(core, second, BCMA_RESET_CTL, 0);
	bcma_wrap_read32(core, second, BCMA_RESET_CTL);
	udelay(1);

	if (fgc_pulse) {
		bcma_wrap_write32(core, second, BCMA_IOCTL,
				  BCMA_IOCTL_CLK | BCMA_IOCTL_FGC | flags);
		bcma_wrap_read32(core, second, BCMA_IOCTL);
		udelay(1);
	}

	bcma_wrap_write32(core, second, BCMA_IOCTL, BCMA_IOCTL_CLK | flags);
	bcma_wrap_read32(core, second, BCMA_IOCTL);
	udelay(1);
}

int bcma_core_enable(struct bcma_device *core, u32 flags)
{
	/* Like the vendor code: second wrapper first */
	if (core->io_wrap2)
		bcma_core_enable_wrap(core, true, flags);
	bcma_core_enable_wrap(core, false, flags);

	return 0;
}
EXPORT_SYMBOL_GPL(bcma_core_enable);

void bcma_core_set_clockmode(struct bcma_device *core,
			     enum bcma_clkmode clkmode)
{
	u16 i;

	WARN_ON(core->id.id != BCMA_CORE_CHIPCOMMON &&
		core->id.id != BCMA_CORE_PCIE &&
		core->id.id != BCMA_CORE_80211);

	switch (clkmode) {
	case BCMA_CLKMODE_FAST:
		bcma_set32(core, BCMA_CLKCTLST, BCMA_CLKCTLST_FORCEHT);
		usleep_range(64, 300);
		for (i = 0; i < 1500; i++) {
			if (bcma_read32(core, BCMA_CLKCTLST) &
			    BCMA_CLKCTLST_HAVEHT) {
				i = 0;
				break;
			}
			udelay(10);
		}
		if (i)
			bcma_err(core->bus, "HT force timeout\n");
		break;
	case BCMA_CLKMODE_DYNAMIC:
		bcma_set32(core, BCMA_CLKCTLST, ~BCMA_CLKCTLST_FORCEHT);
		break;
	}
}
EXPORT_SYMBOL_GPL(bcma_core_set_clockmode);

void bcma_core_pll_ctl(struct bcma_device *core, u32 req, u32 status, bool on)
{
	u16 i;

	WARN_ON(req & ~BCMA_CLKCTLST_EXTRESREQ);
	WARN_ON(status & ~BCMA_CLKCTLST_EXTRESST);

	if (on) {
		bcma_set32(core, BCMA_CLKCTLST, req);
		for (i = 0; i < 10000; i++) {
			if ((bcma_read32(core, BCMA_CLKCTLST) & status) ==
			    status) {
				i = 0;
				break;
			}
			udelay(10);
		}
		if (i)
			bcma_err(core->bus, "PLL enable timeout\n");
	} else {
		/*
		 * Mask the PLL but don't wait for it to be disabled. PLL may be
		 * shared between cores and will be still up if there is another
		 * core using it.
		 */
		bcma_mask32(core, BCMA_CLKCTLST, ~req);
		bcma_read32(core, BCMA_CLKCTLST);
	}
}
EXPORT_SYMBOL_GPL(bcma_core_pll_ctl);

u32 bcma_core_dma_translation(struct bcma_device *core)
{
	switch (core->bus->hosttype) {
	case BCMA_HOSTTYPE_SOC:
		return 0;
	case BCMA_HOSTTYPE_PCI:
		if (bcma_aread32(core, BCMA_IOST) & BCMA_IOST_DMA64)
			return BCMA_DMA_TRANSLATION_DMA64_CMT;
		else
			return BCMA_DMA_TRANSLATION_DMA32_CMT;
	default:
		bcma_err(core->bus, "DMA translation unknown for host %d\n",
			 core->bus->hosttype);
	}
	return BCMA_DMA_TRANSLATION_NONE;
}
EXPORT_SYMBOL(bcma_core_dma_translation);
