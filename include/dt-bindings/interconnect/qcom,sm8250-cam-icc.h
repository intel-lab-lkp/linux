/* SPDX-License-Identifier: (GPL-2.0-only OR BSD-2-Clause) */
/*
 * Qualcomm SM8250 camera NoC interconnect IDs
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef __DT_BINDINGS_INTERCONNECT_QCOM_SM8250_CAM_ICC_H
#define __DT_BINDINGS_INTERCONNECT_QCOM_SM8250_CAM_ICC_H

#define MASTER_CAMNOC_IFE_LINEAR_WR	1
#define MASTER_CAMNOC_IFE_RDI_WR	2
#define MASTER_CAMNOC_IFE_RDI_RD	3
#define MASTER_CAMNOC_JPEG_WR		4
#define MASTER_CAMNOC_JPEG_RD		5
#define MASTER_CAMNOC_AHB		6
#define SLAVE_CAMNOC_HF			7
#define SLAVE_CAMNOC_SF			8
#define SLAVE_CAMNOC_AHB		10

#endif
