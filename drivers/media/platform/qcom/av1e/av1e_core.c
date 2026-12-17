// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

/*
 * AV1E core bring-up and tear-down.
 *
 * av1e_core_init() is called on first open and brings the core up,
 * av1e_core_deinit() undoes it at remove.
 */

#include <linux/firmware.h>
#include <linux/interrupt.h>

#include "av1e_core.h"
#include "av1e_firmware.h"
#include "av1e_hfi_command.h"
#include "av1e_hfi_queue.h"
#include "av1e_hfi_response.h"
#include "av1e_session.h"
#include "av1e_vpu_common.h"

/* Load the firmware and boot the VPU: INIT_VPU, then GET_VPU_INFO */
static int av1e_core_vpu_init(struct av1e_core *core, const struct firmware *fw)
{
	int ret;

	av1e_vpu_init_top_regs(core);

	av1e_vpu_init_cmd_io_space(core);

	ret = av1e_fw_load(core, fw);
	if (ret)
		return ret;

	ret = av1e_vpu_init_vpu(core);
	if (ret) {
		dev_err(core->dev, "INIT_VPU failed %d\n", ret);
		av1e_vpu_dump_status(core);
		/* The VPU interrupts are already enabled */
		goto err_deinit_vpu;
	}

	ret = av1e_vpu_get_vpu_info(core);
	if (ret) {
		dev_err(core->dev, "GET_VPU_INFO failed %d\n", ret);
		av1e_vpu_dump_status(core);
		goto err_deinit_vpu;
	}

	return 0;

err_deinit_vpu:
	av1e_vpu_deinit_vpu(core);
	av1e_fw_unload(core);

	return ret;
}

/*
 * The firmware is always unloaded, even when DEINIT fails, so the TZ side is
 * never left half torn down.
 */
static void av1e_core_vpu_deinit(struct av1e_core *core)
{
	int ret;

	ret = av1e_vpu_deinit_vpu(core);
	if (ret)
		dev_err(core->dev, "VPU deinit failed %d\n", ret);

	ret = av1e_fw_unload(core);
	if (ret)
		dev_err(core->dev, "PIL unload failed %d\n", ret);
}

/*
 * HFI queues are initialised before the VPU is booted since INIT_VPU hands
 * the queue table and SFR addresses to the firmware.
 */
static int av1e_core_hwl_start(struct av1e_core *core, const struct firmware *fw)
{
	int ret;

	av1e_hfi_queues_init(core);

	ret = av1e_core_vpu_init(core, fw);
	if (ret)
		return ret;

	ret = av1e_hfi_send_sys_init(core);
	if (ret)
		goto err_vpu_deinit;

	ret = av1e_hfi_handle_sys_init_resp(core);
	if (ret)
		goto err_vpu_deinit;

	ret = av1e_hfi_send_dbg_msg_level(core);
	if (ret)
		goto err_vpu_deinit;

	if (core->fw_dbg_config) {
		ret = av1e_hfi_send_dbg_config(core, core->fw_dbg_config);
		if (ret)
			goto err_vpu_deinit;
	}

	return 0;

err_vpu_deinit:
	av1e_hfi_process_dbg_queue(core);
	av1e_core_vpu_deinit(core);

	return ret;
}

static int av1e_core_power_on(struct av1e_core *core)
{
	int ret;

	if (core->powered)
		return 0;

	ret = av1e_vpu_power_on(core);
	if (!ret)
		WRITE_ONCE(core->powered, true);

	return ret;
}

static void av1e_core_power_off(struct av1e_core *core)
{
	if (!core->powered)
		return;

	WRITE_ONCE(core->powered, false);
	av1e_vpu_power_off(core);
}

static void av1e_core_set_irq(struct av1e_core *core, bool on)
{
	if (core->irq_on == on)
		return;

	if (on)
		enable_irq(core->irq);
	else
		disable_irq(core->irq);
	core->irq_on = on;
}

/*
 * Boot the core on first open. Resources and the TZ PAS context are set up
 * at probe.
 */
int av1e_core_init(struct av1e_core *core)
{
	const struct firmware *fw = NULL;
	int ret;

	if (READ_ONCE(core->state) == AV1E_CORE_INIT)
		return 0;

	/* Not under @lock, a missing image can take the loader timeout */
	ret = av1e_fw_request(core, &fw);
	if (ret) {
		dev_err(core->dev, "firmware request failed %d\n", ret);
		return ret;
	}

	mutex_lock(&core->lock);
	if (core->removed) {
		ret = -ENODEV;
		goto exit;
	} else if (core->state == AV1E_CORE_INIT) {
		goto exit;
	}

	ret = av1e_hfi_queues_allocate(core);
	if (ret)
		goto exit;

	ret = av1e_core_power_on(core);
	if (ret)
		goto err_queue_deallocate;

	core->hwl_state = AV1E_HWL_STATE_UNINIT;
	core->irq_events = 0;
	/* The sync buffer is zeroed by av1e_hfi_queues_init(), fences restart */
	core->last_fence_id = 0;
	WRITE_ONCE(core->completed_fence_id, 0);
	core->curr_sync_id = 0;

	ret = av1e_core_hwl_start(core, fw);
	if (ret)
		goto err_power_off;

	release_firmware(fw);

	/* SysInit is polled, the interrupt is only needed from here on */
	av1e_core_set_irq(core, true);
	WRITE_ONCE(core->boot_id, core->boot_id + 1);
	core->state = AV1E_CORE_INIT;

	dev_info(core->dev, "AV1E core initialised, HFI host 0x%x engine 0x%x\n",
		 core->intf_ver.host_intf_ver, core->intf_ver.engine_intf_ver);

	mutex_unlock(&core->lock);

	return 0;

err_power_off:
	av1e_core_power_off(core);
err_queue_deallocate:
	av1e_hfi_queues_deallocate(core);
exit:
	release_firmware(fw);
	mutex_unlock(&core->lock);

	return ret;
}

/*
 * Only called at remove. Instances may still be open, they only get to
 * close.
 */
void av1e_core_deinit(struct av1e_core *core)
{
	mutex_lock(&core->lock);
	core->removed = true;
	if (core->state != AV1E_CORE_DEINIT) {
		av1e_core_set_irq(core, false);
		av1e_core_vpu_deinit(core);
		av1e_core_power_off(core);
		/* The core is in reset, nothing writes to these anymore */
		av1e_session_free_dead_bufs(core);
		av1e_hfi_queues_deallocate(core);
		core->state = AV1E_CORE_DEINIT;
	}
	mutex_unlock(&core->lock);
}
