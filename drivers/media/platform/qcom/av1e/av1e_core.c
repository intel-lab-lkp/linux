// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

/*
 * AV1E core bring-up and tear-down.
 *
 * av1e_core_init() is called on first open and brings the core up,
 * av1e_core_deinit() undoes it at remove.
 *
 * In between, runtime PM collapses the idle core and warm boots it again.
 */

#include <linux/firmware.h>
#include <linux/interrupt.h>
#include <linux/pm_runtime.h>
#include <media/v4l2-mem2mem.h>

#include "av1e_core.h"
#include "av1e_firmware.h"
#include "av1e_hfi_command.h"
#include "av1e_hfi_queue.h"
#include "av1e_hfi_response.h"
#include "av1e_resources.h"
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

static void av1e_core_power_off(struct av1e_core *core, bool reset)
{
	if (!core->powered)
		return;

	WRITE_ONCE(core->powered, false);
	av1e_vpu_power_off(core, reset);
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
 * Undo av1e_core_init(). DEINIT_VPU is skipped when the FW is hung, the PAS
 * shutdown and the ARES pulse at power off reset the core either way.
 * Called with a runtime PM reference held.
 */
static void av1e_core_teardown(struct av1e_core *core, bool fw_alive)
{
	int ret;

	av1e_core_set_irq(core, false);
	/* Does not take @lock */
	cancel_delayed_work_sync(&core->hang_work);

	if (fw_alive) {
		av1e_core_vpu_deinit(core);
	} else {
		/* A failed core may have been collapsed, shut the PAS down powered */
		ret = av1e_core_power_on(core);
		if (ret)
			dev_err(core->dev, "power on for PIL unload failed %d\n", ret);

		ret = av1e_fw_unload(core);
		if (ret)
			dev_err(core->dev, "PIL unload failed %d\n", ret);
	}

	av1e_core_power_off(core, true);

	/* The core is in reset, nothing writes to these anymore */
	av1e_session_free_dead_bufs(core);

	av1e_hfi_queues_deallocate(core);

	core->hwl_state = AV1E_HWL_STATE_UNINIT;
	WRITE_ONCE(core->state, AV1E_CORE_DEINIT);
}

/*
 * Reset a failed core: log what the FW left in the DbgQ, abort the VPU, shut
 * the PAS down and pulse ARES. Sessions are already failed; their buffers are
 * freed now or at their stop, and the next av1e_core_init() cold boots the
 * core.
 * The registers are dumped first, under @lock nothing powers the core off
 * meanwhile.
 */
static void av1e_core_reset(struct av1e_core *core)
{
	lockdep_assert_held(&core->lock);

	if (!core->reset_count ||
	    time_after(jiffies, core->reset_window + msecs_to_jiffies(AV1E_RESET_WINDOW_MS))) {
		core->reset_window = jiffies;
		core->reset_count = 0;
	}
	if (++core->reset_count > AV1E_MAX_RESETS && !core->gave_up) {
		dev_err(core->dev, "%u resets within %u ms, leaving the core off\n",
			core->reset_count, AV1E_RESET_WINDOW_MS);
		core->gave_up = true;
	}

	dev_info(core->dev, "resetting the core\n");

	av1e_core_set_irq(core, false);
	if (core->powered) {
		av1e_vpu_dump_status(core);
		av1e_hfi_process_dbg_queue(core);
		if (av1e_vpu_abort_vpu(core))
			dev_err(core->dev, "VPU abort failed\n");
	}

	av1e_core_teardown(core, false);
}

/*
 * Reset a failed core now. Until then its FW may still write to the buffers
 * of the failed sessions, so a session stop calls this before they are handed
 * back. Not under @lock.
 */
void av1e_core_reset_failed(struct av1e_core *core)
{
	/*
	 * Fails after system suspend, the core is in reset then and
	 * av1e_core_init() resets it
	 */
	if (pm_runtime_resume_and_get(core->dev))
		return;

	mutex_lock(&core->lock);
	if (!core->removed && core->state == AV1E_CORE_ERROR)
		av1e_core_reset(core);
	mutex_unlock(&core->lock);

	pm_runtime_put_autosuspend(core->dev);
}

/* Reset a failed core right away, so that the next open finds it off */
static void av1e_core_reset_work(struct work_struct *work)
{
	av1e_core_reset_failed(container_of(work, struct av1e_core, reset_work));
}

static bool av1e_core_fw_idle(struct av1e_core *core)
{
	return READ_ONCE(core->last_fence_id) == READ_ONCE(core->completed_fence_id) ||
	       READ_ONCE(core->state) != AV1E_CORE_INIT;
}

/*
 * Nothing waits for an ENC_FRAME, a FW that stops with frames queued would
 * leave the application blocked in DQBUF. Armed by av1e_core_kick_hang_check().
 * This catches a FW that stops taking commands. One that took the frames and
 * returns none is not caught, it may hold frames until more input or a DRAIN.
 */
static void av1e_core_hang_work(struct work_struct *work)
{
	struct av1e_core *core = container_of(to_delayed_work(work), struct av1e_core,
					      hang_work);

	if (!av1e_core_fw_idle(core))
		av1e_core_fatal(core, "no fence completed");
}

/*
 * Arm the hang check for a new submission, or restart it when a fence
 * completed (@progress). Not under @lock, the IRQ thread calls it.
 */
void av1e_core_kick_hang_check(struct av1e_core *core, bool progress)
{
	unsigned long delay = msecs_to_jiffies(AV1E_SESS_TIMEOUT_MS);

	if (READ_ONCE(core->state) != AV1E_CORE_INIT)
		return;

	/* The fence ids before the pending bit, pairs with the barrier below */
	smp_mb();

	if (!progress) {
		queue_delayed_work(system_freezable_wq, &core->hang_work, delay);
	} else if (av1e_core_fw_idle(core)) {
		cancel_delayed_work(&core->hang_work);
		/* A submission in between found the work still pending, arm it for that */
		smp_mb();
		if (!av1e_core_fw_idle(core))
			mod_delayed_work(system_freezable_wq, &core->hang_work, delay);
	} else {
		mod_delayed_work(system_freezable_wq, &core->hang_work, delay);
	}
}

void av1e_core_init_recovery(struct av1e_core *core)
{
	INIT_WORK(&core->reset_work, av1e_core_reset_work);
	INIT_DELAYED_WORK(&core->hang_work, av1e_core_hang_work);
}

/*
 * Boot the core on first open. Resources and the TZ PAS context are set up
 * at probe.
 *
 * A core in AV1E_CORE_ERROR that av1e_core_reset_work() did not get to yet is
 * reset here, then cold booted. Sessions of the failed boot may still be
 * open, they only get to stop.
 *
 * The runtime PM reference is taken before @lock, the PM callbacks take it.
 */
int av1e_core_init(struct av1e_core *core)
{
	const struct firmware *fw = NULL;
	int ret;

	if (READ_ONCE(core->removed))
		return -ENODEV;

	/* No power for a booted core, a collapsed one wakes at its next session start */
	if (READ_ONCE(core->state) == AV1E_CORE_INIT)
		return 0;

	/* Not under @lock, a missing image can take the loader timeout */
	ret = av1e_fw_request(core, &fw);
	if (ret) {
		dev_err(core->dev, "firmware request failed %d\n", ret);
		return ret;
	}

	ret = pm_runtime_resume_and_get(core->dev);
	if (ret) {
		release_firmware(fw);
		return ret;
	}

	mutex_lock(&core->lock);
	if (core->removed) {
		ret = -ENODEV;
		goto exit;
	} else if (core->state == AV1E_CORE_INIT) {
		ret = 0;
		goto exit;
	} else if (core->state == AV1E_CORE_ERROR) {
		av1e_core_reset(core);
	}

	if (core->gave_up) {
		ret = -EIO;
		goto exit;
	}

	ret = av1e_hfi_queues_allocate(core);
	if (ret)
		goto exit;

	/* Boot and SysInit at the full clock and bandwidth, the session load comes after */
	core->load_mbps = core->soc->max_mbps;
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

	/* Before the interrupt, so that av1e_core_fatal() takes an early exception */
	WRITE_ONCE(core->boot_id, core->boot_id + 1);
	WRITE_ONCE(core->state, AV1E_CORE_INIT);

	/* SysInit is polled, the interrupt is only needed from here on */
	av1e_core_set_irq(core, true);

	dev_info(core->dev, "AV1E core initialised, HFI host 0x%x engine 0x%x\n",
		 core->intf_ver.host_intf_ver, core->intf_ver.engine_intf_ver);

	av1e_core_update_load(core);
	mutex_unlock(&core->lock);
	pm_runtime_put_autosuspend(core->dev);

	return 0;

err_power_off:
	av1e_core_power_off(core, true);
err_queue_deallocate:
	av1e_hfi_queues_deallocate(core);
	/* Powered off, this only goes back to the session load */
	av1e_core_update_load(core);
exit:
	release_firmware(fw);
	mutex_unlock(&core->lock);
	pm_runtime_put_autosuspend(core->dev);

	return ret;
}

/*
 * Only called at remove. Instances may still be open, they only get to
 * close.
 * They see the core leave AV1E_CORE_INIT and stop without touching the
 * hardware.
 * The core is off afterwards, remove then disables runtime PM.
 */
void av1e_core_deinit(struct av1e_core *core)
{
	enum av1e_core_state state;
	int ret;

	/* Warm boot a collapsed core so that DEINIT_VPU can be sent */
	ret = pm_runtime_resume_and_get(core->dev);

	mutex_lock(&core->lock);
	core->removed = true;
	/*
	 * Claimed from INIT with the interrupt off, a later av1e_core_fatal()
	 * does nothing. A failed core is reset as av1e_core_reset_work() would.
	 * So is a collapsed one that did not wake up.
	 */
	av1e_core_set_irq(core, false);
	cancel_delayed_work_sync(&core->hang_work);
	state = cmpxchg(&core->state, AV1E_CORE_INIT, AV1E_CORE_DEINIT);
	if (state == AV1E_CORE_INIT && !ret)
		av1e_core_teardown(core, true);
	else if (state != AV1E_CORE_DEINIT)
		av1e_core_reset(core);
	mutex_unlock(&core->lock);

	/* A reset queued meanwhile sees @removed and does nothing */
	cancel_work_sync(&core->reset_work);

	if (!ret)
		pm_runtime_put_noidle(core->dev);
}

/*
 * The FW crashed or stopped answering. Move the core to AV1E_CORE_ERROR once,
 * fail every running session and queue the reset. Called from process
 * context, a work item or the IRQ thread, with or without core->lock, so it
 * must not take it.
 */
void av1e_core_fatal(struct av1e_core *core, const char *reason)
{
	if (cmpxchg(&core->state, AV1E_CORE_INIT, AV1E_CORE_ERROR) != AV1E_CORE_INIT)
		return;

	dev_err(core->dev, "fatal: %s, fence %u/%u\n", reason,
		READ_ONCE(core->completed_fence_id), READ_ONCE(core->last_fence_id));
	av1e_session_error_all(core);
	queue_work(system_freezable_wq, &core->reset_work);
}

/*
 * Sum the session loads and rescale the clock and the bandwidth when the sum
 * changes. Called under core->lock; a collapsed core picks the load up at the
 * next power on.
 */
void av1e_core_update_load(struct av1e_core *core)
{
	struct av1e_session *sess;
	u64 sum = 0;
	u32 load;
	int ret;

	lockdep_assert_held(&core->lock);

	spin_lock(&core->sess_lock);
	list_for_each_entry(sess, &core->sessions, list)
		sum += READ_ONCE(sess->mbps);
	spin_unlock(&core->sess_lock);

	/* Past soc->max_mbps the clock and the bandwidth are at their maximum */
	load = min_t(u64, sum, core->soc->max_mbps);
	if (load == core->load_mbps)
		return;

	dev_dbg(core->dev, "load %u -> %u MB/s\n", core->load_mbps, load);
	if (!core->powered) {
		core->load_mbps = load;
		return;
	}

	/* A failed step leaves the old load, the next update tries again */
	ret = av1e_scale_resources(core, load);
	if (ret)
		dev_warn(core->dev, "scaling to %u MB/s failed %d\n", load, ret);
}

/*
 * The FW does not take WAKEUP_VPU after a SLEEP_VPU with a session started.
 * End the started sessions instead: their buffers are returned with an error
 * and the core is shut down cold, the next open boots it again. Not a FW
 * failure, so no register dump and no count towards the reset limit.
 */
static void av1e_core_end_sessions(struct av1e_core *core)
{
	struct av1e_session *sess;
	u32 started = 0;

	lockdep_assert_held(&core->lock);

	spin_lock(&core->sess_lock);
	list_for_each_entry(sess, &core->sessions, list)
		started += sess->pm_ref;
	spin_unlock(&core->sess_lock);

	/* Claimed from INIT, a later av1e_core_fatal() does nothing */
	if (!started || cmpxchg(&core->state, AV1E_CORE_INIT, AV1E_CORE_ERROR) != AV1E_CORE_INIT)
		return;

	dev_info(core->dev, "ending %u streaming session(s) for system sleep\n", started);
	av1e_session_error_all(core);

	av1e_core_set_irq(core, false);
	if (core->powered && av1e_vpu_abort_vpu(core))
		dev_err(core->dev, "VPU abort failed\n");
	av1e_core_teardown(core, false);
}

/*
 * System suspend: stop new submissions and let the FW finish the last one. An
 * idle core is then collapsed as runtime PM does, one with a started session
 * is shut down cold and its sessions fail with -EIO. A FW that does not finish
 * is failed, the core is then powered off cold.
 * The ioctls and the work items are frozen by now, only the m2m job queues
 * frames. v4l2_m2m_suspend() waits for the job that runs.
 */
int av1e_core_system_suspend(struct av1e_core *core)
{
	int ret;

	v4l2_m2m_suspend(core->m2m_dev);

	if (!wait_event_timeout(core->fence_wq, av1e_core_fw_idle(core),
				msecs_to_jiffies(AV1E_SESS_TIMEOUT_MS)))
		av1e_core_fatal(core, "submission pending at suspend");

	/* The started sessions hold a runtime PM reference, the core is on */
	mutex_lock(&core->lock);
	av1e_core_end_sessions(core);
	mutex_unlock(&core->lock);

	/* pm_runtime_force_suspend() re-enables runtime PM itself on failure */
	ret = pm_runtime_force_suspend(core->dev);
	if (ret)
		v4l2_m2m_resume(core->m2m_dev);

	return ret;
}

/*
 * System resume: a collapsed core is warm booted at its next session start, a
 * core that was shut down at its next open.
 */
int av1e_core_system_resume(struct av1e_core *core)
{
	int ret;

	ret = pm_runtime_force_resume(core->dev);
	v4l2_m2m_resume(core->m2m_dev);

	return ret;
}

/*
 * Restore from hibernation: the SoC was off, the FW and its TZ state are gone.
 * A booted core is failed with its sessions, the reset and the next
 * av1e_core_init() then boot it cold.
 */
int av1e_core_system_restore(struct av1e_core *core)
{
	if (READ_ONCE(core->state) == AV1E_CORE_INIT)
		av1e_core_fatal(core, "restored from hibernation");

	return av1e_core_system_resume(core);
}

/*
 * Collapse an idle core: SLEEP_VPU, then clocks and GDSC off without the ARES
 * pulse. The FW image, the HFI queues and the sync buffer stay in DDR, so the
 * fence and sync ids carry on after the warm boot. A core that is not running
 * is powered off as at teardown, a failed one is reset now: the reset work is
 * frozen at system suspend.
 * At runtime no session is started then, at system suspend
 * av1e_core_system_suspend() has ended the started ones.
 */
int av1e_core_runtime_suspend(struct av1e_core *core)
{
	int ret = 0;

	mutex_lock(&core->lock);

	if (core->state == AV1E_CORE_INIT && core->powered) {
		av1e_core_set_irq(core, false);

		ret = av1e_vpu_sleep_vpu(core);
		if (!ret) {
			av1e_core_power_off(core, false);
			goto unlock;
		}

		/* Retrying a FW that does not sleep would keep the core on for good */
		av1e_core_fatal(core, "SLEEP_VPU failed");
		ret = 0;
	}

	if (core->state == AV1E_CORE_ERROR) {
		av1e_core_reset(core);
	} else {
		av1e_core_set_irq(core, false);
		av1e_core_power_off(core, true);
	}

unlock:
	mutex_unlock(&core->lock);

	return ret;
}

/*
 * Warm boot a collapsed core: power on, TZ resume, WAKEUP_VPU. On failure the
 * core is failed and reset, and 0 is returned so that the device stays
 * usable; the next av1e_core_init() cold boots it.
 * A cold boot is done by av1e_core_init() itself.
 */
int av1e_core_runtime_resume(struct av1e_core *core)
{
	int ret = 0;

	mutex_lock(&core->lock);

	if (core->removed) {
		ret = -ENODEV;
		goto unlock;
	}

	if (core->state != AV1E_CORE_INIT || core->powered)
		goto unlock;

	ret = av1e_core_power_on(core);
	if (!ret)
		ret = av1e_fw_warmboot(core);
	if (!ret)
		ret = av1e_vpu_wakeup_vpu(core);
	if (ret) {
		dev_err(core->dev, "power collapse exit failed %d\n", ret);
		av1e_core_fatal(core, "warm boot failed");
		av1e_core_reset(core);
		ret = 0;
		goto unlock;
	}

	av1e_core_set_irq(core, true);

unlock:
	mutex_unlock(&core->lock);

	return ret;
}
