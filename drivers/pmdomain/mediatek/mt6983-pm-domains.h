/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef __PMDOMAIN_MEDIATEK_MT6983_PM_DOMAINS_H
#define __PMDOMAIN_MEDIATEK_MT6983_PM_DOMAINS_H

#include <dt-bindings/power/mediatek,mt6983-power.h>
#include "mtk-pm-domains.h"

#define MT6983_SPM_PWR_STATUS				0x0f34
#define MT6983_SPM_PWR_STATUS_2ND			0x0f38

#define MT6983_SPM_VDE0_PWR_CON				0x0e34
#define MT6983_SPM_VDE1_PWR_CON				0x0e38
#define MT6983_SPM_VEN0_PWR_CON				0x0e3c
#define MT6983_SPM_VEN1_PWR_CON				0x0e40
#define MT6983_SPM_MM_PROC_DORMANT_PWR_CON		0x0e70
#define MT6983_SPM_MM_PROC_SRAM_CTRL			0x0f08

#define MT6983_VLP_PROT_EN_SET				0x0214
#define MT6983_VLP_PROT_EN_CLR				0x0218
#define MT6983_VLP_PROT_EN_RDY				0x0220

#define MT6983_SPM_CAM_MAIN_PWR_CON		0x0e44
#define MT6983_SPM_CAM_VCORE_PWR_CON		0x0e58
#define MT6983_SPM_AUDIO_PWR_CON		0x0e14
#define MT6983_SPM_ADSP_INFRA_PWR_CON		0x0e1c
#define MT6983_SPM_DIS0_PWR_CON			0x0e64
#define MT6983_SPM_DIS1_PWR_CON			0x0e68
#define MT6983_SPM_MM_INFRA_PWR_CON		0x0e6c

#define MT6983_PROT_EN_MM_0_SET				0x0c14
#define MT6983_PROT_EN_MM_0_CLR				0x0c18
#define MT6983_PROT_EN_MM_0_RDY				0x0c1c
#define MT6983_PROT_EN_MM_1_SET				0x0c24
#define MT6983_PROT_EN_MM_1_CLR				0x0c28
#define MT6983_PROT_EN_MM_1_RDY				0x0c2c
#define MT6983_PROT_EN_MM_2_SET			0x0c34
#define MT6983_PROT_EN_MM_2_CLR			0x0c38
#define MT6983_PROT_EN_MM_2_RDY			0x0c3c
#define MT6983_PROT_EN_INFRASYS_STA_0_SET		0x0c44
#define MT6983_PROT_EN_INFRASYS_STA_0_CLR		0x0c48
#define MT6983_PROT_EN_INFRASYS_STA_0_RDY		0x0c4c
#define MT6983_PROT_EN_INFRASYS_STA_1_SET		0x0c54
#define MT6983_PROT_EN_INFRASYS_STA_1_CLR		0x0c58
#define MT6983_PROT_EN_INFRASYS_STA_1_RDY		0x0c5c
#define MT6983_PROT_EN_MCU_STA_0_SET			0x0c94
#define MT6983_PROT_EN_MCU_STA_0_CLR			0x0c98
#define MT6983_PROT_EN_MCU_STA_0_RDY			0x0c9c

#define MT6983_PROT_EN_SUB_INFRA_VDNR_SET	0x0cc4
#define MT6983_PROT_EN_SUB_INFRA_VDNR_CLR	0x0cc8
#define MT6983_PROT_EN_SUB_INFRA_VDNR_RDY	0x0ccc

#define MT6983_PROT_EN_EMISYS_STA_0_SET		0x0c64
#define MT6983_PROT_EN_EMISYS_STA_0_CLR		0x0c68
#define MT6983_PROT_EN_EMISYS_STA_0_RDY		0x0c6c
#define MT6983_PROT_EN_EMISYS_STA_1_SET		0x0c74
#define MT6983_PROT_EN_EMISYS_STA_1_CLR		0x0c78
#define MT6983_PROT_EN_EMISYS_STA_1_RDY		0x0c7c

#define MT6983_PROT_EN_MCU_STA_0_CONN			BIT(1)
#define MT6983_PROT_EN_INFRASYS_STA_1_CONN		BIT(12)
#define MT6983_PROT_EN_MCU_STA_0_CONN_2ND		BIT(0)
#define MT6983_PROT_EN_INFRASYS_STA_0_CONN		BIT(8)

#define MT6983_MM_BUS_PROT(_bank, _mask)				\
	BUS_PROT_WR_IGN(INFRA, (_mask), MT6983_PROT_EN_MM_##_bank##_SET,	\
			MT6983_PROT_EN_MM_##_bank##_CLR,			\
			MT6983_PROT_EN_MM_##_bank##_RDY)

#define MT6983_VLP_BUS_PROT(_mask)					\
	BUS_PROT_WR_IGN(VLP, (_mask), MT6983_VLP_PROT_EN_SET,		\
			MT6983_VLP_PROT_EN_CLR, MT6983_VLP_PROT_EN_RDY)

#define MT6983_IFR_BUS_PROT(_bank, _mask) \
	BUS_PROT_WR_IGN(INFRA, (_mask), MT6983_PROT_EN_##_bank##_SET, \
			MT6983_PROT_EN_##_bank##_CLR, MT6983_PROT_EN_##_bank##_RDY)

static enum scpsys_bus_prot_block scpsys_bus_prot_blocks_mt6983[] = {
	BUS_PROT_BLOCK_INFRA,
	BUS_PROT_BLOCK_VLP,
};

static const struct scpsys_domain_data scpsys_domain_data_mt6983[] = {
	[MT6983_POWER_DOMAIN_CONN] = {
		.name = "conn",
		.sta_mask = BIT(1),
		.ctl_offs = 0xe04,
		.pwr_sta_offs = MT6983_SPM_PWR_STATUS,
		.pwr_sta2nd_offs = MT6983_SPM_PWR_STATUS_2ND,
		.bp_cfg = {
			BUS_PROT_WR_IGN(INFRA,
					MT6983_PROT_EN_MCU_STA_0_CONN,
					MT6983_PROT_EN_MCU_STA_0_SET,
					MT6983_PROT_EN_MCU_STA_0_CLR,
					MT6983_PROT_EN_MCU_STA_0_RDY),
			BUS_PROT_WR_IGN(INFRA,
					MT6983_PROT_EN_INFRASYS_STA_1_CONN,
					MT6983_PROT_EN_INFRASYS_STA_1_SET,
					MT6983_PROT_EN_INFRASYS_STA_1_CLR,
					MT6983_PROT_EN_INFRASYS_STA_1_RDY),
			BUS_PROT_WR_IGN(INFRA,
					MT6983_PROT_EN_MCU_STA_0_CONN_2ND,
					MT6983_PROT_EN_MCU_STA_0_SET,
					MT6983_PROT_EN_MCU_STA_0_CLR,
					MT6983_PROT_EN_MCU_STA_0_RDY),
			BUS_PROT_WR_IGN(INFRA,
					MT6983_PROT_EN_INFRASYS_STA_0_CONN,
					MT6983_PROT_EN_INFRASYS_STA_0_SET,
					MT6983_PROT_EN_INFRASYS_STA_0_CLR,
					MT6983_PROT_EN_INFRASYS_STA_0_RDY),
		},
		.caps = MTK_SCPD_KEEP_DEFAULT_OFF | MTK_SCPD_ACTIVE_WAKEUP,
	},
	[MT6983_POWER_DOMAIN_MM_INFRA] = {
		.name = "mm_infra",
		.sta_mask = BIT(30),
		.sta2nd_mask = BIT(31),
		.ctl_offs = MT6983_SPM_MM_INFRA_PWR_CON,
		.pwr_sta_offs = MT6983_SPM_MM_INFRA_PWR_CON,
		.pwr_sta2nd_offs = MT6983_SPM_MM_INFRA_PWR_CON,
		.sram_pdn_bits = BIT(8),
		.sram_pdn_ack_bits = BIT(12),
		.bp_cfg = {
			MT6983_MM_BUS_PROT(0, BIT(0) | BIT(2) | BIT(4) | BIT(6)),
			MT6983_MM_BUS_PROT(1, BIT(4) | BIT(6)),
			MT6983_MM_BUS_PROT(2, BIT(12)),
			MT6983_IFR_BUS_PROT(INFRASYS_STA_1, BIT(11)),
			MT6983_MM_BUS_PROT(0, BIT(9) | BIT(11) | BIT(13) | BIT(15) |
					   BIT(17) | BIT(19) | BIT(21) | BIT(23) |
					   BIT(25) | BIT(27) | BIT(29) | BIT(31)),
			MT6983_MM_BUS_PROT(1, BIT(1) | BIT(3) | BIT(9) | BIT(11) |
					   BIT(13) | BIT(15) | BIT(17) | BIT(19) |
					   BIT(21) | BIT(23) | BIT(25) | BIT(27) |
					   BIT(29) | BIT(31)),
			MT6983_MM_BUS_PROT(2, BIT(15) | BIT(17)),
			MT6983_IFR_BUS_PROT(INFRASYS_STA_0, BIT(14) | BIT(15)),
			MT6983_IFR_BUS_PROT(EMISYS_STA_0, BIT(20) | BIT(21)),
			MT6983_IFR_BUS_PROT(EMISYS_STA_1, BIT(20) | BIT(21)),
		},
		/*
		 * The SMI common and IOMMU state of the multimedia subsystem is
		 * lost when this domain is off, and nothing restores it yet.
		 */
		.caps = MTK_SCPD_ALWAYS_ON,
	},
	[MT6983_POWER_DOMAIN_ADSP_INFRA] = {
		.name = "adsp_infra",
		.sta_mask = BIT(30),
		.sta2nd_mask = BIT(31),
		.ctl_offs = MT6983_SPM_ADSP_INFRA_PWR_CON,
		.pwr_sta_offs = MT6983_SPM_ADSP_INFRA_PWR_CON,
		.pwr_sta2nd_offs = MT6983_SPM_ADSP_INFRA_PWR_CON,
		.bp_cfg = {
			MT6983_VLP_BUS_PROT(BIT(18) | BIT(19) | GENMASK(30, 26)),
			MT6983_IFR_BUS_PROT(INFRASYS_STA_1, BIT(8)),
			MT6983_VLP_BUS_PROT(BIT(21) | BIT(25) | BIT(31)),
			MT6983_IFR_BUS_PROT(INFRASYS_STA_0, BIT(4) | BIT(5)),
		},
	},
	[MT6983_POWER_DOMAIN_DIS0] = {
		.name = "dis0",
		.sta_mask = BIT(30),
		.sta2nd_mask = BIT(31),
		.ctl_offs = MT6983_SPM_DIS0_PWR_CON,
		.pwr_sta_offs = MT6983_SPM_DIS0_PWR_CON,
		.pwr_sta2nd_offs = MT6983_SPM_DIS0_PWR_CON,
		.sram_pdn_bits = BIT(8),
		.sram_pdn_ack_bits = BIT(12),
		.bp_cfg = {
			MT6983_MM_BUS_PROT(0, BIT(8) | BIT(30)),
			MT6983_MM_BUS_PROT(1, BIT(10)),
			MT6983_MM_BUS_PROT(0, BIT(9) | BIT(31)),
			MT6983_MM_BUS_PROT(1, BIT(11)),
		},
		/*
		 * The display path (mmsys routing, PQ chain) is configured once
		 * and not restored after a power cycle: keep it on for now.
		 */
		.caps = MTK_SCPD_ALWAYS_ON,
	},
	[MT6983_POWER_DOMAIN_DIS1] = {
		.name = "dis1",
		.sta_mask = BIT(30),
		.sta2nd_mask = BIT(31),
		.ctl_offs = MT6983_SPM_DIS1_PWR_CON,
		.pwr_sta_offs = MT6983_SPM_DIS1_PWR_CON,
		.pwr_sta2nd_offs = MT6983_SPM_DIS1_PWR_CON,
		.bp_cfg = {
			MT6983_MM_BUS_PROT(1, BIT(0) | BIT(2) | BIT(12)),
			MT6983_MM_BUS_PROT(1, BIT(1) | BIT(3) | BIT(13)),
		},
		/*
		 * The display path (mmsys routing, PQ chain) is configured once
		 * and not restored after a power cycle: keep it on for now.
		 */
		.caps = MTK_SCPD_ALWAYS_ON,
	},
	[MT6983_POWER_DOMAIN_AUDIO] = {
		.name = "audio",
		.sta_mask = BIT(30),
		.sta2nd_mask = BIT(31),
		.ctl_offs = MT6983_SPM_AUDIO_PWR_CON,
		.pwr_sta_offs = MT6983_SPM_AUDIO_PWR_CON,
		.pwr_sta2nd_offs = MT6983_SPM_AUDIO_PWR_CON,
		.sram_pdn_bits = BIT(8),
		.sram_pdn_ack_bits = BIT(12),
		.bp_cfg = {
			MT6983_VLP_BUS_PROT(BIT(20) | BIT(22)),
		},
	},
	[MT6983_POWER_DOMAIN_MM_PROC_DORMANT] = {
		.name = "mm-proc-dormant",
		.sta_mask = BIT(30),
		.sta2nd_mask = BIT(31),
		.ctl_offs = MT6983_SPM_MM_PROC_DORMANT_PWR_CON,
		.pwr_sta_offs = MT6983_SPM_MM_PROC_DORMANT_PWR_CON,
		.pwr_sta2nd_offs = MT6983_SPM_MM_PROC_DORMANT_PWR_CON,
		.sram_pdn_bits = BIT(9),
		.sram_pdn_ack_bits = BIT(13),
		.sram_bank_offs = MT6983_SPM_MM_PROC_SRAM_CTRL,
		.sram_bank_bits = GENMASK(11, 8),
		.bp_cfg = {
			BUS_PROT_WR_IGN(VLP, GENMASK(11, 10),
					MT6983_VLP_PROT_EN_SET,
					MT6983_VLP_PROT_EN_CLR, MT6983_VLP_PROT_EN_RDY),
			BUS_PROT_WR_IGN(VLP, GENMASK(13, 12),
					MT6983_VLP_PROT_EN_SET,
					MT6983_VLP_PROT_EN_CLR, MT6983_VLP_PROT_EN_RDY),
		},
		.caps = MTK_SCPD_KEEP_DEFAULT_OFF | MTK_SCPD_SRAM_ISO |
			MTK_SCPD_SRAM_PDN_INVERTED,
	},
	[MT6983_POWER_DOMAIN_VDE0] = {
		.name = "vdec0",
		.sta_mask = BIT(30),
		.sta2nd_mask = BIT(31),
		.ctl_offs = MT6983_SPM_VDE0_PWR_CON,
		.pwr_sta_offs = MT6983_SPM_VDE0_PWR_CON,
		.pwr_sta2nd_offs = MT6983_SPM_VDE0_PWR_CON,
		.sram_pdn_bits = BIT(8),
		.sram_pdn_ack_bits = BIT(12),
		.bp_cfg = {
			MT6983_MM_BUS_PROT(0, BIT(10)),
			MT6983_MM_BUS_PROT(1, BIT(26) | BIT(30)),
			MT6983_MM_BUS_PROT(0, BIT(11)),
			MT6983_MM_BUS_PROT(1, BIT(27) | BIT(31)),
		},
		.caps = MTK_SCPD_KEEP_DEFAULT_OFF,
	},
	[MT6983_POWER_DOMAIN_VDE1] = {
		.name = "vdec1",
		.sta_mask = BIT(30),
		.sta2nd_mask = BIT(31),
		.ctl_offs = MT6983_SPM_VDE1_PWR_CON,
		.pwr_sta_offs = MT6983_SPM_VDE1_PWR_CON,
		.pwr_sta2nd_offs = MT6983_SPM_VDE1_PWR_CON,
		.sram_pdn_bits = BIT(8),
		.sram_pdn_ack_bits = BIT(12),
		.bp_cfg = {
			MT6983_MM_BUS_PROT(0, BIT(20)),
			MT6983_MM_BUS_PROT(1, BIT(24)),
			MT6983_MM_BUS_PROT(0, BIT(21)),
			MT6983_MM_BUS_PROT(1, BIT(25)),
		},
		.caps = MTK_SCPD_KEEP_DEFAULT_OFF,
	},
	[MT6983_POWER_DOMAIN_CAM_VCORE] = {
		.name = "cam_vcore",
		.sta_mask = BIT(30),
		.sta2nd_mask = BIT(31),
		.ctl_offs = MT6983_SPM_CAM_VCORE_PWR_CON,
		.pwr_sta_offs = MT6983_SPM_CAM_VCORE_PWR_CON,
		.pwr_sta2nd_offs = MT6983_SPM_CAM_VCORE_PWR_CON,
		.bp_cfg = {
			MT6983_IFR_BUS_PROT(MM_2, BIT(4) | BIT(6) | BIT(8)),
			MT6983_IFR_BUS_PROT(SUB_INFRA_VDNR, BIT(12)),
			MT6983_IFR_BUS_PROT(MM_0, BIT(17) | BIT(27)),
			MT6983_IFR_BUS_PROT(MM_1, BIT(19)),
			MT6983_IFR_BUS_PROT(INFRASYS_STA_0, BIT(13)),
		},
		.caps = MTK_SCPD_KEEP_DEFAULT_OFF,
	},
	[MT6983_POWER_DOMAIN_CAM_MAIN] = {
		.name = "cam_main",
		.sta_mask = BIT(30),
		.sta2nd_mask = BIT(31),
		.ctl_offs = MT6983_SPM_CAM_MAIN_PWR_CON,
		.pwr_sta_offs = MT6983_SPM_CAM_MAIN_PWR_CON,
		.pwr_sta2nd_offs = MT6983_SPM_CAM_MAIN_PWR_CON,
		.sram_pdn_bits = BIT(8),
		.sram_pdn_ack_bits = BIT(12),
		.bp_cfg = {
			MT6983_IFR_BUS_PROT(MM_0, BIT(16) | BIT(26)),
			MT6983_IFR_BUS_PROT(MM_1, BIT(18)),
			MT6983_IFR_BUS_PROT(SUB_INFRA_VDNR, BIT(10)),
			MT6983_IFR_BUS_PROT(MM_2, BIT(5) | BIT(7) | BIT(9)),
			MT6983_IFR_BUS_PROT(SUB_INFRA_VDNR, BIT(11)),
		},
		.caps = MTK_SCPD_KEEP_DEFAULT_OFF,
	},
	[MT6983_POWER_DOMAIN_VEN0] = {
		.name = "venc0",
		.sta_mask = BIT(30),
		.sta2nd_mask = BIT(31),
		.ctl_offs = MT6983_SPM_VEN0_PWR_CON,
		.pwr_sta_offs = MT6983_SPM_VEN0_PWR_CON,
		.pwr_sta2nd_offs = MT6983_SPM_VEN0_PWR_CON,
		.sram_pdn_bits = BIT(8),
		.sram_pdn_ack_bits = BIT(12),
		.bp_cfg = {
			MT6983_MM_BUS_PROT(0, BIT(12)),
			MT6983_MM_BUS_PROT(1, BIT(14)),
			MT6983_MM_BUS_PROT(0, BIT(13)),
			MT6983_MM_BUS_PROT(1, BIT(15)),
		},
		.caps = MTK_SCPD_KEEP_DEFAULT_OFF,
	},
	[MT6983_POWER_DOMAIN_VEN1] = {
		.name = "venc1",
		.sta_mask = BIT(30),
		.sta2nd_mask = BIT(31),
		.ctl_offs = MT6983_SPM_VEN1_PWR_CON,
		.pwr_sta_offs = MT6983_SPM_VEN1_PWR_CON,
		.pwr_sta2nd_offs = MT6983_SPM_VEN1_PWR_CON,
		.sram_pdn_bits = BIT(8),
		.sram_pdn_ack_bits = BIT(12),
		.bp_cfg = {
			MT6983_MM_BUS_PROT(0, BIT(22)),
			MT6983_MM_BUS_PROT(1, BIT(16)),
			MT6983_MM_BUS_PROT(0, BIT(23)),
			MT6983_MM_BUS_PROT(1, BIT(17)),
		},
		.caps = MTK_SCPD_KEEP_DEFAULT_OFF,
	},
};

static const struct scpsys_soc_data mt6983_scpsys_data = {
	.domains_data = scpsys_domain_data_mt6983,
	.num_domains = ARRAY_SIZE(scpsys_domain_data_mt6983),
	.bus_prot_blocks = scpsys_bus_prot_blocks_mt6983,
	.num_bus_prot_blocks = ARRAY_SIZE(scpsys_bus_prot_blocks_mt6983),
	.num_optional_bus_prot_blocks = 1,
};

#endif /* __PMDOMAIN_MEDIATEK_MT6983_PM_DOMAINS_H */
