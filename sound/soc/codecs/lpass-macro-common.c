// SPDX-License-Identifier: GPL-2.0-only
// Copyright (c) 2022, The Linux Foundation. All rights reserved.

#include <linux/cleanup.h>
#include <linux/device.h>
#include <linux/export.h>
#include <linux/module.h>
#include <linux/init.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>

#include "lpass-macro-common.h"

static DEFINE_MUTEX(lpass_codec_mutex);
static enum lpass_codec_version lpass_codec_version;

struct lpass_macro *lpass_macro_pds_init(struct device *dev)
{
	struct lpass_macro *l_pds;
	int ret;

	if (!of_property_present(dev->of_node, "power-domains"))
		return NULL;

	l_pds = devm_kzalloc_obj(dev, *l_pds);
	if (!l_pds)
		return ERR_PTR(-ENOMEM);

	l_pds->macro_pd = dev_pm_domain_attach_by_name(dev, "macro");
	if (IS_ERR_OR_NULL(l_pds->macro_pd)) {
		ret = l_pds->macro_pd ? PTR_ERR(l_pds->macro_pd) : -ENODATA;
		goto macro_err;
	}

	ret = pm_runtime_resume_and_get(l_pds->macro_pd);
	if (ret < 0)
		goto macro_sync_err;

	l_pds->dcodec_pd = dev_pm_domain_attach_by_name(dev, "dcodec");
	if (IS_ERR_OR_NULL(l_pds->dcodec_pd)) {
		ret = l_pds->dcodec_pd ? PTR_ERR(l_pds->dcodec_pd) : -ENODATA;
		goto dcodec_err;
	}

	ret = pm_runtime_resume_and_get(l_pds->dcodec_pd);
	if (ret < 0)
		goto dcodec_sync_err;
	return l_pds;

dcodec_sync_err:
	dev_pm_domain_detach(l_pds->dcodec_pd, false);
dcodec_err:
	pm_runtime_put(l_pds->macro_pd);
macro_sync_err:
	dev_pm_domain_detach(l_pds->macro_pd, false);
macro_err:
	return ERR_PTR(ret);
}
EXPORT_SYMBOL_GPL(lpass_macro_pds_init);

void lpass_macro_pds_exit(struct lpass_macro *pds)
{
	if (pds) {
		pm_runtime_put(pds->macro_pd);
		dev_pm_domain_detach(pds->macro_pd, false);
		pm_runtime_put(pds->dcodec_pd);
		dev_pm_domain_detach(pds->dcodec_pd, false);
	}
}
EXPORT_SYMBOL_GPL(lpass_macro_pds_exit);

void lpass_macro_set_codec_version(enum lpass_codec_version version)
{
	guard(mutex)(&lpass_codec_mutex);
	lpass_codec_version = version;
}
EXPORT_SYMBOL_GPL(lpass_macro_set_codec_version);

enum lpass_codec_version lpass_macro_get_codec_version(void)
{
	guard(mutex)(&lpass_codec_mutex);

	return lpass_codec_version;
}
EXPORT_SYMBOL_GPL(lpass_macro_get_codec_version);

/**
 * lpass_macro_link_clk_providers() - make clock providers real suppliers
 * @dev: LPASS macro device
 *
 * The clocks of the LPASS macros are provided by the q6afe clock controller,
 * which lives below the APR service device and is destroyed every time the
 * ADSP is stopped. fw_devlink cannot track that relation, because the DT
 * nodes in between are not devices, so it links the macros to the remoteproc
 * device instead, which never gets unbound. As a result the macros stay bound
 * and keep using clocks, which were unregistered together with their provider.
 *
 * Add an explicit device link to every platform device providing a clock to
 * @dev, so the driver core unbinds the macros (and everything depending on
 * them) before the provider goes away and probes them again once it is back.
 */
void lpass_macro_link_clk_providers(struct device *dev)
{
	struct of_phandle_args args;
	struct platform_device *provider;
	int i;

	for (i = 0; !of_parse_phandle_with_args(dev->of_node, "clocks",
						"#clock-cells", i, &args); i++) {
		provider = of_find_device_by_node(args.np);
		of_node_put(args.np);
		if (!provider)
			continue;

		if (&provider->dev != dev &&
		    !device_link_add(dev, &provider->dev, DL_FLAG_AUTOPROBE_CONSUMER))
			dev_dbg(dev, "failed to link to clock provider %s\n",
				dev_name(&provider->dev));

		put_device(&provider->dev);
	}
}
EXPORT_SYMBOL_GPL(lpass_macro_link_clk_providers);

MODULE_DESCRIPTION("Common macro driver");
MODULE_LICENSE("GPL");
