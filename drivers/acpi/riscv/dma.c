// SPDX-License-Identifier: GPL-2.0-only
#include <linux/acpi.h>
#include <linux/device.h>
#include <linux/dma-direct.h>

void acpi_arch_dma_setup(struct device *dev)
{
	const struct bus_dma_region *map = NULL;
	u64 end, mask;
	int ret;

	if (dev->dma_range_map) {
		dev_dbg(dev, "dma_range_map already set\n");
		return;
	}

	ret = acpi_dma_get_range(dev, &map);
	if (ret || !map)
		return;

	if (!dev->dma_mask) {
		dev_warn(dev, "DMA mask not set\n");
		dev->dma_mask = &dev->coherent_dma_mask;
	}

	end = dma_range_map_max(map);
	mask = DMA_BIT_MASK(ilog2(end) + 1);
	dev->bus_dma_limit = end;
	dev->dma_range_map = map;
	dev->coherent_dma_mask = min(dev->coherent_dma_mask, mask);
	*dev->dma_mask = min(*dev->dma_mask, mask);
}
