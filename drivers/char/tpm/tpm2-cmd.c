// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2014, 2015 Intel Corporation
 * Copyright (C) 2018 James.Bottomley@HansenPartnership.com
 * Copyright (C) 2026 Opinsys Oy
 *
 * Authors:
 * Jarkko Sakkinen <jarkko.sakkinen@linux.intel.com>
 *
 * Maintained by: <tpmdd-devel@lists.sourceforge.net>
 *
 * This file contains TPM2 protocol implementations of the commands
 * used by the kernel internally.
 */

#include "linux/dev_printk.h"
#include "linux/tpm.h"
#include "tpm.h"
#include <crypto/hash_info.h>
#include <crypto/sha2.h>
#include <linux/unaligned.h>

static bool disable_pcr_integrity;
module_param(disable_pcr_integrity, bool, 0444);
MODULE_PARM_DESC(disable_pcr_integrity, "Disable integrity protection of TPM2_PCR_Extend");

static const struct tpm2_hash tpm2_hash_map[] = {
	{HASH_ALGO_SHA1, TCG_ALG_SHA1},
	{HASH_ALGO_SHA256, TCG_ALG_SHA256},
	{HASH_ALGO_SHA384, TCG_ALG_SHA384},
	{HASH_ALGO_SHA512, TCG_ALG_SHA512},
	{HASH_ALGO_SM3_256, TCG_ALG_SM3_256},
};

int tpm2_find_hash_alg(unsigned int crypto_id)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(tpm2_hash_map); i++)
		if (crypto_id == tpm2_hash_map[i].crypto_id)
			return tpm2_hash_map[i].tpm_id;

	return -EINVAL;
}
EXPORT_SYMBOL_GPL(tpm2_find_hash_alg);

int tpm2_get_timeouts(struct tpm_chip *chip)
{
	chip->timeout_a = msecs_to_jiffies(TPM2_TIMEOUT_A);
	chip->timeout_b = msecs_to_jiffies(TPM2_TIMEOUT_B);
	chip->timeout_c = msecs_to_jiffies(TPM2_TIMEOUT_C);
	chip->timeout_d = msecs_to_jiffies(TPM2_TIMEOUT_D);
	chip->flags |= TPM_CHIP_FLAG_HAVE_TIMEOUTS;
	return 0;
}

/*
 * Contains the maximum durations in milliseconds for TPM2 commands.
 */
static const struct {
	unsigned long ordinal;
	unsigned long duration;
} tpm2_ordinal_duration_map[] = {
	{TPM2_CC_STARTUP, 750},
	{TPM2_CC_SELF_TEST, 4000},
	{TPM2_CC_GET_RANDOM, 2000},
	{TPM2_CC_SEQUENCE_UPDATE, 750},
	{TPM2_CC_SEQUENCE_COMPLETE, 750},
	{TPM2_CC_EVENT_SEQUENCE_COMPLETE, 750},
	{TPM2_CC_HASH_SEQUENCE_START, 750},
	{TPM2_CC_VERIFY_SIGNATURE, 30000},
	{TPM2_CC_PCR_EXTEND, 750},
	{TPM2_CC_HIERARCHY_CONTROL, 2000},
	{TPM2_CC_HIERARCHY_CHANGE_AUTH, 2000},
	{TPM2_CC_GET_CAPABILITY, 750},
	{TPM2_CC_NV_READ, 2000},
	{TPM2_CC_CREATE_PRIMARY, 300000},
	{TPM2_CC_CREATE, 300000},
	{TPM2_CC_CREATE_LOADED, 300000},
};

/**
 * tpm2_calc_ordinal_duration() - Calculate the maximum command duration
 * @ordinal: TPM command ordinal.
 *
 * Returns the maximum amount of time the chip is expected by kernel to
 * take in jiffies.
 */
unsigned long tpm2_calc_ordinal_duration(u32 ordinal)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(tpm2_ordinal_duration_map); i++)
		if (ordinal == tpm2_ordinal_duration_map[i].ordinal)
			return msecs_to_jiffies(tpm2_ordinal_duration_map[i].duration);

	return msecs_to_jiffies(TPM2_DURATION_DEFAULT);
}

/**
 * tpm2_pcr_read() - read a PCR value
 * @chip:	TPM chip to use.
 * @pcr_idx:	index of the PCR to read.
 * @digest:	PCR bank and buffer current PCR value is written to.
 * @digest_size_ptr:	pointer to variable that stores the digest size.
 *
 * Return: Same as with tpm_transmit_cmd.
 */
int tpm2_pcr_read(struct tpm_chip *chip, u32 pcr_idx,
		  struct tpm_digest *digest, u16 *digest_size_ptr)
{
	u8 pcr_select[TPM2_PCR_SELECT_MIN] = {0};
	struct tpm_buf *buf = tpm_chip_buf(chip);
	struct tpm2_pcr_read_out *out;
	u16 expected_digest_size = 0;
	u16 digest_size;
	int rc;
	int i;

	if (pcr_idx >= TPM2_PLATFORM_PCR)
		return -EINVAL;

	if (!digest_size_ptr) {
		for (i = 0; i < chip->nr_allocated_banks &&
		     chip->allocated_banks[i].alg_id != digest->alg_id; i++)
			;

		if (i == chip->nr_allocated_banks)
			return -EINVAL;

		expected_digest_size = chip->allocated_banks[i].digest_size;
	}

	tpm_buf_init(buf, TPM_BUFSIZE, TPM2_ST_NO_SESSIONS, TPM2_CC_PCR_READ);

	pcr_select[pcr_idx >> 3] = 1 << (pcr_idx & 0x7);

	tpm_buf_append_u32(buf, 1);
	tpm_buf_append_u16(buf, digest->alg_id);
	tpm_buf_append_u8(buf, TPM2_PCR_SELECT_MIN);
	tpm_buf_append(buf, (const unsigned char *)pcr_select,
		       sizeof(pcr_select));

	rc = tpm_transmit_cmd(chip, 0, "TPM2_PCR_Read");
	if (rc)
		return rc;

	out = (struct tpm2_pcr_read_out *)&buf->data[TPM_HEADER_SIZE];
	digest_size = be16_to_cpu(out->digest_size);
	if (digest_size > sizeof(digest->digest) ||
	    (!digest_size_ptr && digest_size != expected_digest_size))
		return -EINVAL;

	if (digest_size_ptr)
		*digest_size_ptr = digest_size;

	memcpy(digest->digest, out->digest, digest_size);
	return rc;
}

/**
 * tpm2_pcr_extend() - extend a PCR value
 *
 * @chip:	TPM chip to use.
 * @pcr_idx:	index of the PCR.
 * @digests:	list of pcr banks and corresponding digest values to extend.
 *
 * Return: Same as with tpm_transmit_cmd.
 */
int tpm2_pcr_extend(struct tpm_chip *chip, u32 pcr_idx,
		    struct tpm_digest *digests)
{
	struct tpm_buf *buf = tpm_chip_buf(chip);
	int rc;
	int i;

	if (!disable_pcr_integrity) {
		rc = tpm2_start_auth_session(chip);
		if (rc)
			return rc;
	}

	tpm_buf_init(buf, TPM_BUFSIZE, TPM2_ST_SESSIONS, TPM2_CC_PCR_EXTEND);

	if (!disable_pcr_integrity) {
		__be32 pcr_idx_be = cpu_to_be32(pcr_idx);

		rc = tpm_buf_append_name(chip, pcr_idx, &pcr_idx_be, sizeof(pcr_idx_be));
		if (rc)
			return rc;
		tpm_buf_append_hmac_session(chip, 0, NULL, 0);
	} else {
		tpm_buf_append_handle(buf, pcr_idx);
		tpm_buf_append_empty_auth(buf, TPM2_RS_PW);
	}

	tpm_buf_append_u32(buf, chip->nr_allocated_banks);

	for (i = 0; i < chip->nr_allocated_banks; i++) {
		tpm_buf_append_u16(buf, digests[i].alg_id);
		tpm_buf_append(buf, (const unsigned char *)&digests[i].digest,
			       chip->allocated_banks[i].digest_size);
	}

	return tpm_transmit_cmd(chip, 0, "TPM2_PCR_Extend");
}

/**
 * tpm2_get_random() - get random bytes from the TPM RNG
 *
 * @chip:	a &tpm_chip instance
 * @dest:	destination buffer
 * @max:	the max number of random bytes to pull
 *
 * Return:
 *   size of the buffer on success,
 *   -errno otherwise (positive TPM return codes are masked to -EIO)
 */
int tpm2_get_random(struct tpm_chip *chip, u8 *dest, size_t max)
{
	struct tpm_buf *buf = tpm_chip_buf(chip);
	struct tpm2_get_random_out *out;
	struct tpm_header *head;
	u32 num_bytes = max;
	u8 *dest_ptr = dest;
	int retries = 5;
	int total = 0;
	off_t offset;
	u32 recd;
	u16 tag;
	int err;

	if (!num_bytes || max > TPM_MAX_RNG_DATA)
		return -EINVAL;

	err = tpm2_start_auth_session(chip);
	if (err)
		return err;

	tag = tpm2_chip_auth(chip) ? TPM2_ST_SESSIONS : TPM2_ST_NO_SESSIONS;
	tpm_buf_init(buf, TPM_BUFSIZE, tag, TPM2_CC_GET_RANDOM);

	for (;;) {
		if (tag == TPM2_ST_SESSIONS)
			tpm_buf_append_hmac_session(chip,
						    TPM2_SA_ENCRYPT |
						    TPM2_SA_CONTINUE_SESSION,
						    NULL, 0);
		tpm_buf_append_u16(buf, num_bytes);

		err = tpm_transmit_cmd(chip, offsetof(struct tpm2_get_random_out, buffer),
				       "TPM2_GetRandom");
		if (err) {
			if (err > 0)
				err = -EIO;
			tpm2_end_auth_session(chip);
			return err;
		}

		head = (struct tpm_header *)buf->data;
		offset = TPM_HEADER_SIZE;
		/* Skip the parameter size field: */
		if (be16_to_cpu(head->tag) == TPM2_ST_SESSIONS)
			offset += 4;

		out = (struct tpm2_get_random_out *)&buf->data[offset];
		recd = min_t(u32, be16_to_cpu(out->size), num_bytes);
		if (tpm_buf_length(buf) <
		    offset +
		    offsetof(struct tpm2_get_random_out, buffer) +
		    recd) {
			tpm2_end_auth_session(chip);
			return -EFAULT;
		}
		memcpy(dest_ptr, out->buffer, recd);

		dest_ptr += recd;
		total += recd;
		num_bytes -= recd;
		if (!num_bytes || !retries--)
			break;
		tpm_buf_reset(buf, tag, TPM2_CC_GET_RANDOM);
	}

	return total ? total : -EIO;
}

/**
 * tpm2_flush_context() - execute a TPM2_FlushContext command
 * @chip:	TPM chip to use
 * @handle:	context handle
 */
void tpm2_flush_context(struct tpm_chip *chip, u32 handle)
{
	struct tpm_buf *buf = tpm_chip_buf(chip);

	tpm_buf_init(buf, TPM_BUFSIZE, TPM2_ST_NO_SESSIONS, TPM2_CC_FLUSH_CONTEXT);
	tpm_buf_append_u32(buf, handle);

	tpm_transmit_cmd(chip, 0, "TPM2_FlushContext");
}
EXPORT_SYMBOL_GPL(tpm2_flush_context);

/**
 * tpm2_get_tpm_pt() - get value of a TPM_CAP_TPM_PROPERTIES type property
 * @chip:		a &tpm_chip instance
 * @property_id:	property ID.
 * @value:		output variable.
 * @desc:		passed to tpm_transmit_cmd()
 *
 * Return:
 *   0 on success,
 *   -errno or a TPM return code otherwise
 */
ssize_t tpm2_get_tpm_pt(struct tpm_chip *chip, u32 property_id,  u32 *value,
			const char *desc)
{
	struct tpm_buf *buf = tpm_chip_buf(chip);
	struct tpm2_get_cap_out *out;
	int rc;

	tpm_buf_init(buf, TPM_BUFSIZE, TPM2_ST_NO_SESSIONS, TPM2_CC_GET_CAPABILITY);
	tpm_buf_append_u32(buf, TPM2_CAP_TPM_PROPERTIES);
	tpm_buf_append_u32(buf, property_id);
	tpm_buf_append_u32(buf, 1);
	rc = tpm_transmit_cmd(chip, 0, NULL);
	if (!rc) {
		out = (struct tpm2_get_cap_out *)
			&buf->data[TPM_HEADER_SIZE];
		/*
		 * To prevent failing boot up of some systems, Infineon TPM2.0
		 * returns SUCCESS on TPM2_Startup in field upgrade mode. Also
		 * the TPM2_Getcapability command returns a zero length list
		 * in field upgrade mode.
		 */
		if (be32_to_cpu(out->property_cnt) > 0)
			*value = be32_to_cpu(out->value);
		else
			rc = -ENODATA;
	}
	return rc;
}
EXPORT_SYMBOL_GPL(tpm2_get_tpm_pt);

/**
 * tpm2_shutdown() - send a TPM shutdown command
 *
 * Sends a TPM shutdown command. The shutdown command is used in call
 * sites where the system is going down. If it fails, there is not much
 * that can be done except print an error message.
 *
 * @chip:		a &tpm_chip instance
 * @shutdown_type:	TPM_SU_CLEAR or TPM_SU_STATE.
 */
void tpm2_shutdown(struct tpm_chip *chip, u16 shutdown_type)
{
	struct tpm_buf *buf = tpm_chip_buf(chip);

	tpm_buf_init(buf, TPM_BUFSIZE, TPM2_ST_NO_SESSIONS, TPM2_CC_SHUTDOWN);
	tpm_buf_append_u16(buf, shutdown_type);
	tpm_transmit_cmd(chip, 0, "TPM2_Shutdown");
}

/**
 * tpm2_do_selftest() - ensure that all self tests have passed
 *
 * @chip: TPM chip to use
 *
 * Return: Same as with tpm_transmit_cmd.
 *
 * The TPM can either run all self tests synchronously and then return
 * RC_SUCCESS once all tests were successful. Or it can choose to run the tests
 * asynchronously and return RC_TESTING immediately while the self tests still
 * execute in the background. This function handles both cases and waits until
 * all tests have completed.
 */
static int tpm2_do_selftest(struct tpm_chip *chip)
{
	struct tpm_buf *buf = tpm_chip_buf(chip);
	int full;
	int rc;

	for (full = 0; full < 2; full++) {
		tpm_buf_init(buf, TPM_BUFSIZE, TPM2_ST_NO_SESSIONS, TPM2_CC_SELF_TEST);
		tpm_buf_append_u8(buf, full);
		rc = tpm_transmit_cmd(chip, 0, "TPM2_SelfTest");
		if (rc == TPM2_RC_TESTING)
			rc = TPM2_RC_SUCCESS;
		if (rc == TPM2_RC_INITIALIZE || rc == TPM2_RC_SUCCESS)
			return rc;
	}

	return rc;
}

/**
 * tpm2_probe() - probe for the TPM 2.0 protocol
 * @chip:	a &tpm_chip instance
 *
 * Send an idempotent TPM 2.0 command and see whether there is TPM2 chip in the
 * other end based on the response tag. The flag TPM_CHIP_FLAG_TPM2 is set by
 * this function if this is the case.
 *
 * Return:
 *   0 on success,
 *   -errno otherwise
 */
int tpm2_probe(struct tpm_chip *chip)
{
	struct tpm_buf *buf = tpm_chip_buf(chip);
	struct tpm_header *out;
	int rc;

	tpm_buf_init(buf, TPM_BUFSIZE, TPM2_ST_NO_SESSIONS, TPM2_CC_GET_CAPABILITY);
	tpm_buf_append_u32(buf, TPM2_CAP_TPM_PROPERTIES);
	tpm_buf_append_u32(buf, TPM_PT_TOTAL_COMMANDS);
	tpm_buf_append_u32(buf, 1);
	rc = tpm_transmit_cmd(chip, 0, NULL);
	/* We ignore TPM return codes on purpose. */
	if (rc >=  0) {
		out = (struct tpm_header *)buf->data;
		if (be16_to_cpu(out->tag) == TPM2_ST_NO_SESSIONS)
			chip->flags |= TPM_CHIP_FLAG_TPM2;
		return 0;
	}
	return rc;
}
EXPORT_SYMBOL_GPL(tpm2_probe);

static int tpm2_init_bank_info(struct tpm_chip *chip, u32 bank_index)
{
	struct tpm_bank_info *bank = chip->allocated_banks + bank_index;
	struct tpm_digest digest = { .alg_id = bank->alg_id };
	int i;

	/*
	 * Avoid unnecessary PCR read operations to reduce overhead
	 * and obtain identifiers of the crypto subsystem.
	 */
	for (i = 0; i < ARRAY_SIZE(tpm2_hash_map); i++) {
		enum hash_algo crypto_algo = tpm2_hash_map[i].crypto_id;

		if (bank->alg_id != tpm2_hash_map[i].tpm_id)
			continue;

		bank->digest_size = hash_digest_size[crypto_algo];
		bank->crypto_id = crypto_algo;
		return 0;
	}

	bank->crypto_id = HASH_ALGO__LAST;

	return tpm2_pcr_read(chip, 0, &digest, &bank->digest_size);
}

ssize_t tpm2_get_pcr_allocation(struct tpm_chip *chip)
{
	struct tpm_buf *buf = tpm_chip_buf(chip);
	struct tpm2_pcr_selection pcr_selection;
	u32 sizeof_pcr_selection;
	void *pcr_select_offset;
	u32 nr_alloc_banks = 0;
	u32 nr_possible_banks;
	void *marker;
	u16 hash_alg;
	u32 rsp_len;
	void *end;
	int i = 0;
	int rc;
	int j;

	tpm_buf_init(buf, TPM_BUFSIZE, TPM2_ST_NO_SESSIONS, TPM2_CC_GET_CAPABILITY);
	tpm_buf_append_u32(buf, TPM2_CAP_PCRS);
	tpm_buf_append_u32(buf, 0);
	tpm_buf_append_u32(buf, 1);

	rc = tpm_transmit_cmd(chip, 9, "TPM2_GetCapability(TPM2_CAP_PCRS)");
	if (rc)
		return rc;

	nr_possible_banks = be32_to_cpup(
		(__be32 *)&buf->data[TPM_HEADER_SIZE + 5]);
	if (nr_possible_banks > TPM2_MAX_PCR_BANKS) {
		pr_err("tpm: out of bank capacity: %u > %u\n",
		       nr_possible_banks, TPM2_MAX_PCR_BANKS);
		return -ENOMEM;
	}

	marker = &buf->data[TPM_HEADER_SIZE + 9];

	rsp_len = be32_to_cpup((__be32 *)&buf->data[2]);
	end = &buf->data[rsp_len];

	for (i = 0; i < nr_possible_banks; i++) {
		pcr_select_offset = marker +
			offsetof(struct tpm2_pcr_selection, size_of_select);
		if (pcr_select_offset >= end)
			return -EFAULT;

		memcpy(&pcr_selection, marker, sizeof(pcr_selection));
		hash_alg = be16_to_cpu(pcr_selection.hash_alg);

		pcr_select_offset = memchr_inv(pcr_selection.pcr_select, 0,
					       pcr_selection.size_of_select);
		if (pcr_select_offset) {
			for (j = 0; j < nr_alloc_banks; j++) {
				if (chip->allocated_banks[j].alg_id == hash_alg)
					break;
			}

			/*
			 * The TPM protocol does not allow the same hash
			 * algorithm twice.  A duplicate means this device
			 * is not behaving; do not enable it.
			 */
			if (j != nr_alloc_banks) {
				pr_err("tpm: duplicate PCR bank for algorithm 0x%04x\n",
				       hash_alg);
				return -EIO;
			}

			chip->allocated_banks[nr_alloc_banks++].alg_id = hash_alg;
		}

		sizeof_pcr_selection = sizeof(pcr_selection.hash_alg) +
			sizeof(pcr_selection.size_of_select) +
			pcr_selection.size_of_select;
		marker = marker + sizeof_pcr_selection;
	}

	for (i = 0; i < nr_alloc_banks; i++) {
		rc = tpm2_init_bank_info(chip, i);
		if (rc < 0)
			return rc;
	}

	chip->nr_allocated_banks = nr_alloc_banks;
	return 0;
}

static int tpm2_get_cc_attrs_tbl(struct tpm_chip *chip)
{
	struct tpm_buf *buf = tpm_chip_buf(chip);
	u32 nr_commands;
	__be32 *attrs;
	u32 cc;
	int rc;
	int i;

	rc = tpm2_get_tpm_pt(chip, TPM_PT_TOTAL_COMMANDS, &nr_commands, NULL);
	if (rc)
		goto out;

	if (nr_commands > 0xFFFFF) {
		rc = -EFAULT;
		goto out;
	}

	chip->cc_attrs_tbl = devm_kcalloc(&chip->dev, 4, nr_commands,
					  GFP_KERNEL);
	if (!chip->cc_attrs_tbl) {
		rc = -ENOMEM;
		goto out;
	}

	tpm_buf_init(buf, TPM_BUFSIZE, TPM2_ST_NO_SESSIONS, TPM2_CC_GET_CAPABILITY);
	tpm_buf_append_u32(buf, TPM2_CAP_COMMANDS);
	tpm_buf_append_u32(buf, TPM2_CC_FIRST);
	tpm_buf_append_u32(buf, nr_commands);

	rc = tpm_transmit_cmd(chip, 9 + 4 * nr_commands, NULL);
	if (rc)
		goto out;

	if (nr_commands !=
	    be32_to_cpup((__be32 *)&buf->data[TPM_HEADER_SIZE + 5])) {
		rc = -EFAULT;
		goto out;
	}

	chip->nr_commands = nr_commands;

	attrs = (__be32 *)&buf->data[TPM_HEADER_SIZE + 9];
	for (i = 0; i < nr_commands; i++, attrs++) {
		chip->cc_attrs_tbl[i] = be32_to_cpup(attrs);
		cc = chip->cc_attrs_tbl[i] & 0xFFFF;

		if (cc == TPM2_CC_CONTEXT_SAVE || cc == TPM2_CC_FLUSH_CONTEXT) {
			chip->cc_attrs_tbl[i] &=
				~(GENMASK(2, 0) << TPM2_CC_ATTR_CHANDLES);
			chip->cc_attrs_tbl[i] |= 1 << TPM2_CC_ATTR_CHANDLES;
		}
	}

out:
	if (rc > 0)
		rc = -ENODEV;
	return rc;
}

/**
 * tpm2_startup - turn on the TPM
 * @chip: TPM chip to use
 *
 * Normally the firmware should start the TPM. This function is provided as a
 * workaround if this does not happen. A legal case for this could be for
 * example when a TPM emulator is used.
 *
 * Return: same as tpm_transmit_cmd()
 */

static int tpm2_startup(struct tpm_chip *chip)
{
	struct tpm_buf *buf = tpm_chip_buf(chip);

	dev_info(&chip->dev, "starting up the TPM manually\n");

	tpm_buf_init(buf, TPM_BUFSIZE, TPM2_ST_NO_SESSIONS, TPM2_CC_STARTUP);
	tpm_buf_append_u16(buf, TPM2_SU_CLEAR);
	return tpm_transmit_cmd(chip, 0, "TPM2_Startup");
}

/**
 * tpm2_auto_startup - Perform the standard automatic TPM initialization
 *                     sequence
 * @chip: TPM chip to use
 *
 * Returns 0 on success, < 0 in case of fatal error.
 */
int tpm2_auto_startup(struct tpm_chip *chip)
{
	int rc;

	rc = tpm2_get_timeouts(chip);
	if (rc)
		goto out;

	rc = tpm2_do_selftest(chip);
	if (rc && rc != TPM2_RC_INITIALIZE)
		goto out;

	if (rc == TPM2_RC_INITIALIZE) {
		chip->flags &= ~TPM_CHIP_FLAG_DISABLE;

		rc = tpm2_startup(chip);
		if (rc)
			goto out;

		rc = tpm2_do_selftest(chip);
		if (rc)
			goto out;
	}

	rc = tpm2_get_cc_attrs_tbl(chip);
	if (rc == TPM2_RC_FAILURE || (rc < 0 && rc != -ENOMEM)) {
		dev_info(&chip->dev,
			 "TPM in field failure mode, requires firmware upgrade\n");
		chip->flags |= TPM_CHIP_FLAG_FIRMWARE_UPGRADE;
		rc = 0;
	}

	if (rc)
		goto out;

	rc = tpm2_sessions_init(chip);

out:
	/*
	 * Infineon TPM in field upgrade mode will return no data for the number
	 * of supported commands.
	 */
	if (rc == TPM2_RC_UPGRADE || rc == -ENODATA) {
		dev_info(&chip->dev, "TPM in field upgrade mode, requires firmware upgrade\n");
		chip->flags |= TPM_CHIP_FLAG_FIRMWARE_UPGRADE;
		rc = 0;
	}

	if (rc > 0)
		rc = -ENODEV;
	return rc;
}

int tpm2_find_cc(struct tpm_chip *chip, u32 cc)
{
	u32 cc_mask;
	int i;

	cc_mask = 1 << TPM2_CC_ATTR_VENDOR | GENMASK(15, 0);
	for (i = 0; i < chip->nr_commands; i++)
		if (cc == (chip->cc_attrs_tbl[i] & cc_mask))
			return i;

	return -1;
}

/*
 * Name Size based on TPM algorithm (assumes no hash bigger than 255)
 */
static int name_size(const u8 *name)
{
	u16 hash_alg = get_unaligned_be16(name);

	switch (hash_alg) {
	case TCG_ALG_SHA1:
		return SHA1_DIGEST_SIZE + 2;
	case TCG_ALG_SHA256:
		return SHA256_DIGEST_SIZE + 2;
	case TCG_ALG_SHA384:
		return SHA384_DIGEST_SIZE + 2;
	case TCG_ALG_SHA512:
		return SHA512_DIGEST_SIZE + 2;
	default:
		pr_warn("tpm: unsupported name algorithm: 0x%04x\n", hash_alg);
		return -EINVAL;
	}
}

/**
 * tpm2_read_public() - Resolve TPM name for a handle
 * @chip:	TPM chip to use.
 * @handle:	TPM handle.
 * @name:	Buffer for returning the name blob. Must have a capacity of at
 *		least %TPM2_MAX_NAME_SIZE bytes.
 *
 * Context: Sleepable context with chip operations held via tpm_try_get_ops().
 * Return: Size of the TPM name on success or a negative errno.
 */
int tpm2_read_public(struct tpm_chip *chip, u32 handle, void *name)
{
	struct tpm_buf *buf = tpm_chip_buf(chip);
	u32 mso = tpm2_handle_mso(handle);
	off_t offset = TPM_HEADER_SIZE;
	int rc, name_size_alg;
	u16 size;

	if (mso != TPM2_MSO_PERSISTENT && mso != TPM2_MSO_VOLATILE &&
	    mso != TPM2_MSO_NVRAM) {
		put_unaligned_be32(handle, name);
		return sizeof(u32);
	}

	tpm_buf_init(buf, TPM_BUFSIZE, TPM2_ST_NO_SESSIONS, TPM2_CC_READ_PUBLIC);
	tpm_buf_append_u32(buf, handle);

	rc = tpm_transmit_cmd(chip, 0, "TPM2_ReadPublic");
	if (rc)
		return tpm_ret_to_err(rc);

	/* Skip TPMT_PUBLIC: */
	if (!tpm_buf_read_u16(buf, &offset, &size))
		return -EIO;

	offset += size;

	/*
	 * Ensure space for the length field of TPM2B_NAME and hashAlg field of
	 * TPMT_HA (the extra four bytes).
	 */
	if (offset + 4 > tpm_buf_length(buf))
		return -EIO;

	if (!tpm_buf_read_u16(buf, &offset, &size))
		return -EIO;

	name_size_alg = name_size(&buf->data[offset]);
	if (name_size_alg < 0)
		return name_size_alg;

	if (size != name_size_alg)
		return -EIO;

	if (offset + size > tpm_buf_length(buf))
		return -EIO;

	memcpy(name, &buf->data[offset], size);
	return name_size_alg;
}
EXPORT_SYMBOL_GPL(tpm2_read_public);

/*
 * A mask containing the object attributes for the TCG mandated H-2 ECC P-256
 * primary storage key template. For more information on specific attributes
 * look up "8.3 TPMA_OBJECT (Object Attributes)".
 */
#define TPM2_OA_NULL_KEY ( \
	TPM2_OA_NO_DA | \
	TPM2_OA_FIXED_TPM | \
	TPM2_OA_FIXED_PARENT | \
	TPM2_OA_SENSITIVE_DATA_ORIGIN |	\
	TPM2_OA_USER_WITH_AUTH | \
	TPM2_OA_DECRYPT | \
	TPM2_OA_RESTRICTED)

/**
 * tpm2_parse_create_primary() - parse the data returned from TPM_CC_CREATE_PRIMARY
 *
 * @chip:	The TPM the primary was created under
 * @buf:	The response buffer from the chip
 * @handle:	pointer to be filled in with the return handle of the primary
 * @hierarchy:	The hierarchy the primary was created for
 * @name:	pointer to be filled in with the primary key name
 *
 * Return:
 * * 0		- OK
 * * -errno	- A system error
 * * TPM_RC	- A TPM error
 */
static int tpm2_parse_create_primary(struct tpm_chip *chip, struct tpm_buf *buf,
				     u32 *handle, u32 hierarchy, u8 *name)
{
	struct tpm_header *head = (struct tpm_header *)buf->data;
	off_t offset_r = TPM_HEADER_SIZE, offset_t;
	u32 total_len = be32_to_cpu(head->length);
	u8 resp_name[TPM2_NULL_NAME_SIZE];
	u32 val32, param_len, keyhandle;
#ifdef CONFIG_TCG_TPM2_HMAC
	const u8 *ec_x, *ec_y;
#endif
	int rc = -EIO;
	u16 val, len;

	if (!tpm_buf_read_u32(buf, &offset_r, &keyhandle))
		return -EIO;

	if (!tpm_buf_read_u32(buf, &offset_r, &param_len))
		goto err;
	if (total_len < TPM_HEADER_SIZE + 8 ||
	    param_len > total_len - TPM_HEADER_SIZE - 8)
		goto err_inval;

	/*
	 * param_len doesn't include the header, but all the other
	 * lengths and offsets do, so add it to parm len to make
	 * the comparisons easier
	 */
	param_len += TPM_HEADER_SIZE;

	if (!tpm_buf_read_u16(buf, &offset_r, &len))
		goto err;
	offset_t = offset_r;
	offset_r += len;
	if (offset_r > param_len || offset_r > tpm_buf_length(buf))
		goto err_inval;

	/*
	 * Now we have the public area, compute the name of the object.
	 */
	put_unaligned_be16(TCG_ALG_SHA256, resp_name);
	sha256(&buf->data[offset_t], len, resp_name + 2);

	/* validate the public key */
	if (!tpm_buf_read_u16(buf, &offset_t, &val))
		goto err;

	/* key type (must be what we asked for) */
	if (val != TCG_ALG_ECC)
		goto err_inval;

	if (!tpm_buf_read_u16(buf, &offset_t, &val))
		goto err;

	/* name algorithm */
	if (val != TCG_ALG_SHA256)
		goto err_inval;

	if (!tpm_buf_read_u32(buf, &offset_t, &val32))
		goto err;

	/* object properties */
	if (val32 != TPM2_OA_NULL_KEY)
		goto err_inval;

	/* auth policy (empty) */
	if (!tpm_buf_read_u16(buf, &offset_t, &val))
		goto err;
	if (val != 0)
		goto err_inval;

	/* symmetric key parameters */
	if (!tpm_buf_read_u16(buf, &offset_t, &val))
		goto err;
	if (val != TCG_ALG_AES)
		goto err_inval;

	/* symmetric key length */
	if (!tpm_buf_read_u16(buf, &offset_t, &val))
		goto err;
	if (val != AES_KEYSIZE_128 * BITS_PER_BYTE)
		goto err_inval;

	/* symmetric encryption scheme */
	if (!tpm_buf_read_u16(buf, &offset_t, &val))
		goto err;
	if (val != TCG_ALG_CFB)
		goto err_inval;

	/* signing scheme */
	if (!tpm_buf_read_u16(buf, &offset_t, &val))
		goto err;
	if (val != TCG_ALG_NULL)
		goto err_inval;

	/* ECC Curve */
	if (!tpm_buf_read_u16(buf, &offset_t, &val))
		goto err;
	if (val != TPM2_ECC_NIST_P256)
		goto err_inval;

	/* KDF Scheme */
	if (!tpm_buf_read_u16(buf, &offset_t, &val))
		goto err;
	if (val != TCG_ALG_NULL)
		goto err_inval;

	/* extract public key (x and y points) */
	if (!tpm_buf_read_u16(buf, &offset_t, &val))
		goto err;
	if (val != EC_PT_SZ || offset_t + val > offset_r)
		goto err_inval;
#ifdef CONFIG_TCG_TPM2_HMAC
	ec_x = &buf->data[offset_t];
#endif
	offset_t += val;

	if (!tpm_buf_read_u16(buf, &offset_t, &val))
		goto err;
	if (val != EC_PT_SZ || offset_t + val > offset_r)
		goto err_inval;
#ifdef CONFIG_TCG_TPM2_HMAC
	ec_y = &buf->data[offset_t];
#endif
	offset_t += val;

	/* should have exactly consumed the TPM2B public structure */
	if (offset_t != offset_r)
		goto err_inval;

	/* creation data (skip) */
	if (!tpm_buf_read_u16(buf, &offset_r, &len))
		goto err;
	offset_r += len;
	if (offset_r > param_len)
		goto err_inval;

	/* creation digest (must be sha256) */
	if (!tpm_buf_read_u16(buf, &offset_r, &len))
		goto err;
	offset_r += len;
	if (len != SHA256_DIGEST_SIZE || offset_r > param_len)
		goto err_inval;

	/* TPMT_TK_CREATION follows */
	/* tag, must be TPM_ST_CREATION (0x8021) */
	if (!tpm_buf_read_u16(buf, &offset_r, &val))
		goto err;
	if (val != TPM2_ST_CREATION || offset_r > param_len)
		goto err_inval;

	/* hierarchy */
	if (!tpm_buf_read_u32(buf, &offset_r, &val32))
		goto err;
	if (val32 != hierarchy || offset_r > param_len)
		goto err_inval;

	/* the ticket digest HMAC (might not be sha256) */
	if (!tpm_buf_read_u16(buf, &offset_r, &len))
		goto err;
	offset_r += len;
	if (offset_r > param_len)
		goto err_inval;

	/*
	 * finally we have the name, which is a sha256 digest plus a 2
	 * byte algorithm type
	 */
	if (!tpm_buf_read_u16(buf, &offset_r, &len))
		goto err;
	if (offset_r + len != param_len + 8 || len != sizeof(resp_name))
		goto err_inval;
	if (offset_r + len > tpm_buf_length(buf))
		goto err;

	if (memcmp(resp_name, &buf->data[offset_r], sizeof(resp_name)) != 0) {
		dev_err(&chip->dev, "primary key name comparison failed\n");
		goto err_inval;
	}

#ifdef CONFIG_TCG_TPM2_HMAC
	if (hierarchy == TPM2_RH_NULL) {
		if (name == chip->null_key_name) {
			memcpy(chip->null_ec_key_x, ec_x, EC_PT_SZ);
			memcpy(chip->null_ec_key_y, ec_y, EC_PT_SZ);
		} else if (memcmp(chip->null_key_name, resp_name, sizeof(resp_name)) != 0) {
			dev_err(&chip->dev, "NULL Seed name comparison failed\n");
			goto err_inval;
		}
	}
#endif

	if (name)
		memcpy(name, resp_name, sizeof(resp_name));

	if (handle)
		*handle = keyhandle;
	else
		tpm2_flush_context(chip, keyhandle);

	return 0;

err_inval:
	rc = -EINVAL;
err:
	tpm2_flush_context(chip, keyhandle);
	return rc;
}

/**
 * tpm2_create_primary() - create a primary key using a fixed P-256 template
 *
 * @chip:      the TPM chip to create under
 * @hierarchy: The hierarchy handle to create under
 * @handle:    Optional output for the transient handle
 * @name:      Optional output buffer of at least %TPM2_NULL_NAME_SIZE bytes
 *
 * The caller must flush the returned handle with tpm2_flush_context().
 * If @handle is NULL the handle is flushed internally.
 *
 * Context: Sleepable context with chip operations held via tpm_try_get_ops().
 *
 * For platforms that might not have a persistent primary, this can be
 * used to create one quickly on the fly (it uses Elliptic Curve not
 * RSA, so even slow TPMs can create one fast).  The template uses the
 * TCG mandated H one for non-endorsement ECC primaries, i.e. P-256
 * elliptic curve (the only current one all TPM2s are required to
 * have) a sha256 name hash and no policy.
 *
 * Return:
 * * 0		- OK
 * * -errno	- A system error
 * * TPM_RC	- A TPM error
 */
int tpm2_create_primary(struct tpm_chip *chip, u32 hierarchy, u32 *handle, u8 *name)
{
	/*
	 * User space must be able to recreate and certify the NULL primary.
	 * Follow TCG TPM v2.0 Provisioning Guidance for the SRK ECC key H
	 * template (H has zero size unique points).
	 */
	static const struct {
		struct {
			__be16 size;
			struct {
				__be16 user_auth_size;
				__be16 data_size;
			} __packed sensitive;
		} __packed in_sensitive;
		struct {
			__be16 size;
			struct {
				__be16 object_type;
				__be16 name_alg;
				__be32 object_attributes;
				__be16 auth_policy_size;
				struct {
					struct {
						__be16 algorithm;
						__be16 key_bits;
						__be16 mode;
					} __packed symmetric;
					__be16 scheme;
					__be16 curve_id;
					__be16 kdf;
				} __packed parameters;
				struct {
					__be16 x_size;
					__be16 y_size;
				} __packed unique;
			} __packed public_area;
		} __packed in_public;
		struct {
			__be16 size;
		} __packed outside_info;
		struct {
			__be32 count;
		} __packed creation_pcr;
	} __packed body = {
		.in_sensitive.size = cpu_to_be16(sizeof(body.in_sensitive.sensitive)),
		.in_public.size = cpu_to_be16(sizeof(body.in_public.public_area)),
		.in_public.public_area = {
			.object_type = cpu_to_be16(TCG_ALG_ECC),
			.name_alg = cpu_to_be16(TCG_ALG_SHA256),
			.object_attributes = cpu_to_be32(TPM2_OA_NULL_KEY),
			.parameters = {
				.symmetric = {
					.algorithm = cpu_to_be16(TCG_ALG_AES),
					.key_bits = cpu_to_be16(AES_KEYSIZE_128 * BITS_PER_BYTE),
					.mode = cpu_to_be16(TCG_ALG_CFB),
				},
				.scheme = cpu_to_be16(TCG_ALG_NULL),
				.curve_id = cpu_to_be16(TPM2_ECC_NIST_P256),
				.kdf = cpu_to_be16(TCG_ALG_NULL),
			},
		},
	};
	static_assert(sizeof(body) == 40);
	bool protect = IS_ENABLED(CONFIG_TCG_TPM2_HMAC) && hierarchy != TPM2_RH_NULL;
	struct tpm_buf *buf = tpm_chip_buf(chip);
	int rc;

	/* The NULL primary bootstraps the salted session itself. */
	if (protect) {
		rc = tpm2_start_auth_session(chip);
		if (rc)
			return rc;
	}

	tpm_buf_init(buf, TPM_BUFSIZE, TPM2_ST_SESSIONS, TPM2_CC_CREATE_PRIMARY);
	if (protect) {
		__be32 hier_name = cpu_to_be32(hierarchy);

		rc = tpm_buf_append_name(chip, hierarchy, &hier_name, sizeof(hier_name));
		if (rc)
			return rc;
		tpm_buf_append_hmac_session(chip, 0, NULL, 0);
	} else {
		tpm_buf_append_u32(buf, hierarchy);
		tpm_buf_append_empty_auth(buf, TPM2_RS_PW);
	}

	tpm_buf_append(buf, (const u8 *)&body, sizeof(body));
	rc = tpm_transmit_cmd(chip, 0, "TPM2_CreatePrimary");
	if (rc)
		return rc;

	return tpm2_parse_create_primary(chip, buf, handle, hierarchy, name);
}
EXPORT_SYMBOL_GPL(tpm2_create_primary);
