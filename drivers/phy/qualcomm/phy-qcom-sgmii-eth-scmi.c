// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * Firmware-managed variant of the Qualcomm DWMAC SGMII SerDes/PHY driver.
 */

#include <linux/device-id/of.h>
#include <linux/ethtool.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/phy.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>

/* Lowest performance level accepted by the firmware */
#define QCOM_SGMII_PHY_SCMI_MIN_PERF_LEVEL	SPEED_10

/* Index into pds->pd_devs[], in power-domain-names order */
#define PD_IDX_SERDES		0
#define PD_IDX_5G_SERDES	1

struct qcom_dwmac_sgmii_phy_scmi_mode {
	phy_interface_t submode;
	unsigned int pd_idx;
	unsigned int level;
};

struct qcom_dwmac_sgmii_phy_scmi_cfg {
	const char * const *pd_names;
	unsigned int num_pds;
	const struct qcom_dwmac_sgmii_phy_scmi_mode *modes;
	unsigned int num_modes;
};

struct qcom_dwmac_sgmii_phy_scmi {
	const struct qcom_dwmac_sgmii_phy_scmi_cfg *cfg;
	struct dev_pm_domain_list *pds;
	unsigned int active_pd_idx;
	unsigned int perf_state;	/* 0 until set_mode() is called */
	int submode;
};

static const struct qcom_dwmac_sgmii_phy_scmi_mode sa8255p_modes[] = {
	{ PHY_INTERFACE_MODE_SGMII,	PD_IDX_SERDES,	SPEED_1000 },
	{ PHY_INTERFACE_MODE_1000BASEX,	PD_IDX_SERDES,	SPEED_1000 },
	{ PHY_INTERFACE_MODE_2500BASEX,	PD_IDX_SERDES,	SPEED_2500 },
};

static const struct qcom_dwmac_sgmii_phy_scmi_cfg sa8255p_cfg = {
	.num_pds	= 1,
	.modes		= sa8255p_modes,
	.num_modes	= ARRAY_SIZE(sa8255p_modes),
};

static const char * const sa8797p_pd_names[] = {
	"serdes",
	"serdes-5g",
};

static const struct qcom_dwmac_sgmii_phy_scmi_mode sa8797p_modes[] = {
	{ PHY_INTERFACE_MODE_5GBASER,	PD_IDX_5G_SERDES, SPEED_5000 },
	/* Initial level, then set by set_speed() */
	{ PHY_INTERFACE_MODE_USXGMII,	PD_IDX_SERDES,	  SPEED_10000 },
	{ PHY_INTERFACE_MODE_10GBASER,	PD_IDX_SERDES,	  SPEED_10000 },
};

static const struct qcom_dwmac_sgmii_phy_scmi_cfg sa8797p_cfg = {
	.pd_names	= sa8797p_pd_names,
	.num_pds	= ARRAY_SIZE(sa8797p_pd_names),
	.modes		= sa8797p_modes,
	.num_modes	= ARRAY_SIZE(sa8797p_modes),
};

static struct device *qcom_dwmac_sgmii_phy_scmi_pd_dev(struct phy *phy)
{
	struct qcom_dwmac_sgmii_phy_scmi *priv = phy_get_drvdata(phy);

	/* A single domain is attached to the PHY device itself */
	if (!priv->pds)
		return phy->dev.parent;

	return priv->pds->pd_devs[priv->active_pd_idx];
}

static int qcom_dwmac_sgmii_phy_scmi_power_on(struct phy *phy)
{
	struct qcom_dwmac_sgmii_phy_scmi *priv = phy_get_drvdata(phy);
	struct device *pd_dev = qcom_dwmac_sgmii_phy_scmi_pd_dev(phy);
	struct device *dev = phy->dev.parent;
	int ret;

	ret = pm_runtime_resume_and_get(dev);
	if (ret < 0) {
		dev_err(dev, "failed to power on SerDes domain: %d\n", ret);
		return ret;
	}

	/* No mode set yet, set_mode() applies the level when it's called */
	if (!priv->perf_state)
		return 0;

	ret = dev_pm_genpd_set_performance_state(pd_dev, priv->perf_state);
	if (ret) {
		dev_err(dev, "failed to set state %u on domain %u: %d\n",
			priv->perf_state, priv->active_pd_idx, ret);
		pm_runtime_put(dev);
		return ret;
	}

	return 0;
}

static int qcom_dwmac_sgmii_phy_scmi_power_off(struct phy *phy)
{
	struct qcom_dwmac_sgmii_phy_scmi *priv = phy_get_drvdata(phy);
	struct device *pd_dev = qcom_dwmac_sgmii_phy_scmi_pd_dev(phy);
	struct device *dev = phy->dev.parent;
	int ret;

	if (priv->perf_state) {
		/* Level 0 is never sent to the firmware, so request the lowest level */
		ret = dev_pm_genpd_set_performance_state(pd_dev,
							 QCOM_SGMII_PHY_SCMI_MIN_PERF_LEVEL);
		if (ret)
			dev_err(dev, "failed to drop vote on domain %u: %d\n",
				priv->active_pd_idx, ret);

		/* Clear the genpd vote so runtime resume doesn't restore that level */
		dev_pm_genpd_set_performance_state(pd_dev, 0);
	}

	pm_runtime_put_sync(dev);

	return 0;
}

static int qcom_dwmac_sgmii_phy_scmi_apply_state(struct phy *phy, unsigned int state)
{
	struct qcom_dwmac_sgmii_phy_scmi *priv = phy_get_drvdata(phy);
	struct device *pd_dev = qcom_dwmac_sgmii_phy_scmi_pd_dev(phy);
	struct device *dev = phy->dev.parent;
	unsigned int old_state = priv->perf_state;
	int ret;

	if (state == old_state)
		return 0;

	priv->perf_state = state;

	if (!phy->power_count)
		return 0;

	ret = dev_pm_genpd_set_performance_state(pd_dev, state);
	if (ret) {
		priv->perf_state = old_state;
		dev_err(dev, "failed to set state %u on domain %u: %d\n",
			state, priv->active_pd_idx, ret);
		return ret;
	}

	return 0;
}

static const struct qcom_dwmac_sgmii_phy_scmi_mode *
qcom_dwmac_sgmii_phy_scmi_find_mode(const struct qcom_dwmac_sgmii_phy_scmi_cfg *cfg,
				    int submode)
{
	unsigned int i;

	for (i = 0; i < cfg->num_modes; i++)
		if (cfg->modes[i].submode == submode)
			return &cfg->modes[i];

	return NULL;
}

static int qcom_dwmac_sgmii_phy_scmi_validate(struct phy *phy, enum phy_mode mode,
					      int submode,
					      union phy_configure_opts *opts)
{
	struct qcom_dwmac_sgmii_phy_scmi *priv = phy_get_drvdata(phy);

	if (mode != PHY_MODE_ETHERNET ||
	    !qcom_dwmac_sgmii_phy_scmi_find_mode(priv->cfg, submode))
		return -EINVAL;

	return 0;
}

static int qcom_dwmac_sgmii_phy_scmi_set_mode(struct phy *phy, enum phy_mode mode,
					      int submode)
{
	struct qcom_dwmac_sgmii_phy_scmi *priv = phy_get_drvdata(phy);
	const struct qcom_dwmac_sgmii_phy_scmi_mode *m;
	struct device *dev = phy->dev.parent;
	int ret;

	if (mode != PHY_MODE_ETHERNET)
		return -EINVAL;

	m = qcom_dwmac_sgmii_phy_scmi_find_mode(priv->cfg, submode);
	if (!m)
		return -EINVAL;

	/*
	 * The SerDes is connected to a fixed-link switch port or to a PHY
	 * using a single host interface, so the mode never has to move to
	 * the other domain once a level has been voted. Before the first
	 * set_mode() nothing is voted, so either domain can be picked even
	 * if the PHY is already powered on.
	 */
	if (priv->perf_state && phy->power_count &&
	    m->pd_idx != priv->active_pd_idx) {
		dev_err(dev, "cannot change performance domain while powered on\n");
		return -EBUSY;
	}

	priv->active_pd_idx = m->pd_idx;

	ret = qcom_dwmac_sgmii_phy_scmi_apply_state(phy, m->level);
	if (ret)
		return ret;

	priv->submode = submode;

	return 0;
}

static int qcom_dwmac_sgmii_phy_scmi_set_speed(struct phy *phy, int speed)
{
	struct qcom_dwmac_sgmii_phy_scmi *priv = phy_get_drvdata(phy);

	/*
	 * The USXGMII lane rate is the same for every link speed, but the
	 * firmware scales its bandwidth vote with the level, so the level
	 * follows the link speed. Other submodes keep the fixed level set
	 * by set_mode().
	 */
	if (priv->submode != PHY_INTERFACE_MODE_USXGMII)
		return 0;

	switch (speed) {
	case SPEED_10:
	case SPEED_100:
	case SPEED_1000:
	case SPEED_2500:
	case SPEED_5000:
	case SPEED_10000:
		break;
	default:
		return -EINVAL;
	}

	return qcom_dwmac_sgmii_phy_scmi_apply_state(phy, speed);
}

static const struct phy_ops qcom_dwmac_sgmii_phy_scmi_ops = {
	.power_on	= qcom_dwmac_sgmii_phy_scmi_power_on,
	.power_off	= qcom_dwmac_sgmii_phy_scmi_power_off,
	.set_mode	= qcom_dwmac_sgmii_phy_scmi_set_mode,
	.set_speed	= qcom_dwmac_sgmii_phy_scmi_set_speed,
	.validate	= qcom_dwmac_sgmii_phy_scmi_validate,
	.owner		= THIS_MODULE,
};

static int qcom_dwmac_sgmii_phy_scmi_probe(struct platform_device *pdev)
{
	const struct qcom_dwmac_sgmii_phy_scmi_cfg *cfg;
	struct qcom_dwmac_sgmii_phy_scmi *priv;
	struct device *dev = &pdev->dev;
	struct phy_provider *provider;
	struct phy *phy;
	int ret;

	cfg = device_get_match_data(dev);
	if (!cfg)
		return -ENODEV;

	if (cfg->num_pds == 0)
		return dev_err_probe(dev, -EINVAL, "no performance domains configured\n");

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->cfg = cfg;

	if (cfg->num_pds == 1) {
		/* The device core attaches a single domain before probe */
		if (!dev->pm_domain)
			return dev_err_probe(dev, -ENODEV,
					     "no performance domain attached\n");
	} else {
		const struct dev_pm_domain_attach_data pd_data = {
			.pd_names	= cfg->pd_names,
			.num_pd_names	= cfg->num_pds,
		};

		ret = devm_pm_domain_attach_list(dev, &pd_data, &priv->pds);
		if (ret < 0)
			return dev_err_probe(dev, ret, "failed to attach perf domains\n");
		if (ret != cfg->num_pds)
			return dev_err_probe(dev, -EINVAL,
					     "unexpected number of perf domains\n");
	}

	ret = devm_pm_runtime_enable(dev);
	if (ret)
		return ret;

	phy = devm_phy_create(dev, NULL, &qcom_dwmac_sgmii_phy_scmi_ops);
	if (IS_ERR(phy))
		return dev_err_probe(dev, PTR_ERR(phy), "failed to create the phy\n");

	phy_set_drvdata(phy, priv);

	provider = devm_of_phy_provider_register(dev, of_phy_simple_xlate);
	if (IS_ERR(provider))
		return dev_err_probe(dev, PTR_ERR(provider),
				     "failed to register the PHY provider\n");

	return 0;
}

static const struct of_device_id qcom_dwmac_sgmii_phy_scmi_of_match[] = {
	{ .compatible = "qcom,sa8255p-dwmac-sgmii-phy", .data = &sa8255p_cfg },
	{ .compatible = "qcom,sa8797p-dwmac-sgmii-phy", .data = &sa8797p_cfg },
	{ }
};
MODULE_DEVICE_TABLE(of, qcom_dwmac_sgmii_phy_scmi_of_match);

static struct platform_driver qcom_dwmac_sgmii_phy_scmi_driver = {
	.probe	= qcom_dwmac_sgmii_phy_scmi_probe,
	.driver = {
		.name = "qcom-dwmac-sgmii-phy-scmi",
		.of_match_table = qcom_dwmac_sgmii_phy_scmi_of_match,
	},
};
module_platform_driver(qcom_dwmac_sgmii_phy_scmi_driver);

MODULE_DESCRIPTION("Qualcomm DWMAC SGMII PHY driver (firmware managed)");
MODULE_AUTHOR("Bartosz Golaszewski <bartosz.golaszewski@oss.qualcomm.com>");
MODULE_LICENSE("GPL");
