// SPDX-License-Identifier: GPL-2.0-only
/*
 * SiRF AT550 SDHCI host
 *
 * The addresses at which the controller sees system memory have not been
 * verified yet, so the driver uses PIO only.
 */
#include <linux/mmc/host.h>
#include <linux/module.h>
#include <linux/platform_device.h>

#include "sdhci-pltfm.h"

static const struct sdhci_pltfm_data at550_sdhci_data = {
	.quirks = SDHCI_QUIRK_BROKEN_DMA | SDHCI_QUIRK_BROKEN_ADMA,
};

static int at550_sdhci_probe(struct platform_device *pdev)
{
	struct sdhci_host *host;
	int ret;

	host = sdhci_pltfm_init(pdev, &at550_sdhci_data, 0);
	if (IS_ERR(host))
		return PTR_ERR(host);

	ret = mmc_of_parse(host->mmc);
	if (ret)
		return ret;

	sdhci_get_property(pdev);

	return sdhci_add_host(host);
}

static const struct of_device_id at550_sdhci_of_match[] = {
	{ .compatible = "sirf,at550-sdhci" },
	{ }
};
MODULE_DEVICE_TABLE(of, at550_sdhci_of_match);

static struct platform_driver at550_sdhci_driver = {
	.probe = at550_sdhci_probe,
	.remove = sdhci_pltfm_remove,
	.driver = {
		.name = "sdhci-at550",
		.of_match_table = at550_sdhci_of_match,
		.pm = &sdhci_pltfm_pmops,
	},
};
module_platform_driver(at550_sdhci_driver);

MODULE_DESCRIPTION("SiRF AT550 SDHCI PIO host");
MODULE_LICENSE("GPL");
