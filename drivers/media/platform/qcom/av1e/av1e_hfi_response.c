// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

/*
 * FW to host HFI handling.
 *
 * The SysInit responses are polled from the MsgQ before the interrupt is
 * enabled.
 *
 * The interrupt is read and cleared in the hard IRQ handler and handled in
 * the threaded handler.
 */

#include <linux/bitops.h>
#include <linux/iopoll.h>

#include "av1e_core.h"
#include "av1e_hfi_packet.h"
#include "av1e_hfi_queue.h"
#include "av1e_hfi_response.h"
#include "av1e_session.h"
#include "av1e_vpu_common.h"

/* MsgQ poll during SysInit */
#define AV1E_HFI_MSGQ_READ_SLEEP_US		40
#define AV1E_HFI_SYS_INIT_TIMEOUT_US		USEC_PER_SEC

/*
 * The firmware answers the SysInit packets in a fixed order: interface
 * version, codec caps, then CMD_INIT. A packet of another type is skipped,
 * one of these out of order is a protocol error.
 */
static int av1e_hfi_process_sys_init_resp(struct av1e_core *core, struct av1e_hfi_pkt *pkt,
					  u32 read_len)
{
	struct av1e_codec_caps caps;
	int ret;

	switch (pkt->packet.type) {
	case HFI_PROP_INTERFACE_VERSION:
	case HFI_PROP_CODEC_CAPS:
	case HFI_CMD_INIT:
		break;
	default:
		dev_warn(core->dev, "sys init: skipping packet 0x%08x\n", pkt->packet.type);
		return 0;
	}

	switch (core->hwl_state) {
	case AV1E_HWL_STATE_UNINIT:
		if (pkt->packet.type != HFI_PROP_INTERFACE_VERSION)
			break;
		ret = av1e_hfi_process_prop_intf_ver_resp(core, pkt, read_len, &core->intf_ver);
		if (ret)
			return ret;
		core->hwl_state = AV1E_HWL_STATE_INTF_VER;
		return 0;
	case AV1E_HWL_STATE_INTF_VER:
		if (pkt->packet.type != HFI_PROP_CODEC_CAPS)
			break;
		ret = av1e_hfi_process_prop_caps_resp(core, pkt, read_len, &caps);
		if (ret)
			return ret;
		/*
		 * Open instances read the caps without a lock, a boot after a
		 * reset keeps the ones of the first boot. The firmware image is
		 * the same, so are its caps.
		 */
		if (!core->caps.codec)
			core->caps = caps;
		core->hwl_state = AV1E_HWL_STATE_CODEC_CAPS;
		return 0;
	case AV1E_HWL_STATE_CODEC_CAPS:
		if (pkt->packet.type != HFI_CMD_INIT)
			break;
		ret = av1e_hfi_process_cmd_init_resp(core, pkt, read_len);
		if (ret)
			return ret;
		core->hwl_state = AV1E_HWL_STATE_INIT;
		return 0;
	default:
		break;
	}

	dev_err(core->dev, "unexpected sys init response 0x%08x in state %d\n",
		pkt->packet.type, core->hwl_state);

	return -EPROTO;
}

/* Read and handle one MsgQ packet: 0 once SysInit is done, -EAGAIN to poll on */
static int av1e_hfi_sys_init_step(struct av1e_core *core)
{
	struct av1e_hfi_pkt *pkt = (struct av1e_hfi_pkt *)core->hfi.msg_scratch;
	u32 read_len;
	int ret;

	ret = av1e_hfi_msgq_read(core, pkt, AV1E_HFI_SCRATCH_SIZE, &read_len);
	if (ret == -ENODATA)
		return -EAGAIN;
	if (ret) {
		dev_err(core->dev, "sys init: MsgQ read failed %d\n", ret);
		return ret;
	}

	ret = av1e_hfi_process_sys_init_resp(core, pkt, read_len);
	if (ret)
		return ret;

	return core->hwl_state == AV1E_HWL_STATE_INIT ? 0 : -EAGAIN;
}

/*
 * Poll the MsgQ until all SysInit responses are in. The IRQ is still disabled
 * at this point.
 */
int av1e_hfi_handle_sys_init_resp(struct av1e_core *core)
{
	int ret, err;

	ret = read_poll_timeout(av1e_hfi_sys_init_step, err, err != -EAGAIN,
				AV1E_HFI_MSGQ_READ_SLEEP_US, AV1E_HFI_SYS_INIT_TIMEOUT_US,
				false, core);
	if (ret) {
		dev_err(core->dev, "timeout waiting for sys init responses, state %d\n",
			core->hwl_state);
		return ret;
	}

	return err;
}

/* Drain the firmware debug queue into the kernel log */
int av1e_hfi_process_dbg_queue(struct av1e_core *core)
{
	struct av1e_hfi_debug_header *hdr = (void *)core->hfi.dbg_scratch;
	char *dbg_data = (char *)core->hfi.dbg_scratch;
	u32 read_len;
	int ret;

	/* Until the queue is empty, a failed boot may have logged before the level is set */
	for (;;) {
		/* One byte is kept for the NUL */
		ret = av1e_hfi_dbgq_read(core, hdr, AV1E_HFI_SCRATCH_SIZE - 1, &read_len);
		if (ret == -ENODATA)
			return 0;
		if (ret) {
			dev_err_ratelimited(core->dev, "DbgQ read failed %d\n", ret);
			return ret;
		}

		if (read_len < sizeof(*hdr)) {
			dev_err_ratelimited(core->dev, "debug packet too short %u\n", read_len);
			continue;
		}

		/* Null terminate at the length that was checked, not at hdr->size */
		dbg_data[read_len] = '\0';

		dev_dbg(core->dev, "FW_MSG:<0x%x:0x%x>: %s\n", read_len, hdr->debug_level,
			dbg_data + sizeof(*hdr));
	}

	return 0;
}

/* Drain the MsgQ and dispatch each packet */
void av1e_hfi_process_msg_queue(struct av1e_core *core)
{
	struct av1e_hfi_pkt *pkt = (struct av1e_hfi_pkt *)core->hfi.msg_scratch;
	u32 read_len;
	int ret;

	for (;;) {
		ret = av1e_hfi_msgq_read(core, pkt, AV1E_HFI_SCRATCH_SIZE, &read_len);
		if (ret == -ENODATA)
			break;
		if (ret) {
			dev_err(core->dev, "MsgQ read failed %d\n", ret);
			break;
		}

		/* A short packet would be parsed with the previous message's fields */
		if (pkt->header.size < sizeof(pkt->header) + sizeof(pkt->packet) ||
		    pkt->header.size > read_len) {
			dev_err_ratelimited(core->dev, "MsgQ: bad packet size %u, read %u\n",
					    pkt->header.size, read_len);
			continue;
		}

		/* The host only sends single-packet messages and expects the same back */
		if (pkt->header.num_packets != 1)
			dev_warn_ratelimited(core->dev, "MsgQ: %u packets, only the first is handled\n",
					     pkt->header.num_packets);

		av1e_session_process_msg_pkt(core, pkt);
	}
}

/*
 * Read and clear the VPU interrupt, record the event for the IRQ thread.
 */
irqreturn_t av1e_hfi_isr(int irq, void *data)
{
	struct av1e_core *core = data;
	u32 irq_bits;

	irq_bits = av1e_vpu_process_interrupt(core);
	if (!irq_bits)
		return IRQ_NONE;

	if (irq_bits & AV1E_VPU_IRQ_CMD_DONE)
		set_bit(AV1E_IRQ_EVT_CMD_DONE, &core->irq_events);
	if (irq_bits & AV1E_VPU_IRQ_EXCEPTION)
		set_bit(AV1E_IRQ_EVT_EXCEPTION, &core->irq_events);

	return IRQ_WAKE_THREAD;
}

/* IRQ thread, handles the events recorded by av1e_hfi_isr() */
irqreturn_t av1e_hfi_isr_handler(int irq, void *data)
{
	struct av1e_core *core = data;

	if (test_and_clear_bit(AV1E_IRQ_EVT_EXCEPTION, &core->irq_events)) {
		av1e_vpu_handle_sfr(core);
		av1e_hfi_process_dbg_queue(core);
		/* Does not take core->lock, which is held around disable_irq() */
		av1e_core_fatal(core, "FW exception");
		return IRQ_HANDLED;
	}

	if (test_and_clear_bit(AV1E_IRQ_EVT_CMD_DONE, &core->irq_events)) {
		av1e_session_process_fence(core);
		av1e_hfi_process_msg_queue(core);
		av1e_hfi_process_dbg_queue(core);
	}

	return IRQ_HANDLED;
}
