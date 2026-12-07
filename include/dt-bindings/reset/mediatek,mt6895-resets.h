/* SPDX-License-Identifier: (GPL-2.0-only OR BSD-2-Clause) */
/*
 * Copyright (c) 2026 Alexander Letuchiy <asalde.le1@gmail.com>
 */

#ifndef _DT_BINDINGS_RESET_CONTROLLER_MT6895
#define _DT_BINDINGS_RESET_CONTROLLER_MT6895

/* INFRACFG_AO resets */
#define MT6895_INFRA_RST0_THERM_CTRL_SWRST		0
#define MT6895_INFRA_RST4_THERM_CTRL_MCU_SWRST		1

/* UFSCFG_AO resets */
#define MT6895_UFSAO_RST0_UFS_UNIPRO			0

/* UFSCFG_PDN resets */
#define MT6895_UFSPDN_RST0_UFS_CRYPTO			0
#define MT6895_UFSPDN_RST0_UFSHCI			1

#endif  /* _DT_BINDINGS_RESET_CONTROLLER_MT6895 */
