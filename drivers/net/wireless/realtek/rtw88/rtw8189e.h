/* SPDX-License-Identifier: GPL-2.0 OR BSD-3-Clause */
/* Copyright(c) 2026 Alex Novak <neur-alx@agentmail.to>
 */

#ifndef __RTW8189E_H__
#define __RTW8189E_H__

#include "main.h"
#include "rtw8723x.h"

extern const struct rtw_chip_info rtw8189e_hw_spec;
extern const struct rtw_chip_info s9082c_hw_spec;

#define VAL_S9082C_PLL_FIX		0xac82

#define SDIO_VENDOR_ID_SMARTCHIP	0x02e7
#define SDIO_DEVICE_ID_S9082C		0x9082
#define SDIO_DEVICE_ID_REALTEK_8189ES	0x8179

#endif /* __RTW8189E_H__ */
