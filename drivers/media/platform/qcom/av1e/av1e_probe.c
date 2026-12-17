// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/clk.h>
#include <linux/debugfs.h>
#include <linux/dma-mapping.h>
#include <linux/firmware/qcom/qcom_pas.h>
#include <linux/interconnect.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_opp.h>
#include <linux/pm_runtime.h>
#include <linux/reset.h>
#include <media/v4l2-mem2mem.h>

#include "av1e_core.h"
#include "av1e_firmware.h"
#include "av1e_hfi_response.h"
#include "av1e_session.h"
#include "av1e_vidc.h"

static int av1e_init_icc(struct av1e_core *core)
{
	core->icc_tbl = devm_kcalloc(core->dev, AV1E_NUM_ICC, sizeof(*core->icc_tbl),
				     GFP_KERNEL);
	if (!core->icc_tbl)
		return -ENOMEM;

	core->icc_tbl[AV1E_ICC_CPU_CFG].name = "cpu-cfg";
	core->icc_tbl[AV1E_ICC_VIDEO_MEM].name = "video-mem";

	return devm_of_icc_bulk_get(core->dev, AV1E_NUM_ICC, core->icc_tbl);
}

/* Names from qcom,glymur-av1e.yaml, enabled in this order */
static const char * const av1e_clk_names[AV1E_NUM_CLKS] = {
	"axi",
	"qmip-ahb",
	"iface",
	"core",
	"core-axi",
	"noc-xo",
	"gdsc-noc-ahb",
	"noc-core-axi",
	"noc-ahb",
	"core-apb",
};

static int av1e_init_clocks(struct av1e_core *core)
{
	u32 i;

	core->clock_tbl = devm_kcalloc(core->dev, AV1E_NUM_CLKS, sizeof(*core->clock_tbl),
				       GFP_KERNEL);
	if (!core->clock_tbl)
		return -ENOMEM;

	for (i = 0; i < AV1E_NUM_CLKS; i++)
		core->clock_tbl[i].id = av1e_clk_names[i];
	core->clk_count = AV1E_NUM_CLKS;

	return devm_clk_bulk_get(core->dev, AV1E_NUM_CLKS, core->clock_tbl);
}

static const char * const av1e_reset_names[AV1E_NUM_RESETS] = {
	"core",
	"core-axi",
	"gdsc-noc-ahb",
	"noc-core-axi",
	"noc-xo",
};

static int av1e_init_resets(struct av1e_core *core)
{
	u32 i;

	core->resets = devm_kcalloc(core->dev, AV1E_NUM_RESETS, sizeof(*core->resets),
				    GFP_KERNEL);
	if (!core->resets)
		return -ENOMEM;

	for (i = 0; i < AV1E_NUM_RESETS; i++)
		core->resets[i].id = av1e_reset_names[i];

	return devm_reset_control_bulk_get_exclusive(core->dev, AV1E_NUM_RESETS,
						     core->resets);
}

/* AV1ECC core GDSC, switched by hand */
static const char * const av1e_pd_names[] = { "core" };

/* Rails scaled through the OPP table */
static const char * const av1e_opp_pd_names[] = { "mmcx", "mxc" };

/* Clocks set from the OPP table */
static const char * const av1e_opp_clk_names[] = {
	"core",
	"core-axi",
	"core-apb",
	NULL,
};

static int av1e_init_power_domains(struct av1e_core *core)
{
	struct dev_pm_domain_list *opp_pmdomain_tbl;
	int ret;

	struct dev_pm_domain_attach_data pd_data = {
		.pd_names = av1e_pd_names,
		.num_pd_names = ARRAY_SIZE(av1e_pd_names),
		.pd_flags = PD_FLAG_NO_DEV_LINK,
	};

	struct dev_pm_domain_attach_data opp_pd_data = {
		.pd_names = av1e_opp_pd_names,
		.num_pd_names = ARRAY_SIZE(av1e_opp_pd_names),
		.pd_flags = PD_FLAG_DEV_LINK_ON | PD_FLAG_REQUIRED_OPP,
	};

	struct dev_pm_opp_config opp_clk_data = {
		.clk_names = av1e_opp_clk_names,
		.config_clks = dev_pm_opp_config_clks_simple,
	};

	ret = devm_pm_domain_attach_list(core->dev, &pd_data, &core->pmdomain_tbl);
	if (ret != ARRAY_SIZE(av1e_pd_names))
		return ret < 0 ? ret : -ENODEV;

	ret = devm_pm_domain_attach_list(core->dev, &opp_pd_data, &opp_pmdomain_tbl);
	if (ret != ARRAY_SIZE(av1e_opp_pd_names))
		return ret < 0 ? ret : -ENODEV;

	ret = devm_pm_opp_set_config(core->dev, &opp_clk_data);
	if (ret)
		return ret;

	ret = devm_pm_opp_of_add_table(core->dev);
	if (ret)
		return ret;

	core->pd_dev = core->pmdomain_tbl->pd_devs[0];

	return 0;
}

/*
 * Glymur DT splits the wrapper around the AV1ECC block at 0x20000:
 * "top-noc", "ubwc-rd" and "ps".
 */
static int av1e_map_registers(struct platform_device *pdev, struct av1e_core *core)
{
	core->reg_base = devm_platform_ioremap_resource_byname(pdev, "top-noc");
	if (IS_ERR(core->reg_base))
		return PTR_ERR(core->reg_base);

	core->ubwc_base = devm_platform_ioremap_resource_byname(pdev, "ubwc-rd");
	if (IS_ERR(core->ubwc_base))
		return PTR_ERR(core->ubwc_base);

	core->ps_base = devm_platform_ioremap_resource_byname(pdev, "ps");

	return PTR_ERR_OR_ZERO(core->ps_base);
}

static int av1e_register_video_device(struct av1e_core *core)
{
	struct video_device *vdev;
	int ret;

	vdev = video_device_alloc();
	if (!vdev)
		return -ENOMEM;

	strscpy(vdev->name, "qcom-av1e-encoder", sizeof(vdev->name));
	vdev->release = video_device_release;
	vdev->fops = &av1e_v4l2_file_ops;
	vdev->ioctl_ops = &av1e_v4l2_ioctl_ops_enc;
	vdev->vfl_dir = VFL_DIR_M2M;
	vdev->v4l2_dev = &core->v4l2_dev;
	vdev->device_caps = V4L2_CAP_VIDEO_M2M_MPLANE | V4L2_CAP_STREAMING;
	video_set_drvdata(vdev, core);

	ret = video_register_device(vdev, VFL_TYPE_VIDEO, -1);
	if (ret) {
		video_device_release(vdev);
		return ret;
	}

	core->vdev_enc = vdev;

	return 0;
}

/* Last reference, all files are closed and the video device is released */
static void av1e_v4l2_release(struct v4l2_device *v4l2_dev)
{
	struct av1e_core *core = container_of(v4l2_dev, struct av1e_core, v4l2_dev);

	v4l2_m2m_release(core->m2m_dev);
	ida_destroy(&core->sess_ida);
	mutex_destroy(&core->lock);
	kfree(core);
}

static void av1e_remove(struct platform_device *pdev)
{
	struct av1e_core *core = platform_get_drvdata(pdev);

	if (!core)
		return;

	debugfs_remove_recursive(core->debugfs);

	/* No new open or ioctl, files already open only get to close */
	video_unregister_device(core->vdev_enc);

	/* Stop the FW and fail what is left, the core waits for the last close */
	av1e_core_deinit(core);
	av1e_session_error_all(core);
	av1e_session_put_pm_refs(core);

	/* The core is off, drop MMCX/MXC before devres detaches them */
	pm_runtime_disable(core->dev);
	pm_runtime_set_suspended(core->dev);
	pm_runtime_dont_use_autosuspend(core->dev);

	v4l2_device_unregister(&core->v4l2_dev);

	av1e_fw_deinit(core);

	v4l2_device_put(&core->v4l2_dev);
}

static int av1e_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct av1e_core *core;
	int ret;

	/*
	 * Not devm, open files may outlive the device. Nothing devres releases
	 * may point into it (the reset and ICC arrays).
	 */
	core = kzalloc_obj(*core);
	if (!core)
		return -ENOMEM;
	core->dev = dev;

	core->state = AV1E_CORE_DEINIT;
	mutex_init(&core->lock);
	spin_lock_init(&core->sess_lock);
	INIT_LIST_HEAD(&core->sessions);
	INIT_LIST_HEAD(&core->dead_bufs);
	ida_init(&core->sess_ida);
	init_waitqueue_head(&core->fence_wq);
	av1e_core_init_recovery(core);

	ret = av1e_map_registers(pdev, core);
	if (ret)
		goto err_free;

	core->irq = platform_get_irq(pdev, 0);
	if (core->irq < 0) {
		ret = core->irq;
		goto err_free;
	}

	core->soc = of_device_get_match_data(dev);

	/* Enabled by av1e_core_init() once SysInit has been polled */
	ret = devm_request_threaded_irq(dev, core->irq, av1e_hfi_isr, av1e_hfi_isr_handler,
					IRQF_NO_AUTOEN, "av1e", core);
	if (ret)
		goto err_free;

	ret = av1e_init_icc(core);
	if (ret)
		goto err_free;

	ret = av1e_init_power_domains(core);
	if (ret)
		goto err_free;

	ret = av1e_init_clocks(core);
	if (ret)
		goto err_free;

	ret = av1e_init_resets(core);
	if (ret)
		goto err_free;

	/* The AV1E context bank and all HFI addresses are 32 bit */
	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		goto err_free;

	dma_set_max_seg_size(dev, DMA_BIT_MASK(32));
	dma_set_seg_boundary(dev, DMA_BIT_MASK(32));

	/* TZ PAS may not be up yet */
	if (!qcom_pas_is_available()) {
		ret = -EPROBE_DEFER;
		goto err_free;
	}

	/*
	 * Adding the firmware child resumes its parent, so do it while runtime
	 * PM is still disabled.
	 */
	ret = av1e_fw_init(core);
	if (ret)
		goto err_free;

	/* The PM callbacks run as soon as runtime PM is enabled */
	platform_set_drvdata(pdev, core);

	/* MMCX/MXC follow the device, the callbacks collapse the idle core */
	pm_runtime_set_autosuspend_delay(dev, AV1E_AUTOSUSPEND_DELAY_MS);
	pm_runtime_use_autosuspend(dev);
	/* Not devm, remove disables it once the sessions dropped their references */
	pm_runtime_enable(dev);

	ret = v4l2_device_register(dev, &core->v4l2_dev);
	if (ret)
		goto err_pm_disable;

	core->m2m_dev = v4l2_m2m_init(&av1e_m2m_ops);
	if (IS_ERR(core->m2m_dev)) {
		ret = PTR_ERR(core->m2m_dev);
		goto err_v4l2_unreg;
	}

	ret = av1e_register_video_device(core);
	if (ret)
		goto err_m2m_release;

	/* From here on the core is freed by the last v4l2_device_put() */
	core->v4l2_dev.release = av1e_v4l2_release;

	/* HFI_DEBUG_LOG_* and HFI_DEBUG_CONFIG_* masks, sent at the next core boot */
	core->debugfs = debugfs_create_dir("av1e", NULL);
	debugfs_create_x32("fw_log_level", 0600, core->debugfs, &core->fw_dbg_msg_mask_req);
	debugfs_create_x32("fw_debug_config", 0600, core->debugfs, &core->fw_dbg_config);

	return 0;

err_m2m_release:
	v4l2_m2m_release(core->m2m_dev);
err_v4l2_unreg:
	v4l2_device_unregister(&core->v4l2_dev);
err_pm_disable:
	pm_runtime_disable(dev);
	pm_runtime_dont_use_autosuspend(dev);
	av1e_fw_deinit(core);
err_free:
	ida_destroy(&core->sess_ida);
	mutex_destroy(&core->lock);
	kfree(core);

	return ret;
}

static int av1e_pm_suspend(struct device *dev)
{
	return av1e_core_runtime_suspend(dev_get_drvdata(dev));
}

static int av1e_pm_resume(struct device *dev)
{
	return av1e_core_runtime_resume(dev_get_drvdata(dev));
}

static int av1e_pm_sys_suspend(struct device *dev)
{
	return av1e_core_system_suspend(dev_get_drvdata(dev));
}

static int av1e_pm_sys_resume(struct device *dev)
{
	return av1e_core_system_resume(dev_get_drvdata(dev));
}

static int av1e_pm_sys_restore(struct device *dev)
{
	return av1e_core_system_restore(dev_get_drvdata(dev));
}

/* As SYSTEM_SLEEP_PM_OPS(), with a restore of its own */
static const struct dev_pm_ops av1e_pm_ops = {
	.suspend = pm_sleep_ptr(av1e_pm_sys_suspend),
	.resume = pm_sleep_ptr(av1e_pm_sys_resume),
	.freeze = pm_sleep_ptr(av1e_pm_sys_suspend),
	.thaw = pm_sleep_ptr(av1e_pm_sys_resume),
	.poweroff = pm_sleep_ptr(av1e_pm_sys_suspend),
	.restore = pm_sleep_ptr(av1e_pm_sys_restore),
	RUNTIME_PM_OPS(av1e_pm_suspend, av1e_pm_resume, NULL)
};

static const struct av1e_soc_data glymur_soc = {
	.fw_name = "qcom/vpu/qcav1e8480.mbn",
	.max_core_clk = 600000000,
	/* 5800000000 bytes/s */
	.ddr_max_kbps = 5800000,
	/* 3840x2160 at 60 fps */
	.max_mbps = 1944000,
};

static const struct of_device_id av1e_dt_match[] = {
	{
		.compatible = "qcom,glymur-av1e",
		.data = &glymur_soc,
	},
	{ },
};
MODULE_DEVICE_TABLE(of, av1e_dt_match);

static struct platform_driver qcom_av1e_driver = {
	.probe = av1e_probe,
	.remove = av1e_remove,
	.driver = {
		.name = "qcom-av1e",
		.of_match_table = av1e_dt_match,
		.pm = pm_ptr(&av1e_pm_ops),
	},
};

module_platform_driver(qcom_av1e_driver);
MODULE_DESCRIPTION("Qualcomm AV1 encoder driver");
MODULE_FIRMWARE("qcom/vpu/qcav1e8480.mbn");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("DMA_BUF");
