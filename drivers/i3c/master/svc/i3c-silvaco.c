// SPDX-License-Identifier: GPL-2.0
/*
 * Silvaco dual-role I3C master driver
 *
 * Copyright (C) 2020 Silvaco
 * Author: Miquel RAYNAL <miquel.raynal@bootlin.com>
 * Based on a work from: Conor Culhane <conor.culhane@silvaco.com>
 */
#include "i3c-main.h"

struct svc_origin_priv {
	int num_clks;
	struct clk_bulk_data *clks;
};

static int silvaco_i3c_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct svc_i3c_master *master;
	struct svc_origin_priv *priv;
	int ret, i;

	master = svc_i3c_master_alloc(dev);
	if (!master)
		return -ENOMEM;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	master->drvdata = of_device_get_match_data(dev);
	if (!master->drvdata)
		return -EINVAL;

	master->regs = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(master->regs))
		return PTR_ERR(master->regs);

	master->irq = platform_get_irq(pdev, 0);
	if (master->irq < 0)
		return master->irq;

	priv->num_clks = devm_clk_bulk_get_all(dev, &priv->clks);
	if (priv->num_clks < 0)
		return dev_err_probe(dev, -EINVAL, "can't get I3C clocks\n");

	for (i = 0; i < priv->num_clks; i++) {
		if (!strcmp(priv->clks[i].id, "fast_clk"))
			break;
	}

	if (i == priv->num_clks)
		return dev_err_probe(dev, -EINVAL,
				     "can't get I3C peripheral clock\n");

	if (IS_ERR(priv->clks[i].clk))
		return PTR_ERR(priv->clks[i].clk);

	ret = clk_bulk_prepare_enable(priv->num_clks, priv->clks);
	if (ret)
		return dev_err_probe(dev, ret, "can't enable I3C clocks\n");

	master->dev = dev;
	master->bsp_priv = priv;
	master->fclk_rate = clk_get_rate(priv->clks[i].clk);
	if (!master->fclk_rate) {
		dev_err(dev, "can't get I3C fast clock rate\n");
		ret = -EINVAL;
		goto err_disable_clks;
	}

	pm_runtime_set_autosuspend_delay(dev, SVC_I3C_PM_TIMEOUT_MS);
	pm_runtime_use_autosuspend(dev);
	pm_runtime_get_noresume(dev);
	pm_runtime_set_active(dev);
	pm_runtime_enable(dev);

	ret = svc_i3c_master_probe(pdev, master);
	if (ret)
		goto rpm_disable;

	platform_set_drvdata(pdev, master);
	pm_runtime_put_autosuspend(dev);

	return 0;

rpm_disable:
	pm_runtime_dont_use_autosuspend(dev);
	pm_runtime_put_noidle(dev);
	pm_runtime_disable(dev);
	pm_runtime_set_suspended(dev);

err_disable_clks:
	clk_bulk_disable_unprepare(priv->num_clks, priv->clks);

	return ret;
}

static void silvaco_i3c_remove(struct platform_device *pdev)
{
	struct svc_i3c_master *master = platform_get_drvdata(pdev);

	svc_i3c_master_remove(master);

	pm_runtime_dont_use_autosuspend(&pdev->dev);
	pm_runtime_disable(&pdev->dev);
}

static int __maybe_unused silvaco_i3c_runtime_suspend(struct device *dev)
{
	struct svc_i3c_master *master = dev_get_drvdata(dev);
	struct svc_origin_priv *priv = master->bsp_priv;

	svc_i3c_save_regs(master);
	clk_bulk_disable_unprepare(priv->num_clks, priv->clks);
	pinctrl_pm_select_sleep_state(dev);

	return 0;
}

static int __maybe_unused silvaco_i3c_runtime_resume(struct device *dev)
{
	struct svc_i3c_master *master = dev_get_drvdata(dev);
	struct svc_origin_priv *priv = master->bsp_priv;
	int ret;

	pinctrl_pm_select_default_state(dev);
	ret = clk_bulk_prepare_enable(priv->num_clks, priv->clks);
	if (ret)
		return ret;

	svc_i3c_restore_regs(master);

	return 0;
}

static const struct dev_pm_ops silvaco_i3c_pm_ops = {
	SET_NOIRQ_SYSTEM_SLEEP_PM_OPS(pm_runtime_force_suspend,
				      pm_runtime_force_resume)
	SET_RUNTIME_PM_OPS(silvaco_i3c_runtime_suspend,
			   silvaco_i3c_runtime_resume, NULL)
};

static const struct svc_i3c_drvdata npcm845_drvdata = {
	.quirks = SVC_I3C_QUIRK_FIFO_EMPTY |
		SVC_I3C_QUIRK_FALSE_SLVSTART |
		SVC_I3C_QUIRK_DAA_CORRUPT,
};

static const struct svc_i3c_drvdata svc_default_drvdata = {};

static const struct of_device_id svc_i3c_master_of_match_tbl[] = {
	{ .compatible = "nuvoton,npcm845-i3c", .data = &npcm845_drvdata },
	{ .compatible = "silvaco,i3c-master-v1", .data = &svc_default_drvdata },
	{ /* sentinel */ },
};
MODULE_DEVICE_TABLE(of, svc_i3c_master_of_match_tbl);

static struct platform_driver silvaco_i3c_driver = {
	.probe = silvaco_i3c_probe,
	.remove = silvaco_i3c_remove,
	.driver = {
		.name = "silvaco-i3c-master",
		.of_match_table = svc_i3c_master_of_match_tbl,
		.pm = &silvaco_i3c_pm_ops,
	},
};
module_platform_driver(silvaco_i3c_driver);

MODULE_AUTHOR("Conor Culhane <conor.culhane@silvaco.com>");
MODULE_AUTHOR("Miquel Raynal <miquel.raynal@bootlin.com>");
MODULE_DESCRIPTION("Silvaco dual-role I3C master driver");
MODULE_LICENSE("GPL v2");
