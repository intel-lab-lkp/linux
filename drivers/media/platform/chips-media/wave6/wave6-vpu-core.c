// SPDX-License-Identifier: (GPL-2.0 OR BSD-3-Clause)
/*
 * Wave6 series multi-standard codec IP - wave6 core driver
 *
 * Copyright (C) 2026 CHIPS&MEDIA INC
 */

#include <linux/kernel.h>
#include <linux/platform_device.h>
#include <linux/clk.h>
#include <linux/interrupt.h>
#include <linux/pm_runtime.h>
#include <linux/debugfs.h>
#include <linux/iopoll.h>

#include "wave6-vpu-core.h"
#include "wave6-regdefine.h"
#include "wave6-vpuconfig.h"
#include "wave6-hw.h"

#define CREATE_TRACE_POINTS
#include "wave6-trace.h"

#define WAVE6_VPU_DEBUGFS_DIR "wave6"

static irqreturn_t wave6_vpu_core_irq(int irq, void *dev_id)
{
	struct vpu_core_device *core = dev_id;
	struct vpu_irq irq_info;

	if (!vpu_read_reg(core, W6_VPU_VPU_INT_STS))
		return IRQ_NONE;

	irq_info.status = vpu_read_reg(core, W6_VPU_VINT_REASON);
	irq_info.inst_idc = vpu_read_reg(core, W6_RET_INT_INSTANCE_INFO);

	vpu_write_reg(core, W6_RET_INT_INSTANCE_INFO, INT_INSTANCE_INFO_CLEAR);
	vpu_write_reg(core, W6_VPU_VINT_REASON_CLEAR, irq_info.status);
	vpu_write_reg(core, W6_VPU_VINT_CLEAR, VINT_CLEAR);

	trace_wave6_vpu_irq(core, irq_info.status, irq_info.inst_idc);

	if (irq_info.status & BIT(W6_INT_BIT_REQ_WORK_BUF)) {
		wave6_vpu_require_work_buffer(core->vpu, core->reg_base);

		return IRQ_HANDLED;
	}

	if (kfifo_in(&core->irq_fifo, &irq_info, sizeof(struct vpu_irq)) !=
	    sizeof(struct vpu_irq))
		dev_err(core->dev, "IRQ overflow status 0x%x idc 0x%x\n",
			irq_info.status, irq_info.inst_idc);

	return IRQ_WAKE_THREAD;
}

static struct vpu_instance *wave6_vpu_core_get_instance(struct vpu_core_device *core,
							u32 inst_idc)
{
	struct vpu_instance *inst;

	guard(spinlock)(&core->inst_lock);

	list_for_each_entry(inst, &core->instances, list) {
		if ((BIT(inst->id) & inst_idc) && inst->enable)
			return inst;
	}

	return NULL;
}

void wave6_vpu_enable_instance(struct vpu_instance *inst)
{
	scoped_guard(spinlock, &inst->dev->inst_lock)
		inst->enable = true;
}

void wave6_vpu_disable_instance(struct vpu_instance *inst)
{
	scoped_guard(spinlock, &inst->dev->inst_lock)
		inst->enable = false;

	synchronize_irq(inst->dev->irq);
	cancel_delayed_work_sync(&inst->task_timer);
}

static irqreturn_t wave6_vpu_core_irq_thread(int irq, void *dev_id)
{
	struct vpu_core_device *core = dev_id;
	struct vpu_instance *inst;
	struct vpu_irq irq_info;

	while (kfifo_len(&core->irq_fifo)) {
		bool error = false;

		if (!kfifo_out(&core->irq_fifo, &irq_info, sizeof(struct vpu_irq)))
			break;

		inst = wave6_vpu_core_get_instance(core, irq_info.inst_idc);
		if (!inst)
			continue;

		if ((irq_info.status & BIT(W6_INT_BIT_INIT_SEQ)) ||
		    (irq_info.status & BIT(W6_INT_BIT_ENC_SET_PARAM))) {
			complete(&inst->irq_done);
			continue;
		}

		if (irq_info.status & BIT(W6_INT_BIT_BSBUF_ERROR))
			error = true;

		if (inst->ops && inst->ops->finish_process)
			inst->ops->finish_process(inst, error);
	}

	return IRQ_HANDLED;
}

static int wave6_vpu_core_check_state(struct vpu_core_device *core)
{
	u32 val;
	int ret;

	guard(mutex)(&core->hw_lock);

	ret = read_poll_timeout(vpu_read_reg, val, val != 0,
				W6_VPU_POLL_DELAY_US, W6_VPU_POLL_TIMEOUT,
				false, core, W6_VPU_VCPU_CUR_PC);
	if (ret)
		return ret;

	wave6_vpu_enable_interrupt(core);
	ret = wave6_vpu_get_version(core);
	if (ret) {
		dev_err(core->dev, "wave6_vpu_get_version fail\n");
		return ret;
	}

	dev_dbg(core->dev, "product 0x%x, fw_ver %d.%d.%d(r%d), hw_ver 0x%x\n",
		core->attr.product_code,
		FW_VERSION_MAJOR(core->attr.fw_version),
		FW_VERSION_MINOR(core->attr.fw_version),
		FW_VERSION_REL(core->attr.fw_version),
		core->attr.fw_revision,
		core->attr.hw_version);

	if (core->attr.fw_version < core->res->compatible_fw_version)
		dev_err(core->dev, "fw version is too low (< v%d.%d.%d)\n",
			FW_VERSION_MAJOR(core->res->compatible_fw_version),
			FW_VERSION_MINOR(core->res->compatible_fw_version),
			FW_VERSION_REL(core->res->compatible_fw_version));

	return 0;
}

void wave6_vpu_core_activate(struct vpu_core_device *core)
{
	atomic_inc(&core->active_count);
}

void wave6_vpu_core_deactivate(struct vpu_core_device *core)
{
	atomic_dec(&core->active_count);
}

static int wave6_vpu_core_wait_activated(struct vpu_core_device *core)
{
	if (!atomic_read(&core->active_count))
		return 0;

	return wave6_vpu_core_check_state(core);
}

static void wave6_vpu_core_unregister_v4l2_dev(void *data)
{
	struct vpu_core_device *core = data;

	v4l2_device_unregister(&core->v4l2_dev);
}

static void wave6_vpu_core_release_m2m_dev(void *data)
{
	wave6_vpu_release_m2m_dev(data);
}

static void wave6_vpu_core_free_temp_vbuf(void *data)
{
	struct vpu_core_device *core = data;

	wave6_vdi_free_dma(&core->temp_vbuf);
}

static void wave6_vpu_core_unregister_dec(void *data)
{
	wave6_vpu_dec_unregister_device(data);
}

static void wave6_vpu_core_unregister_enc(void *data)
{
	wave6_vpu_enc_unregister_device(data);
}

static int wave6_vpu_core_probe(struct platform_device *pdev)
{
	struct vpu_core_device *core;
	const struct wave6_vpu_core_resource *res;
	int ret;

	res = dev_get_platdata(&pdev->dev);
	if (!res)
		return -ENODEV;

	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
	if (ret < 0) {
		dev_err(&pdev->dev, "failed to set DMA mask: %d\n", ret);
		return ret;
	}

	core = devm_kzalloc(&pdev->dev, sizeof(*core), GFP_KERNEL);
	if (!core)
		return -ENOMEM;

	ret = devm_mutex_init(&pdev->dev, &core->dev_lock);
	if (ret)
		return ret;

	ret = devm_mutex_init(&pdev->dev, &core->hw_lock);
	if (ret)
		return ret;

	spin_lock_init(&core->inst_lock);
	INIT_LIST_HEAD(&core->instances);
	dev_set_drvdata(&pdev->dev, core);
	core->dev = &pdev->dev;
	core->res = res;

	core->vpu = dev_get_drvdata(pdev->dev.parent);

	core->reg_base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(core->reg_base))
		return PTR_ERR(core->reg_base);

	ret = devm_clk_bulk_get_all(&pdev->dev, &core->clks);
	if (ret < 0)
		return dev_err_probe(&pdev->dev, ret, "failed to get clocks\n");

	core->num_clks = ret;

	ret = kfifo_init(&core->irq_fifo, core->irq_buffer,
			 sizeof(core->irq_buffer));
	if (ret)
		return ret;

	core->irq = platform_get_irq(pdev, 0);
	if (core->irq < 0)
		return core->irq;

	ret = devm_request_threaded_irq(&pdev->dev, core->irq,
					wave6_vpu_core_irq,
					wave6_vpu_core_irq_thread,
					0, "vpu_irq", core);
	if (ret) {
		dev_err(&pdev->dev, "failed to request IRQ: %d\n", ret);
		return ret;
	}

	ret = v4l2_device_register(&pdev->dev, &core->v4l2_dev);
	if (ret) {
		dev_err(&pdev->dev, "failed to register v4l2_dev: %d\n", ret);
		return ret;
	}

	ret = devm_add_action_or_reset(&pdev->dev, wave6_vpu_core_unregister_v4l2_dev, core);
	if (ret)
		return ret;

	ret = wave6_vpu_init_m2m_dev(core);
	if (ret)
		return ret;

	ret = devm_add_action_or_reset(&pdev->dev, wave6_vpu_core_release_m2m_dev, core);
	if (ret)
		return ret;

	core->temp_vbuf.size = ALIGN(W6_TEMPBUF_SIZE, 4096);
	ret = wave6_vdi_alloc_dma(core->dev, &core->temp_vbuf);
	if (ret) {
		dev_err(&pdev->dev, "failed to allocate temp_vbuf: %d\n", ret);
		return ret;
	}

	ret = devm_add_action_or_reset(&pdev->dev, wave6_vpu_core_free_temp_vbuf, core);
	if (ret)
		return ret;

	core->debugfs = debugfs_lookup(WAVE6_VPU_DEBUGFS_DIR, NULL);
	if (!IS_ERR_OR_NULL(core->debugfs))
		dput(core->debugfs);
	else
		core->debugfs = debugfs_create_dir(WAVE6_VPU_DEBUGFS_DIR, NULL);

	ret = devm_pm_runtime_enable(&pdev->dev);
	if (ret)
		return ret;

	if (core->res->codec_types & WAVE6_IS_DEC) {
		ret = wave6_vpu_dec_register_device(core);
		if (ret) {
			dev_err(&pdev->dev,
				"failed to register video_dev_dec: %d\n", ret);
			return ret;
		}

		ret = devm_add_action_or_reset(&pdev->dev, wave6_vpu_core_unregister_dec, core);
		if (ret)
			return ret;
	}
	if (core->res->codec_types & WAVE6_IS_ENC) {
		ret = wave6_vpu_enc_register_device(core);
		if (ret) {
			dev_err(&pdev->dev,
				"failed to register video_dev_enc: %d\n", ret);
			return ret;
		}

		ret = devm_add_action_or_reset(&pdev->dev, wave6_vpu_core_unregister_enc, core);
		if (ret)
			return ret;
	}

	dev_dbg(&pdev->dev, "Added wave6 driver with caps %s %s\n",
		core->res->codec_types & WAVE6_IS_ENC ? "'ENCODE'" : "",
		core->res->codec_types & WAVE6_IS_DEC ? "'DECODE'" : "");

	return 0;
}

static int wave6_vpu_core_runtime_suspend(struct device *dev)
{
	struct vpu_core_device *core = dev_get_drvdata(dev);

	if (WARN_ON(!core))
		return -ENODEV;

	if (core->vpu_held) {
		wave6_vpu_put(core->vpu, core->reg_base);
		core->vpu_held = false;
	}

	clk_bulk_disable_unprepare(core->num_clks, core->clks);

	return 0;
}

static int wave6_vpu_core_runtime_resume(struct device *dev)
{
	struct vpu_core_device *core = dev_get_drvdata(dev);
	int ret;

	if (WARN_ON(!core))
		return -ENODEV;

	ret = clk_bulk_prepare_enable(core->num_clks, core->clks);
	if (ret) {
		dev_err(dev, "failed to enable clocks: %d\n", ret);
		return ret;
	}

	if (atomic_read(&core->active_count)) {
		ret = wave6_vpu_get(core->vpu, core->reg_base);
		if (ret)
			goto error_get_vpu;

		core->vpu_held = true;
	}

	ret = wave6_vpu_core_wait_activated(core);
	if (ret)
		goto error_activate;

	return 0;

error_activate:
	if (core->vpu_held) {
		wave6_vpu_put(core->vpu, core->reg_base);
		core->vpu_held = false;
	}
error_get_vpu:
	clk_bulk_disable_unprepare(core->num_clks, core->clks);

	return ret;
}

static int wave6_vpu_core_suspend(struct device *dev)
{
	struct vpu_core_device *core = dev_get_drvdata(dev);
	int ret;

	v4l2_m2m_suspend(core->m2m_dev);

	ret = pm_runtime_force_suspend(dev);
	if (ret)
		v4l2_m2m_resume(core->m2m_dev);

	return ret;
}

static int wave6_vpu_core_resume(struct device *dev)
{
	struct vpu_core_device *core = dev_get_drvdata(dev);
	int ret;

	ret = pm_runtime_force_resume(dev);
	if (ret)
		return ret;

	v4l2_m2m_resume(core->m2m_dev);

	return 0;
}

static const struct dev_pm_ops wave6_vpu_core_pm_ops = {
	RUNTIME_PM_OPS(wave6_vpu_core_runtime_suspend,
		       wave6_vpu_core_runtime_resume, NULL)
	SYSTEM_SLEEP_PM_OPS(wave6_vpu_core_suspend,
			    wave6_vpu_core_resume)
};

static struct platform_driver wave6_vpu_core_driver = {
	.driver = {
		.name = WAVE6_VPU_CORE_PLATFORM_DRIVER_NAME,
		.pm = pm_ptr(&wave6_vpu_core_pm_ops),
		.suppress_bind_attrs = true,
	},
	.probe = wave6_vpu_core_probe,
};

int __init wave6_vpu_core_register_driver(void)
{
	return platform_driver_register(&wave6_vpu_core_driver);
}

void wave6_vpu_core_unregister_driver(void)
{
	platform_driver_unregister(&wave6_vpu_core_driver);
}
