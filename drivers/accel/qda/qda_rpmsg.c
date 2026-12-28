// SPDX-License-Identifier: GPL-2.0-only
// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
#include <linux/array_size.h>
#include <linux/bitfield.h>
#include <linux/completion.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/rpmsg.h>
#include <linux/wait.h>
#include <drm/drm_print.h>

#include "qda_cb.h"
#include "qda_drv.h"
#include "qda_fastrpc.h"
#include "qda_rpmsg.h"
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

/**
 * qda_rpmsg_send_msg() - Send a packed invocation to the remote processor
 * @qdev: QDA device structure
 * @msg: Packed message to send
 *
 * Takes a reference on the invocation context on behalf of whoever finishes
 * the invocation, which keeps the context alive until the DSP has replied.
 *
 * The reference is recorded in @send_ref_held under the xarray lock before
 * the message goes out, so a response that arrives while this function is
 * still running already finds it set. Only one of the response callback and
 * the teardown that fails outstanding invocations can then claim it, and a
 * failed send claims it back the same way rather than assuming it is still
 * the owner.
 *
 * Return: 0 on success, negative error code on failure
 */
int qda_rpmsg_send_msg(struct qda_dev *qdev, struct qda_msg *msg)
{
	struct qda_fastrpc_invoke_ctx *ctx = msg->fastrpc_ctx;
	int ret, idx;

	if (!drm_dev_enter(&qdev->drm_dev, &idx))
		return -ENODEV;

	if (!qdev->rpdev) {
		ret = -ENODEV;
		goto out_exit;
	}

	kref_get(&ctx->refcount);
	scoped_guard(spinlock_irqsave, &qdev->ctx_xa.xa_lock)
		ctx->send_ref_held = true;

	ret = rpmsg_send(qdev->rpdev->ept, &msg->fastrpc, sizeof(msg->fastrpc));
	if (ret) {
		drm_err_ratelimited(&qdev->drm_dev, "Failed to send rpmsg: %d\n", ret);
		if (qda_fastrpc_claim_send_ref(ctx))
			kref_put(&ctx->refcount, qda_fastrpc_context_free);
	}

out_exit:
	drm_dev_exit(idx);

	return ret;
}

/**
 * qda_rpmsg_wait_for_rsp() - Wait for the DSP to answer an invocation
 * @ctx: FastRPC invocation context
 *
 * An ordinary invocation is interruptible, so a stuck DSP cannot make a
 * process unkillable. A teardown request tells the DSP to stop using memory
 * that is released as soon as this returns, so it waits uninterruptibly,
 * bounded by a timeout rather than by a signal: it issues from the close of
 * the file, where a killed client already has a fatal signal pending.
 *
 * Return: 0 once the response arrived, -ERESTARTSYS if a signal interrupted
 * an interruptible wait, or -ETIMEDOUT if a teardown request went unanswered
 */
int qda_rpmsg_wait_for_rsp(struct qda_fastrpc_invoke_ctx *ctx)
{
	if (!ctx->is_teardown)
		return wait_for_completion_interruptible(&ctx->work);

	if (!wait_for_completion_timeout(&ctx->work,
					 msecs_to_jiffies(QDA_FASTRPC_TEARDOWN_TIMEOUT_MS))) {
		drm_err_ratelimited(&ctx->qdev->drm_dev,
				    "Timed out waiting for the DSP to drop session %d state\n",
				    ctx->session->remote_session_id);
		return -ETIMEDOUT;
	}

	return 0;
}

static int qda_rpmsg_cb(struct rpmsg_device *rpdev, void *data, int len,
			void *priv, u32 src)
{
	struct qda_dev *qdev = dev_get_drvdata(&rpdev->dev);
	struct qda_invoke_rsp *resp_msg = data;
	struct qda_fastrpc_invoke_ctx *ctx;
	int ret = 0, idx;

	if (!qdev)
		return -ENODEV;

	if (!drm_dev_enter(&qdev->drm_dev, &idx))
		return -ENODEV;

	if (len < sizeof(*resp_msg)) {
		ret = -EINVAL;
		goto out_exit;
	}

	/*
	 * The lookup, the stale-response check and taking the send path's
	 * reference all happen under the xarray lock, so the invocation cannot
	 * be freed between being found and being claimed. Anything the response
	 * does not match, or that something else has already finished, leaves
	 * nothing to do here.
	 */
	ctx = qda_fastrpc_claim_response(qdev, resp_msg->ctx);
	if (!ctx) {
		drm_dbg_driver(&qdev->drm_dev, "Nothing to complete for response 0x%llx\n",
			       resp_msg->ctx);
		ret = -ENOENT;
		goto out_exit;
	}

	ctx->retval = resp_msg->retval;
	complete(&ctx->work);

	/*
	 * Release the reference just claimed. This callback runs in atomic
	 * context, and if it drops the last reference the context's DMA
	 * buffers are freed, which must not happen here.
	 */
	schedule_work(&ctx->put_work);

out_exit:
	drm_dev_exit(idx);

	return ret;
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
	qda_fastrpc_flush_pending(qdev);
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
