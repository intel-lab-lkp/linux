/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef _LINUX_SOC_QCOM_QDCP_H
#define _LINUX_SOC_QCOM_QDCP_H

#include <linux/types.h>

struct device;
struct qdcp_client;

/**
 * struct qdcp_service - QMI service implementing QDCP for a set of blocks
 * @service_id:	QMI service identifier.
 * @version:	QMI service version.
 * @instance_id: QMI service instance identifier.
 *
 * The service is fixed by the platform firmware, so drivers provide it
 * from their SoC specific match data. The blocks controlled through the
 * service are identified by the base address of their registers: the
 * source ID of a trace source such as the STM, and the TMC ID of a TMC.
 */
struct qdcp_service {
	u32 service_id;
	u32 version;
	u32 instance_id;
};

/**
 * enum qdcp_source_type - firmware owned trace source types
 * @QDCP_SOURCE_STM:	System Trace Macrocell.
 *
 * The values are used by the firmware to identify the type of a source.
 */
enum qdcp_source_type {
	QDCP_SOURCE_STM = 0,
};

/**
 * enum qdcp_sink_type - firmware owned trace sink types
 * @QDCP_SINK_ETR:	TMC configured as an Embedded Trace Router.
 */
enum qdcp_sink_type {
	QDCP_SINK_ETR,
};

/*
 * QDCP STM parameter identifiers used in QDCP_STM_GET_PARAM/SET_PARAM
 * requests. Register parameters use the offset of the STM register, the
 * firmware reads or writes the register on behalf of the caller.
 */
enum qdcp_stm_param {
	QDCP_STM_PARAM_SPFEAT2R = 0xea4,
	QDCP_STM_PARAM_DEVID = 0xfc8,
	QDCP_STM_PARAM_PORT_ENABLE = 0x1002,
};

/*
 * QDCP TMC parameter identifiers used in QDCP_TMC_GET_PARAM/SET_PARAM
 * requests. Register parameters use the offset of the TMC register, the
 * firmware reads or writes the register on behalf of the caller. SG_MODE,
 * RRP and RWP are firmware only parameter IDs.
 */
enum qdcp_tmc_param {
	QDCP_TMC_PARAM_STS = 0x00c,
	QDCP_TMC_PARAM_TRG = 0x01c,
	QDCP_TMC_PARAM_FFCR = 0x304,
	QDCP_TMC_PARAM_AUTHSTATUS = 0xfb8,
	QDCP_TMC_PARAM_DEVID = 0xfc8,
	QDCP_TMC_PARAM_SG_MODE = 0x1002,
	QDCP_TMC_PARAM_RRP = 0x1003,
	QDCP_TMC_PARAM_RWP = 0x1004,
};

/**
 * struct qdcp_tmc_cfg - TMC ETR configuration passed to firmware
 * @paddr:	physical address of the trace buffer.
 * @iaddr:	DMA address of the trace buffer as seen by the ETR.
 * @size:	size of the trace buffer in bytes.
 * @sg_mode:	the buffer uses the TMC ETR scatter-gather table format.
 * @ffcr:	formatter and flush control register value.
 */
struct qdcp_tmc_cfg {
	phys_addr_t paddr;
	dma_addr_t iaddr;
	size_t size;
	bool sg_mode;
	u32 ffcr;
};

struct qdcp_client *devm_qdcp_client_get(struct device *dev,
					 const struct qdcp_service *svc);
int qdcp_client_wait_for_service(struct qdcp_client *client,
				 unsigned int timeout_ms);

int qdcp_source_set_atid(struct qdcp_client *client,
			 enum qdcp_source_type type, u64 source_id, u8 atid);
int qdcp_source_enable(struct qdcp_client *client, enum qdcp_source_type type,
		       u64 source_id);
int qdcp_source_disable(struct qdcp_client *client, enum qdcp_source_type type,
			u64 source_id);
int qdcp_stm_set_port_mask(struct qdcp_client *client, u64 source_id,
			   u32 port_mask);
int qdcp_stm_get_param(struct qdcp_client *client, u64 source_id,
		       enum qdcp_stm_param param, u32 *value);

int qdcp_sink_enable(struct qdcp_client *client, enum qdcp_sink_type type,
		     u64 sink_id);
int qdcp_sink_disable(struct qdcp_client *client, enum qdcp_sink_type type,
		      u64 sink_id);
int qdcp_tmc_etr_configure(struct qdcp_client *client, u64 tmc_id,
			   const struct qdcp_tmc_cfg *cfg);
int qdcp_tmc_get_param(struct qdcp_client *client, u64 tmc_id,
		       enum qdcp_tmc_param param, u64 *value);
int qdcp_tmc_begin_read(struct qdcp_client *client, u64 tmc_id);
int qdcp_tmc_end_read(struct qdcp_client *client, u64 tmc_id);

#endif
