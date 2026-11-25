/* SPDX-License-Identifier: (GPL-2.0-only OR BSD-2-Clause) */
/*
 * Copyright (c) 2024 MediaTek Inc.
 * Author: MediaTek MMDVFS Team
 */

#ifndef _DT_BINDINGS_MMDVFS_CLK_MT8196_H
#define _DT_BINDINGS_MMDVFS_CLK_MT8196_H

/*
 * MMDVFS Clock IDs for MT8196
 *
 * These IDs are used by multimedia clients in device tree to reference
 * MMDVFS virtual clocks for DVFS voting.
 *
 * MT8196 uses HWCCF (Hardware Clock Control Fabric) architecture.
 *
 * Usage in device tree:
 *   clocks = <&mmdvfs MMDVFS_USER_VDEC>;
 *   clock-names = "mmdvfs";
 */

/* Core user clocks used by multimedia hardware drivers */
#define MMDVFS_USER_DISP	0	/* user-disp */
#define MMDVFS_USER_MDP		1	/* user-mdp */
#define MMDVFS_USER_MML		2	/* user-mml */
#define MMDVFS_USER_SMI		3	/* user-smi */
#define MMDVFS_USER_JPEGDEC	4	/* user-jpegdec */
#define MMDVFS_USER_JPEGENC	5	/* user-jpegenc */
#define MMDVFS_USER_VENC	6	/* user-venc */
#define MMDVFS_USER_VFMT	7	/* user-vfmt */
#define MMDVFS_USER_IMG		8	/* user-img */
#define MMDVFS_USER_CAM		9	/* user-cam */
#define MMDVFS_USER_VCORE	10	/* user-vcore */
#define MMDVFS_USER_VMM		11	/* user-vmm */
#define MMDVFS_USER_VDISP	12	/* user-vdisp */
#define MMDVFS_USER_VDEC	13	/* user-vdec */
#define DUMMY_USER_DIS		14	/* dummy-dis */
#define DUMMY_USER_MDP		15	/* dummy-mdp */
#define DUMMY_USER_MML		16	/* dummy-mml */
#define DUMMY_USER_SMI		17	/* dummy-smi */
#define DUMMY_USER_VEN		18	/* dummy-ven */
#define DUMMY_USER_VDE		19	/* dummy-vde */
#define DUMMY_USER_IMG		20	/* dummy-img */
#define DUMMY_USER_CAM		21	/* dummy-cam */
#define MMDVFS_USER_CAM_SMI	22	/* user-cam-smi */
#define MMDVFS_USER_VCP_SMI	23	/* user-vcp-smi */

/* AP voter clocks (24-33) - System level control */
#define MMDVFS_AP_CAM		24
#define MMDVFS_AP_CAMTM		25
#define MMDVFS_AP_VDE		26
#define MMDVFS_AP_IMG		27
#define MMDVFS_AP_IPE		28
#define MMDVFS_AP_DIS		29
#define MMDVFS_AP_MML		30
#define MMDVFS_AP_SMI		31
#define MMDVFS_AP_VEN		32
#define MMDVFS_AP_MDP		33

/* VCP voter clocks (34-43) - VCP firmware control */
#define MMDVFS_VCP_CAM		34
#define MMDVFS_VCP_CAMTM	35
#define MMDVFS_VCP_VDE		36
#define MMDVFS_VCP_IMG		37
#define MMDVFS_VCP_IPE		38
#define MMDVFS_VCP_DIS		39
#define MMDVFS_VCP_MML		40
#define MMDVFS_VCP_SMI		41
#define MMDVFS_VCP_VEN		42
#define MMDVFS_VCP_MDP		43

#define MMDVFS_USER_NUM		44
#endif /* _DT_BINDINGS_MMDVFS_CLK_MT8196_H */
