// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2026 MediaTek Inc.
 * Author: Echo Zhang <echo.zhang@mediatek.com>
 *
 * MMDVFS VCP Abstraction Layer
 * VCP (RV55) + MMUP (RV33) microprocessor management
 */

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/remoteproc/mtk_vcp_public.h>
#include <linux/slab.h>

#include "mmdvfs-internal.h"
#include "mmdvfs-up-priv.h"
#include "mmdvfs-vcp-memory.h"

#define VCP_IPI_TIMEOUT_MS		100
#define VCP_MMDVFS_CMD_SET_FREQ		0x1001
#define VCP_MMDVFS_CMD_GET_FREQ		0x1002
#define PIN_OUT_SIZE_MMDVFS		2
#ifndef VCP_SYNC_TIMEOUT_MS
#define VCP_SYNC_TIMEOUT_MS		1000
#endif
#define VCP_IPIDEV_RETRY_MAX		100

enum boot_mode_t {
	NORMAL_BOOT		= 0,
	META_BOOT		= 1,
	RECOVERY_BOOT		= 2,
	SW_REBOOT		= 3,
	FACTORY_BOOT		= 4,
	ADVMETA_BOOT		= 5,
	ATE_FACTORY_BOOT	= 6,
	ALARM_BOOT		= 7,
	UNKNOWN_BOOT		= 8,
};

static int bootmode = UNKNOWN_BOOT;

/**
 * struct mmdvfs_vcp_priv - VCP private data
 * @mmup_enable: MMUP enable flag
 * @vcp_feature_id: VCP feature ID
 * @mmup_feature_id: MMUP feature ID
 * @current_feature_id: Current registered feature ID
 * @vcp_pdev: VCP platform device
 * @vcp_ipi_id: VCP IPI channel ID
 * @vcp_va: VCP shared memory virtual address
 * @vcp_pa: VCP shared memory physical address
 * @vcp_iova: VCP shared memory IOVA address
 * @mmup_pdev: MMUP platform device
 * @mmup_ipi_id: MMUP IPI channel ID
 * @mmup_va: MMUP shared memory virtual address
 * @mmup_pa: MMUP shared memory physical address
 * @mmup_iova: MMUP shared memory IOVA address
 * @mmup_sram_va: MMUP SRAM virtual address
 * @mmup_sram_enable: MMUP SRAM enable flag
 * @power: VCP power reference count
 * @pwr_usage: Per-user power reference count
 * @pwr_mutex: Power management mutex
 * @ipi_mutex: Serializes shared-memory IPI transactions
 * @init_ready_mask: Successful initialization IPI path
 * @cb_ready: Initialization IPI completed
 * @cb_mutex: Protects init_ready_mask and cb_ready
 * @mmdvfs: MMDVFS device reference
 * @initialized: Initialization flag
 */
struct mmdvfs_vcp_priv {
	bool mmup_enable;
	enum vcp_feature_id vcp_feature_id;
	enum vcp_feature_id mmup_feature_id;
	enum vcp_feature_id current_feature_id;

	struct mtk_vcp_device *vcp_device;
	struct platform_device *vcp_pdev;
	u32 vcp_ipi_id;
	void __iomem *vcp_va;
	phys_addr_t vcp_pa;
	phys_addr_t vcp_iova;

	struct platform_device *mmup_pdev;
	u32 mmup_ipi_id;
	void __iomem *mmup_va;
	phys_addr_t mmup_pa;
	phys_addr_t mmup_iova;
	void __iomem *mmup_sram_va;
	bool mmup_sram_enable;

	int power;
	int pwr_usage[VCP_PWR_USR_NUM];
	/* Protects power and pwr_usage. */
	struct mutex pwr_mutex;
	/* Serializes shared-memory writes and the following IPI sync. */
	struct mutex ipi_mutex;

	u8 init_ready_mask;
	bool cb_ready;
	/* Protects init_ready_mask and cb_ready. */
	struct mutex cb_mutex;

	/* VCP state flags */
	bool vcp_stop;
	bool rst_clk_done;
	bool release_step_done;

	struct notifier_block mmup_notifier;

	struct mmdvfs_device *mmdvfs;
	bool initialized;
};

static inline struct mmdvfs_vcp_priv *mmdvfs_vcp_priv(struct mmdvfs_device *mmdvfs)
{
	return mmdvfs_up_get_priv(mmdvfs, MMDVFS_UP_VCP);
}

static bool mmdvfs_vcp_is_ready(struct mmdvfs_vcp_priv *priv, enum vcp_feature_id id)
{
	if (!priv || !priv->vcp_device || !priv->vcp_device->ops ||
	    !priv->vcp_device->ops->vcp_is_ready)
		return false;

	return priv->vcp_device->ops->vcp_is_ready(priv->vcp_device, id);
}

static int mmdvfs_vcp_register_feature(struct mmdvfs_vcp_priv *priv, enum vcp_feature_id id)
{
	if (!priv || !priv->vcp_device || !priv->vcp_device->ops ||
	    !priv->vcp_device->ops->register_feature)
		return -ENODEV;

	return priv->vcp_device->ops->register_feature(priv->vcp_device, id);
}

static int mmdvfs_vcp_deregister_feature(struct mmdvfs_vcp_priv *priv, enum vcp_feature_id id)
{
	if (!priv || !priv->vcp_device || !priv->vcp_device->ops ||
	    !priv->vcp_device->ops->deregister_feature)
		return -ENODEV;

	return priv->vcp_device->ops->deregister_feature(priv->vcp_device, id);
}

static void mmdvfs_vcp_register_notify(struct mmdvfs_vcp_priv *priv, enum vcp_feature_id id,
				       struct notifier_block *nb)
{
	if (priv && priv->vcp_device && priv->vcp_device->ops &&
	    priv->vcp_device->ops->register_notify)
		priv->vcp_device->ops->register_notify(priv->vcp_device, id, nb);
}

static void mmdvfs_vcp_unregister_notify(struct mmdvfs_vcp_priv *priv, enum vcp_feature_id id,
					 struct notifier_block *nb)
{
	if (priv && priv->vcp_device && priv->vcp_device->ops &&
	    priv->vcp_device->ops->unregister_notify)
		priv->vcp_device->ops->unregister_notify(priv->vcp_device, id, nb);
}

static struct mtk_ipi_device *mmdvfs_vcp_get_ipidev(struct mmdvfs_vcp_priv *priv)
{
	if (!priv || !priv->vcp_device)
		return NULL;

	return vcp_get_ipidev(priv->vcp_device);
}

/*
 * mmdvfs_get_bootmode - Get system boot mode
 *
 * Query boot mode from device tree /chosen node
 */
static void mmdvfs_get_bootmode(void)
{
	struct device_node *np_chosen;
	struct tag_bootmode {
		u32 size;
		u32 tag;
		u32 bootmode;
		u32 boottype;
	} *tag;

	if (bootmode < UNKNOWN_BOOT)
		return;

	np_chosen = of_find_node_by_path("/chosen");
	if (!np_chosen) {
		bootmode = NORMAL_BOOT;
		return;
	}

	tag = (struct tag_bootmode *)of_get_property(np_chosen, "atag,boot", NULL);
	of_node_put(np_chosen);

	if (tag)
		bootmode = tag->bootmode;
	else
		bootmode = NORMAL_BOOT;
}

/*
 * mmdvfs_vcp_wait_target_ready - Wait for VCP/MMUP ready
 */
static int
mmdvfs_vcp_wait_target_ready(struct mmdvfs_device *mmdvfs,
			     struct mmdvfs_vcp_priv *priv,
			     enum vcp_feature_id target_feature,
			     const char *target_name,
			     struct mmdvfs_vcp_ipi_data *ipi_data)
{
	int retry = 0;
	bool hw_ready = mmdvfs_vcp_is_ready(priv, target_feature);

	while (!hw_ready || !READ_ONCE(priv->cb_ready) || priv->rst_clk_done) {
		if (!READ_ONCE(priv->cb_ready) &&
		    (ipi_data->func == FUNC_MMDVFS_INIT ||
		     ipi_data->func == FUNC_MMDVFSRC_INIT))
			break;

		if (++retry > VCP_SYNC_TIMEOUT_MS) {
			mmdvfs_err(mmdvfs->dev,
				   "%s not ready after %d ms (func=%u)\n",
				   target_name, VCP_SYNC_TIMEOUT_MS, ipi_data->func);
			return -ETIMEDOUT;
		}
		mdelay(1);
		hw_ready = mmdvfs_vcp_is_ready(priv, target_feature);
	}

	return 0;
}

/*
 * mmdvfs_vcp_send_and_sync - Send IPI and sync
 */
static int
mmdvfs_vcp_send_and_sync(struct mmdvfs_device *mmdvfs,
			 struct mmdvfs_vcp_priv *priv,
			 struct mtk_ipi_device *ipidev,
			 enum vcp_feature_id target_feature,
			 u32 target_ipi_id,
			 const char *target_name,
			 void *data,
			 struct mmdvfs_vcp_ipi_data *ipi_data,
			 void __iomem *mem_base,
			 u32 sync_func_val)
{
	int ret, retry;

	if (!priv) {
		mmdvfs_err(mmdvfs->dev, "%s IPI path invalid: priv is NULL\n",
			   target_name);
		return -ENODEV;
	}

	if (!mem_base || !ipidev || !priv->vcp_device ||
	    !priv->vcp_device->ipi_ops || !priv->vcp_device->ipi_ops->ipi_send) {
		mmdvfs_err(mmdvfs->dev,
			   "%s IPI path invalid: mem=%p ipidev=%p ipi_ops=%p ipi_send=%p\n",
			   target_name, mem_base, ipidev,
			   priv->vcp_device ? priv->vcp_device->ipi_ops : NULL,
			   priv->vcp_device && priv->vcp_device->ipi_ops ?
			   priv->vcp_device->ipi_ops->ipi_send : NULL);
		return -ENODEV;
	}

	mutex_lock(&priv->pwr_mutex);

	writel(0, mem_base + MEM_IPI_SYNC_DATA);
	writel(sync_func_val | (1 << ipi_data->func),
	       mem_base + MEM_IPI_SYNC_FUNC);

	mutex_lock(&priv->cb_mutex);
	if (!priv->cb_ready &&
	    ipi_data->func != FUNC_MMDVFS_INIT &&
	    ipi_data->func != FUNC_MMDVFSRC_INIT) {
		mutex_unlock(&priv->cb_mutex);
		mmdvfs_err(mmdvfs->dev, "%s cb_ready false before IPI\n", target_name);
		mutex_unlock(&priv->pwr_mutex);
		return -ETIMEDOUT;
	}
	mutex_unlock(&priv->cb_mutex);
	mutex_unlock(&priv->pwr_mutex);

	ret = priv->vcp_device->ipi_ops->ipi_send(ipidev, target_ipi_id,
						  data, PIN_OUT_SIZE_MMDVFS);
	if (ret != IPI_ACTION_DONE) {
		mmdvfs_err(mmdvfs->dev, "IPI send to %s failed: %d\n",
			   target_name, ret);
		ret = -EIO;
		goto cleanup_sync;
	}

	retry = 0;
	while (1) {
		u32 sync_data = readl(mem_base + MEM_IPI_SYNC_DATA);

		if (sync_data & (1 << ipi_data->func))
			break;

		if (++retry > 1000000) {
			mmdvfs_err(mmdvfs->dev, "IPI timeout (func=%u)\n", ipi_data->func);
			ret = -ETIMEDOUT;
			goto cleanup_sync;
		}

		if (!mmdvfs_vcp_is_ready(priv, target_feature)) {
			mmdvfs_err(mmdvfs->dev, "%s not ready during wait (func=%u)\n",
				   target_name, ipi_data->func);
			ret = -ETIMEDOUT;
			goto cleanup_sync;
		}
		udelay(1);
	}

	ret = 0;

cleanup_sync:
	mutex_lock(&priv->pwr_mutex);
	if (ret == 0) {
		u32 sync_func = readl(mem_base + MEM_IPI_SYNC_FUNC);
		u32 sync_data = readl(mem_base + MEM_IPI_SYNC_DATA);

		writel(sync_func & ~sync_data, mem_base + MEM_IPI_SYNC_FUNC);
	}
	mutex_unlock(&priv->pwr_mutex);

	return ret;
}

/*
 * mmdvfs_vcp_send_ipi_impl - Send IPI to VCP/MMUP
 */
static int
mmdvfs_vcp_send_ipi_impl(struct mmdvfs_device *mmdvfs, void *data, u32 len,
			 const bool vcp)
{
	struct mmdvfs_vcp_priv *priv = mmdvfs_vcp_priv(mmdvfs);
	struct mmdvfs_vcp_ipi_data *ipi_data;
	struct mtk_ipi_device *ipidev;
	enum vcp_feature_id target_feature;
	u32 target_ipi_id;
	const char *target_name;
	void __iomem *mem_base;
	u32 sync_func_val;
	int ret;

	mmdvfs_get_bootmode();
	if (bootmode == RECOVERY_BOOT) {
		mmdvfs_err(mmdvfs->dev, "IPI skipped: bootmode=%d\n", bootmode);
		return -EACCES;
	}

	if (!priv || !priv->initialized)
		return -ENODEV;

	if (!data || len < sizeof(*ipi_data)) {
		mmdvfs_err(mmdvfs->dev, "Invalid IPI data (len=%u, minimum=%zu)\n",
			   len, sizeof(*ipi_data));
		return -EINVAL;
	}

	ipi_data = (struct mmdvfs_vcp_ipi_data *)data;

	if (len != sizeof(*ipi_data)) {
		mmdvfs_err(mmdvfs->dev, "Invalid IPI data (len=%u, expected=%zu)\n",
			   len, sizeof(*ipi_data));
		return -EINVAL;
	}

	if (vcp || !priv->mmup_enable) {
		target_feature = priv->vcp_feature_id;
		target_ipi_id = priv->vcp_ipi_id;
		target_name = "VCP";
		mem_base = priv->vcp_va;
	} else {
		target_feature = priv->mmup_feature_id;
		target_ipi_id = priv->mmup_ipi_id;
		target_name = "MMUP";
		mem_base = priv->mmup_va;
	}

	mutex_lock(&priv->ipi_mutex);
	if (!mem_base) {
		mmdvfs_err(mmdvfs->dev, "Shared memory base is NULL\n");
		ret = -ENOMEM;
		goto unlock_ipi;
	}

	sync_func_val = readl(mem_base + MEM_IPI_SYNC_FUNC);

	ret = mmdvfs_vcp_wait_target_ready(mmdvfs, priv, target_feature,
					   target_name, ipi_data);
	if (ret)
		goto unlock_ipi;

	ipidev = mmdvfs_vcp_get_ipidev(priv);
	if (!ipidev) {
		mmdvfs_err(mmdvfs->dev, "vcp_get_ipidev failed for %s\n", target_name);
		ret = -ENODEV;
		goto unlock_ipi;
	}

	ret = mmdvfs_vcp_send_and_sync(mmdvfs, priv, ipidev, target_feature,
				       target_ipi_id, target_name, data,
				       ipi_data, mem_base, sync_func_val);

unlock_ipi:
	mutex_unlock(&priv->ipi_mutex);
	return ret;
}

/*
 * mmdvfs_reset_vcp - Check VCP power usage on suspend
 * @priv: VCP private data
 */
static void mmdvfs_reset_vcp(struct mmdvfs_vcp_priv *priv)
{
	int i;

	for (i = 0; i < VCP_PWR_USR_NUM; i++) {
		if (priv->pwr_usage[i])
			mmdvfs_err(priv->mmdvfs->dev,
				   "VCP reset: user %d still has usage=%d\n",
				   i, priv->pwr_usage[i]);
	}
}

#define MMDVFS_UP_INIT_READY	BIT(0)

static void mmdvfs_vcp_set_init_ready(struct mmdvfs_vcp_priv *priv, u8 path, bool done)
{
	u8 mask;
	bool ready;

	mutex_lock(&priv->cb_mutex);
	mask = READ_ONCE(priv->init_ready_mask);
	if (done)
		mask |= path;
	else
		mask &= ~path;
	WRITE_ONCE(priv->init_ready_mask, mask);

	ready = !!(mask & MMDVFS_UP_INIT_READY);
	WRITE_ONCE(priv->cb_ready, ready);
	WRITE_ONCE(priv->mmdvfs->data->init_done, ready);
	mutex_unlock(&priv->cb_mutex);
}

/*
 * mmdvfs_mmup_notifier_callback - MMUP/VCP system event handler
 * @nb: notifier block
 * @event: Event type (VCP_EVENT_READY/STOP/SUSPEND/RESUME)
 * @data: Event data
 */
static int mmdvfs_mmup_notifier_callback(struct notifier_block *nb,
					 unsigned long event, void *data)
{
	struct mmdvfs_vcp_priv *priv =
		container_of(nb, struct mmdvfs_vcp_priv, mmup_notifier);
	struct mmdvfs_device *mmdvfs = priv->mmdvfs;
	int ret;

	switch (event) {
	case VCP_EVENT_READY:
		mmdvfs_vcp_set_init_ready(priv, MMDVFS_UP_INIT_READY, false);
		priv->rst_clk_done = false;
		priv->release_step_done = false;

		/* Send FUNC_MMDVFS_INIT */
		{
			u64 target_iova = priv->mmup_enable ? priv->mmup_iova : priv->vcp_iova;
			struct mmdvfs_vcp_ipi_data ipi_data = {
				.func = FUNC_MMDVFS_INIT,
				.idx = MAX_OPP,
				.opp = MAX_OPP,
				.ack = target_iova >> 32,
				.base = (u32)target_iova
			};

			ret = mmdvfs_vcp_send_ipi_impl(mmdvfs, &ipi_data,
						       sizeof(ipi_data), false);
			if (ret) {
				mmdvfs_err(mmdvfs->dev, "MMDVFS init IPI failed: %d\n", ret);
				break;
			}
		}

		priv->vcp_stop = false;

		/* Send FUNC_MMDVFSRC_INIT */
		{
			u64 target_iova = priv->mmup_enable ? priv->mmup_iova : priv->vcp_iova;
			struct mmdvfs_vcp_ipi_data ipi_data = {
				.func = FUNC_MMDVFSRC_INIT,
				.idx = MAX_OPP,
				.opp = MAX_OPP,
				.ack = target_iova >> 32,
				.base = (u32)target_iova
			};

			ret = mmdvfs_vcp_send_ipi_impl(mmdvfs, &ipi_data,
						       sizeof(ipi_data), false);
			if (ret) {
				mmdvfs_err(mmdvfs->dev, "MMDVFSRC init IPI failed: %d\n", ret);
				break;
			}
		}

		/* Initialize MMUP SRAM */
		if (priv->mmup_enable && priv->mmup_sram_enable && !priv->mmup_sram_va) {
			void __iomem *sram_base;
			void __iomem *mem_base;
			u32 sram_offset;

			sram_base = priv->vcp_device->ops->get_vcp_sram_virt(priv->vcp_device);
			if (sram_base) {
				mem_base = priv->mmup_enable ? priv->mmup_va : priv->vcp_va;
				sram_offset = readl(mem_base + MEM_SRAM_OFFSET);
				priv->mmup_sram_va = sram_base + sram_offset;
			}
		}

		mmdvfs_vcp_set_init_ready(priv, MMDVFS_UP_INIT_READY, true);

		break;

	case VCP_EVENT_STOP:
		priv->vcp_stop = true;
		mmdvfs_vcp_set_init_ready(priv, MMDVFS_UP_INIT_READY, false);
		break;

	case VCP_EVENT_SUSPEND:
		priv->release_step_done = true;
		mmdvfs_reset_vcp(priv);
		WRITE_ONCE(priv->init_ready_mask, 0);
		WRITE_ONCE(priv->cb_ready, false);
		WRITE_ONCE(mmdvfs->data->init_done, false);
		break;

	case VCP_EVENT_RESUME:
		break;

	default:
		break;
	}

	return NOTIFY_OK;
}

/*
 * mmdvfs_vcp_enable_impl - VCP enable/disable implementation
 * @mmdvfs: MMDVFS device
 * @enable: Enable/disable
 * @idx: User index
 */
static int mmdvfs_vcp_enable_impl(struct mmdvfs_device *mmdvfs,
				  bool enable, u8 idx)
{
	struct mmdvfs_vcp_priv *priv;
	enum vcp_feature_id feature_id;
	int ret = 0;

	/* Get priv - may be NULL during init before set_priv() */
	priv = mmdvfs_vcp_priv(mmdvfs);
	if (!priv || idx >= VCP_PWR_USR_NUM)
		return -EINVAL;

	feature_id = priv->mmup_enable ?
		     priv->mmup_feature_id : priv->vcp_feature_id;

	mutex_lock(&priv->pwr_mutex);
	if (enable) {
		if (!priv->power) {
			ret = mmdvfs_vcp_register_feature(priv, feature_id);
			if (ret < 0) {
				mmdvfs_err(mmdvfs->dev,
					   "Failed to register VCP feature %d: %d\n",
					   feature_id, ret);
				goto unlock;
			}
			priv->current_feature_id = feature_id;
		}
		priv->power++;
		priv->pwr_usage[idx]++;

		mmdvfs_dbg(mmdvfs->dev,
			   "VCP enable: power=%d, usage[%u]=%d\n",
			   priv->power, idx, priv->pwr_usage[idx]);
	} else {
		if (!priv->power || !priv->pwr_usage[idx]) {
			mmdvfs_err(mmdvfs->dev,
				   "VCP disable failed: power=%d, usage[%u]=%d\n",
				   priv->power, idx, priv->pwr_usage[idx]);
			ret = -EINVAL;
			goto unlock;
		}

		priv->power--;
		priv->pwr_usage[idx]--;

		if (!priv->power) {
			ret = mmdvfs_vcp_deregister_feature(priv, priv->current_feature_id);
			if (ret < 0) {
				mmdvfs_err(mmdvfs->dev,
					   "Failed to deregister VCP feature %d: %d\n",
					   priv->current_feature_id, ret);
				priv->power++;
				priv->pwr_usage[idx]++;
				goto unlock;
			}
		}

		mmdvfs_dbg(mmdvfs->dev,
			   "VCP disable: power=%d, usage[%u]=%d\n",
			   priv->power, idx, priv->pwr_usage[idx]);
	}

unlock:
	mutex_unlock(&priv->pwr_mutex);
	return ret < 0 ? ret : 0;
}

int mmdvfs_vcp_release_init(struct mmdvfs_device *mmdvfs)
{
	struct mmdvfs_vcp_priv *priv = mmdvfs_vcp_priv(mmdvfs);

	if (!priv || !priv->initialized)
		return -ENODEV;

	return mmdvfs_vcp_enable_impl(mmdvfs, false, VCP_PWR_USR_MMDVFS_INIT);
}

/*
 * mmdvfs_vcp_get_base_impl - Get VCP base address
 * @mmdvfs: MMDVFS device structure
 * @mem_id: Memory ID (MMDVFS_VCP_MEM_ID or MMDVFS_MMUP_MEM_ID)
 * @pa: Physical address output
 */
static void *mmdvfs_vcp_get_base_impl(struct mmdvfs_device *mmdvfs, u32 mem_id, phys_addr_t *pa)
{
	struct mmdvfs_vcp_priv *priv = mmdvfs_vcp_priv(mmdvfs);

	if (!priv)
		return NULL;

	if (mem_id == MMDVFS_MMUP_MEM_ID) {
		if (pa)
			*pa = priv->mmup_pa;
		return priv->mmup_va;
	} else if (mem_id == MMDVFS_VCP_MEM_ID) {
		if (pa)
			*pa = priv->vcp_pa;
		return priv->vcp_va;
	}

	mmdvfs_warn(mmdvfs->dev, "Unknown mem_id %u, defaulting to VCP\n", mem_id);
	if (pa)
		*pa = priv->vcp_pa;
	return priv->vcp_va;
}

/*
 * mmdvfs_vcp_get_sram_impl - Get VCP SRAM virtual address
 * @mmdvfs: MMDVFS device structure
 */
static void __iomem *mmdvfs_vcp_get_sram_impl(struct mmdvfs_device *mmdvfs)
{
	struct mmdvfs_vcp_priv *priv = mmdvfs_vcp_priv(mmdvfs);

	if (!priv)
		return NULL;

	return priv->mmup_sram_va;
}

/*
 * mmdvfs_vcp_init_impl - Initialize VCP abstraction
 * @mmdvfs: MMDVFS device structure
 */
static int mmdvfs_vcp_init_impl(struct mmdvfs_device *mmdvfs)
{
	struct mmdvfs_vcp_priv *priv;
	struct device_node *vcp_node;
	struct device_node *mmup_node;
	struct mtk_ipi_device *vcp_ipi_dev = NULL;
	u32 ipi_id;
	int ret, retry;

	priv = devm_kzalloc(mmdvfs->dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->mmdvfs = mmdvfs;
	mutex_init(&priv->pwr_mutex);
	mutex_init(&priv->ipi_mutex);
	mutex_init(&priv->cb_mutex);
	priv->cb_ready = false;

	/* Set feature IDs */
	priv->vcp_feature_id = MMDVFS_VCP_FEATURE_ID;
	priv->mmup_feature_id = MMDVFS_MMUP_FEATURE_ID;

	vcp_node = of_parse_phandle(mmdvfs->dev->of_node, "mediatek,vcp", 0);
	if (!vcp_node) {
		mmdvfs_err(mmdvfs->dev, "missing mediatek,vcp phandle in %pOF\n",
			   mmdvfs->dev->of_node);
		return -ENODEV;
	}
	of_node_put(vcp_node);

	priv->vcp_device = vcp_get(to_platform_device(mmdvfs->dev));
	if (!priv->vcp_device) {
		return dev_err_probe(mmdvfs->dev, -EPROBE_DEFER,
				     "VCP device is not ready\n");
	}
	if (!priv->vcp_device->dev || !priv->vcp_device->ops || !priv->vcp_device->ipi_ops) {
		mmdvfs_err(mmdvfs->dev, "VCP object incomplete: dev=%p ops=%p ipi_ops=%p\n",
			   priv->vcp_device->dev, priv->vcp_device->ops,
			   priv->vcp_device->ipi_ops);
		ret = -ENODEV;
		goto put_vcp;
	}
	if (!priv->vcp_device->ops->get_mem_phys ||
	    !priv->vcp_device->ops->get_mem_iova ||
	    !priv->vcp_device->ops->get_mem_virt ||
	    !priv->vcp_device->ipi_ops->ipi_send) {
		mmdvfs_err(mmdvfs->dev,
			   "VCP callbacks missing: get_phys=%p get_iova=%p get_virt=%p ipi_send=%p\n",
			   priv->vcp_device->ops->get_mem_phys,
			   priv->vcp_device->ops->get_mem_iova,
			   priv->vcp_device->ops->get_mem_virt,
			   priv->vcp_device->ipi_ops->ipi_send);
		ret = -ENODEV;
		goto put_vcp;
	}

	ret = of_property_read_u32(mmdvfs->dev->of_node, "mediatek,vcp-ipi-id", &ipi_id);
	if (ret)
		priv->vcp_ipi_id = IPI_OUT_MMDVFS_VCP;
	else
		priv->vcp_ipi_id = ipi_id;

	priv->mmup_enable = of_property_read_bool(mmdvfs->dev->of_node,
						  "mediatek,mmup-enable");

	/* Set priv early so enable_impl can access it */
	ret = mmdvfs_up_set_priv(mmdvfs, MMDVFS_UP_VCP, priv);
	if (ret) {
		mmdvfs_err(mmdvfs->dev, "Failed to set VCP priv: %d\n", ret);
		goto put_vcp;
	}

	ret = mmdvfs_vcp_enable_impl(mmdvfs, true, VCP_PWR_USR_MMDVFS_INIT);
	if (ret) {
		mmdvfs_err(mmdvfs->dev, "Failed to enable VCP power: %d\n", ret);
		goto put_vcp;
	}
	retry = 0;
	while (!mmdvfs_vcp_is_ready(priv, priv->vcp_feature_id)) {
		if (++retry > VCP_SYNC_TIMEOUT_MS) {
			mmdvfs_err(mmdvfs->dev, "VCP not ready after %d ms\n",
				   VCP_SYNC_TIMEOUT_MS);
			ret = -ETIMEDOUT;
			goto disable_vcp_power;
		}
		mdelay(1);
	}
	mmdvfs_info(mmdvfs->dev, "VCP ready after %d ms\n", retry);

	retry = 0;
	while (!(vcp_ipi_dev = mmdvfs_vcp_get_ipidev(priv))) {
		if (++retry > VCP_IPIDEV_RETRY_MAX) {
			mmdvfs_err(mmdvfs->dev,
				   "Cannot get VCP IPI device after %d retries\n",
				   VCP_IPIDEV_RETRY_MAX);
			ret = -ETIMEDOUT;
			goto disable_vcp_power;
		}
		ssleep(1);
	}

	priv->vcp_iova = priv->vcp_device->ops->get_mem_iova(priv->vcp_device,
							      MMDVFS_VCP_MEM_ID);
	priv->vcp_pa = priv->vcp_device->ops->get_mem_phys(priv->vcp_device,
							 MMDVFS_VCP_MEM_ID);
	priv->vcp_va = priv->vcp_device->ops->get_mem_virt(priv->vcp_device,
							    MMDVFS_VCP_MEM_ID);
	if (!priv->vcp_va) {
		mmdvfs_err(mmdvfs->dev, "VCP shared memory VA is NULL\n");
		ret = -ENOMEM;
		goto disable_vcp_power;
	}

	if (priv->mmup_enable) {
		retry = 0;
		while (!mmdvfs_vcp_is_ready(priv, priv->mmup_feature_id)) {
			if (++retry > VCP_SYNC_TIMEOUT_MS) {
				mmdvfs_err(mmdvfs->dev,
					   "MMUP not ready after %d ms\n",
					   VCP_SYNC_TIMEOUT_MS);
				ret = -ETIMEDOUT;
				goto disable_vcp_power;
			}
			mdelay(1);
		}

		/* Get MMUP IPI device through feature ID */
		retry = 0;
		while (!(vcp_ipi_dev = mmdvfs_vcp_get_ipidev(priv))) {
			if (++retry > VCP_IPIDEV_RETRY_MAX) {
				mmdvfs_err(mmdvfs->dev,
					   "Cannot get MMUP IPI device after %d retries\n",
					   VCP_IPIDEV_RETRY_MAX);
				ret = -ETIMEDOUT;
				goto disable_vcp_power;
			}
			ssleep(1);
		}

		priv->mmup_iova = priv->vcp_device->ops->get_mem_iova(priv->vcp_device,
								      MMDVFS_MMUP_MEM_ID);
		priv->mmup_pa = priv->vcp_device->ops->get_mem_phys(priv->vcp_device,
							  MMDVFS_MMUP_MEM_ID);
		priv->mmup_va = priv->vcp_device->ops->get_mem_virt(priv->vcp_device,
								    MMDVFS_MMUP_MEM_ID);
		if (!priv->mmup_va) {
			mmdvfs_err(mmdvfs->dev, "MMUP shared memory VA is NULL\n");
			ret = -ENOMEM;
			goto disable_vcp_power;
		}

		ret = of_property_read_u32(mmdvfs->dev->of_node,
					   "mediatek,mmup-ipi-id", &ipi_id);
		if (ret)
			priv->mmup_ipi_id = IPI_OUT_MMDVFS_MMUP;
		else
			priv->mmup_ipi_id = ipi_id;

		mmup_node = of_find_compatible_node(NULL, NULL, "mediatek,mmup-core");
		if (mmup_node) {
			priv->mmup_pdev = of_find_device_by_node(mmup_node);
			of_node_put(mmup_node);
		}
	}
	/* Parse MMUP SRAM if enabled */
	priv->mmup_sram_enable = of_property_read_bool(mmdvfs->dev->of_node,
						       "mediatek,mmup-sram");

	/* Initialize shared memory registers */
	{
		void __iomem *mem_base = priv->mmup_enable ? priv->mmup_va : priv->vcp_va;
		int i;

		if (!mem_base) {
			mmdvfs_err(mmdvfs->dev,
				   "shared memory base is NULL before default init (mmup_enable=%d)\n",
				   priv->mmup_enable);
			ret = -ENOMEM;
			goto disable_vcp_power;
		}

		/* Keep firmware-owned control slots inactive unless firmware changes them. */
		for (i = 0; i < MEM_FW_RSVD_OPP_PWR_COUNT; i++) {
			writel(MAX_OPP, mem_base + MEM_FW_RSVD_OPP_PWR(i));
			writel(MAX_OPP, mem_base + MEM_VOTE_OPP_PWR(i));
			writel(MAX_OPP, mem_base + MEM_PWR_OPP(i));
			writel(MAX_OPP, mem_base + MEM_PWR_CUR_GEAR(i));
			writel(MAX_OPP, mem_base + MEM_FW_RSVD_VOL(i));
		}
		for (i = 0; i < MEM_VOTE_OPP_USR_COUNT; i++) {
			writel(MAX_OPP, mem_base + MEM_VOTE_OPP_USR(i));
			writel(MAX_OPP, mem_base + MEM_MUX_OPP(i));
			writel(MAX_OPP, mem_base + MEM_MUX_MIN(i));
			writel(MAX_OPP, mem_base + MEM_FW_RSVD_CLK(i));
		}
		for (i = 0; i < 32; i++)
			writel(MAX_OPP, mem_base + MEM_USR_OPP(i));
	}

	/*
	 * CRITICAL: Set initialized flag BEFORE registering notifiers!
	 *
	 * The notifier callbacks (especially MMUP_EVENT_READY) may fire immediately
	 * upon registration, and they need to send IPI (FUNC_MMDVFS_INIT).
	 * If initialized is false, send_ipi_impl() will return -ENODEV and the
	 * IPI won't be sent, causing VCP to never receive the shared memory address.
	 */
	priv->initialized = true;

	/* Register notifiers */
	priv->mmup_notifier.notifier_call = mmdvfs_mmup_notifier_callback;
	mmdvfs_vcp_register_notify(priv,
				   priv->mmup_enable ? priv->mmup_feature_id :
				   priv->vcp_feature_id,
				   &priv->mmup_notifier);

	return 0;

disable_vcp_power:
	mmdvfs_vcp_enable_impl(mmdvfs, false, VCP_PWR_USR_MMDVFS_INIT);
put_vcp:
	if (priv->vcp_pdev)
		platform_device_put(priv->vcp_pdev);
	if (priv->mmup_pdev)
		platform_device_put(priv->mmup_pdev);
	if (priv->vcp_device && priv->vcp_device->dev)
		vcp_put(priv->vcp_device);
	/* Clear priv on error */
	mmdvfs_up_set_priv(mmdvfs, MMDVFS_UP_VCP, NULL);
	return ret;
}

/*
 * mmdvfs_vcp_deinit_impl - Deinitialize VCP abstraction
 * @mmdvfs: MMDVFS device structure
 */
static void mmdvfs_vcp_deinit_impl(struct mmdvfs_device *mmdvfs)
{
	struct mmdvfs_vcp_priv *priv = mmdvfs_vcp_priv(mmdvfs);

	if (!priv)
		return;

	if (!priv->initialized) {
		mmdvfs_up_set_priv(mmdvfs, MMDVFS_UP_VCP, NULL);
		return;
	}

	mmdvfs_vcp_unregister_notify(priv,
				     priv->mmup_enable ? priv->mmup_feature_id :
				     priv->vcp_feature_id,
				     &priv->mmup_notifier);

	if (priv->pwr_usage[VCP_PWR_USR_MMDVFS_INIT])
		mmdvfs_vcp_enable_impl(mmdvfs, false, VCP_PWR_USR_MMDVFS_INIT);

	if (priv->vcp_pdev)
		platform_device_put(priv->vcp_pdev);
	if (priv->mmup_pdev)
		platform_device_put(priv->mmup_pdev);
	if (priv->vcp_device && priv->vcp_device->dev)
		vcp_put(priv->vcp_device);

	priv->initialized = false;
	mmdvfs_up_set_priv(mmdvfs, MMDVFS_UP_VCP, NULL);
}

/*
 * mmdvfs_vcp_lock_cb_mutex - Lock VCP callback mutex
 * @mmdvfs: MMDVFS device
 */
void mmdvfs_vcp_lock_cb_mutex(struct mmdvfs_device *mmdvfs)
{
	struct mmdvfs_vcp_priv *priv = mmdvfs_vcp_priv(mmdvfs);

	if (priv)
		mutex_lock(&priv->cb_mutex);
}

/*
 * mmdvfs_vcp_unlock_cb_mutex - Unlock VCP callback mutex
 * @mmdvfs: MMDVFS device
 */
void mmdvfs_vcp_unlock_cb_mutex(struct mmdvfs_device *mmdvfs)
{
	struct mmdvfs_vcp_priv *priv = mmdvfs_vcp_priv(mmdvfs);

	if (priv)
		mutex_unlock(&priv->cb_mutex);
}

/*
 * mmdvfs_vcp_get_cb_ready_impl - Get VCP callback ready state
 * @mmdvfs: MMDVFS device
 *
 * Note: This function does not acquire cb_mutex. The caller should hold
 * the mutex if synchronization is required.
 */
static bool mmdvfs_vcp_get_cb_ready_impl(struct mmdvfs_device *mmdvfs)
{
	struct mmdvfs_vcp_priv *priv = mmdvfs_vcp_priv(mmdvfs);

	if (!priv)
		return false;

	return READ_ONCE(priv->cb_ready);
}

/*
 * mmdvfs_vcp_get_power_info - Get VCP power management info for debug
 * @mmdvfs: MMDVFS device
 * @power: Output power refcount
 * @pwr_usage: Output power usage array (must be VCP_PWR_USR_NUM size)
 *
 * Return: 0 on success, negative error code on failure
 */
int mmdvfs_vcp_get_power_info(struct mmdvfs_device *mmdvfs, int *power, int *pwr_usage)
{
	struct mmdvfs_vcp_priv *priv;
	int i;

	priv = mmdvfs_vcp_priv(mmdvfs);
	if (!priv || !power || !pwr_usage)
		return -EINVAL;

	mutex_lock(&priv->pwr_mutex);
	*power = priv->power;
	for (i = 0; i < VCP_PWR_USR_NUM; i++)
		pwr_usage[i] = priv->pwr_usage[i];
	mutex_unlock(&priv->pwr_mutex);

	return 0;
}

/*
 * mmdvfs_vcp_get_mmup_enable - Get MMUP enable status
 * @mmdvfs: MMDVFS device
 *
 * Return: true if MMUP is enabled, false otherwise
 */
bool mmdvfs_vcp_get_mmup_enable(struct mmdvfs_device *mmdvfs)
{
	struct mmdvfs_vcp_priv *priv;

	priv = mmdvfs_vcp_priv(mmdvfs);
	if (!priv)
		return false;

	return priv->mmup_enable;
}

/*
 * mmdvfs_vcp_get_mmup_sram_enable - Get MMUP SRAM enable status
 * @mmdvfs: MMDVFS device
 *
 * Return: true if MMUP SRAM is enabled, false otherwise
 */
bool mmdvfs_vcp_get_mmup_sram_enable(struct mmdvfs_device *mmdvfs)
{
	struct mmdvfs_vcp_priv *priv;

	priv = mmdvfs_vcp_priv(mmdvfs);
	if (!priv)
		return false;

	return priv->mmup_sram_enable;
}

/*
 * mmdvfs_vcp_ops - VCP UP operations
 */
const struct mmdvfs_up_ops mmdvfs_vcp_ops = {
	.init = mmdvfs_vcp_init_impl,
	.deinit = mmdvfs_vcp_deinit_impl,
	.send_ipi = mmdvfs_vcp_send_ipi_impl,
	.enable = mmdvfs_vcp_enable_impl,
	.get_base = mmdvfs_vcp_get_base_impl,
	.get_sram = mmdvfs_vcp_get_sram_impl,
	.get_cb_ready = mmdvfs_vcp_get_cb_ready_impl,
};

MODULE_DESCRIPTION("MediaTek MMDVFS VCP Abstraction Layer");
MODULE_AUTHOR("MediaTek Inc.");
MODULE_LICENSE("GPL");
