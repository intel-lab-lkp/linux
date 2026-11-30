// SPDX-License-Identifier: GPL-2.0-only
/*
 * devlink support for cxgb4
 */

#include <net/devlink.h>

#include "cxgb4.h"

struct cxgb4_devlink {
	struct adapter *adap;
};

static const struct devlink_ops cxgb4_devlink_ops = {
};

static int cxgb4_devlink_enable_rdma_get(struct devlink *devlink, u32 id,
					 struct devlink_param_gset_ctx *ctx,
					 struct netlink_ext_ack *extack)
{
	struct cxgb4_devlink *priv = devlink_priv(devlink);

	ctx->val.vbool = !priv->adap->rdma_disabled;

	return 0;
}

/*
 * The RDMA ULD (iw_cxgb4) is detached or attached again for this
 * adapter, which has the same effect as unloading or loading iw_cxgb4,
 * but the other adapters and the netdevs stay. There's one RDMA device
 * for all ports of the adapter.
 */
static int cxgb4_devlink_enable_rdma_set(struct devlink *devlink, u32 id,
					 struct devlink_param_gset_ctx *ctx,
					 struct netlink_ext_ack *extack)
{
	struct cxgb4_devlink *priv = devlink_priv(devlink);
	int ret;

	ret = cxgb4_uld_set_rdma(priv->adap, ctx->val.vbool);
	if (ret == -EBUSY)
		NL_SET_ERR_MSG_MOD(extack,
				   "The RDMA device is in use by user space applications");
	return ret;
}

static const struct devlink_param cxgb4_devlink_params[] = {
	DEVLINK_PARAM_GENERIC(ENABLE_RDMA, BIT(DEVLINK_PARAM_CMODE_RUNTIME),
			      cxgb4_devlink_enable_rdma_get,
			      cxgb4_devlink_enable_rdma_set, NULL),
};

int cxgb4_devlink_register(struct adapter *adap)
{
	struct cxgb4_devlink *priv;
	struct devlink *devlink;
	int ret;

	devlink = devlink_alloc(&cxgb4_devlink_ops, sizeof(*priv),
				adap->pdev_dev);
	if (!devlink)
		return -ENOMEM;

	priv = devlink_priv(devlink);
	priv->adap = adap;

	ret = devlink_params_register(devlink, cxgb4_devlink_params,
				      ARRAY_SIZE(cxgb4_devlink_params));
	if (ret) {
		devlink_free(devlink);
		return ret;
	}

	devlink_register(devlink);
	adap->devlink = devlink;

	return 0;
}

void cxgb4_devlink_unregister(struct adapter *adap)
{
	struct devlink *devlink = adap->devlink;

	if (!devlink)
		return;

	devlink_unregister(devlink);
	devlink_params_unregister(devlink, cxgb4_devlink_params,
				  ARRAY_SIZE(cxgb4_devlink_params));
	devlink_free(devlink);
	adap->devlink = NULL;
}
