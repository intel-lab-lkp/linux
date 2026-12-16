// SPDX-License-Identifier: GPL-2.0-only
/* Copyright(c) 2020 Intel Corporation. All rights reserved. */
#include <linux/security.h>
#include <linux/debugfs.h>
#include <linux/ktime.h>
#include <linux/mutex.h>
#include <linux/unaligned.h>
#include <linux/list.h>
#include <linux/list_sort.h>
#include <cxlpci.h>
#include <cxlmem.h>
#include <cxl.h>

#include "core.h"
#include "trace.h"

static bool cxl_raw_allow_all;

/**
 * DOC: cxl mbox
 *
 * Core implementation of the CXL 2.0 Type-3 Memory Device Mailbox. The
 * implementation is used by the cxl_pci driver to initialize the device
 * and implement the cxl_mem.h IOCTL UAPI. It also implements the
 * backend of the cxl_pmem_ctl() transport for LIBNVDIMM.
 */

#define cxl_for_each_cmd(cmd)                                                  \
	for ((cmd) = &cxl_mem_commands[0];                                     \
	     ((cmd) - cxl_mem_commands) < ARRAY_SIZE(cxl_mem_commands); (cmd)++)

#define CXL_CMD(_id, sin, sout, _flags)                                        \
	[CXL_MEM_COMMAND_ID_##_id] = {                                         \
	.info =	{                                                              \
			.id = CXL_MEM_COMMAND_ID_##_id,                        \
			.size_in = sin,                                        \
			.size_out = sout,                                      \
		},                                                             \
	.opcode = CXL_MBOX_OP_##_id,                                           \
	.flags = _flags,                                                       \
	}

#define CXL_VARIABLE_PAYLOAD	~0U
/*
 * This table defines the supported mailbox commands for the driver. This table
 * is made up of a UAPI structure. Non-negative values as parameters in the
 * table will be validated against the user's input. For example, if size_in is
 * 0, and the user passed in 1, it is an error.
 */
static struct cxl_mem_command cxl_mem_commands[CXL_MEM_COMMAND_ID_MAX] = {
	CXL_CMD(IDENTIFY, 0, 0x43, CXL_CMD_FLAG_FORCE_ENABLE),
#ifdef CONFIG_CXL_MEM_RAW_COMMANDS
	CXL_CMD(RAW, CXL_VARIABLE_PAYLOAD, CXL_VARIABLE_PAYLOAD, 0),
#endif
	CXL_CMD(GET_SUPPORTED_LOGS, 0, CXL_VARIABLE_PAYLOAD, CXL_CMD_FLAG_FORCE_ENABLE),
	CXL_CMD(GET_FW_INFO, 0, 0x50, 0),
	CXL_CMD(GET_PARTITION_INFO, 0, 0x20, 0),
	CXL_CMD(GET_LSA, 0x8, CXL_VARIABLE_PAYLOAD, 0),
	CXL_CMD(GET_HEALTH_INFO, 0, 0x12, 0),
	CXL_CMD(GET_LOG, 0x18, CXL_VARIABLE_PAYLOAD, CXL_CMD_FLAG_FORCE_ENABLE),
	CXL_CMD(GET_LOG_CAPS, 0x10, 0x4, 0),
	CXL_CMD(CLEAR_LOG, 0x10, 0, 0),
	CXL_CMD(GET_SUP_LOG_SUBLIST, 0x2, CXL_VARIABLE_PAYLOAD, 0),
	CXL_CMD(SET_PARTITION_INFO, 0x0a, 0, 0),
	CXL_CMD(SET_LSA, CXL_VARIABLE_PAYLOAD, 0, 0),
	CXL_CMD(GET_ALERT_CONFIG, 0, 0x10, 0),
	CXL_CMD(SET_ALERT_CONFIG, 0xc, 0, 0),
	CXL_CMD(GET_SHUTDOWN_STATE, 0, 0x1, 0),
	CXL_CMD(SET_SHUTDOWN_STATE, 0x1, 0, 0),
	CXL_CMD(GET_SCAN_MEDIA_CAPS, 0x10, 0x4, 0),
	CXL_CMD(GET_TIMESTAMP, 0, 0x8, 0),
};

/*
 * Commands that RAW doesn't permit. The rationale for each:
 *
 * CXL_MBOX_OP_ACTIVATE_FW: Firmware activation requires adjustment /
 * coordination of transaction timeout values at the root bridge level.
 *
 * CXL_MBOX_OP_SET_PARTITION_INFO: The device memory map may change live
 * and needs to be coordinated with HDM updates.
 *
 * CXL_MBOX_OP_SET_LSA: The label storage area may be cached by the
 * driver and any writes from userspace invalidates those contents.
 *
 * CXL_MBOX_OP_SET_SHUTDOWN_STATE: Set shutdown state assumes no writes
 * to the device after it is marked clean, userspace can not make that
 * assertion.
 *
 * CXL_MBOX_OP_[GET_]SCAN_MEDIA: The kernel provides a native error list that
 * is kept up to date with patrol notifications and error management.
 *
 * CXL_MBOX_OP_[GET_,INJECT_,CLEAR_]POISON: These commands require kernel
 * driver orchestration for safety.
 *
 * CXL_MBOX_OP_[GET_SUPPORTED_FEATURES,GET_FEATURE,SET_FEATURE]: Features are
 * accessed through the fwctl ABI, which applies scope-based access control.
 * The RAW path would bypass those checks, so it is not permitted here.
 */
static u16 cxl_disabled_raw_commands[] = {
	CXL_MBOX_OP_ACTIVATE_FW,
	CXL_MBOX_OP_SET_PARTITION_INFO,
	CXL_MBOX_OP_SET_LSA,
	CXL_MBOX_OP_SET_SHUTDOWN_STATE,
	CXL_MBOX_OP_SCAN_MEDIA,
	CXL_MBOX_OP_GET_SCAN_MEDIA,
	CXL_MBOX_OP_GET_POISON,
	CXL_MBOX_OP_INJECT_POISON,
	CXL_MBOX_OP_CLEAR_POISON,
	CXL_MBOX_OP_GET_SUPPORTED_FEATURES,
	CXL_MBOX_OP_GET_FEATURE,
	CXL_MBOX_OP_SET_FEATURE,
	CXL_MBOX_OP_ADD_DC_RESPONSE,
	CXL_MBOX_OP_RELEASE_DC,
};

/*
 * Command sets that RAW doesn't permit. All opcodes in this set are
 * disabled because they pass plain text security payloads over the
 * user/kernel boundary. This functionality is intended to be wrapped
 * behind the keys ABI which allows for encrypted payloads in the UAPI
 */
static u8 security_command_sets[] = {
	0x44, /* Sanitize */
	0x45, /* Persistent Memory Data-at-rest Security */
	0x46, /* Security Passthrough */
};

static bool cxl_is_security_command(u16 opcode)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(security_command_sets); i++)
		if (security_command_sets[i] == (opcode >> 8))
			return true;
	return false;
}

static void cxl_set_security_cmd_enabled(struct cxl_security_state *security,
					 u16 opcode)
{
	switch (opcode) {
	case CXL_MBOX_OP_SANITIZE:
		set_bit(CXL_SEC_ENABLED_SANITIZE, security->enabled_cmds);
		break;
	case CXL_MBOX_OP_SECURE_ERASE:
		set_bit(CXL_SEC_ENABLED_SECURE_ERASE,
			security->enabled_cmds);
		break;
	case CXL_MBOX_OP_GET_SECURITY_STATE:
		set_bit(CXL_SEC_ENABLED_GET_SECURITY_STATE,
			security->enabled_cmds);
		break;
	case CXL_MBOX_OP_SET_PASSPHRASE:
		set_bit(CXL_SEC_ENABLED_SET_PASSPHRASE,
			security->enabled_cmds);
		break;
	case CXL_MBOX_OP_DISABLE_PASSPHRASE:
		set_bit(CXL_SEC_ENABLED_DISABLE_PASSPHRASE,
			security->enabled_cmds);
		break;
	case CXL_MBOX_OP_UNLOCK:
		set_bit(CXL_SEC_ENABLED_UNLOCK, security->enabled_cmds);
		break;
	case CXL_MBOX_OP_FREEZE_SECURITY:
		set_bit(CXL_SEC_ENABLED_FREEZE_SECURITY,
			security->enabled_cmds);
		break;
	case CXL_MBOX_OP_PASSPHRASE_SECURE_ERASE:
		set_bit(CXL_SEC_ENABLED_PASSPHRASE_SECURE_ERASE,
			security->enabled_cmds);
		break;
	default:
		break;
	}
}

static bool cxl_is_dcd_command(u16 opcode)
{
#define CXL_MBOX_OP_DCD_CMDS 0x48

	return (opcode >> 8) == CXL_MBOX_OP_DCD_CMDS;
}

static void cxl_set_dcd_cmd_enabled(u16 opcode, unsigned long *cmd_mask)
{
	switch (opcode) {
	case CXL_MBOX_OP_GET_DC_CONFIG:
		set_bit(CXL_DCD_ENABLED_GET_CONFIG, cmd_mask);
		break;
	case CXL_MBOX_OP_GET_DC_EXTENT_LIST:
		set_bit(CXL_DCD_ENABLED_GET_EXTENT_LIST, cmd_mask);
		break;
	case CXL_MBOX_OP_ADD_DC_RESPONSE:
		set_bit(CXL_DCD_ENABLED_ADD_RESPONSE, cmd_mask);
		break;
	case CXL_MBOX_OP_RELEASE_DC:
		set_bit(CXL_DCD_ENABLED_RELEASE, cmd_mask);
		break;
	default:
		break;
	}
}

static bool cxl_is_poison_command(u16 opcode)
{
#define CXL_MBOX_OP_POISON_CMDS 0x43

	if ((opcode >> 8) == CXL_MBOX_OP_POISON_CMDS)
		return true;

	return false;
}

static void cxl_set_poison_cmd_enabled(struct cxl_poison_state *poison,
				       u16 opcode)
{
	switch (opcode) {
	case CXL_MBOX_OP_GET_POISON:
		set_bit(CXL_POISON_ENABLED_LIST, poison->enabled_cmds);
		break;
	case CXL_MBOX_OP_INJECT_POISON:
		set_bit(CXL_POISON_ENABLED_INJECT, poison->enabled_cmds);
		break;
	case CXL_MBOX_OP_CLEAR_POISON:
		set_bit(CXL_POISON_ENABLED_CLEAR, poison->enabled_cmds);
		break;
	case CXL_MBOX_OP_GET_SCAN_MEDIA_CAPS:
		set_bit(CXL_POISON_ENABLED_SCAN_CAPS, poison->enabled_cmds);
		break;
	case CXL_MBOX_OP_SCAN_MEDIA:
		set_bit(CXL_POISON_ENABLED_SCAN_MEDIA, poison->enabled_cmds);
		break;
	case CXL_MBOX_OP_GET_SCAN_MEDIA:
		set_bit(CXL_POISON_ENABLED_SCAN_RESULTS, poison->enabled_cmds);
		break;
	default:
		break;
	}
}

static struct cxl_mem_command *cxl_mem_find_command(u16 opcode)
{
	struct cxl_mem_command *c;

	cxl_for_each_cmd(c)
		if (c->opcode == opcode)
			return c;

	return NULL;
}

static const char *cxl_mem_opcode_to_name(u16 opcode)
{
	struct cxl_mem_command *c;

	c = cxl_mem_find_command(opcode);
	if (!c)
		return NULL;

	return cxl_command_names[c->info.id].name;
}

/**
 * cxl_internal_send_cmd() - Kernel internal interface to send a mailbox command
 * @cxl_mbox: CXL mailbox context
 * @mbox_cmd: initialized command to execute
 *
 * Context: Any context.
 * Return:
 *  * %>=0	- Number of bytes returned in @out.
 *  * %-E2BIG	- Payload is too large for hardware.
 *  * %-EBUSY	- Couldn't acquire exclusive mailbox access.
 *  * %-EFAULT	- Hardware error occurred.
 *  * %-ENXIO	- Command completed, but device reported an error.
 *  * %-EIO	- Unexpected output size.
 *
 * Mailbox commands may execute successfully yet the device itself reported an
 * error. While this distinction can be useful for commands from userspace, the
 * kernel will only be able to use results when both are successful.
 */
int cxl_internal_send_cmd(struct cxl_mailbox *cxl_mbox,
			  struct cxl_mbox_cmd *mbox_cmd)
{
	size_t out_size, min_out;
	int rc;

	if (mbox_cmd->size_in > cxl_mbox->payload_size ||
	    mbox_cmd->size_out > cxl_mbox->payload_size)
		return -E2BIG;

	out_size = mbox_cmd->size_out;
	min_out = mbox_cmd->min_out;
	rc = cxl_mbox->mbox_send(cxl_mbox, mbox_cmd);
	/*
	 * EIO is reserved for a payload size mismatch and mbox_send()
	 * may not return this error.
	 */
	if (WARN_ONCE(rc == -EIO, "Bad return code: -EIO"))
		return -ENXIO;
	if (rc)
		return rc;

	if (mbox_cmd->return_code != CXL_MBOX_CMD_RC_SUCCESS &&
	    mbox_cmd->return_code != CXL_MBOX_CMD_RC_BACKGROUND)
		return cxl_mbox_cmd_rc2errno(mbox_cmd);

	if (!out_size)
		return 0;

	/*
	 * Variable sized output needs to at least satisfy the caller's
	 * minimum if not the fully requested size.
	 */
	if (min_out == 0)
		min_out = out_size;

	if (mbox_cmd->size_out < min_out)
		return -EIO;
	return 0;
}
EXPORT_SYMBOL_NS_GPL(cxl_internal_send_cmd, "CXL");

static bool cxl_mem_raw_command_allowed(u16 opcode)
{
	int i;

	if (!IS_ENABLED(CONFIG_CXL_MEM_RAW_COMMANDS))
		return false;

	if (security_locked_down(LOCKDOWN_PCI_ACCESS))
		return false;

	if (cxl_raw_allow_all)
		return true;

	if (cxl_is_security_command(opcode))
		return false;

	for (i = 0; i < ARRAY_SIZE(cxl_disabled_raw_commands); i++)
		if (cxl_disabled_raw_commands[i] == opcode)
			return false;

	return true;
}

/**
 * cxl_payload_from_user_allowed() - Check contents of in_payload.
 * @opcode: The mailbox command opcode.
 * @payload_in: Pointer to the input payload passed in from user space.
 * @in_size: Size of @payload_in in bytes.
 *
 * Return:
 *  * true	- payload_in passes check for @opcode.
 *  * false	- payload_in contains invalid or unsupported values.
 *
 * The driver may inspect payload contents before sending a mailbox
 * command from user space to the device. The intent is to reject
 * commands with input payloads that are known to be unsafe. This
 * check is not intended to replace the users careful selection of
 * mailbox command parameters and makes no guarantee that the user
 * command will succeed, nor that it is appropriate.
 *
 * The specific checks are determined by the opcode.
 */
static bool cxl_payload_from_user_allowed(u16 opcode, void *payload_in,
					  size_t in_size)
{
	switch (opcode) {
	case CXL_MBOX_OP_SET_PARTITION_INFO: {
		struct cxl_mbox_set_partition_info *pi = payload_in;

		if (in_size < sizeof(*pi))
			return false;
		if (pi->flags & CXL_SET_PARTITION_IMMEDIATE_FLAG)
			return false;
		break;
	}
	case CXL_MBOX_OP_CLEAR_LOG: {
		const uuid_t *uuid = (uuid_t *)payload_in;

		if (in_size < sizeof(uuid_t))
			return false;
		/*
		 * Restrict the ‘Clear log’ action to only apply to
		 * Vendor debug logs.
		 */
		return uuid_equal(uuid, &DEFINE_CXL_VENDOR_DEBUG_UUID);
	}
	default:
		break;
	}
	return true;
}

static int cxl_mbox_cmd_ctor(struct cxl_mbox_cmd *mbox_cmd,
			     struct cxl_mailbox *cxl_mbox, u16 opcode,
			     size_t in_size, size_t out_size, u64 in_payload)
{
	*mbox_cmd = (struct cxl_mbox_cmd) {
		.opcode = opcode,
		.size_in = in_size,
	};

	if (in_size) {
		mbox_cmd->payload_in = vmemdup_user(u64_to_user_ptr(in_payload),
						    in_size);
		if (IS_ERR(mbox_cmd->payload_in))
			return PTR_ERR(mbox_cmd->payload_in);

		if (!cxl_payload_from_user_allowed(opcode, mbox_cmd->payload_in,
						  in_size)) {
			dev_dbg(cxl_mbox->host, "%s: input payload not allowed\n",
				cxl_mem_opcode_to_name(opcode));
			kvfree(mbox_cmd->payload_in);
			return -EBUSY;
		}
	}

	mbox_cmd->size_out = min_t(size_t, out_size, cxl_mbox->payload_size);

	if (mbox_cmd->size_out) {
		mbox_cmd->payload_out = kvzalloc(mbox_cmd->size_out, GFP_KERNEL);
		if (!mbox_cmd->payload_out) {
			kvfree(mbox_cmd->payload_in);
			return -ENOMEM;
		}
	}
	return 0;
}

static void cxl_mbox_cmd_dtor(struct cxl_mbox_cmd *mbox)
{
	kvfree(mbox->payload_in);
	kvfree(mbox->payload_out);
}

static int cxl_to_mem_cmd_raw(struct cxl_mem_command *mem_cmd,
			      const struct cxl_send_command *send_cmd,
			      struct cxl_mailbox *cxl_mbox)
{
	if (send_cmd->raw.rsvd)
		return -EINVAL;

	/*
	 * Unlike supported commands, the output size of RAW commands
	 * gets passed along without further checking, so it must be
	 * validated here.
	 */
	if (send_cmd->out.size > cxl_mbox->payload_size)
		return -EINVAL;

	if (!cxl_mem_raw_command_allowed(send_cmd->raw.opcode))
		return -EPERM;

	dev_WARN_ONCE(cxl_mbox->host, true, "raw command path used\n");

	*mem_cmd = (struct cxl_mem_command) {
		.info = {
			.id = CXL_MEM_COMMAND_ID_RAW,
			.size_in = send_cmd->in.size,
			.size_out = send_cmd->out.size,
		},
		.opcode = send_cmd->raw.opcode
	};

	return 0;
}

static int cxl_to_mem_cmd(struct cxl_mem_command *mem_cmd,
			  const struct cxl_send_command *send_cmd,
			  struct cxl_mailbox *cxl_mbox)
{
	struct cxl_mem_command *c = &cxl_mem_commands[send_cmd->id];
	const struct cxl_command_info *info = &c->info;

	if (send_cmd->flags & ~CXL_MEM_COMMAND_FLAG_MASK)
		return -EINVAL;

	if (send_cmd->rsvd)
		return -EINVAL;

	if (send_cmd->in.rsvd || send_cmd->out.rsvd)
		return -EINVAL;

	/* Check that the command is enabled for hardware */
	if (!test_bit(info->id, cxl_mbox->enabled_cmds))
		return -ENOTTY;

	/* Check that the command is not claimed for exclusive kernel use */
	if (test_bit(info->id, cxl_mbox->exclusive_cmds))
		return -EBUSY;

	/* Check the input buffer is the expected size */
	if ((info->size_in != CXL_VARIABLE_PAYLOAD) &&
	    (info->size_in != send_cmd->in.size))
		return -ENOMEM;

	/* Check the output buffer is at least large enough */
	if ((info->size_out != CXL_VARIABLE_PAYLOAD) &&
	    (send_cmd->out.size < info->size_out))
		return -ENOMEM;

	*mem_cmd = (struct cxl_mem_command) {
		.info = {
			.id = info->id,
			.flags = info->flags,
			.size_in = send_cmd->in.size,
			.size_out = send_cmd->out.size,
		},
		.opcode = c->opcode
	};

	return 0;
}

/**
 * cxl_validate_cmd_from_user() - Check fields for CXL_MEM_SEND_COMMAND.
 * @mbox_cmd: Sanitized and populated &struct cxl_mbox_cmd.
 * @cxl_mbox: CXL mailbox context
 * @send_cmd: &struct cxl_send_command copied in from userspace.
 *
 * Return:
 *  * %0	- @out_cmd is ready to send.
 *  * %-ENOTTY	- Invalid command specified.
 *  * %-EINVAL	- Reserved fields or invalid values were used.
 *  * %-ENOMEM	- Input or output buffer wasn't sized properly.
 *  * %-EPERM	- Attempted to use a protected command.
 *  * %-EBUSY	- Kernel has claimed exclusive access to this opcode
 *
 * The result of this command is a fully validated command in @mbox_cmd that is
 * safe to send to the hardware.
 */
static int cxl_validate_cmd_from_user(struct cxl_mbox_cmd *mbox_cmd,
				      struct cxl_mailbox *cxl_mbox,
				      const struct cxl_send_command *send_cmd)
{
	struct cxl_mem_command mem_cmd;
	int rc;

	if (send_cmd->id == 0 || send_cmd->id >= CXL_MEM_COMMAND_ID_MAX)
		return -ENOTTY;

	/*
	 * The user can never specify an input payload larger than what hardware
	 * supports, but output can be arbitrarily large (simply write out as
	 * much data as the hardware provides).
	 */
	if (send_cmd->in.size > cxl_mbox->payload_size)
		return -EINVAL;

	/* Sanitize and construct a cxl_mem_command */
	if (send_cmd->id == CXL_MEM_COMMAND_ID_RAW)
		rc = cxl_to_mem_cmd_raw(&mem_cmd, send_cmd, cxl_mbox);
	else
		rc = cxl_to_mem_cmd(&mem_cmd, send_cmd, cxl_mbox);

	if (rc)
		return rc;

	/* Sanitize and construct a cxl_mbox_cmd */
	return cxl_mbox_cmd_ctor(mbox_cmd, cxl_mbox, mem_cmd.opcode,
				 mem_cmd.info.size_in, mem_cmd.info.size_out,
				 send_cmd->in.payload);
}

int cxl_query_cmd(struct cxl_mailbox *cxl_mbox,
		  struct cxl_mem_query_commands __user *q)
{
	struct device *dev = cxl_mbox->host;
	struct cxl_mem_command *cmd;
	u32 n_commands;
	int j = 0;

	dev_dbg(dev, "Query IOCTL\n");

	if (get_user(n_commands, &q->n_commands))
		return -EFAULT;

	/* returns the total number if 0 elements are requested. */
	if (n_commands == 0)
		return put_user(ARRAY_SIZE(cxl_mem_commands), &q->n_commands);

	/*
	 * otherwise, return min(n_commands, total commands) cxl_command_info
	 * structures.
	 */
	cxl_for_each_cmd(cmd) {
		struct cxl_command_info info = cmd->info;

		if (test_bit(info.id, cxl_mbox->enabled_cmds))
			info.flags |= CXL_MEM_COMMAND_FLAG_ENABLED;
		if (test_bit(info.id, cxl_mbox->exclusive_cmds))
			info.flags |= CXL_MEM_COMMAND_FLAG_EXCLUSIVE;

		if (copy_to_user(&q->commands[j++], &info, sizeof(info)))
			return -EFAULT;

		if (j == n_commands)
			break;
	}

	return 0;
}

/**
 * handle_mailbox_cmd_from_user() - Dispatch a mailbox command for userspace.
 * @cxl_mbox: The mailbox context for the operation.
 * @mbox_cmd: The validated mailbox command.
 * @out_payload: Pointer to userspace's output payload.
 * @size_out: (Input) Max payload size to copy out.
 *            (Output) Payload size hardware generated.
 * @retval: Hardware generated return code from the operation.
 *
 * Return:
 *  * %0	- Mailbox transaction succeeded. This implies the mailbox
 *		  protocol completed successfully not that the operation itself
 *		  was successful.
 *  * %-ENOMEM  - Couldn't allocate a bounce buffer.
 *  * %-EFAULT	- Something happened with copy_to/from_user.
 *  * %-EINTR	- Mailbox acquisition interrupted.
 *  * %-EXXX	- Transaction level failures.
 *
 * Dispatches a mailbox command on behalf of a userspace request.
 * The output payload is copied to userspace.
 *
 * See cxl_send_cmd().
 */
static int handle_mailbox_cmd_from_user(struct cxl_mailbox *cxl_mbox,
					struct cxl_mbox_cmd *mbox_cmd,
					u64 out_payload, s32 *size_out,
					u32 *retval)
{
	struct device *dev = cxl_mbox->host;
	int rc;

	dev_dbg(dev,
		"Submitting %s command for user\n"
		"\topcode: %x\n"
		"\tsize: %zx\n",
		cxl_mem_opcode_to_name(mbox_cmd->opcode),
		mbox_cmd->opcode, mbox_cmd->size_in);

	rc = cxl_mbox->mbox_send(cxl_mbox, mbox_cmd);
	if (rc)
		goto out;

	/*
	 * @size_out contains the max size that's allowed to be written back out
	 * to userspace. While the payload may have written more output than
	 * this it will have to be ignored.
	 */
	if (mbox_cmd->size_out) {
		dev_WARN_ONCE(dev, mbox_cmd->size_out > *size_out,
			      "Invalid return size\n");
		if (copy_to_user(u64_to_user_ptr(out_payload),
				 mbox_cmd->payload_out, mbox_cmd->size_out)) {
			rc = -EFAULT;
			goto out;
		}
	}

	*size_out = mbox_cmd->size_out;
	*retval = mbox_cmd->return_code;

out:
	cxl_mbox_cmd_dtor(mbox_cmd);
	return rc;
}

int cxl_send_cmd(struct cxl_mailbox *cxl_mbox, struct cxl_send_command __user *s)
{
	struct device *dev = cxl_mbox->host;
	struct cxl_send_command send;
	struct cxl_mbox_cmd mbox_cmd;
	int rc;

	dev_dbg(dev, "Send IOCTL\n");

	if (copy_from_user(&send, s, sizeof(send)))
		return -EFAULT;

	rc = cxl_validate_cmd_from_user(&mbox_cmd, cxl_mbox, &send);
	if (rc)
		return rc;

	rc = handle_mailbox_cmd_from_user(cxl_mbox, &mbox_cmd, send.out.payload,
					  &send.out.size, &send.retval);
	if (rc)
		return rc;

	if (copy_to_user(s, &send, sizeof(send)))
		return -EFAULT;

	return 0;
}

static int cxl_xfer_log(struct cxl_memdev_state *mds, uuid_t *uuid,
			u32 *size, u8 *out)
{
	struct cxl_mailbox *cxl_mbox = &mds->cxlds.cxl_mbox;
	u32 remaining = *size;
	u32 offset = 0;

	while (remaining) {
		u32 xfer_size = min_t(u32, remaining, cxl_mbox->payload_size);
		struct cxl_mbox_cmd mbox_cmd;
		struct cxl_mbox_get_log log;
		int rc;

		log = (struct cxl_mbox_get_log) {
			.uuid = *uuid,
			.offset = cpu_to_le32(offset),
			.length = cpu_to_le32(xfer_size),
		};

		mbox_cmd = (struct cxl_mbox_cmd) {
			.opcode = CXL_MBOX_OP_GET_LOG,
			.size_in = sizeof(log),
			.payload_in = &log,
			.size_out = xfer_size,
			.payload_out = out,
		};

		rc = cxl_internal_send_cmd(cxl_mbox, &mbox_cmd);

		/*
		 * The output payload length that indicates the number
		 * of valid bytes can be smaller than the Log buffer
		 * size.
		 */
		if (rc == -EIO && mbox_cmd.size_out < xfer_size) {
			offset += mbox_cmd.size_out;
			break;
		}

		if (rc < 0)
			return rc;

		out += xfer_size;
		remaining -= xfer_size;
		offset += xfer_size;
	}

	*size = offset;

	return 0;
}

static int check_features_opcodes(u16 opcode, int *ro_cmds, int *wr_cmds)
{
	switch (opcode) {
	case CXL_MBOX_OP_GET_SUPPORTED_FEATURES:
	case CXL_MBOX_OP_GET_FEATURE:
		(*ro_cmds)++;
		return 1;
	case CXL_MBOX_OP_SET_FEATURE:
		(*wr_cmds)++;
		return 1;
	default:
		return 0;
	}
}

/* 'Get Supported Features' and 'Get Feature' */
#define MAX_FEATURES_READ_CMDS	2
static void set_features_cap(struct cxl_mailbox *cxl_mbox,
			     int ro_cmds, int wr_cmds)
{
	/* Setting up Features capability while walking the CEL */
	if (ro_cmds == MAX_FEATURES_READ_CMDS) {
		if (wr_cmds)
			cxl_mbox->feat_cap = CXL_FEATURES_RW;
		else
			cxl_mbox->feat_cap = CXL_FEATURES_RO;
	}
}

/**
 * cxl_walk_cel() - Walk through the Command Effects Log.
 * @mds: The driver data for the operation
 * @size: Length of the Command Effects Log.
 * @cel: CEL
 *
 * Iterate over each entry in the CEL and determine if the driver supports the
 * command. If so, the command is enabled for the device and can be used later.
 */
static void cxl_walk_cel(struct cxl_memdev_state *mds, size_t size, u8 *cel)
{
	struct cxl_mailbox *cxl_mbox = &mds->cxlds.cxl_mbox;
	struct cxl_cel_entry *cel_entry;
	const int cel_entries = size / sizeof(*cel_entry);
	DECLARE_BITMAP(dcd_cmds, CXL_DCD_ENABLED_MAX) = {};
	struct device *dev = mds->cxlds.dev;
	int i, ro_cmds = 0, wr_cmds = 0;

	cel_entry = (struct cxl_cel_entry *) cel;

	for (i = 0; i < cel_entries; i++) {
		u16 opcode = le16_to_cpu(cel_entry[i].opcode);
		struct cxl_mem_command *cmd = cxl_mem_find_command(opcode);
		int enabled = 0;

		if (cmd) {
			set_bit(cmd->info.id, cxl_mbox->enabled_cmds);
			enabled++;
		}

		enabled += check_features_opcodes(opcode, &ro_cmds,
						  &wr_cmds);

		if (cxl_is_poison_command(opcode)) {
			cxl_set_poison_cmd_enabled(&mds->poison, opcode);
			enabled++;
		}

		if (cxl_is_security_command(opcode)) {
			cxl_set_security_cmd_enabled(&mds->security, opcode);
			enabled++;
		}

		if (cxl_is_dcd_command(opcode)) {
			cxl_set_dcd_cmd_enabled(opcode, dcd_cmds);
			enabled++;
		}

		dev_dbg(dev, "Opcode 0x%04x %s\n", opcode,
			enabled ? "enabled" : "unsupported by driver");
	}

	set_features_cap(cxl_mbox, ro_cmds, wr_cmds);
	/*
	 * Disabled until event handling implemented.
	 */
	if (bitmap_full(dcd_cmds, CXL_DCD_ENABLED_MAX))
		dev_dbg(dev, "Device supports DCD; capability disabled\n");
	mds->dcd_supported = false;
}

static struct cxl_mbox_get_supported_logs *cxl_get_gsl(struct cxl_memdev_state *mds)
{
	struct cxl_mailbox *cxl_mbox = &mds->cxlds.cxl_mbox;
	struct cxl_mbox_get_supported_logs *ret;
	struct cxl_mbox_cmd mbox_cmd;
	int rc;

	ret = kvmalloc(cxl_mbox->payload_size, GFP_KERNEL);
	if (!ret)
		return ERR_PTR(-ENOMEM);

	mbox_cmd = (struct cxl_mbox_cmd) {
		.opcode = CXL_MBOX_OP_GET_SUPPORTED_LOGS,
		.size_out = cxl_mbox->payload_size,
		.payload_out = ret,
		/* At least the record number field must be valid */
		.min_out = 2,
	};
	rc = cxl_internal_send_cmd(cxl_mbox, &mbox_cmd);
	if (rc < 0) {
		kvfree(ret);
		return ERR_PTR(rc);
	}


	return ret;
}

enum {
	CEL_UUID,
	VENDOR_DEBUG_UUID,
};

/* See CXL 2.0 Table 170. Get Log Input Payload */
static const uuid_t log_uuid[] = {
	[CEL_UUID] = DEFINE_CXL_CEL_UUID,
	[VENDOR_DEBUG_UUID] = DEFINE_CXL_VENDOR_DEBUG_UUID,
};

/**
 * cxl_enumerate_cmds() - Enumerate commands for a device.
 * @mds: The driver data for the operation
 *
 * Returns 0 if enumerate completed successfully.
 *
 * CXL devices have optional support for certain commands. This function will
 * determine the set of supported commands for the hardware and update the
 * enabled_cmds bitmap in the @mds.
 */
int cxl_enumerate_cmds(struct cxl_memdev_state *mds)
{
	struct cxl_mailbox *cxl_mbox = &mds->cxlds.cxl_mbox;
	struct cxl_mbox_get_supported_logs *gsl;
	struct device *dev = mds->cxlds.dev;
	struct cxl_mem_command *cmd;
	int i, rc;

	gsl = cxl_get_gsl(mds);
	if (IS_ERR(gsl))
		return PTR_ERR(gsl);

	rc = -ENOENT;
	for (i = 0; i < le16_to_cpu(gsl->entries); i++) {
		u32 size = le32_to_cpu(gsl->entry[i].size);
		uuid_t uuid = gsl->entry[i].uuid;
		u8 *log;

		dev_dbg(dev, "Found LOG type %pU of size %d", &uuid, size);

		if (!uuid_equal(&uuid, &log_uuid[CEL_UUID]))
			continue;

		log = kvmalloc(size, GFP_KERNEL);
		if (!log) {
			rc = -ENOMEM;
			goto out;
		}

		rc = cxl_xfer_log(mds, &uuid, &size, log);
		if (rc) {
			kvfree(log);
			goto out;
		}

		cxl_walk_cel(mds, size, log);
		kvfree(log);

		/* In case CEL was bogus, enable some default commands. */
		cxl_for_each_cmd(cmd)
			if (cmd->flags & CXL_CMD_FLAG_FORCE_ENABLE)
				set_bit(cmd->info.id, cxl_mbox->enabled_cmds);

		/* Found the required CEL */
		rc = 0;
	}
out:
	kvfree(gsl);
	return rc;
}
EXPORT_SYMBOL_NS_GPL(cxl_enumerate_cmds, "CXL");

void cxl_event_trace_record(struct cxl_memdev *cxlmd,
			    enum cxl_event_log_type type,
			    enum cxl_event_type event_type,
			    const uuid_t *uuid, union cxl_event *evt)
{
	if (event_type == CXL_CPER_EVENT_MEM_MODULE) {
		trace_cxl_memory_module(cxlmd, type, &evt->mem_module);
		return;
	}
	if (event_type == CXL_CPER_EVENT_GENERIC) {
		trace_cxl_generic_event(cxlmd, type, uuid, &evt->generic);
		return;
	}
	if (event_type == CXL_CPER_EVENT_MEM_SPARING) {
		trace_cxl_memory_sparing(cxlmd, type, &evt->mem_sparing);
		return;
	}

	if (trace_cxl_general_media_enabled() || trace_cxl_dram_enabled()) {
		u64 dpa, hpa = ULLONG_MAX, hpa_alias = ULLONG_MAX;
		struct cxl_region *cxlr;

		/*
		 * These trace points are annotated with HPA and region
		 * translations. Take topology mutation locks and lookup
		 * { HPA, REGION } from { DPA, MEMDEV } in the event record.
		 */
		guard(device)(&cxlmd->dev);
		guard(rwsem_read)(&cxl_rwsem.region);
		guard(rwsem_read)(&cxl_rwsem.dpa);

		dpa = le64_to_cpu(evt->media_hdr.phys_addr) & CXL_DPA_MASK;
		cxlr = cxl_dpa_to_region(cxlmd, dpa, NULL);
		if (cxlr) {
			u64 cache_size = cxlr->params.cache_size;

			hpa = cxl_dpa_to_hpa(cxlr, cxlmd, dpa);
			if (cache_size)
				hpa_alias = hpa - cache_size;
		}

		if (event_type == CXL_CPER_EVENT_GEN_MEDIA) {
			if (cxl_store_rec_gen_media((struct cxl_memdev *)cxlmd, evt))
				dev_dbg(&cxlmd->dev, "CXL store rec_gen_media failed\n");

			if (evt->gen_media.media_hdr.descriptor &
			    CXL_GMER_EVT_DESC_THRESHOLD_EVENT)
				WARN_ON_ONCE((evt->gen_media.media_hdr.type ==
					      CXL_GMER_MEM_EVT_TYPE_AP_CME_COUNTER_EXPIRE) &&
					     !get_unaligned_le24(evt->gen_media.cme_count));
			else
				WARN_ON_ONCE(evt->gen_media.media_hdr.type ==
					     CXL_GMER_MEM_EVT_TYPE_AP_CME_COUNTER_EXPIRE);

			trace_cxl_general_media(cxlmd, type, cxlr, hpa,
						hpa_alias, &evt->gen_media);
		} else if (event_type == CXL_CPER_EVENT_DRAM) {
			if (cxl_store_rec_dram((struct cxl_memdev *)cxlmd, evt))
				dev_dbg(&cxlmd->dev, "CXL store rec_dram failed\n");

			if (evt->dram.media_hdr.descriptor &
			    CXL_GMER_EVT_DESC_THRESHOLD_EVENT)
				WARN_ON_ONCE((evt->dram.media_hdr.type ==
					      CXL_DER_MEM_EVT_TYPE_AP_CME_COUNTER_EXPIRE) &&
					     !get_unaligned_le24(evt->dram.cvme_count));
			else
				WARN_ON_ONCE(evt->dram.media_hdr.type ==
					     CXL_DER_MEM_EVT_TYPE_AP_CME_COUNTER_EXPIRE);

			trace_cxl_dram(cxlmd, type, cxlr, hpa, hpa_alias,
				       &evt->dram);
		}
	}
}
EXPORT_SYMBOL_NS_GPL(cxl_event_trace_record, "CXL");

static void __cxl_event_trace_record(struct cxl_memdev *cxlmd,
				     enum cxl_event_log_type type,
				     struct cxl_event_record_raw *record)
{
	enum cxl_event_type ev_type = CXL_CPER_EVENT_GENERIC;
	const uuid_t *uuid = &record->id;

	if (uuid_equal(uuid, &CXL_EVENT_GEN_MEDIA_UUID))
		ev_type = CXL_CPER_EVENT_GEN_MEDIA;
	else if (uuid_equal(uuid, &CXL_EVENT_DRAM_UUID))
		ev_type = CXL_CPER_EVENT_DRAM;
	else if (uuid_equal(uuid, &CXL_EVENT_MEM_MODULE_UUID))
		ev_type = CXL_CPER_EVENT_MEM_MODULE;
	else if (uuid_equal(uuid, &CXL_EVENT_MEM_SPARING_UUID))
		ev_type = CXL_CPER_EVENT_MEM_SPARING;
	else if (uuid_equal(uuid, &CXL_EVENT_DC_EVENT_UUID)) {
		trace_cxl_dynamic_capacity(cxlmd, type, &record->event.dcd);
		return;
	}

	cxl_event_trace_record(cxlmd, type, ev_type, uuid, &record->event);
}

static int cxl_clear_event_record(struct cxl_memdev_state *mds,
				  enum cxl_event_log_type log,
				  struct cxl_get_event_payload *get_pl)
{
	struct cxl_mailbox *cxl_mbox = &mds->cxlds.cxl_mbox;
	struct cxl_mbox_clear_event_payload *payload;
	u16 total = le16_to_cpu(get_pl->record_count);
	u8 max_handles = CXL_CLEAR_EVENT_MAX_HANDLES;
	size_t pl_size = struct_size(payload, handles, max_handles);
	struct cxl_mbox_cmd mbox_cmd;
	u16 cnt;
	int rc = 0;
	int i;

	/* Payload size may limit the max handles */
	if (pl_size > cxl_mbox->payload_size) {
		max_handles = (cxl_mbox->payload_size - sizeof(*payload)) /
			      sizeof(__le16);
		pl_size = struct_size(payload, handles, max_handles);
	}

	payload = kvzalloc(pl_size, GFP_KERNEL);
	if (!payload)
		return -ENOMEM;

	*payload = (struct cxl_mbox_clear_event_payload) {
		.event_log = log,
	};

	mbox_cmd = (struct cxl_mbox_cmd) {
		.opcode = CXL_MBOX_OP_CLEAR_EVENT_RECORD,
		.payload_in = payload,
		.size_in = pl_size,
	};

	/*
	 * Clear Event Records uses u8 for the handle cnt while Get Event
	 * Record can return up to 0xffff records.
	 */
	i = 0;
	for (cnt = 0; cnt < total; cnt++) {
		struct cxl_event_record_raw *raw = &get_pl->records[cnt];
		struct cxl_event_generic *gen = &raw->event.generic;

		payload->handles[i++] = gen->hdr.handle;
		dev_dbg(mds->cxlds.dev, "Event log '%d': Clearing %u\n", log,
			le16_to_cpu(payload->handles[i - 1]));

		if (i == max_handles) {
			payload->nr_recs = i;
			rc = cxl_internal_send_cmd(cxl_mbox, &mbox_cmd);
			if (rc)
				goto free_pl;
			i = 0;
		}
	}

	/* Clear what is left if any */
	if (i) {
		payload->nr_recs = i;
		mbox_cmd.size_in = struct_size(payload, handles, i);
		rc = cxl_internal_send_cmd(cxl_mbox, &mbox_cmd);
		if (rc)
			goto free_pl;
	}

free_pl:
	kvfree(payload);
	return rc;
}

static int send_one_response(struct cxl_mailbox *cxl_mbox,
			     struct cxl_mbox_dc_response *response,
			     int opcode, u32 extent_list_size, u8 flags)
{
	struct cxl_mbox_cmd mbox_cmd = {
		.opcode = opcode,
		.size_in = struct_size(response, extent_list, extent_list_size),
		.payload_in = response,
	};

	response->extent_list_size = cpu_to_le32(extent_list_size);
	response->flags = flags;
	return cxl_internal_send_cmd(cxl_mbox, &mbox_cmd);
}

/*
 * Size a response for @cnt extents: capped by the mailbox payload, and room
 * for at least one so that a buffer sized ahead of time can always chain.
 */
static size_t dc_response_size(struct cxl_mailbox *cxl_mbox, int cnt,
			       u32 *max_extents)
{
	size_t pl_size;

	cnt = max(cnt, 1);
	pl_size = struct_size_t(struct cxl_mbox_dc_response, extent_list, cnt);
	if (pl_size > cxl_mbox->payload_size) {
		cnt = (cxl_mbox->payload_size -
		       sizeof(struct cxl_mbox_dc_response)) /
		      sizeof(struct updated_extent_list);
		pl_size = struct_size_t(struct cxl_mbox_dc_response,
					extent_list, cnt);
	}
	*max_extents = cnt;
	return pl_size;
}

/* Send @extent_list as @opcode from @response, which holds @max_extents */
static int send_dc_response(struct cxl_mailbox *cxl_mbox, int opcode,
			    struct list_head *extent_list,
			    struct cxl_mbox_dc_response *response,
			    u32 max_extents)
{
	int cnt = list_count_nodes(extent_list);
	struct cxl_extent_list_node *pos;
	struct cxl_extent *extent;
	u32 pl_index = 0;
	int rc;

	/* An empty Release DC is invalid (CXL r4.0 Table 8-352): nothing to send */
	if (!cnt && opcode == CXL_MBOX_OP_RELEASE_DC)
		return 0;

	/* Set __counted_by to capacity before populating; reset per response. */
	response->extent_list_size = cpu_to_le32(max_extents);

	if (cnt == 0)
		return send_one_response(cxl_mbox, response, opcode, 0, 0);

	list_for_each_entry(pos, extent_list, list) {
		extent = &pos->extent;
		response->extent_list[pl_index].dpa_start = extent->start_dpa;
		response->extent_list[pl_index].length = extent->length;
		pl_index++;

		if (pl_index != max_extents)
			continue;

		rc = send_one_response(cxl_mbox, response, opcode, pl_index,
				       pl_index < cnt ? CXL_DCD_EVENT_MORE : 0);
		if (rc)
			return rc;
		cnt -= pl_index;
		if (cnt < max_extents)
			max_extents = cnt;
		pl_index = 0;
	}

	if (!pl_index)
		return 0;
	return send_one_response(cxl_mbox, response, opcode, pl_index, 0);
}

/* Allocate a response for @extent_list and send it */
static int cxl_send_dc_response(struct cxl_memdev_state *mds, int opcode,
				struct list_head *extent_list)
{
	struct cxl_mailbox *cxl_mbox = &mds->cxlds.cxl_mbox;
	int cnt = list_count_nodes(extent_list);
	u32 max_extents;
	size_t pl_size;
	int rc;

	/* An empty Release DC is invalid (CXL r4.0 Table 8-352): nothing to send */
	if (!cnt && opcode == CXL_MBOX_OP_RELEASE_DC)
		return 0;

	pl_size = dc_response_size(cxl_mbox, cnt, &max_extents);
	struct cxl_mbox_dc_response *response __free(kvfree) =
						kvzalloc(pl_size, GFP_KERNEL);
	if (!response) {
		struct cxl_mbox_dc_response empty = { };

		/* An empty Release DC is invalid (CXL r4.0 Table 8-352) */
		if (opcode == CXL_MBOX_OP_RELEASE_DC)
			return -ENOMEM;
		/* Refuse all extents rather than stall the device. */
		rc = send_one_response(cxl_mbox, &empty, opcode, 0, 0);
		return rc ?: -ENOMEM;
	}

	return send_dc_response(cxl_mbox, opcode, extent_list, response,
				max_extents);
}

static void delete_extent_node(struct cxl_extent_list_node *node)
{
	list_del(&node->list);
	kfree(node);
}

/* Drop every node in @group, releasing its extent. */
static void drop_extent_group(struct list_head *group)
{
	struct cxl_extent_list_node *pos, *tmp;

	list_for_each_entry_safe(pos, tmp, group, list)
		delete_extent_node(pos);
}

/* Queue @r for a Release DC command */
static int stage_release_ack(struct list_head *acks, const struct range *r)
{
	struct cxl_extent_list_node *node = kzalloc_obj(*node);

	if (!node)
		return -ENOMEM;
	node->extent.start_dpa = cpu_to_le64(r->start);
	node->extent.length = cpu_to_le64(range_len(r));
	list_add_tail(&node->list, acks);
	return 0;
}

/*
 * Queue every member of @group on @acks.  Returns the number queued, or
 * -ENOMEM with nothing queued.
 */
static int stage_group_release(struct cxl_dc_tag_group *group,
			       struct list_head *acks)
{
	struct cxl_dc_extent *dc_extent;
	LIST_HEAD(members);
	unsigned long idx;
	int cnt = 0, rc;

	xa_for_each(&group->dc_extents, idx, dc_extent) {
		rc = stage_release_ack(&members, &dc_extent->dpa_range);
		if (rc) {
			drop_extent_group(&members);
			return rc;
		}
		cnt++;
	}

	list_splice_tail(&members, acks);
	return cnt;
}

/* Give @group's capacity back to the device with a Release DC */
void cxl_send_group_release(struct cxl_memdev_state *mds,
			    struct cxl_dc_tag_group *group)
{
	LIST_HEAD(acks);
	int cnt, rc;

	cnt = stage_group_release(group, &acks);
	rc = cnt < 0 ? cnt :
	     cxl_send_dc_response(mds, CXL_MBOX_OP_RELEASE_DC, &acks);
	if (rc)
		dev_err(mds->cxlds.dev,
			"Tag %pUb: failed to release (%d); capacity stays assigned to the host\n",
			&group->uuid, rc);
	drop_extent_group(&acks);
}

/* Drop every built group still waiting on @chain->tag_groups */
static void discard_chain_groups(struct cxl_dc_event_chain *chain)
{
	struct cxl_dc_tag_group *group, *tmp;

	list_for_each_entry_safe(group, tmp, &chain->tag_groups, pending_online) {
		list_del_init(&group->pending_online);
		cxl_rm_tag_group(group);
	}
}

static void clear_pending_extents(void *_mds)
{
	struct cxl_memdev_state *mds = _mds;
	struct cxl_extent_list_node *pos, *tmp;

	list_for_each_entry_safe(pos, tmp, &mds->dc_chain.pending_extents, list)
		delete_extent_node(pos);
	mds->dc_chain.discard = false;
	discard_chain_groups(&mds->dc_chain);
	mds->dc_chain.group = NULL;
}

static const char *cxl_dcd_evt_type_str(u8 type)
{
	switch (type) {
	case DCD_ADD_CAPACITY:
		return "add";
	case DCD_RELEASE_CAPACITY:
		return "release";
	case DCD_FORCED_CAPACITY_RELEASE:
		return "force release";
	case DCD_REGION_CONFIGURATION_UPDATED:
		return "region configuration updated";
	default:
		break;
	}

	return "<unknown>";
}

/*
 * Drop the open chain.  An add chain is refused with an empty response so
 * the device can reclaim the offered capacity; a release chain is simply
 * dropped, the capacity stays with the host and the device may retry.
 */
static void cxl_dc_chain_abort(struct cxl_memdev_state *mds)
{
	struct cxl_dc_event_chain *chain = &mds->dc_chain;
	struct device *dev = mds->cxlds.dev;
	LIST_HEAD(none);

	/*
	 * A region teardown sends its Release DC chain under the write lock
	 * and not the chain lock: keep this response out of it.
	 */
	guard(rwsem_read)(&cxl_rwsem.region);
	if (chain->event_type == DCD_ADD_CAPACITY &&
	    cxl_send_dc_response(mds, CXL_MBOX_OP_ADD_DC_RESPONSE, &none))
		dev_dbg(dev, "Failed to refuse add chain\n");

	clear_pending_extents(mds);
}

/*
 * Drop a chain left open when the memdev driver detaches (unbind, reset
 * recovery): the device may no longer know it, and a rebind must not flush it.
 */
void cxl_drop_dc_chain(void *_mds)
{
	struct cxl_memdev_state *mds = _mds;

	guard(mutex)(&mds->dc_chain.lock);
	if (!list_empty(&mds->dc_chain.pending_extents) ||
	    mds->dc_chain.discard)
		cxl_dc_chain_abort(mds);
}
EXPORT_SYMBOL_NS_GPL(cxl_drop_dc_chain, "CXL");

static int stage_pending_extent(struct list_head *pending,
				struct cxl_extent *to_add)
{
	struct cxl_extent_list_node *node = kmalloc(sizeof(*node), GFP_KERNEL);

	if (!node)
		return -ENOMEM;
	node->extent = *to_add;
	list_add_tail(&node->list, pending);
	return 0;
}

/*
 * Compare two extents by shared_extn_seq (ascending).  list_sort is
 * stable, so extents with equal keys keep their arrival order from
 * stage_pending_extent()'s list_add_tail().
 */
static int extent_seq_compare(void *priv,
			      const struct list_head *a,
			      const struct list_head *b)
{
	const struct cxl_extent_list_node *ea =
		list_entry(a, struct cxl_extent_list_node, list);
	const struct cxl_extent_list_node *eb =
		list_entry(b, struct cxl_extent_list_node, list);
	u16 sa = le16_to_cpu(ea->extent.shared_extn_seq);
	u16 sb = le16_to_cpu(eb->extent.shared_extn_seq);

	if (sa < sb)
		return -1;
	if (sa > sb)
		return 1;
	return 0;
}

/*
 * Move every pending extent whose tag matches @tag onto @group, preserving
 * the order they appear in @pending.
 */
static void extract_tag_group(struct list_head *pending,
			      const uuid_t *tag,
			      struct list_head *group)
{
	struct cxl_extent_list_node *pos, *tmp;

	list_for_each_entry_safe(pos, tmp, pending, list) {
		uuid_t t;

		import_uuid(&t, pos->extent.uuid);
		if (uuid_equal(&t, tag))
			list_move_tail(&pos->list, group);
	}
}

/*
 * Recovered extents are already the host's: a group the host will not keep
 * goes back to the device rather than leaking there.
 */
static void cxl_release_recovered(struct cxl_memdev_state *mds,
				  const uuid_t *tag, struct list_head *group)
{
	int rc = cxl_send_dc_response(mds, CXL_MBOX_OP_RELEASE_DC, group);

	if (rc)
		dev_err(mds->cxlds.dev,
			"Tag %pUb: failed to release recovered extents (%d); capacity stays assigned to the host\n",
			tag, rc);
}

/*
 * Build a tag @group: assign each extent its dax-side @seq_num and add it
 * via cxl_add_extent(), then queue the resulting tag group on
 * mds->dc_chain.tag_groups to be onlined once the device has the Add
 * response.  Returns the number of accepted extents (>= 0) with @group left
 * holding them for the caller to splice, or a negative errno on failure
 * with @group untouched for the caller to drop.
 */
static int cxl_build_tag_group(struct cxl_memdev_state *mds, const uuid_t *tag,
			       struct list_head *group, bool existing)
{
	struct device *dev = mds->cxlds.dev;
	struct cxl_extent_list_node *pos;
	struct cxl_dc_tag_group *tag_group;
	int group_cnt = 0;
	int rc;

	lockdep_assert_held(&cxl_rwsem.region);
	lockdep_assert_held(&cxl_rwsem.dpa);

	/* seq_num is a u16: a longer group cannot be numbered */
	if (list_count_nodes(group) > U16_MAX + 1) {
		dev_err(dev, "Tag %pUb: more than %d extents; dropping group\n",
			tag, U16_MAX + 1);
		rc = -E2BIG;
		goto err_discard;
	}

	/* A tag names one allocation: a repeated one is refused in the response */
	if (cxl_tag_online(tag)) {
		dev_warn_ratelimited(dev,
				     "Tag %pUb already online on this host; refusing the group\n",
				     tag);
		rc = -EBUSY;
		goto err_discard;
	}

	/* Each extent gets a dense dax-side seq_num, 0..n-1 */
	list_for_each_entry(pos, group, list) {
		rc = cxl_add_extent(mds, &pos->extent, group_cnt, existing);
		if (rc < 0) {
			dev_dbg(dev,
				"Tag %pUb: dropping group, failed to add extent DPA:%#llx LEN:%#llx\n",
				tag,
				le64_to_cpu(pos->extent.start_dpa),
				le64_to_cpu(pos->extent.length));
			goto err_discard;
		}
		group_cnt++;
	}

	tag_group = mds->dc_chain.group;
	mds->dc_chain.group = NULL;
	list_add_tail(&tag_group->pending_online, &mds->dc_chain.tag_groups);

	return group_cnt;

err_discard:
	/*
	 * A tag group is one allocation and shareable capacity must be
	 * accepted all or none (CXL r4.0 8.2.10.9.9.3): unstage what was
	 * built before the failing extent.
	 */
	tag_group = mds->dc_chain.group;
	mds->dc_chain.group = NULL;
	if (tag_group)
		cxl_rm_tag_group(tag_group);
	/* A fresh group is simply left out of the Add response */
	if (!existing)
		return rc;
	/* A Release DC for what the host holds would free capacity in use */
	if (rc == -EEXIST || rc == -EBUSY)
		dev_err(dev,
			"Tag %pUb: recovered group repeats a tag or range the host holds; dropping it\n",
			tag);
	else
		cxl_release_recovered(mds, tag, group);
	return rc;
}

/*
 * Online an accepted @group.  The device already counts its extents as the
 * host's, so a group that fails to online goes back with a Release DC.
 */
static void cxl_online_group(struct cxl_memdev_state *mds,
			     struct cxl_dc_tag_group *group)
{
	struct device *dev = mds->cxlds.dev;
	LIST_HEAD(acks);
	uuid_t tag;
	int cnt, rc;

	/* Stage the release first: a failed online frees @group */
	uuid_copy(&tag, &group->uuid);
	cnt = stage_group_release(group, &acks);

	rc = cxl_online_tag_group(group);
	if (rc) {
		dev_warn(dev, "Tag %pUb: failed to online tag group (%d)\n",
			 &tag, rc);
		rc = cnt < 0 ? cnt :
		     cxl_send_dc_response(mds, CXL_MBOX_OP_RELEASE_DC, &acks);
		if (rc)
			dev_err(dev,
				"Tag %pUb: failed to release (%d); capacity stays assigned to the host\n",
				&tag, rc);
	}
	drop_extent_group(&acks);
}

/*
 * Drive the pending Add-Capacity records through cxl_build_tag_group() one
 * tag group at a time, moving each group that builds onto the accepted
 * list.  The Add response goes out before any group is onlined, so a group
 * that fails to online is released rather than left pending on the device.
 */
static int cxl_add_pending(struct cxl_memdev_state *mds,
			   struct list_head *pending, bool existing)
{
	struct cxl_dc_event_chain *chain = &mds->dc_chain;
	struct cxl_dc_tag_group *group, *tmp;
	LIST_HEAD(accepted);
	int rc;

	/* Building a group goes through mds->dc_chain.group */
	lockdep_assert_held(&mds->dc_chain.lock);

	while (!list_empty(pending)) {
		struct cxl_extent_list_node *first;
		LIST_HEAD(group);
		uuid_t tag;
		int cnt;

		first = list_first_entry(pending, struct cxl_extent_list_node,
					 list);
		import_uuid(&tag, first->extent.uuid);
		/*
		 * A null tag carries no allocation identity: surface each
		 * untagged extent as its own single-extent group rather than
		 * coalescing all untagged extents together.
		 */
		if (uuid_is_null(&tag))
			list_move_tail(&first->list, &group);
		else
			extract_tag_group(pending, &tag, &group);

		/*
		 * Only a shareable allocation carries a meaningful per-extent
		 * shared_extn_seq; order those by it.  For non-shareable
		 * groups, the stable sort maintains arrival order.
		 */
		list_sort(NULL, &group, extent_seq_compare);

		cnt = cxl_build_tag_group(mds, &tag, &group, existing);
		if (cnt < 0) {
			drop_extent_group(&group);
			continue;
		}

		list_splice_tail_init(&group, &accepted);
	}

	list_splice(&accepted, pending);

	/*
	 * Recovered (already-accepted) extents must not be re-reported in an
	 * Add-DC-Response: the device rejects a DPA range already added by a
	 * previous response (CXL r4.0 8.2.10.9.9.3, Invalid Physical Address).
	 */
	if (!existing) {
		rc = cxl_send_dc_response(mds, CXL_MBOX_OP_ADD_DC_RESPONSE,
					  pending);
		if (rc) {
			discard_chain_groups(chain);
			return rc;
		}
	}

	list_for_each_entry_safe(group, tmp, &chain->tag_groups, pending_online) {
		list_del_init(&group->pending_online);
		cxl_online_group(mds, group);
	}

	return 0;
}

/*
 * Upper bound on the entries a Release DC for @pending carries: every
 * untracked extent, and every member of each group an extent names.  A
 * group named twice counts twice; the mailbox payload caps the size.
 */
static int count_release_acks(struct cxl_memdev_state *mds,
			      struct list_head *pending)
{
	struct cxl_extent_list_node *pos;
	int cnt = 0;

	list_for_each_entry(pos, pending, list) {
		struct cxl_dc_tag_group *group;
		struct cxl_dc_extent *dc_extent;
		unsigned long idx;
		int rc;

		rc = cxl_resolve_extent(mds, &pos->extent, &group);
		if (rc == -ENXIO) {
			cnt++;
		} else if (!rc) {
			xa_for_each(&group->dc_extents, idx, dc_extent)
				cnt++;
		}
	}

	return cnt;
}

/* Whether a group before @groups[i] lies in the same region as it */
static bool region_invalidated(struct cxl_dc_tag_group **groups,
			       unsigned int i)
{
	struct cxl_region *cxlr = groups[i]->cxlr_dax->cxlr;

	while (i--)
		if (groups[i] && groups[i]->cxlr_dax->cxlr == cxlr)
			return true;
	return false;
}

/*
 * Invalidate the cached lines of each region that a group in @groups lies
 * in, once per region, before the capacity goes back to the device, which
 * may reassign it.  The groups of a region that cannot be invalidated are
 * cleared from @groups and stay intact for the device to retry.
 */
static void invalidate_group_regions(struct device *dev,
				     struct cxl_dc_tag_group **groups,
				     unsigned int n)
{
	for (unsigned int i = 0; i < n; i++) {
		struct cxl_region *cxlr;
		int rc;

		if (!groups[i] || region_invalidated(groups, i))
			continue;
		cxlr = groups[i]->cxlr_dax->cxlr;
		rc = cxl_region_invalidate_memregion(cxlr);
		if (!rc)
			continue;
		for (unsigned int j = i; j < n; j++) {
			if (!groups[j] || groups[j]->cxlr_dax->cxlr != cxlr)
				continue;
			dev_dbg(dev, "DC release of tag %pUb deferred: %d\n",
				&groups[j]->uuid, rc);
			groups[j] = NULL;
		}
	}
}

/*
 * Process a staged Release chain.
 *
 * A tag group is one logical allocation: naming any extent of a group
 * releases the whole group, and members the chain did not name go back as
 * an unsolicited release (CXL r4.0 9.13.3).  Each extent is decided on its
 * own, so a group that refuses teardown, or an extent that overlaps owned
 * capacity without naming an owned extent, is held for the device to retry
 * while the rest proceed.  Extents the host is not tracking at all (nothing
 * owned in range) hold no capacity here and are acknowledged as named.
 *
 * The groups the chain names are resolved before any is torn down, so a
 * region's cached lines are invalidated once for all of its groups here.
 * Everything released is acknowledged in one Release DC (More-chained when
 * it outgrows the mailbox payload), allocated before the first teardown:
 * the groups are gone by then, so only the device can still refuse it.
 */
static int cxl_rm_pending(struct cxl_memdev_state *mds)
{
	struct list_head *pending = &mds->dc_chain.pending_extents;
	struct cxl_mailbox *cxl_mbox = &mds->cxlds.cxl_mbox;
	struct device *dev = mds->cxlds.dev;
	struct cxl_extent_list_node *pos, *tmp;
	unsigned int i, ngroups = 0;
	LIST_HEAD(acks);
	u32 max_extents;
	size_t pl_size;
	int rc;

	/* Excludes a region teardown, which releases its groups under the write lock */
	guard(rwsem_read)(&cxl_rwsem.region);

	/* Allocated before any teardown: a torn-down group cannot be put back */
	pl_size = dc_response_size(cxl_mbox, count_release_acks(mds, pending),
				   &max_extents);
	struct cxl_mbox_dc_response *response __free(kvfree) =
						kvzalloc(pl_size, GFP_KERNEL);
	if (!response)
		return -ENOMEM;

	/* The distinct groups the chain names: at most one per record */
	struct cxl_dc_tag_group **groups __free(kfree) =
		kcalloc(list_count_nodes(pending), sizeof(*groups), GFP_KERNEL);
	if (!groups)
		return -ENOMEM;

	list_for_each_entry_safe(pos, tmp, pending, list) {
		struct cxl_dc_tag_group *group;
		struct range r;

		rc = cxl_resolve_extent(mds, &pos->extent, &group);
		if (rc == -ENXIO) {	/* nothing owned in range */
			list_move_tail(&pos->list, &acks);
			continue;
		}
		if (rc) {
			r.start = le64_to_cpu(pos->extent.start_dpa);
			r.end = r.start + le64_to_cpu(pos->extent.length) - 1;
			dev_warn_ratelimited(dev,
					     "DC release %pra (%pUb) names no owned extent; holding for retry\n",
					     &r, pos->extent.uuid);
			continue;
		}
		for (i = 0; i < ngroups; i++)
			if (groups[i] == group)
				break;
		if (i == ngroups)
			groups[ngroups++] = group;
	}

	invalidate_group_regions(dev, groups, ngroups);

	/* Members are queued before cxl_rm_tag_group() frees them */
	for (i = 0; i < ngroups; i++) {
		if (!groups[i])
			continue;
		rc = stage_group_release(groups[i], &acks);
		if (rc < 0) {
			dev_dbg(dev, "DC release of tag %pUb deferred: %d\n",
				&groups[i]->uuid, rc);
			continue;
		}
		cxl_rm_tag_group(groups[i]);
	}

	rc = send_dc_response(cxl_mbox, CXL_MBOX_OP_RELEASE_DC, &acks, response,
			      max_extents);
	if (rc)
		dev_err(dev,
			"Failed to release %zu extents (%d); capacity stays assigned to the host\n",
			list_count_nodes(&acks), rc);

	/* The caller frees @pending; hand the acknowledged entries back */
	list_splice(&acks, pending);
	return rc;
}

static int handle_dcd_chain_event(struct cxl_memdev_state *mds,
				  struct cxl_event_dcd *event)
{
	struct cxl_dc_event_chain *chain = &mds->dc_chain;
	struct device *dev = mds->cxlds.dev;
	int rc;

	/*
	 * Hold the memdev's device lock so that an Add or Release chain
	 * cannot race the memdev driver's unbind, which tears down the
	 * endpoint the extents resolve through and drops the open chain
	 * (cxl_drop_dc_chain()).
	 */
	guard(device)(&mds->cxlds.cxlmd->dev);
	guard(mutex)(&chain->lock);

	/* Chained records share one event type (CXL r4.0 Table 8-229) */
	if (list_empty(&chain->pending_extents) && !chain->discard) {
		chain->event_type = event->event_type;
	} else if (chain->event_type != event->event_type) {
		dev_warn_ratelimited(dev, "DC %s record inside an open %s chain; dropping the chain\n",
				     cxl_dcd_evt_type_str(event->event_type),
				     cxl_dcd_evt_type_str(chain->event_type));
		cxl_dc_chain_abort(mds);
		chain->event_type = event->event_type;
	}

	/*
	 * A record failed to stage, so its tag group is incomplete and the
	 * host cannot tell which one.  Refuse the whole chain at its closing
	 * record.
	 */
	if (chain->discard ||
	    stage_pending_extent(&chain->pending_extents, &event->extent))
		chain->discard = true;

	if (event->flags & CXL_DCD_EVENT_MORE) {
		dev_dbg(dev, "more bit set; delay processing of extent\n");
		return 0;
	}

	if (chain->discard) {
		cxl_dc_chain_abort(mds);
		return -ENOMEM;
	}

	if (event->event_type == DCD_ADD_CAPACITY) {
		/*
		 * Held across validation, add and online, so that
		 * cxlr_dax_unpublish() waits for the whole chain;
		 * cxl_dpa_to_region() also walks every dpa_res.
		 */
		guard(rwsem_read)(&cxl_rwsem.region);
		guard(rwsem_read)(&cxl_rwsem.dpa);
		/* Fresh add events: extents are not yet accepted (not existing). */
		rc = cxl_add_pending(mds, &chain->pending_extents, false);
	} else {
		rc = cxl_rm_pending(mds);
	}
	clear_pending_extents(mds);
	return rc;
}

static void cxl_handle_dcd_event_records(struct cxl_memdev_state *mds,
					 struct cxl_event_record_raw *raw_rec)
{
	struct cxl_event_dcd *event = &raw_rec->event.dcd;
	struct cxl_extent *extent = &event->extent;
	struct device *dev = mds->cxlds.dev;
	uuid_t *id = &raw_rec->id;
	int rc;

	if (!uuid_equal(id, &CXL_EVENT_DC_EVENT_UUID))
		return;

	dev_dbg(dev, "DCD event %s : DPA:%#llx LEN:%#llx\n",
		cxl_dcd_evt_type_str(event->event_type),
		le64_to_cpu(extent->start_dpa), le64_to_cpu(extent->length));

	switch (event->event_type) {
	case DCD_ADD_CAPACITY:
	case DCD_RELEASE_CAPACITY:
		rc = handle_dcd_chain_event(mds, event);
		break;
	case DCD_FORCED_CAPACITY_RELEASE:
		panic("%s: DC capacity forcibly released\n", dev_name(dev));
	case DCD_REGION_CONFIGURATION_UPDATED:
		dev_dbg(dev, "Region configuration updated event ignored.\n");
		rc = 0;
		break;
	default:
		rc = -EINVAL;
		break;
	}

	if (rc)
		dev_err_ratelimited(dev, "dcd event failed: %d\n", rc);
}

static void cxl_dc_resync(struct cxl_memdev_state *mds);

static void cxl_mem_get_records_log(struct cxl_memdev_state *mds,
				    enum cxl_event_log_type type)
{
	struct cxl_mailbox *cxl_mbox = &mds->cxlds.cxl_mbox;
	struct cxl_memdev *cxlmd = mds->cxlds.cxlmd;
	struct device *dev = mds->cxlds.dev;
	struct cxl_get_event_payload *payload;
	bool resync = false;
	u8 log_type = type;
	u16 nr_rec;

	mutex_lock(&mds->event.log_lock);
	payload = mds->event.buf;

	do {
		int rc, i;
		struct cxl_mbox_cmd mbox_cmd = (struct cxl_mbox_cmd) {
			.opcode = CXL_MBOX_OP_GET_EVENT_RECORD,
			.payload_in = &log_type,
			.size_in = sizeof(log_type),
			.payload_out = payload,
			.size_out = cxl_mbox->payload_size,
			.min_out = struct_size(payload, records, 0),
		};

		rc = cxl_internal_send_cmd(cxl_mbox, &mbox_cmd);
		if (rc) {
			dev_err_ratelimited(dev,
				"Event log '%d': Failed to query event records : %d",
				type, rc);
			break;
		}

		nr_rec = le16_to_cpu(payload->record_count);
		if (!nr_rec)
			break;

		for (i = 0; i < nr_rec; i++) {
			__cxl_event_trace_record(cxlmd, type,
						 &payload->records[i]);
			if (type == CXL_EVENT_TYPE_DCD)
				cxl_handle_dcd_event_records(mds, &payload->records[i]);
		}

		if (payload->flags & CXL_GET_EVENT_FLAG_OVERFLOW) {
			trace_cxl_overflow(cxlmd, type, payload);
			resync |= type == CXL_EVENT_TYPE_DCD;
		}

		rc = cxl_clear_event_record(mds, type, payload);
		if (rc) {
			dev_err_ratelimited(dev,
				"Event log '%d': Failed to clear events : %d",
				type, rc);
			break;
		}
	} while (nr_rec);

	mutex_unlock(&mds->event.log_lock);
	if (resync)
		cxl_dc_resync(mds);
}

/**
 * cxl_mem_get_event_records - Get Event Records from the device
 * @mds: The driver data for the operation
 * @status: Event Status register value identifying which events are available.
 *
 * Retrieve all event records available on the device, report them as trace
 * events, and clear them.
 *
 * See CXL rev 3.0 @8.2.9.2.2 Get Event Records
 * See CXL rev 3.0 @8.2.9.2.3 Clear Event Records
 */
void cxl_mem_get_event_records(struct cxl_memdev_state *mds, u32 status)
{
	dev_dbg(mds->cxlds.dev, "Reading event logs: %x\n", status);

	if (status & CXLDEV_EVENT_STATUS_FATAL)
		cxl_mem_get_records_log(mds, CXL_EVENT_TYPE_FATAL);
	if (status & CXLDEV_EVENT_STATUS_FAIL)
		cxl_mem_get_records_log(mds, CXL_EVENT_TYPE_FAIL);
	if (status & CXLDEV_EVENT_STATUS_WARN)
		cxl_mem_get_records_log(mds, CXL_EVENT_TYPE_WARN);
	if (status & CXLDEV_EVENT_STATUS_INFO)
		cxl_mem_get_records_log(mds, CXL_EVENT_TYPE_INFO);
	/* Last: the extents of a DC record take work, a fatal record cannot wait */
	if (cxl_dcd_supported(mds) && (status & CXLDEV_EVENT_STATUS_DCD))
		cxl_mem_get_records_log(mds, CXL_EVENT_TYPE_DCD);
}
EXPORT_SYMBOL_NS_GPL(cxl_mem_get_event_records, "CXL");

/**
 * cxl_mem_get_partition_info - Get partition info
 * @mds: The driver data for the operation
 *
 * Retrieve the current partition info for the device specified.  The active
 * values are the current capacity in bytes.  If not 0, the 'next' values are
 * the pending values, in bytes, which take affect on next cold reset.
 *
 * Return: 0 if no error: or the result of the mailbox command.
 *
 * See CXL @8.2.9.5.2.1 Get Partition Info
 */
int cxl_mem_get_partition_info(struct cxl_memdev_state *mds)
{
	struct cxl_mailbox *cxl_mbox = &mds->cxlds.cxl_mbox;
	struct cxl_mbox_get_partition_info pi;
	struct cxl_mbox_cmd mbox_cmd;
	int rc;

	mbox_cmd = (struct cxl_mbox_cmd) {
		.opcode = CXL_MBOX_OP_GET_PARTITION_INFO,
		.size_out = sizeof(pi),
		.payload_out = &pi,
	};
	rc = cxl_internal_send_cmd(cxl_mbox, &mbox_cmd);
	if (rc)
		return rc;

	mds->active_volatile_bytes =
		le64_to_cpu(pi.active_volatile_cap) * CXL_CAPACITY_MULTIPLIER;
	mds->active_persistent_bytes =
		le64_to_cpu(pi.active_persistent_cap) * CXL_CAPACITY_MULTIPLIER;

	return 0;
}

/**
 * cxl_dev_state_identify() - Send the IDENTIFY command to the device.
 * @mds: The driver data for the operation
 *
 * Return: 0 if identify was executed successfully or media not ready.
 *
 * This will dispatch the identify command to the device and on success populate
 * structures to be exported to sysfs.
 */
int cxl_dev_state_identify(struct cxl_memdev_state *mds)
{
	struct cxl_mailbox *cxl_mbox = &mds->cxlds.cxl_mbox;
	/* See CXL 2.0 Table 175 Identify Memory Device Output Payload */
	struct cxl_mbox_identify id;
	struct cxl_mbox_cmd mbox_cmd;
	u32 val;
	int rc;

	if (!mds->cxlds.media_ready)
		return 0;

	mbox_cmd = (struct cxl_mbox_cmd) {
		.opcode = CXL_MBOX_OP_IDENTIFY,
		.size_out = sizeof(id),
		.payload_out = &id,
	};
	rc = cxl_internal_send_cmd(cxl_mbox, &mbox_cmd);
	if (rc < 0)
		return rc;

	mds->total_bytes =
		le64_to_cpu(id.total_capacity) * CXL_CAPACITY_MULTIPLIER;
	mds->volatile_only_bytes =
		le64_to_cpu(id.volatile_capacity) * CXL_CAPACITY_MULTIPLIER;
	mds->persistent_only_bytes =
		le64_to_cpu(id.persistent_capacity) * CXL_CAPACITY_MULTIPLIER;
	mds->partition_align_bytes =
		le64_to_cpu(id.partition_align) * CXL_CAPACITY_MULTIPLIER;

	mds->lsa_size = le32_to_cpu(id.lsa_size);
	memcpy(mds->firmware_version, id.fw_revision,
	       sizeof(id.fw_revision));

	if (test_bit(CXL_POISON_ENABLED_LIST, mds->poison.enabled_cmds)) {
		val = get_unaligned_le24(id.poison_list_max_mer);
		mds->poison.max_errors = min_t(u32, val, CXL_POISON_LIST_MAX);
	}

	return 0;
}
EXPORT_SYMBOL_NS_GPL(cxl_dev_state_identify, "CXL");

static int __cxl_mem_sanitize(struct cxl_memdev_state *mds, u16 cmd)
{
	struct cxl_mailbox *cxl_mbox = &mds->cxlds.cxl_mbox;
	int rc;
	u32 sec_out = 0;
	struct cxl_get_security_output {
		__le32 flags;
	} out;
	struct cxl_mbox_cmd sec_cmd = {
		.opcode = CXL_MBOX_OP_GET_SECURITY_STATE,
		.payload_out = &out,
		.size_out = sizeof(out),
	};
	struct cxl_mbox_cmd mbox_cmd = { .opcode = cmd };

	if (cmd != CXL_MBOX_OP_SANITIZE && cmd != CXL_MBOX_OP_SECURE_ERASE)
		return -EINVAL;

	rc = cxl_internal_send_cmd(cxl_mbox, &sec_cmd);
	if (rc < 0) {
		dev_err(cxl_mbox->host, "Failed to get security state : %d", rc);
		return rc;
	}

	/*
	 * Prior to using these commands, any security applied to
	 * the user data areas of the device shall be DISABLED (or
	 * UNLOCKED for secure erase case).
	 */
	sec_out = le32_to_cpu(out.flags);
	if (sec_out & CXL_PMEM_SEC_STATE_USER_PASS_SET)
		return -EINVAL;

	if (cmd == CXL_MBOX_OP_SECURE_ERASE &&
	    sec_out & CXL_PMEM_SEC_STATE_LOCKED)
		return -EINVAL;

	rc = cxl_internal_send_cmd(cxl_mbox, &mbox_cmd);
	if (rc < 0) {
		dev_err(cxl_mbox->host, "Failed to sanitize device : %d", rc);
		return rc;
	}

	return 0;
}


/**
 * cxl_mem_sanitize() - Send a sanitization command to the device.
 * @cxlmd: The device for the operation
 * @cmd: The specific sanitization command opcode
 *
 * Return: 0 if the command was executed successfully, regardless of
 * whether or not the actual security operation is done in the background,
 * such as for the Sanitize case.
 * Error return values can be the result of the mailbox command, -EINVAL
 * when security requirements are not met or invalid contexts, or -EBUSY
 * if the sanitize operation is already in flight.
 *
 * See CXL 3.0 @8.2.9.8.5.1 Sanitize and @8.2.9.8.5.2 Secure Erase.
 */
int cxl_mem_sanitize(struct cxl_memdev *cxlmd, u16 cmd)
{
	struct cxl_memdev_state *mds = to_cxl_memdev_state(cxlmd->cxlds);
	struct cxl_port  *endpoint;

	/* synchronize with cxl_mem_probe() and decoder write operations */
	guard(device)(&cxlmd->dev);
	endpoint = cxlmd->endpoint;
	guard(rwsem_read)(&cxl_rwsem.region);
	/*
	 * Require an endpoint to be safe otherwise the driver can not
	 * be sure that the device is unmapped.
	 */
	if (cxlmd->dev.driver && cxl_num_decoders_committed(endpoint) == 0)
		return __cxl_mem_sanitize(mds, cmd);

	return -EBUSY;
}

/*
 * A partition unavailable for Dynamic Capacity reports zeros for decode_length,
 * length, and block_size.
 */
static bool cxl_dc_partition_unavailable(struct cxl_dc_partition *dev_part)
{
	return !le64_to_cpu(dev_part->decode_length) &&
	       !le64_to_cpu(dev_part->length) &&
	       !le64_to_cpu(dev_part->block_size);
}

static int cxl_dc_check(struct device *dev, struct cxl_dc_partition_info *part,
			struct cxl_dc_partition *dev_part)
{
	u64 decode_len = le64_to_cpu(dev_part->decode_length);
	u64 blk_size = le64_to_cpu(dev_part->block_size);
	u64 len = le64_to_cpu(dev_part->length);
	u32 handle = le32_to_cpu(dev_part->dsmad_handle);
	u64 size;

	/*
	 * Not an error; leave the entry empty. A partially zeroed partition
	 * is rejected by the checks below. CXL r4.0 Table 8-347.
	 */
	if (cxl_dc_partition_unavailable(dev_part)) {
		*part = (struct cxl_dc_partition_info) { };
		dev_dbg(dev, "Partition 0 unavailable for DC\n");
		return 0;
	}

	/* The CDAT DSMAD handle this refers to is 8 bits */
	if (handle > U8_MAX) {
		dev_warn(dev, "DSMAD handle 0x%x exceeds the 8 bit CDAT DSMAD handle\n",
			 handle);
		return -EINVAL;
	}

	/*
	 * Decode length is a count of 256M units, so a device reporting 2^36
	 * or more wraps.
	 */
	if (check_mul_overflow(decode_len, (u64)CXL_CAPACITY_MULTIPLIER, &size)) {
		dev_err(dev, "DC partition 0 decode length %#llx overflows\n",
			decode_len);
		return -EINVAL;
	}

	*part = (struct cxl_dc_partition_info) {
		.start = le64_to_cpu(dev_part->base),
		.size = size,
		.handle = handle,
	};

	/*
	 * Block size is a power of 2 and a multiple of 40h. is_power_of_2()
	 * takes an unsigned long, which truncates blk_size on 32 bit.
	 */
	if (blk_size == 0 || (blk_size & (blk_size - 1)) ||
	    blk_size % CXL_DCD_BLOCK_LINE_SIZE) {
		dev_err(dev, "DC partition 0 invalid block size %#llx\n", blk_size);
		return -EINVAL;
	}

	if (part->size == 0) {
		dev_err(dev, "DC partition 0 zero decode length\n");
		return -EINVAL;
	}

	if (len == 0) {
		dev_err(dev, "DC partition 0 zero length\n");
		return -EINVAL;
	}

	if (len > part->size) {
		dev_err(dev, "DC partition 0 length %#llx exceeds decode length %#llx\n",
			len, part->size);
		return -EINVAL;
	}

	if (!IS_ALIGNED(len, blk_size)) {
		dev_err(dev, "DC partition 0 length %#llx not a multiple of block size %#llx\n",
			len, blk_size);
		return -EINVAL;
	}

	if (!IS_ALIGNED(part->start, SZ_256M)) {
		dev_err(dev, "DC partition 0 base %#llx not aligned to 256M\n",
			part->start);
		return -EINVAL;
	}

	dev_dbg(dev, "DC partition 0 start %#llx size %#llx blk_size: %#llx\n",
		part->start, part->size, blk_size);

	return 0;
}

/* Returns the number of partitions in dc_resp or -ERRNO */
static int cxl_get_dc_config(struct cxl_mailbox *mbox, u8 start_partition,
			     u8 partition_count,
			     struct cxl_mbox_get_dc_config_out *dc_resp,
			     size_t dc_resp_size)
{
	struct cxl_mbox_get_dc_config_in get_dc = (struct cxl_mbox_get_dc_config_in) {
		.partition_count = partition_count,
		.start_partition_index = start_partition,
	};
	struct cxl_mbox_cmd mbox_cmd = (struct cxl_mbox_cmd) {
		.opcode = CXL_MBOX_OP_GET_DC_CONFIG,
		.payload_in = &get_dc,
		.size_in = sizeof(get_dc),
		.size_out = dc_resp_size,
		.payload_out = dc_resp,
		/* The device must return at least the fixed header */
		.min_out = sizeof(*dc_resp),
	};
	size_t expected_sz;
	int rc;

	rc = cxl_internal_send_cmd(mbox, &mbox_cmd);
	if (rc < 0)
		return rc;

	if (dc_resp->partitions_returned > partition_count) {
		dev_err(mbox->host, "Device returned %u partitions, requested %u\n",
			dc_resp->partitions_returned, partition_count);
		return -EIO;
	}

	/* The trailing extent/tag counts (CXL r4.0 Table 8-346) are not read */
	expected_sz = struct_size(dc_resp, partition,
				  dc_resp->partitions_returned);

	if (mbox_cmd.size_out < expected_sz) {
		dev_err(mbox->host,
			"Payload size %zu less than expected %zu for %u partitions\n",
			mbox_cmd.size_out, expected_sz,
			dc_resp->partitions_returned);
		return -EIO;
	}

	dev_dbg(mbox->host, "Read %d/%d DC partitions\n",
		dc_resp->partitions_returned, dc_resp->avail_partition_count);
	return dc_resp->partitions_returned;
}

/**
 * cxl_dev_dc_identify() - Reads the dynamic capacity information from the
 *                         device.
 * @mbox: Mailbox to query
 * @dc_info: The dynamic partition information to return
 *
 * Read every partition the device reports, but validate only the first:
 * Linux maps partition 0 and nothing else, so a defect in capacity the
 * driver never touches is not a reason to refuse the device dynamic
 * capacity.  The remaining partitions are read but not recorded.
 *
 * Return: 0 if identify was executed successfully, -ERRNO on error.
 *         On error, @dc_info is left unchanged.
 */
int cxl_dev_dc_identify(struct cxl_mailbox *mbox,
			struct cxl_dc_partition_info *dc_info)
{
	struct cxl_dc_partition_info partitions[CXL_MAX_DC_PARTITIONS] = { };
	struct device *dev = mbox->host;
	u8 avail_partitions = 0;
	u8 num_partitions;
	u8 partition_count;
	size_t dc_resp_size;

	/*
	 * Bound requested number of partitions by mailbox payload size. The
	 * 256 byte spec minimum, verified in cxl_pci_setup_mailbox(), keeps
	 * the subtraction below from underflowing.
	 */
	partition_count = min(CXL_MAX_DC_PARTITIONS,
			      (mbox->payload_size -
			       sizeof(struct cxl_mbox_get_dc_config_out) -
			       sizeof(struct cxl_mbox_get_dc_config_tail)) /
			      sizeof(struct cxl_dc_partition));
	dc_resp_size = struct_size_t(struct cxl_mbox_get_dc_config_out,
				     partition, partition_count) +
				     sizeof(struct cxl_mbox_get_dc_config_tail);

	struct cxl_mbox_get_dc_config_out *dc_resp __free(kfree) =
		kmalloc(dc_resp_size, GFP_KERNEL);
	if (!dc_resp)
		return -ENOMEM;

	num_partitions = 0;
	do {
		int returned, rc;

		returned = cxl_get_dc_config(mbox, num_partitions,
					     partition_count, dc_resp,
					     dc_resp_size);
		if (returned < 0) {
			dev_err(dev, "Failed to get DC config: %d\n", returned);
			return returned;
		}

		if (returned == 0) {
			dev_err(dev,
				"Device reported %u partitions available but returned none at index %u\n",
				dc_resp->avail_partition_count, num_partitions);
			return -EIO;
		}

		/* A DCD reports at least one partition (CXL r4.0 Table 8-346) */
		if (dc_resp->avail_partition_count == 0) {
			dev_err(dev, "Device reported no DC partitions\n");
			return -EIO;
		}

		avail_partitions = min(dc_resp->avail_partition_count,
				       CXL_MAX_DC_PARTITIONS);

		/*
		 * Only partition 0 is mapped, so it is the only one checked.
		 * The rest are read to complete the enumeration and dropped.
		 */
		if (num_partitions == 0) {
			rc = cxl_dc_check(dev, &partitions[0],
					  &dc_resp->partition[0]);
			if (rc)
				return rc;
		}

		num_partitions += returned;

	} while (num_partitions < avail_partitions);

	/* Linux only supports the 1st partition; nothing to do if it is unavailable */
	if (partitions[0].size == 0)
		return -ENODEV;

	*dc_info = partitions[0];
	dev_dbg(dev, "Returning partition 0 %#llx size %#llx\n",
		dc_info->start, dc_info->size);

	return 0;
}
EXPORT_SYMBOL_NS_GPL(cxl_dev_dc_identify, "CXL");

/*
 * Stage on @recovered the device's extents inside @dpa_range and the rest
 * of any tag group that reaches into it; @outside takes the others.
 * Returns -EAGAIN if the list changes while it is being read.
 */
static int cxl_read_extent_list(struct cxl_memdev_state *mds,
				const struct range *dpa_range,
				struct list_head *recovered,
				struct list_head *outside)
{
	u32 current_index, total_read, total_expected, initial_gen_num;
	struct cxl_mailbox *cxl_mbox = &mds->cxlds.cxl_mbox;
	struct device *dev = mds->cxlds.dev;
	struct cxl_extent_list_node *pos;
	struct cxl_mbox_cmd mbox_cmd;
	u32 max_extent_count;
	bool first = true;
	uuid_t tag;
	int rc;

	struct cxl_mbox_get_extent_out *extents __free(kvfree) =
				kvmalloc(cxl_mbox->payload_size, GFP_KERNEL);
	if (!extents)
		return -ENOMEM;

	total_read = 0;
	current_index = 0;
	total_expected = 0;
	max_extent_count = (cxl_mbox->payload_size - sizeof(*extents)) /
			    sizeof(struct cxl_extent);
	do {
		u32 nr_returned, current_total, current_gen_num;
		struct cxl_mbox_get_extent_in get_extent;

		get_extent = (struct cxl_mbox_get_extent_in) {
			.extent_cnt = cpu_to_le32(max_extent_count),
			.start_extent_index = cpu_to_le32(current_index),
		};

		mbox_cmd = (struct cxl_mbox_cmd) {
			.opcode = CXL_MBOX_OP_GET_DC_EXTENT_LIST,
			.payload_in = &get_extent,
			.size_in = sizeof(get_extent),
			.size_out = cxl_mbox->payload_size,
			.payload_out = extents,
			.min_out = sizeof(*extents),
		};

		rc = cxl_internal_send_cmd(cxl_mbox, &mbox_cmd);
		if (rc < 0)
			return rc;

		/* Save initial data */
		if (first) {
			total_expected = le32_to_cpu(extents->total_extent_count);
			initial_gen_num = le32_to_cpu(extents->generation_num);
			first = false;
		}

		nr_returned = le32_to_cpu(extents->returned_extent_count);
		if (nr_returned > max_extent_count ||
		    struct_size(extents, extent, nr_returned) > mbox_cmd.size_out) {
			dev_err(dev, "Extent list returned %u extents, asked for %u in %zu bytes\n",
				nr_returned, max_extent_count, mbox_cmd.size_out);
			return -EIO;
		}
		total_read += nr_returned;
		current_total = le32_to_cpu(extents->total_extent_count);
		current_gen_num = le32_to_cpu(extents->generation_num);

		dev_dbg(dev, "Got extent list %u-%u of %u generation Num:%u\n",
			current_index, total_read ? total_read - 1 : 0,
			current_total, current_gen_num);

		if (current_gen_num != initial_gen_num || total_expected != current_total) {
			dev_warn(dev, "Extent list change detected; gen %u != %u : cnt %u != %u\n",
				 current_gen_num, initial_gen_num,
				 total_expected, current_total);
			return -EAGAIN;
		}

		/* No progress with more expected: a buggy device would loop forever. */
		if (!nr_returned && total_expected > total_read) {
			dev_warn(dev, "Device returned 0 of %u remaining extents\n",
				 total_expected - total_read);
			return -EIO;
		}

		for (int i = 0; i < nr_returned; i++) {
			struct cxl_extent *extent = &extents->extent[i];
			struct range ext_range;

			ext_range.start = le64_to_cpu(extent->start_dpa);
			ext_range.end = ext_range.start +
					le64_to_cpu(extent->length) - 1;
			dev_dbg(dev, "Processing extent %u/%u %pra (%pUb) seq %u\n",
				current_index + i, total_expected, &ext_range,
				extent->uuid,
				le16_to_cpu(extent->shared_extn_seq));
			/*
			 * Track extents outside the current decoder's range in
			 * order to release its tag group as a whole.
			 */
			rc = stage_pending_extent(range_overlaps(dpa_range, &ext_range) ?
						  recovered : outside, extent);
			if (rc)
				return rc;
		}

		current_index += nr_returned;
	} while (total_expected > total_read);

	/* A tag group is recovered whole or released whole: complete each one */
	list_for_each_entry(pos, recovered, list) {
		import_uuid(&tag, pos->extent.uuid);
		if (!uuid_is_null(&tag))
			extract_tag_group(outside, &tag, recovered);
	}

	return 0;
}

static int __cxl_process_extent_list(struct cxl_dax_region *cxlr_dax)
{
	struct cxl_endpoint_decoder *cxled = cxlr_dax->cxled;
	struct cxl_memdev *cxlmd = cxlr_dax->cxlmd;
	struct cxl_memdev_state *mds = NULL;
	struct range dpa_range;
	LIST_HEAD(recovered);
	LIST_HEAD(outside);
	int rc;

	/*
	 * An admin's detach clears the decoder's region without waiting for
	 * this probe, and the memdev's removal waits only for an attached
	 * decoder, so the memdev can go away mid-scan.  Its driver state goes
	 * with it: hold cxl_memdev_rwsem across the read.
	 */
	guard(rwsem_read)(&cxl_memdev_rwsem);
	if (cxlmd->cxlds)
		mds = to_cxl_memdev_state(cxlmd->cxlds);
	if (!mds)
		return -ENXIO;

	/*
	 * Building a group goes through mds->dc_chain.group, shared with the
	 * event path, so hold its lock.  Stage into a private list so an event
	 * chain the device left open is not consumed as existing extents.
	 */
	guard(mutex)(&mds->dc_chain.lock);
	/* Held from the list read on: the decoder cannot change region mid-scan */
	guard(rwsem_read)(&cxl_rwsem.region);
	guard(rwsem_read)(&cxl_rwsem.dpa);
	if (cxled->cxld.region != cxlr_dax->cxlr || !cxled->dpa_res)
		return -ENXIO;

	/*
	 * The list covers every DC partition and region of the device.  This
	 * region's are the extents in its decoder's DPA range and the rest of
	 * their tag groups.
	 */
	dpa_range = (struct range) {
		.start = cxled->dpa_res->start,
		.end = cxled->dpa_res->end,
	};

	rc = cxl_read_extent_list(mds, &dpa_range, &recovered, &outside);
	drop_extent_group(&outside);

	/*
	 * Already accepted on the device: no Add response is sent for existing
	 * extents, and one that fails validation or online is released back to
	 * the device rather than dropped.
	 */
	if (!rc && !list_empty(&recovered))
		rc = cxl_add_pending(mds, &recovered, true);
	drop_extent_group(&recovered);
	/* Pairs with the acquire in cxl_validate_extent(); adds may proceed */
	smp_store_release(&cxlr_dax->extents_scanned, !rc);

	return rc;
}

#define CXL_READ_EXTENT_LIST_RETRY 10

/**
 * cxl_process_extent_list() - Read existing extents
 * @cxlr_dax: DAX region whose decoder's extents are read
 *
 * Issue the Get Dynamic Capacity Extent List command to the device
 * and add existing extents if found.
 *
 * A retry of 10 is somewhat arbitrary, however, extent changes should be
 * relatively rare while bringing up a region.  So 10 should be plenty.
 *
 * Return: 0 on success, -EAGAIN when the extent list generation changed on
 * every one of CXL_READ_EXTENT_LIST_RETRY reads, otherwise the mailbox or
 * extent-add error.
 */
int cxl_process_extent_list(struct cxl_dax_region *cxlr_dax)
{
	int retry = CXL_READ_EXTENT_LIST_RETRY;
	int rc;

	do {
		rc = __cxl_process_extent_list(cxlr_dax);
	} while (rc == -EAGAIN && --retry);

	return rc;
}

/*
 * Records were lost to a DC event log overflow (CXL r4.0 9.13.3).  A lost
 * add is still pending on the device and a lost release is still listed, so
 * only a forced removal changes what the host may use: capacity the host
 * holds that the device no longer lists.
 */
static void cxl_dc_resync(struct cxl_memdev_state *mds)
{
	struct range all = { .end = U64_MAX };
	int retry = CXL_READ_EXTENT_LIST_RETRY;
	struct device *dev = mds->cxlds.dev;
	LIST_HEAD(listed);
	LIST_HEAD(unused);
	int rc;

	guard(device)(&mds->cxlds.cxlmd->dev);
	guard(mutex)(&mds->dc_chain.lock);

	/* The lost records may be the rest of an open chain: drop it too */
	if (!list_empty(&mds->dc_chain.pending_extents) ||
	    mds->dc_chain.discard)
		cxl_dc_chain_abort(mds);

	guard(rwsem_read)(&cxl_rwsem.region);

	do {
		drop_extent_group(&listed);
		rc = cxl_read_extent_list(mds, &all, &listed, &unused);
	} while (rc == -EAGAIN && --retry);

	if (rc)
		dev_err(dev, "DC extent list not read after log overflow: %d\n", rc);
	else if (cxl_unlisted_group(mds, &listed))
		panic("%s: DC capacity forcibly released\n", dev_name(dev));
	drop_extent_group(&listed);
}

int cxl_get_dirty_count(struct cxl_memdev_state *mds, u32 *count)
{
	struct cxl_mailbox *cxl_mbox = &mds->cxlds.cxl_mbox;
	struct cxl_mbox_get_health_info_out hi;
	struct cxl_mbox_cmd mbox_cmd;
	int rc;

	mbox_cmd = (struct cxl_mbox_cmd) {
		.opcode = CXL_MBOX_OP_GET_HEALTH_INFO,
		.size_out = sizeof(hi),
		.payload_out = &hi,
	};

	rc = cxl_internal_send_cmd(cxl_mbox, &mbox_cmd);
	if (!rc)
		*count = le32_to_cpu(hi.dirty_shutdown_cnt);

	return rc;
}
EXPORT_SYMBOL_NS_GPL(cxl_get_dirty_count, "CXL");

int cxl_arm_dirty_shutdown(struct cxl_memdev_state *mds)
{
	struct cxl_mailbox *cxl_mbox = &mds->cxlds.cxl_mbox;
	struct cxl_mbox_cmd mbox_cmd;
	struct cxl_mbox_set_shutdown_state_in in = {
		.state = 1
	};

	mbox_cmd = (struct cxl_mbox_cmd) {
		.opcode = CXL_MBOX_OP_SET_SHUTDOWN_STATE,
		.size_in = sizeof(in),
		.payload_in = &in,
	};

	return cxl_internal_send_cmd(cxl_mbox, &mbox_cmd);
}
EXPORT_SYMBOL_NS_GPL(cxl_arm_dirty_shutdown, "CXL");

int cxl_set_timestamp(struct cxl_memdev_state *mds)
{
	struct cxl_mailbox *cxl_mbox = &mds->cxlds.cxl_mbox;
	struct cxl_mbox_cmd mbox_cmd;
	struct cxl_mbox_set_timestamp_in pi;
	int rc;

	pi.timestamp = cpu_to_le64(ktime_get_real_ns());
	mbox_cmd = (struct cxl_mbox_cmd) {
		.opcode = CXL_MBOX_OP_SET_TIMESTAMP,
		.size_in = sizeof(pi),
		.payload_in = &pi,
	};

	rc = cxl_internal_send_cmd(cxl_mbox, &mbox_cmd);
	/*
	 * Command is optional. Devices may have another way of providing
	 * a timestamp, or may return all 0s in timestamp fields.
	 * Don't report an error if this command isn't supported
	 */
	if (rc && (mbox_cmd.return_code != CXL_MBOX_CMD_RC_UNSUPPORTED))
		return rc;

	return 0;
}
EXPORT_SYMBOL_NS_GPL(cxl_set_timestamp, "CXL");

int cxl_mem_get_poison(struct cxl_memdev *cxlmd, u64 offset, u64 len,
		       struct cxl_region *cxlr)
{
	struct cxl_memdev_state *mds = to_cxl_memdev_state(cxlmd->cxlds);
	struct cxl_mailbox *cxl_mbox = &cxlmd->cxlds->cxl_mbox;
	struct cxl_mbox_poison_out *po;
	struct cxl_mbox_poison_in pi;
	int nr_records = 0;
	int rc;

	if (!len)
		return 0;

	ACQUIRE(mutex_intr, lock)(&mds->poison.mutex);
	if ((rc = ACQUIRE_ERR(mutex_intr, &lock)))
		return rc;

	po = mds->poison.list_out;
	pi.offset = cpu_to_le64(offset);
	pi.length = cpu_to_le64(len / CXL_POISON_LEN_MULT);

	do {
		struct cxl_mbox_cmd mbox_cmd = (struct cxl_mbox_cmd){
			.opcode = CXL_MBOX_OP_GET_POISON,
			.size_in = sizeof(pi),
			.payload_in = &pi,
			.size_out = cxl_mbox->payload_size,
			.payload_out = po,
			.min_out = struct_size(po, record, 0),
		};

		rc = cxl_internal_send_cmd(cxl_mbox, &mbox_cmd);
		if (rc)
			break;

		if (!le16_to_cpu(po->count)) {
			dev_dbg(&cxlmd->dev, "Poison empty payload!\n");
			break;
		}

		for (int i = 0; i < le16_to_cpu(po->count); i++)
			trace_cxl_poison(cxlmd, cxlr, &po->record[i],
					 po->flags, po->overflow_ts,
					 CXL_POISON_TRACE_LIST);

		/* Protect against an uncleared _FLAG_MORE */
		nr_records = nr_records + le16_to_cpu(po->count);
		if (nr_records >= mds->poison.max_errors) {
			dev_dbg(&cxlmd->dev, "Max Error Records reached: %d\n",
				nr_records);
			break;
		}
	} while (po->flags & CXL_POISON_FLAG_MORE);

	return rc;
}
EXPORT_SYMBOL_NS_GPL(cxl_mem_get_poison, "CXL");

static void free_poison_buf(void *buf)
{
	kvfree(buf);
}

/* Get Poison List output buffer is protected by mds->poison.lock */
static int cxl_poison_alloc_buf(struct cxl_memdev_state *mds)
{
	struct cxl_mailbox *cxl_mbox = &mds->cxlds.cxl_mbox;

	mds->poison.list_out = kvmalloc(cxl_mbox->payload_size, GFP_KERNEL);
	if (!mds->poison.list_out)
		return -ENOMEM;

	return devm_add_action_or_reset(mds->cxlds.dev, free_poison_buf,
					mds->poison.list_out);
}

int cxl_poison_state_init(struct cxl_memdev_state *mds)
{
	int rc;

	if (!test_bit(CXL_POISON_ENABLED_LIST, mds->poison.enabled_cmds))
		return 0;

	rc = cxl_poison_alloc_buf(mds);
	if (rc) {
		clear_bit(CXL_POISON_ENABLED_LIST, mds->poison.enabled_cmds);
		return rc;
	}

	mutex_init(&mds->poison.mutex);
	return 0;
}
EXPORT_SYMBOL_NS_GPL(cxl_poison_state_init, "CXL");

int cxl_mailbox_init(struct cxl_mailbox *cxl_mbox, struct device *host)
{
	if (!cxl_mbox || !host)
		return -EINVAL;

	cxl_mbox->host = host;
	mutex_init(&cxl_mbox->mbox_mutex);
	mutex_init(&cxl_mbox->feat_mutex);
	rcuwait_init(&cxl_mbox->mbox_wait);

	return 0;
}
EXPORT_SYMBOL_NS_GPL(cxl_mailbox_init, "CXL");

struct cxl_memdev_state *cxl_memdev_state_create(struct device *dev, u64 serial,
						 u16 dvsec)
{
	struct cxl_memdev_state *mds;
	int rc;

	mds = devm_cxl_dev_state_create(dev, CXL_DEVTYPE_CLASSMEM, serial,
					dvsec, struct cxl_memdev_state, cxlds,
					true);
	if (!mds) {
		dev_err(dev, "No memory available\n");
		return ERR_PTR(-ENOMEM);
	}

	mutex_init(&mds->event.log_lock);
	INIT_LIST_HEAD(&mds->dc_chain.pending_extents);
	INIT_LIST_HEAD(&mds->dc_chain.tag_groups);
	mutex_init(&mds->dc_chain.lock);

	rc = devm_add_action_or_reset(dev, clear_pending_extents, mds);
	if (rc)
		return ERR_PTR(rc);

	return mds;
}
EXPORT_SYMBOL_NS_GPL(cxl_memdev_state_create, "CXL");

void __init cxl_mbox_init(void)
{
	struct dentry *mbox_debugfs;

	mbox_debugfs = cxl_debugfs_create_dir("mbox");
	debugfs_create_bool("raw_allow_all", 0600, mbox_debugfs,
			    &cxl_raw_allow_all);
}
