/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Arm Ltd.
 */

#ifndef _LINUX_ARM_FIRME_H
#define _LINUX_ARM_FIRME_H

#include <linux/bitfield.h>
#include <linux/cpuhplock.h>
#include <linux/device.h>
#include <linux/types.h>

/*
 * This file provides common defines for Fimware Interface for Realm
 * Management Extension (FIRME) as specified in
 * https://developer.arm.com/documentation/den0149/latest
 */

#define FIRME_SMC(func_num)						\
	ARM_SMCCC_CALL_VAL(ARM_SMCCC_FAST_CALL, ARM_SMCCC_SMC_64,	\
			   ARM_SMCCC_OWNER_STANDARD, (func_num))

/*
 * FIRME base service function ids.
 */
#define FIRME_SERVICE_VERSION		FIRME_SMC(0x400)
#define FIRME_SERVICE_FEATURES		FIRME_SMC(0x401)

/*
 * FIRME granule management service function ids.
 */
#define FIRME_GM_GPI_SET		FIRME_SMC(0x402)
#define FIRME_GM_GPI_OP_CONTINUE	FIRME_SMC(0x412)

/*
 * FIRME IDE key mangement service function ids.
 */
#define FIRME_IDE_KEYSET_PROG		FIRME_SMC(0x403)
#define FIRME_IDE_KEYSET_GO		FIRME_SMC(0x404)
#define FIRME_IDE_KEYSET_STOP		FIRME_SMC(0x405)
#define FIRME_IDE_KEYSET_POLL		FIRME_SMC(0x406)

/*
 * FIRME IDE key mangement service function ids.
 *
 * NOTE:
 *   Other functions except FIRME_ATTEST_PAT_GET are not supported 
 *   by normal world instance.
 */
#define FIRME_ATTEST_PAT_GET		FIRME_SMC(0x408)

/*
 * FIRME error codes.
 */
#define FIRME_RET_SUCCESS		(0)
#define FIRME_RET_NOT_SUPPORTED		(-1)
#define FIRME_RET_INVALID_PARAMETER	(-2)
#define FIRME_RET_ABORTED		(-3)
#define FIRME_RET_INCOMPLETE		(-4)
#define FIRME_RET_DENIED		(-5)
#define FIRME_RET_BUSY			(-6)
#define FIRME_RET_OP_CONFLICT		(-7)
#define FIRME_RET_ALREADY_EXISTS	(-8)
#define FIRME_RET_NOT_FOUND		(-9)
#define FIRME_RET_NO_MEMORY		(-10)
#define FIRME_RET_BAD_DATA		(-11)

/*
 * GPI attributes in GPT for FIRME granule management service.
 */
#define GPT_GPI_NO_ACCESS		(0x0)
#define GPT_GPI_SA			(0x4)
#define GPT_GPI_NSP			(0x5)
#define GPT_GPI_SECURE			(0x8)
#define GPT_GPI_NS			(0x9)
#define GPT_GPI_ROOT			(0xa)
#define GPT_GPI_REALM			(0xb)
#define GPT_GPI_NS_BY_NS_OR_ROOT	(0xd)
#define GPT_GPI_ANY			(0xf)
#define GPT_GPI_MASK			GENMASK(3, 0)

/*
 * FIRME version encoding
 */
#define FIRME_MAJOR_VERSION_MASK	GENMASK(30, 16)
#define FIRME_MINOR_VERSION_MASK	GENMASK(15, 0)
#define FIRME_MAJOR_VERSION(x)		((u16)(FIELD_GET(FIRME_MAJOR_VERSION_MASK, (x))))
#define FIRME_MINOR_VERSION(x)		((u16)(FIELD_GET(FIRME_MINOR_VERSION_MASK, (x))))
#define FIRME_PACK_VERSION_INFO(major, minor)			\
	(FIELD_PREP(FIRME_MAJOR_VERSION_MASK, (major)) |	\
	 FIELD_PREP(FIRME_MINOR_VERSION_MASK, (minor)))

#define FIRME_VERSION_1_0		FIRME_PACK_VERSION_INFO(1, 0)

#define FIRME_KEYSET_ID_KEYSET_MASK	BIT(0)
#define FIRME_KEYSET_ID_DIRECTION_MASK	BIT(1)
#define FIRME_KEYSET_ID_SUBSTREAM_MASK	GENMASK(5, 2)
#define FIRME_KEYSET_ID_STREAM_MASK	GENMASK(13, 6)
#define FIRME_KEYSET_ID_ROOT_PORT_MASK	GENMASK(29, 14)
#define FIRME_KEYSET_ID_SEGMENT_MASK	GENMASK(37, 30)
#define FIRME_PACK_KEYSET_ID(ks, d, ss_id, s_id, rp_id, sg_id)	\
	(FIELD_PREP(FIRME_KEYSET_ID_KEYSET_MASK, ks) |		\
	 FIELD_PREP(FIRME_KEYSET_ID_DIRECTION_MASK, d) |	\
	 FIELD_PREP(FIRME_KEYSET_ID_SUBSTREAM_MASK, ss_id) |	\
	 FIELD_PREP(FIRME_KEYSET_ID_STREAM_MASK, s_id) |	\
	 FIELD_PREP(FIRME_KEYSET_ID_ROOT_PORT_MASK, rp_id) |	\
	 FIELD_PREP(FIRME_KEYSET_ID_SEGMENT_MASK, sg_id))

#define FIRME_PGS_4K			(0)
#define FIRME_PGS_64K			(1)
#define FIRME_PGS_16K			(2)

#define FIRME_L0GPTSZ_1GB		(0)
#define FIRME_L0GPTSZ_16GB		(4)
#define FIRME_L0GPTSZ_64GB		(6)
#define FIRME_L0GPTSZ_512GB		(9)

#define FIRME_PPS_4GB			(0)
#define FIRME_PPS_64GB			(1)
#define FIRME_PPS_1TB			(2)
#define FIRME_PPS_4TB			(3)
#define FIRME_PPS_16TB			(4)
#define FIRME_PPS_256TB			(5)
#define FIRME_PPS_4PB			(6)
#define FIRME_PPS_64PB			(7)

/*
 * FIRME Base service features.
 */
#define FIRME_BASE_FEAT0_FUNC_VERSION		BIT(0)
#define FIRME_BASE_FEAT0_FUNC_FEATURE		BIT(1)
#define FIRME_BASE_FEAT0_FUNC_MASK		GENMASK(2, 0)

#define FIRME_BASE_FEAT1_SH_BUF_MIN_SZ_MASK	GENMASK(1, 0)
#define FIRME_BASE_FEAT1_SH_BUF_MAX_PG_CNT_MASK	GENMASK(15, 2)
#define FIRME_BASE_FEAT1_SERVICE_LIST_MASK	GENMASK(31, 16)

/*
 * FIRME Granule management service features.
 */
#define FIRME_GM_FEAT0_FUNC_GPI_SET		BIT(0)
#define FIRME_GM_FEAT0_FUNC_GPI_OP_COUTINUME	BIT(1)
#define FIRME_GM_FEAT0_FUNC_MASK		GENMASK(3, 0)

#define FIRME_GM_FEAT1_PGS_MASK			GENMASK(1, 0)
#define FIRME_GM_FEAT1_L0GPTSZ_MASK		GENMASK(5, 2)
#define FIRME_GM_FEAT1_PPS_MASK			GENMASK(8, 6)

/*
 * FIRME IDE key management service features.
 */
#define FIRME_IDE_KEYSET_FEAT0_FUNC_PROG	BIT(0)
#define FIRME_IDE_KEYSET_FEAT0_FUNC_GO		BIT(1)
#define FIRME_IDE_KEYSET_FEAT0_FUNC_STOP	BIT(2)
#define FIRME_IDE_KEYSET_FEAT0_FUNC_POLL	BIT(3)
#define FIRME_IDE_KEYSET_FEAT0_FUNC_MASK	GENMASK(3, 0)

/*
 * FIRME IDE key management service features.
 */
#define FIRME_ATTEST_FEAT0_FUNC_PAT_GET		BIT(0)
#define FIRME_ATTEST_FEAT0_FUNC_MASK		GENMASK(5, 0)

#define FIRME_ATTEST_FEAT1_MAX_PAT_PG_CNT_MASK	GENMASK(7, 0)

/*
 * FIRME devices
 */
#define FIRME_DEV_NAME				"arm-firme"

/*
 * FIRME Service ID
 */
enum firme_service_id {
	FIRME_BASE_SERVICE_ID = 0,
	FIRME_GM_SERVICE_ID,
	FIRME_IDE_KEYSET_SERVICE_ID,
	FIRME_MEC_SERVICE_ID,
	FIRME_ATTEST_SERVICE_ID,
	FIRME_IDEV_SERVICE_ID,
	FIRME_SERVICE_ID_MAX,
};

enum firme_ide_type {
	FIRME_IDE_TYPE_SELECTIVE,
	FIRME_IDE_TYPE_PCIE_LINK,
	FIRME_IDE_TYPE_CXL_CACHEMEM,
};

struct firme_shared_buf_info {
	size_t min_size;
	size_t max_size;
};

struct firme_attest_info {
	u32 version;
	size_t max_challenge_size;
	size_t max_pat_size;
};

struct firme_base_ops {
	u32 (*get_version)(void);
	int (*get_shared_buffer_info)(struct firme_shared_buf_info *info);
	void *(*alloc_shared_buffer)(size_t *size, gfp_t gfp_flags);
	void (*free_shared_buffer)(void *buf, size_t size);
};

struct firme_attest_ops {
	int (*get_attest_info)(struct firme_attest_info *info);
	int (*get_platform_attestion_token)(void *challenge, size_t challenge_size,
					    void *token, size_t *token_size);
};

struct firme_ops {
	const struct firme_base_ops *base_ops;
	const struct firme_attest_ops *attest_ops;
};

struct firme_instance {
	struct device *dev;
	const struct firme_ops *ops;
};

#if IS_ENABLED(CONFIG_ARM_FIRME)
extern struct firme_instance *firme_get_instance(void);
#else
static __always_inline struct firme_instance *firme_get_instance(void)
{
	return ERR_PTR(-EOPNOTSUPP);
}
#endif

#endif /* _LINUX_ARM_FIRME_H */
