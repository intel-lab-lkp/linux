/* SPDX-License-Identifier: (GPL-2.0-only OR BSD-2-Clause) */
/*
 * Qualcomm SC7280 camera NoC interconnect IDs
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef __DT_BINDINGS_INTERCONNECT_QCOM_SC7280_CAM_ICC_H
#define __DT_BINDINGS_INTERCONNECT_QCOM_SC7280_CAM_ICC_H

#define MASTER_CAMNOC_IFE_RDI_WR	0
#define MASTER_CAMNOC_IFE_PIXEL_WR	1
#define MASTER_CAMNOC_IFE2_PIXEL_WR	2
#define MASTER_CAMNOC_JPEG_WR		3
#define MASTER_CAMNOC_JPEG_RD		4
#define MASTER_CAMNOC_AHB		5
#define SLAVE_CAMNOC_HF			6
#define SLAVE_CAMNOC_SF			7
#define SLAVE_CAMNOC_AHB		8

#endif
