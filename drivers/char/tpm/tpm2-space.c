// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2016 Intel Corporation
 *
 * Authors:
 * Jarkko Sakkinen <jarkko.sakkinen@linux.intel.com>
 *
 * Maintained by: <tpmdd-devel@lists.sourceforge.net>
 *
 * This file contains TPM2 protocol implementations of the commands
 * used by the kernel internally.
 */

#include <linux/gfp.h>
#include <linux/sizes.h>
#include <linux/unaligned.h>
#include "tpm.h"

struct tpm_space_buffers {
	u8 context[SZ_16K];
	u8 session[SZ_16K];
};

void tpm2_space_flush(struct tpm_chip *chip, const struct tpm_space *space)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(space->handles.session); i++) {
		if (space->handles.session[i])
			tpm2_flush_context(chip, space->handles.session[i]);
	}
}

int tpm2_space_init(struct tpm_space *space)
{
	space->buffers = kvzalloc_obj(*space->buffers);
	return space->buffers ? 0 : -ENOMEM;
}

void tpm2_space_free(struct tpm_space *space)
{
	kvfree(space->buffers);
}

int tpm2_load_context(struct tpm_chip *chip, const u8 *buf,
		      unsigned int *offset, u32 *handle)
{
	const struct tpm2_context *ctx;
	unsigned int body_size;
	int rc;

	struct tpm_buf *tbuf __free(kfree) = kzalloc(TPM_BUFSIZE, GFP_KERNEL);
	if (!tbuf)
		return -ENOMEM;

	tpm_buf_init(tbuf, TPM_BUFSIZE);
	tpm_buf_reset(tbuf, TPM2_ST_NO_SESSIONS, TPM2_CC_CONTEXT_LOAD);

	ctx = (const struct tpm2_context *)&buf[*offset];
	body_size = sizeof(*ctx) + be16_to_cpu(ctx->blob_size);
	tpm_buf_append(tbuf, &buf[*offset], body_size);

	rc = tpm_transmit_cmd(chip, tbuf, 4, NULL);
	if (rc < 0) {
		dev_warn(&chip->dev, "%s: failed with a system error %d\n",
			 __func__, rc);
		return -EFAULT;
	} else if (tpm2_rc_value(rc) == TPM2_RC_HANDLE ||
		   rc == TPM2_RC_REFERENCE_H0) {
		/*
		 * TPM_RC_HANDLE means that the session context can't
		 * be loaded because of an internal counter mismatch
		 * that makes the TPM think there might have been a
		 * replay.  This might happen if the context was saved
		 * and loaded outside the space.
		 *
		 * TPM_RC_REFERENCE_H0 means the session has been
		 * flushed outside the space
		 */
		*handle = 0;
		*offset += body_size;
		return -ENOENT;
	} else if (tpm2_rc_value(rc) == TPM2_RC_INTEGRITY) {
		return -EINVAL;
	} else if (rc > 0) {
		dev_warn(&chip->dev, "%s: failed with a TPM error 0x%04X\n",
			 __func__, rc);
		return -EFAULT;
	}

	*handle = be32_to_cpup((__be32 *)&tbuf->data[TPM_HEADER_SIZE]);
	*offset += body_size;
	return 0;
}

int tpm2_save_context(struct tpm_chip *chip, u32 handle, u8 *buf,
		      unsigned int buf_size, unsigned int *offset)
{
	unsigned int body_size;
	int rc;

	struct tpm_buf *tbuf __free(kfree) = kzalloc(TPM_BUFSIZE, GFP_KERNEL);
	if (!tbuf)
		return -ENOMEM;

	tpm_buf_init(tbuf, TPM_BUFSIZE);
	tpm_buf_reset(tbuf, TPM2_ST_NO_SESSIONS, TPM2_CC_CONTEXT_SAVE);
	tpm_buf_append_u32(tbuf, handle);

	rc = tpm_transmit_cmd(chip, tbuf, 0, NULL);
	if (rc < 0) {
		dev_warn(&chip->dev, "%s: failed with a system error %d\n",
			 __func__, rc);
		return -EFAULT;
	} else if (tpm2_rc_value(rc) == TPM2_RC_REFERENCE_H0) {
		return -ENOENT;
	} else if (rc) {
		dev_warn(&chip->dev, "%s: failed with a TPM error 0x%04X\n",
			 __func__, rc);
		return -EFAULT;
	}

	body_size = tpm_buf_length(tbuf) - TPM_HEADER_SIZE;
	if ((*offset + body_size) > buf_size) {
		dev_warn(&chip->dev, "%s: out of backing storage\n", __func__);
		return -ENOMEM;
	}

	memcpy(&buf[*offset], &tbuf->data[TPM_HEADER_SIZE], body_size);
	*offset += body_size;
	return 0;
}

void tpm2_flush_space(struct tpm_chip *chip)
{
	struct tpm_space *space = &chip->work_space;
	int i;

	for (i = 0; i < ARRAY_SIZE(space->handles.context); i++)
		if (space->handles.context[i] && ~space->handles.context[i])
			tpm2_flush_context(chip, space->handles.context[i]);

	tpm2_space_flush(chip, space);
}

static int tpm2_load_space(struct tpm_chip *chip, const struct tpm_space *src)
{
	struct tpm_space *space = &chip->work_space;
	unsigned int offset;
	int i;
	int rc;

	for (i = 0, offset = 0; i < ARRAY_SIZE(space->handles.context); i++) {
		if (!space->handles.context[i])
			continue;

		/* sanity check, should never happen */
		if (~space->handles.context[i]) {
			dev_err(&chip->dev, "context table is inconsistent");
			return -EFAULT;
		}

		rc = tpm2_load_context(chip, src->buffers->context, &offset,
				       &space->handles.context[i]);
		if (rc)
			return rc;
	}

	for (i = 0, offset = 0; i < ARRAY_SIZE(space->handles.session); i++) {
		u32 handle;

		if (!space->handles.session[i])
			continue;

		rc = tpm2_load_context(chip, src->buffers->session, &offset, &handle);
		if (rc == -ENOENT) {
			space->handles.session[i] = 0;
			continue;
		}
		if (rc)
			return rc;
		if (handle != space->handles.session[i]) {
			unsigned int j;

			dev_warn(&chip->dev, "session restored to wrong handle\n");
			for (j = 0; j < ARRAY_SIZE(space->handles.session); j++)
				if (space->handles.session[j] == handle)
					break;
			if (j == ARRAY_SIZE(space->handles.session))
				tpm2_flush_context(chip, handle);
			return -EFAULT;
		}
	}

	return 0;
}

static int tpm2_map_command(struct tpm_chip *chip, u32 attrs, u8 *cmd)
{
	const struct tpm_space *space = &chip->work_space;
	unsigned int nr_handles = tpm2_cmd_handles(attrs);
	u8 *p = cmd + TPM_HEADER_SIZE;
	unsigned int i;

	for (i = 0; i < nr_handles; i++, p += sizeof(u32)) {
		u32 handle = get_unaligned_be32(p);
		u32 slot;

		if (tpm2_handle_mso(handle) != TPM2_MSO_VOLATILE)
			continue;

		slot = 0xFFFFFF - (handle & 0xFFFFFF);
		if (slot >= ARRAY_SIZE(space->handles.context) || !space->handles.context[slot])
			return -EINVAL;
		put_unaligned_be32(space->handles.context[slot], p);
	}

	return 0;
}

static int tpm_find_and_validate_cc(struct tpm_chip *chip, const void *cmd,
				    size_t len, u32 *cc_attrs)
{
	const struct tpm_header *header = cmd;
	size_t handle_bytes;
	u32 cc, attrs;
	int i;

	if (len < TPM_HEADER_SIZE || !chip->nr_commands)
		return -EINVAL;

	cc = be32_to_cpu(header->ordinal);

	i = tpm2_find_cc(chip, cc);
	if (i < 0) {
		dev_dbg(&chip->dev, "0x%04X is an invalid command\n", cc);
		return -EOPNOTSUPP;
	}

	attrs = chip->cc_attrs_tbl[i];
	handle_bytes = sizeof(u32) * tpm2_cmd_handles(attrs);
	if (len < TPM_HEADER_SIZE + handle_bytes) {
		dev_dbg(&chip->dev, "%s: insufficient command length %zu",
			__func__, len);
		return -EINVAL;
	}

	*cc_attrs = attrs;
	return 0;
}

int tpm2_prepare_space(struct tpm_chip *chip, const struct tpm_space *space,
		       u8 *cmd, size_t cmdsiz)
{
	u32 attrs;
	int rc;

	if (!space)
		return 0;

	rc = tpm_find_and_validate_cc(chip, cmd, cmdsiz, &attrs);
	if (rc)
		return rc;

	chip->work_space.handles = space->handles;

	rc = tpm2_load_space(chip, space);
	if (rc)
		goto err_flush;

	rc = tpm2_map_command(chip, attrs, cmd);
	if (rc)
		goto err_flush;

	chip->last_cc_attrs = attrs;
	return 0;

err_flush:
	tpm2_flush_space(chip);
	return rc;
}

static bool tpm2_add_session(struct tpm_chip *chip, u32 handle)
{
	struct tpm_space *space = &chip->work_space;
	int i;

	for (i = 0; i < ARRAY_SIZE(space->handles.session); i++)
		if (space->handles.session[i] == 0)
			break;

	if (i == ARRAY_SIZE(space->handles.session))
		return false;

	space->handles.session[i] = handle;
	return true;
}

static u32 tpm2_map_to_vhandle(struct tpm_space *space, u32 phandle, bool alloc)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(space->handles.context); i++) {
		if (alloc) {
			if (!space->handles.context[i]) {
				space->handles.context[i] = phandle;
				break;
			}
		} else if (space->handles.context[i] == phandle)
			break;
	}

	if (i == ARRAY_SIZE(space->handles.context))
		return 0;

	return TPM2_HT_TRANSIENT | (0xFFFFFF - i);
}

static int tpm2_map_response_header(struct tpm_chip *chip, u8 *rsp)
{
	struct tpm_space *space = &chip->work_space;
	struct tpm_header *header = (struct tpm_header *)rsp;
	u32 phandle;
	u32 vhandle;

	if (be32_to_cpu(header->return_code) != TPM2_RC_SUCCESS)
		return 0;

	if (!(chip->last_cc_attrs & BIT(TPM2_CC_ATTR_RHANDLE)))
		return 0;

	phandle = get_unaligned_be32(rsp + TPM_HEADER_SIZE);
	switch (tpm2_handle_mso(phandle)) {
	case TPM2_MSO_VOLATILE:
		vhandle = tpm2_map_to_vhandle(space, phandle, true);
		if (!vhandle)
			goto out_no_slots;

		put_unaligned_be32(vhandle, rsp + TPM_HEADER_SIZE);
		break;
	case TPM2_MSO_SESSION:
	case TPM2_MSO_POLICY:
		if (!tpm2_add_session(chip, phandle))
			goto out_no_slots;
		break;
	default:
		dev_err(&chip->dev, "%s: unknown handle 0x%08X\n",
			__func__, phandle);
		break;
	}

	return 0;
out_no_slots:
	tpm2_flush_context(chip, phandle);
	dev_warn(&chip->dev, "%s: out of slots for 0x%08X\n", __func__,
		 phandle);
	return -ENOMEM;
}

struct tpm2_cap_handles {
	u8 more_data;
	__be32 capability;
	__be32 count;
	__be32 handles[];
} __packed;

static int tpm2_map_response_body(struct tpm_chip *chip, u8 *rsp, size_t len)
{
	struct tpm_space *space = &chip->work_space;
	struct tpm_header *header = (struct tpm_header *)rsp;
	struct tpm2_cap_handles *data;
	u32 cc, count, i, j;

	cc = chip->last_cc_attrs & TPM2_CC_MASK;
	if (cc != TPM2_CC_GET_CAPABILITY ||
	    be32_to_cpu(header->return_code) != TPM2_RC_SUCCESS) {
		return 0;
	}

	if (len < TPM_HEADER_SIZE + sizeof(*data))
		return -EFAULT;

	data = (void *)&rsp[TPM_HEADER_SIZE];
	if (be32_to_cpu(data->capability) != TPM2_CAP_HANDLES)
		return 0;

	count = be32_to_cpu(data->count);
	if (len - TPM_HEADER_SIZE != struct_size(data, handles, count))
		return -EFAULT;

	for (i = 0, j = 0; i < count; i++) {
		u32 handle = be32_to_cpu(data->handles[i]);

		if (tpm2_handle_mso(handle) == TPM2_MSO_VOLATILE) {
			handle = tpm2_map_to_vhandle(space, handle, false);
			if (!handle)
				continue;
		}
		data->handles[j++] = cpu_to_be32(handle);
	}

	header->length = cpu_to_be32(TPM_HEADER_SIZE + struct_size(data, handles, j));
	data->count = cpu_to_be32(j);
	return 0;
}

static int tpm2_save_space(struct tpm_chip *chip, struct tpm_space *dst)
{
	struct tpm_space *space = &chip->work_space;
	struct tpm_space_buffers *buffers = space->buffers;
	unsigned int context_size = 0;
	unsigned int session_size = 0;
	int i;
	int rc;

	for (i = 0; i < ARRAY_SIZE(space->handles.context); i++) {
		if (!(space->handles.context[i] && ~space->handles.context[i]))
			continue;

		rc = tpm2_save_context(chip, space->handles.context[i],
				       buffers->context, sizeof(buffers->context),
				       &context_size);
		if (rc == -ENOENT) {
			space->handles.context[i] = 0;
			continue;
		} else if (rc)
			return rc;

		tpm2_flush_context(chip, space->handles.context[i]);
		space->handles.context[i] = ~0;
	}

	for (i = 0; i < ARRAY_SIZE(space->handles.session); i++) {
		if (!space->handles.session[i])
			continue;

		rc = tpm2_save_context(chip, space->handles.session[i],
				       buffers->session, sizeof(buffers->session),
				       &session_size);
		if (rc == -ENOENT)
			space->handles.session[i] = 0;
		else if (rc)
			return rc;
	}

	if (context_size)
		memcpy(dst->buffers->context, buffers->context, context_size);
	if (session_size)
		memcpy(dst->buffers->session, buffers->session, session_size);

	return 0;
}

int tpm2_commit_space(struct tpm_chip *chip, struct tpm_space *space,
		      void *buf, size_t *bufsiz)
{
	const struct tpm_header *header = buf;
	int rc;

	if (!space)
		return 0;

	rc = tpm2_map_response_header(chip, buf);
	if (rc)
		goto err_flush;

	rc = tpm2_map_response_body(chip, buf, *bufsiz);
	if (rc)
		goto err_flush;

	rc = tpm2_save_space(chip, space);
	if (rc)
		goto err_flush;

	*bufsiz = be32_to_cpu(header->length);

	space->handles = chip->work_space.handles;

	return 0;

err_flush:
	tpm2_flush_space(chip);
	dev_err(&chip->dev, "%s: error %d\n", __func__, rc);
	return rc;
}
