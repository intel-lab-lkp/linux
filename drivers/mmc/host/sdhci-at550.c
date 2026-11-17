// SPDX-License-Identifier: GPL-2.0-only
/* Standard SDHCI PIO only: do not assume CPU/PCI DMA address equivalence. */
#include <linux/module.h>
#include <linux/mmc/host.h>
#include <linux/platform_device.h>
#include "sdhci-pltfm.h"
static const struct sdhci_ops at550_sdhci_ops = {
	.set_clock = sdhci_set_clock,
	.set_bus_width = sdhci_set_bus_width,
	.reset = sdhci_reset,
	.set_uhs_signaling = sdhci_set_uhs_signaling,
};
static const struct sdhci_pltfm_data at550_sdhci_data = {
	.ops = &at550_sdhci_ops,
	.quirks = SDHCI_QUIRK_BROKEN_DMA | SDHCI_QUIRK_BROKEN_ADMA,
	.quirks2 = SDHCI_QUIRK2_NO_1_8_V,
};
static int at550_sdhci_probe(struct platform_device *pdev)
{
	struct sdhci_host *host;
	u32 caps;
	int ret;

	host = sdhci_pltfm_init(pdev, &at550_sdhci_data, 0);
	if (IS_ERR(host))
		return PTR_ERR(host);
	caps = sdhci_readl(host, SDHCI_CAPABILITIES);
	if ((sdhci_readw(host, SDHCI_HOST_VERSION) & SDHCI_SPEC_VER_MASK) >
	    SDHCI_SPEC_200 || !(caps & SDHCI_CLOCK_BASE_MASK)) {
		ret = -ENODEV;
		return ret;
	}
	ret = mmc_of_parse(host->mmc);
	if (ret)
		return ret;
	sdhci_get_property(pdev);
	ret = sdhci_add_host(host);
	if (!ret)
		return 0;
	return ret;
}
static void at550_sdhci_remove(struct platform_device *pdev)
{
	sdhci_pltfm_remove(pdev);
}
static const struct of_device_id at550_sdhci_of_match[] = {
	{ .compatible = "sirf,at550-sdhci" },
	{ }
};
MODULE_DEVICE_TABLE(of, at550_sdhci_of_match);
static struct platform_driver at550_sdhci_driver = {
	.probe = at550_sdhci_probe,
	.remove = at550_sdhci_remove,
	.driver = {
		.name = "sdhci-at550",
		.of_match_table = at550_sdhci_of_match,
		.pm = &sdhci_pltfm_pmops,
	},
};
module_platform_driver(at550_sdhci_driver);
MODULE_DESCRIPTION("SiRF AT550 SDHCI PIO host");
MODULE_LICENSE("GPL");
