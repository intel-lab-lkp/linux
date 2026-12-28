// SPDX-License-Identifier: GPL-2.0-only
// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
#include <linux/array_size.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/rpmsg.h>
#include <linux/string.h>
#include <drm/drm_print.h>

#include "qda_cb.h"
#include "qda_drv.h"
#include "qda_soc.h"

static const struct of_device_id qda_rpmsg_of_match[] = {
	{ .compatible = "qcom,kaanapali-fastrpc", .data = &kaanapali_soc_data },
	{ .compatible = "qcom,fastrpc", .data = &default_soc_data },
	{ }
};
MODULE_DEVICE_TABLE(of, qda_rpmsg_of_match);

/*
 * The only place the @label value is interpreted. The trailing instance
 * number of names such as "cdsp1" distinguishes channels for user space,
 * not domains, so only the prefix is matched here.
 */
static int qda_rpmsg_resolve_domain(const char *name, enum qda_domain *domain)
{
	static const struct {
		const char *prefix;
		enum qda_domain domain;
	} domains[] = {
		{ "adsp", QDA_DOMAIN_ADSP },
		{ "mdsp", QDA_DOMAIN_MDSP },
		{ "sdsp", QDA_DOMAIN_SDSP },
		{ "cdsp", QDA_DOMAIN_CDSP },
		{ "gdsp", QDA_DOMAIN_GDSP },
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(domains); i++) {
		if (!strncmp(name, domains[i].prefix, 4)) {
			*domain = domains[i].domain;
			return 0;
		}
	}

	return -EINVAL;
}

static struct qda_dev *qda_rpmsg_alloc_and_init_qdev(struct rpmsg_device *rpdev)
{
	struct qda_dev *qdev;

	qdev = qda_alloc_device(&rpdev->dev);
	if (IS_ERR(qdev))
		return qdev;

	qdev->dev = &rpdev->dev;
	qdev->rpdev = rpdev;
	dev_set_drvdata(&rpdev->dev, qdev);

	return qdev;
}

/*
 * Registering a callback is what makes the rpmsg core create the endpoint
 * for this channel in rpmsg_dev_probe(), which the driver needs in order to
 * reach the DSP at all, so the callback is registered from the start and
 * drops the messages it has no use for.
 */
static int qda_rpmsg_cb(struct rpmsg_device *rpdev, void *data, int len,
			void *priv, u32 src)
{
	return 0;
}

static void qda_rpmsg_remove(struct rpmsg_device *rpdev)
{
	struct qda_dev *qdev = dev_get_drvdata(&rpdev->dev);

	/* Take the legacy nodes away first, so nothing new opens during teardown */
	qda_unregister_device(qdev);

	/*
	 * Unplug before clearing @rpdev, so that nothing can observe the
	 * transport going away: the unplug stops new users from entering the
	 * driver and waits for the ones already inside it to leave.
	 */
	drm_dev_unplug(&qdev->drm_dev);
	qdev->rpdev = NULL;
	qda_cb_unpopulate(qdev);
	qda_deinit_device(qdev);
}

static int qda_count_cb_nodes(struct device_node *parent_node)
{
	struct device_node *child;
	int count = 0;

	for_each_available_child_of_node(parent_node, child)
		if (of_device_is_compatible(child, "qcom,fastrpc-compute-cb"))
			count++;

	return count;
}

static int qda_rpmsg_probe(struct rpmsg_device *rpdev)
{
	struct qda_dev *qdev;
	int ret;

	qdev = qda_rpmsg_alloc_and_init_qdev(rpdev);
	if (IS_ERR(qdev))
		return PTR_ERR(qdev);

	qdev->soc_data = of_device_get_match_data(&rpdev->dev);
	if (!qdev->soc_data)
		return -ENODEV;

	ret = of_property_read_string(rpdev->dev.of_node, "label", &qdev->dsp_name);
	if (ret) {
		dev_err(&rpdev->dev, "Missing 'label' property in DT node: %d\n", ret);
		return ret;
	}

	ret = qda_rpmsg_resolve_domain(qdev->dsp_name, &qdev->domain);
	if (ret) {
		dev_err(&rpdev->dev, "Unsupported DSP domain '%s'\n", qdev->dsp_name);
		return ret;
	}

	ret = qda_init_device(qdev, qda_count_cb_nodes(rpdev->dev.of_node));
	if (ret)
		return ret;

	ret = qda_cb_populate(qdev, rpdev->dev.of_node);
	if (ret)
		goto err_deinit;

	ret = qda_register_device(qdev);
	if (ret)
		goto err_unpopulate;

	return 0;

err_unpopulate:
	qda_cb_unpopulate(qdev);
err_deinit:
	qda_deinit_device(qdev);
	return ret;
}

static struct rpmsg_driver qda_rpmsg_driver = {
	.probe = qda_rpmsg_probe,
	.remove = qda_rpmsg_remove,
	.callback = qda_rpmsg_cb,
	.drv = {
		.name = QDA_DRIVER_NAME,
		.of_match_table = qda_rpmsg_of_match,
	},
};

module_rpmsg_driver(qda_rpmsg_driver);
