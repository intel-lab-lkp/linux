// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

/*
 * Host to FW HFI commands.
 *
 * All senders build into hfi.cmd_scratch and must be called with core->lock
 * held.
 */

#include <linux/lockdep.h>

#include "av1e_core.h"
#include "av1e_hfi_command.h"
#include "av1e_hfi_packet.h"
#include "av1e_hfi_queue.h"
#include "av1e_vpu_common.h"

int av1e_hfi_send_cmd_prop(struct av1e_core *core, u32 cmd_prop, u32 payload, u32 sess_id)
{
	struct av1e_hfi_data *hfi = &core->hfi;
	int ret;

	lockdep_assert_held(&core->lock);

	ret = av1e_hfi_build_cmd_prop(hfi, hfi->cmd_scratch, AV1E_HFI_SCRATCH_SIZE,
				      cmd_prop, payload, sess_id);
	if (ret) {
		dev_err(core->dev, "build HFI 0x%08x failed %d\n", cmd_prop, ret);
		return ret;
	}

	ret = av1e_hfi_cmdq_write(core, hfi->cmd_scratch);
	if (ret)
		dev_err(core->dev, "send HFI 0x%08x failed %d\n", cmd_prop, ret);

	return ret;
}

/*
 * Queue HFI_CMD_INIT, HFI_PROP_INTERFACE_VERSION and HFI_PROP_CODEC_CAPS as
 * three separate packets and raise a single host interrupt.
 * The responses are collected by av1e_hfi_handle_sys_init_resp().
 */
int av1e_hfi_send_sys_init(struct av1e_core *core)
{
	int ret;

	lockdep_assert_held(&core->lock);

	ret = av1e_hfi_send_cmd_prop(core, HFI_CMD_INIT, HFI_VIDEO_ARCH_DX, 0);
	if (ret)
		return ret;

	core->intf_ver.host_intf_ver = ((HFI_INTERFACE_MAJOR_VERSION << 16) & 0xffff0000) |
				       (HFI_INTERFACE_MINOR_VERSION & 0x0000ffff);
	ret = av1e_hfi_send_cmd_prop(core, HFI_PROP_INTERFACE_VERSION,
				     core->intf_ver.host_intf_ver, 0);
	if (ret)
		return ret;

	ret = av1e_hfi_send_cmd_prop(core, HFI_PROP_CODEC_CAPS, 0, 0);
	if (ret)
		return ret;

	av1e_vpu_host_int_req(core);

	return 0;
}

#define AV1E_HFI_DEBUG_LOG_ALL		(HFI_DEBUG_LOG_ERROR | HFI_DEBUG_LOG_FATAL | \
					 HFI_DEBUG_LOG_PERF | HFI_DEBUG_LOG_HIGH | \
					 HFI_DEBUG_LOG_MEDIUM | HFI_DEBUG_LOG_LOW)

/*
 * Send the firmware log level mask (fw_dbg_msg_mask_req, set through debugfs),
 * ERROR and FATAL when it has no known level. No host interrupt is raised
 * here, the firmware picks the packet up together with the next command that
 * rings the doorbell.
 */
int av1e_hfi_send_dbg_msg_level(struct av1e_core *core)
{
	u32 dbg_msg_mask;

	lockdep_assert_held(&core->lock);

	dbg_msg_mask = core->fw_dbg_msg_mask_req & AV1E_HFI_DEBUG_LOG_ALL;
	if (!dbg_msg_mask)
		dbg_msg_mask = HFI_DEBUG_LOG_ERROR | HFI_DEBUG_LOG_FATAL;

	return av1e_hfi_send_cmd_prop(core, HFI_PROP_DEBUG_LOG_LEVEL, dbg_msg_mask, 0);
}

int av1e_hfi_send_dbg_config(struct av1e_core *core, u32 dbg_config)
{
	lockdep_assert_held(&core->lock);

	return av1e_hfi_send_cmd_prop(core, HFI_PROP_DEBUG_CONFIG, dbg_config, 0);
}

int av1e_hfi_send_multi_payload(struct av1e_core *core, u32 cmd_prop, const void *payload,
				u32 sess_id)
{
	struct av1e_hfi_data *hfi = &core->hfi;
	int ret;

	lockdep_assert_held(&core->lock);

	ret = av1e_hfi_build_multi_payload(hfi, hfi->cmd_scratch, AV1E_HFI_SCRATCH_SIZE,
					   cmd_prop, payload, sess_id);
	if (!ret)
		ret = av1e_hfi_cmdq_write(core, hfi->cmd_scratch);
	if (ret)
		dev_err(core->dev, "send HFI 0x%08x failed %d\n", cmd_prop, ret);

	return ret;
}

int av1e_hfi_send_cmd_buffer(struct av1e_core *core, u32 buf_type, bool secure, u32 buf_addr,
			     u32 buf_size, u32 sess_id)
{
	struct av1e_hfi_data *hfi = &core->hfi;
	int ret;

	lockdep_assert_held(&core->lock);

	ret = av1e_hfi_build_cmd_buffer(hfi, hfi->cmd_scratch, AV1E_HFI_SCRATCH_SIZE, buf_type,
					secure, buf_addr, buf_size, sess_id);
	if (!ret)
		ret = av1e_hfi_cmdq_write(core, hfi->cmd_scratch);
	if (ret)
		dev_err(core->dev, "send HFI_CMD_BUFFER type %u failed %d\n", buf_type, ret);

	return ret;
}

int av1e_hfi_send_start_fence(struct av1e_core *core, u32 fence_id)
{
	struct av1e_hfi_data *hfi = &core->hfi;
	int ret;

	lockdep_assert_held(&core->lock);

	ret = av1e_hfi_build_start_fence(hfi, hfi->cmd_scratch, AV1E_HFI_SCRATCH_SIZE, fence_id);
	if (!ret)
		ret = av1e_hfi_cmdq_write(core, hfi->cmd_scratch);
	if (ret)
		dev_err(core->dev, "send start fence %u failed %d\n", fence_id, ret);

	return ret;
}

/*
 * End of a submission. The caller rings the doorbell once the close fence is
 * queued.
 */
int av1e_hfi_send_close_fence(struct av1e_core *core, u32 fence_id, u32 sync_id, u32 sync_flags)
{
	struct av1e_hfi_data *hfi = &core->hfi;
	int ret;

	lockdep_assert_held(&core->lock);

	ret = av1e_hfi_build_close_fence(hfi, hfi->cmd_scratch, AV1E_HFI_SCRATCH_SIZE, fence_id,
					 sync_id, sync_flags);
	if (!ret)
		ret = av1e_hfi_cmdq_write(core, hfi->cmd_scratch);
	if (ret)
		dev_err(core->dev, "send close fence %u failed %d\n", fence_id, ret);

	return ret;
}
