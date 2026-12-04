// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/clk.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/interconnect-provider.h>
#include <linux/interconnect.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/math64.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_opp.h>
#include <linux/pm_runtime.h>
#include <linux/property.h>
#include <linux/slab.h>

#include <media/qcom-cam-icc.h>

#include "qcom-cam-icc-core.h"

#define QCOM_CAM_ICC_MIN_BW_KBPS	3000000
#define QCOM_CAM_ICC_BUS_WIDTH		32
#define QCOM_CAM_ICC_MARGIN_PCT		20
#define QCOM_CAM_ICC_CFG_KBPS		76800
#define QCOM_CAM_ICC_AHB_RATE		80000000
/* Set minimum bandwidth required to keep data path functional */
#define QCOM_CAM_ICC_HF_MIN_KBPS	1

#define QCOM_CAM_ICC_ERL_MAINCTL		0x08
#define QCOM_CAM_ICC_ERL_MAINCTL_STALL_EN	BIT(0)
#define QCOM_CAM_ICC_ERL_MAINCTL_FAULT_EN	BIT(1)
#define QCOM_CAM_ICC_ERL_ERRCLR			0x18
#define QCOM_CAM_ICC_ERL_ERRLOG0		0x20
#define QCOM_CAM_ICC_ERL_ERRLOG0_CODE		GENMASK(10, 8)
#define QCOM_CAM_ICC_ERL_ERRLOG1		0x28

struct qcom_cam_icc {
	struct device *dev;
	const struct qcom_cam_icc_data *data;
	void __iomem *base;
	int irq;
	u32 irq_mask;
	struct clk_bulk_data *clks;
	int num_clks;
	struct clk *axi_clk;
	struct clk *ahb_clk;
	struct icc_provider provider;
	struct icc_onecell_data *icc_data;
	u64 axi_rate;
	unsigned long ahb_rate;
	struct dev_pm_domain_list *pd_list;
	struct dev_pm_domain_list *rail_pd_list;
	struct icc_path *cfg_path;
	struct icc_path *hf_path;
};

static int qcom_cam_icc_icc_aggregate(struct icc_node *node, u32 tag, u32 avg_bw,
				      u32 peak_bw, u32 *agg_avg, u32 *agg_peak)
{
	const struct qcom_cam_icc_node *desc = node->data;

	if (desc->merge == QCOM_CAM_ICC_MERGE_SUM_INTERLEAVE) {
		avg_bw /= 2;
		peak_bw /= 2;
	}

	*agg_avg += avg_bw;
	*agg_peak = max(*agg_peak, peak_bw);

	return 0;
}

static u64 qcom_cam_icc_axi_rate(struct qcom_cam_icc *camnoc)
{
	const struct qcom_cam_icc_data *data = camnoc->data;
	u64 bw = 0;
	size_t i;

	for (i = 0; i < data->num_nodes; i++) {
		const struct qcom_cam_icc_node *desc = &data->nodes[i];
		struct icc_node *node = camnoc->icc_data->nodes[desc->id];

		if (!desc->rate_node || !node)
			continue;

		bw = max_t(u64, bw, max(node->avg_bw, node->peak_bw));
	}

	if (!bw)
		return 0;

	bw += div_u64(bw * QCOM_CAM_ICC_MARGIN_PCT, 100);
	bw = max_t(u64, bw, QCOM_CAM_ICC_MIN_BW_KBPS);

	return div_u64(bw * 1000, QCOM_CAM_ICC_BUS_WIDTH);
}

static int qcom_cam_icc_set_axi_rate(struct qcom_cam_icc *camnoc, u64 rate)
{
	unsigned long freq = min_t(u64, rate, ULONG_MAX);
	struct dev_pm_opp *opp;
	int ret;

	if (!rate) {
		ret = clk_set_min_rate(camnoc->axi_clk, 0);
		if (ret)
			return ret;

		ret = clk_set_rate(camnoc->axi_clk, 0);
		if (ret)
			return ret;

		return dev_pm_opp_set_opp(camnoc->dev, NULL);
	}

	opp = dev_pm_opp_find_freq_ceil(camnoc->dev, &freq);
	if (IS_ERR(opp))
		opp = dev_pm_opp_find_freq_floor(camnoc->dev, &freq);
	if (IS_ERR(opp))
		return PTR_ERR(opp);

	ret = dev_pm_opp_set_opp(camnoc->dev, opp);
	dev_pm_opp_put(opp);

	return ret;
}

static int qcom_cam_icc_update(struct qcom_cam_icc *camnoc)
{
	struct icc_node *ahb = camnoc->icc_data->nodes[camnoc->data->ahb_id];
	unsigned long ahb_rate;
	u64 rate;
	int ret;

	rate = qcom_cam_icc_axi_rate(camnoc);
	ahb_rate = (ahb && (ahb->avg_bw || ahb->peak_bw)) ? QCOM_CAM_ICC_AHB_RATE : 0;
	if (rate == camnoc->axi_rate && ahb_rate == camnoc->ahb_rate)
		return 0;

	if (rate != camnoc->axi_rate) {
		ret = qcom_cam_icc_set_axi_rate(camnoc, rate);
		if (ret)
			return ret;

		camnoc->axi_rate = rate;
	}

	if (ahb_rate != camnoc->ahb_rate) {
		ret = clk_set_min_rate(camnoc->ahb_clk, ahb_rate);
		if (ret)
			return ret;

		ret = clk_set_rate(camnoc->ahb_clk, ahb_rate);
		if (ret)
			return ret;

		camnoc->ahb_rate = ahb_rate;
	}

	dev_dbg(camnoc->dev, "axi %llu Hz, cpas_ahb %lu Hz\n", rate, ahb_rate);

	return 0;
}

static int qcom_cam_icc_icc_set(struct icc_node *src, struct icc_node *dst)
{
	struct qcom_cam_icc *camnoc = container_of(src->provider, struct qcom_cam_icc, provider);

	return qcom_cam_icc_update(camnoc);
}

static int qcom_cam_icc_icc_get_bw(struct icc_node *node, u32 *avg, u32 *peak)
{
	*avg = 0;
	*peak = 0;

	return 0;
}

static int qcom_cam_icc_icc_link_path(struct qcom_cam_icc *camnoc,
				      struct icc_node *node, const char *path)
{
	struct device_node *np = camnoc->dev->of_node;
	struct icc_node_data *link_data;
	struct of_phandle_args args;
	struct icc_node *link;
	int idx, ret;

	idx = of_property_match_string(np, "interconnect-names", path);
	if (idx < 0)
		return idx;

	ret = of_parse_phandle_with_args(np, "interconnects", "#interconnect-cells", idx * 2,
					 &args);
	if (ret)
		return ret;

	link_data = of_icc_get_from_provider(&args);
	of_node_put(args.np);
	if (IS_ERR(link_data))
		return PTR_ERR(link_data);

	link = link_data->node;
	kfree(link_data);

	return icc_link_nodes(node, &link);
}

static struct icc_node_data *qcom_cam_icc_xlate(const struct of_phandle_args *spec, void *data)
{
	struct icc_node_data *ndata;
	struct icc_node *node;

	node = of_icc_xlate_onecell(spec, data);
	if (IS_ERR(node))
		return ERR_CAST(node);

	ndata = kzalloc_obj(*ndata);
	if (!ndata)
		return ERR_PTR(-ENOMEM);

	ndata->node = node;
	ndata->tag = spec->args[1];

	return ndata;
}

static int qcom_cam_icc_icc_init(struct qcom_cam_icc *camnoc)
{
	const struct qcom_cam_icc_data *data = camnoc->data;
	struct icc_provider *provider = &camnoc->provider;
	struct icc_onecell_data *icc_data;
	size_t i;
	int ret;

	icc_data = devm_kzalloc(camnoc->dev, struct_size(icc_data, nodes, data->num_ids),
				GFP_KERNEL);
	if (!icc_data)
		return -ENOMEM;

	icc_data->num_nodes = data->num_ids;
	camnoc->icc_data = icc_data;

	provider->dev = camnoc->dev;
	provider->set = qcom_cam_icc_icc_set;
	provider->aggregate = qcom_cam_icc_icc_aggregate;
	provider->get_bw = qcom_cam_icc_icc_get_bw;
	provider->xlate_extended = qcom_cam_icc_xlate;
	provider->data = icc_data;
	icc_provider_init(provider);

	for (i = 0; i < data->num_nodes; i++) {
		const struct qcom_cam_icc_node *desc = &data->nodes[i];
		struct icc_node *node;

		node = icc_node_create_dyn();
		if (IS_ERR(node)) {
			ret = PTR_ERR(node);
			goto err_remove_nodes;
		}

		ret = icc_node_set_name(node, provider, desc->name);
		if (ret) {
			icc_node_destroy(node->id);
			goto err_remove_nodes;
		}

		node->data = (void *)desc;
		icc_data->nodes[desc->id] = node;
		icc_node_add(node, provider);
	}

	for (i = 0; i < data->num_nodes; i++) {
		const struct qcom_cam_icc_node *desc = &data->nodes[i];

		if (desc->link_path)
			ret = qcom_cam_icc_icc_link_path(camnoc, icc_data->nodes[desc->id],
							 desc->link_path);
		else
			ret = icc_link_nodes(icc_data->nodes[desc->id],
					     &icc_data->nodes[desc->link]);
		if (ret)
			goto err_remove_nodes;
	}

	ret = icc_provider_register(provider);
	if (ret)
		goto err_remove_nodes;

	return 0;

err_remove_nodes:
	icc_nodes_remove(provider);

	return ret;
}

static void qcom_cam_icc_qos_init(struct qcom_cam_icc *camnoc)
{
	const struct qcom_cam_icc_data *data = camnoc->data;
	size_t i;

	for (i = 0; i < data->num_qos; i++)
		writel(data->qos[i].value, camnoc->base + data->qos[i].offset);
}

static void qcom_cam_icc_irq_init(struct qcom_cam_icc *camnoc)
{
	const struct qcom_cam_icc_data *data = camnoc->data;
	size_t i;

	writel(data->sbm->clear_val, camnoc->base + data->sbm->clear_reg);

	for (i = 0; i < data->num_irq_errs; i++) {
		const struct qcom_cam_icc_irq_err *err = &data->irq_errs[i];

		writel(1, camnoc->base + err->base + err->clear_off);
		writel(err->enable_val, camnoc->base + err->base + err->enable_off);
	}

	if (data->err_logger) {
		writel(1, camnoc->base + data->err_logger->base + QCOM_CAM_ICC_ERL_ERRCLR);
		writel(QCOM_CAM_ICC_ERL_MAINCTL_STALL_EN | QCOM_CAM_ICC_ERL_MAINCTL_FAULT_EN,
		       camnoc->base + data->err_logger->base + QCOM_CAM_ICC_ERL_MAINCTL);
	}

	writel(camnoc->irq_mask, camnoc->base + data->sbm->enable_reg);
}

static void qcom_cam_icc_erl_handle(struct qcom_cam_icc *camnoc)
{
	void __iomem *erl = camnoc->base + camnoc->data->err_logger->base;
	u32 log0 = readl(erl + QCOM_CAM_ICC_ERL_ERRLOG0);

	dev_err_ratelimited(camnoc->dev, "slave error, code %lu, errlog0 %#x, errlog1 %#x\n",
			    FIELD_GET(QCOM_CAM_ICC_ERL_ERRLOG0_CODE, log0), log0,
			    readl(erl + QCOM_CAM_ICC_ERL_ERRLOG1));
	writel(1, erl + QCOM_CAM_ICC_ERL_ERRCLR);
}

static irqreturn_t qcom_cam_icc_irq(int irq, void *dev_id)
{
	struct qcom_cam_icc *camnoc = dev_id;
	const struct qcom_cam_icc_data *data = camnoc->data;
	u32 status, pending;
	size_t i;

	if (pm_runtime_get_if_active(camnoc->dev) <= 0)
		return IRQ_NONE;

	status = readl(camnoc->base + data->sbm->status_reg);
	pending = status & camnoc->irq_mask;
	if (!pending) {
		pm_runtime_put(camnoc->dev);
		return IRQ_NONE;
	}

	if (data->err_logger && (pending & data->err_logger->sbm_mask))
		qcom_cam_icc_erl_handle(camnoc);

	for (i = 0; i < data->num_irq_errs; i++) {
		const struct qcom_cam_icc_irq_err *err = &data->irq_errs[i];

		if (!(pending & err->sbm_mask))
			continue;

		dev_err_ratelimited(camnoc->dev, "%s error, status %#x\n", err->name,
				    readl(camnoc->base + err->base + err->status_off));
		writel(1, camnoc->base + err->base + err->clear_off);
	}

	writel(data->sbm->clear_val, camnoc->base + data->sbm->clear_reg);

	pm_runtime_put(camnoc->dev);

	return IRQ_HANDLED;
}

static int qcom_cam_icc_irq_request(struct platform_device *pdev, struct qcom_cam_icc *camnoc)
{
	const struct qcom_cam_icc_data *data = camnoc->data;
	size_t i;
	int irq;

	for (i = 0; i < data->num_irq_errs; i++)
		camnoc->irq_mask |= data->irq_errs[i].sbm_mask;

	if (data->err_logger)
		camnoc->irq_mask |= data->err_logger->sbm_mask;

	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;

	camnoc->irq = irq;

	return devm_request_threaded_irq(camnoc->dev, irq, NULL, qcom_cam_icc_irq, IRQF_ONESHOT,
					 dev_name(camnoc->dev), camnoc);
}

static int qcom_cam_icc_runtime_suspend(struct device *dev)
{
	struct qcom_cam_icc *camnoc = dev_get_drvdata(dev);

	clk_bulk_disable_unprepare(camnoc->num_clks, camnoc->clks);
	icc_set_bw(camnoc->hf_path, 0, 0);
	icc_set_bw(camnoc->cfg_path, 0, 0);

	return 0;
}

static int qcom_cam_icc_runtime_resume(struct device *dev)
{
	struct qcom_cam_icc *camnoc = dev_get_drvdata(dev);
	int ret;

	ret = icc_set_bw(camnoc->cfg_path, 0, QCOM_CAM_ICC_CFG_KBPS);
	if (ret)
		return ret;

	ret = icc_set_bw(camnoc->hf_path, 0, QCOM_CAM_ICC_HF_MIN_KBPS);
	if (ret)
		goto err_cfg;

	ret = clk_bulk_prepare_enable(camnoc->num_clks, camnoc->clks);
	if (ret)
		goto err_cfg;

	qcom_cam_icc_qos_init(camnoc);
	qcom_cam_icc_irq_init(camnoc);

	return 0;

err_cfg:
	icc_set_bw(camnoc->hf_path, 0, 0);
	icc_set_bw(camnoc->cfg_path, 0, 0);

	return ret;
}

static int qcom_cam_icc_suspend(struct device *dev)
{
	struct qcom_cam_icc *camnoc = dev_get_drvdata(dev);
	int ret;

	disable_irq(camnoc->irq);

	ret = pm_runtime_force_suspend(dev);
	if (ret)
		enable_irq(camnoc->irq);

	return ret;
}

static int qcom_cam_icc_resume(struct device *dev)
{
	struct qcom_cam_icc *camnoc = dev_get_drvdata(dev);
	int ret;

	ret = pm_runtime_force_resume(dev);
	if (ret)
		return ret;

	enable_irq(camnoc->irq);

	return 0;
}

static const struct dev_pm_ops qcom_cam_icc_pm_ops = {
	SYSTEM_SLEEP_PM_OPS(qcom_cam_icc_suspend, qcom_cam_icc_resume)
	RUNTIME_PM_OPS(qcom_cam_icc_runtime_suspend, qcom_cam_icc_runtime_resume, NULL)
};

static const char * const qcom_cam_icc_pd_names[] = { "top" };

static const struct dev_pm_domain_attach_data qcom_cam_icc_pd_data = {
	.pd_names = qcom_cam_icc_pd_names,
	.num_pd_names = ARRAY_SIZE(qcom_cam_icc_pd_names),
};

static int qcom_cam_icc_pd_init(struct qcom_cam_icc *camnoc)
{
	int ret;

	ret = devm_pm_domain_attach_list(camnoc->dev, &qcom_cam_icc_pd_data, &camnoc->pd_list);
	if (ret < 0)
		return ret;

	ret = devm_pm_domain_attach_list(camnoc->dev, camnoc->data->rail_pd_data,
					 &camnoc->rail_pd_list);
	if (ret < 0)
		return ret;

	return 0;
}

static int qcom_cam_icc_config_clks(struct device *dev, struct opp_table *opp_table,
				    struct dev_pm_opp *opp, void *data, bool scaling_down)
{
	struct qcom_cam_icc *camnoc = dev_get_drvdata(dev);
	unsigned long freq = dev_pm_opp_get_freq(opp);
	int ret;

	ret = clk_set_min_rate(camnoc->axi_clk, freq);
	if (ret)
		return ret;

	return clk_set_rate(camnoc->axi_clk, freq);
}

static int qcom_cam_icc_opp_init(struct qcom_cam_icc *camnoc)
{
	struct dev_pm_opp_config config = {
		.clk_names = (const char *[]){ camnoc->data->rate_clk, NULL },
		.config_clks = qcom_cam_icc_config_clks,
	};
	int ret;

	ret = devm_pm_opp_set_config(camnoc->dev, &config);
	if (ret)
		return ret;

	return devm_pm_opp_of_add_table(camnoc->dev);
}

static const struct of_device_id qcom_cam_icc_of_match[] = {
	{ .compatible = "qcom,sa8775p-cam-icc", .data = &qcom_cam_icc_sa8775p_data },
	{ .compatible = "qcom,sc7280-cam-icc", .data = &qcom_cam_icc_sc7280_data },
	{ .compatible = "qcom,sm8250-cam-icc", .data = &qcom_cam_icc_sm8250_data },
	{ }
};
MODULE_DEVICE_TABLE(of, qcom_cam_icc_of_match);

/**
 * qcom_cam_icc_link() - link a camera NoC client to the camera NoC
 * @client: client device with a camera NoC path in its "interconnects"
 *
 * Add a runtime PM device link from @client to the camera NoC, so that a
 * runtime resume of @client resumes the camera NoC first. @client must get
 * its camera NoC interconnect path before this call.
 *
 * Return: 0 on success, -ENODEV if @client has no camera NoC path,
 * -EPROBE_DEFER if the camera NoC device is not created yet, or another
 * negative error code.
 */
int qcom_cam_icc_link(struct device *client)
{
	struct platform_device *pdev;
	struct of_phandle_args args;
	struct device_link *link;
	int i;

	for (i = 0; ; i++) {
		if (of_parse_phandle_with_args(client->of_node, "interconnects",
					       "#interconnect-cells", i, &args))
			return -ENODEV;

		if (of_match_node(qcom_cam_icc_of_match, args.np))
			break;

		of_node_put(args.np);
	}

	pdev = of_find_device_by_node(args.np);
	of_node_put(args.np);
	if (!pdev)
		return -EPROBE_DEFER;

	link = device_link_add(client, &pdev->dev,
			       DL_FLAG_PM_RUNTIME | DL_FLAG_AUTOREMOVE_CONSUMER);
	put_device(&pdev->dev);

	return link ? 0 : -EINVAL;
}
EXPORT_SYMBOL_GPL(qcom_cam_icc_link);

static int qcom_cam_icc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct qcom_cam_icc *camnoc;
	int ret;

	camnoc = devm_kzalloc(dev, sizeof(*camnoc), GFP_KERNEL);
	if (!camnoc)
		return -ENOMEM;

	camnoc->dev = dev;
	camnoc->data = device_get_match_data(dev);

	camnoc->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(camnoc->base))
		return PTR_ERR(camnoc->base);

	camnoc->num_clks = devm_clk_bulk_get_all(dev, &camnoc->clks);
	if (camnoc->num_clks < 0)
		return dev_err_probe(dev, camnoc->num_clks, "failed to get clocks\n");

	camnoc->axi_clk = devm_clk_get(dev, camnoc->data->rate_clk);
	if (IS_ERR(camnoc->axi_clk))
		return dev_err_probe(dev, PTR_ERR(camnoc->axi_clk), "no %s clock\n",
				     camnoc->data->rate_clk);

	camnoc->ahb_clk = devm_clk_get(dev, "cpas_ahb");
	if (IS_ERR(camnoc->ahb_clk))
		return dev_err_probe(dev, PTR_ERR(camnoc->ahb_clk), "no cpas_ahb clock\n");

	camnoc->cfg_path = devm_of_icc_get(dev, "cfg");
	if (IS_ERR(camnoc->cfg_path))
		return dev_err_probe(dev, PTR_ERR(camnoc->cfg_path),
				     "failed to get the cfg path\n");

	camnoc->hf_path = devm_of_icc_get(dev, "hf");
	if (IS_ERR(camnoc->hf_path))
		return dev_err_probe(dev, PTR_ERR(camnoc->hf_path),
				     "failed to get the hf path\n");

	platform_set_drvdata(pdev, camnoc);

	ret = qcom_cam_icc_pd_init(camnoc);
	if (ret)
		return dev_err_probe(dev, ret, "failed to attach the power domains\n");

	ret = qcom_cam_icc_opp_init(camnoc);
	if (ret)
		return dev_err_probe(dev, ret, "failed to add the OPP table\n");

	ret = qcom_cam_icc_irq_request(pdev, camnoc);
	if (ret)
		return dev_err_probe(dev, ret, "failed to request the interrupt\n");

	ret = devm_pm_runtime_enable(dev);
	if (ret)
		return ret;

	ret = qcom_cam_icc_icc_init(camnoc);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register the interconnect provider\n");

	return 0;
}

static void qcom_cam_icc_remove(struct platform_device *pdev)
{
	struct qcom_cam_icc *camnoc = platform_get_drvdata(pdev);

	icc_provider_deregister(&camnoc->provider);
	icc_nodes_remove(&camnoc->provider);
}

static struct platform_driver qcom_cam_icc_driver = {
	.probe = qcom_cam_icc_probe,
	.remove = qcom_cam_icc_remove,
	.driver = {
		.name = "qcom-cam-icc",
		.of_match_table = qcom_cam_icc_of_match,
		.pm = pm_ptr(&qcom_cam_icc_pm_ops),
		.sync_state = icc_sync_state,
	},
};
module_platform_driver(qcom_cam_icc_driver);

MODULE_DESCRIPTION("Qualcomm Titan camera NoC core driver");
MODULE_LICENSE("GPL");
