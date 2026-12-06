// SPDX-License-Identifier: GPL-2.0-only
/* Copyright(c) 2026 Alex Novak <neur-alx@agentmail.to> */

#include <linux/mmc/sdio_func.h>
#include <linux/mmc/sdio_ids.h>
#include <linux/module.h>
#include "main.h"
#include "rtws9082c.h"
#include "sdio.h"

static const struct sdio_device_id rtw_s9082cs_id_table[] = {
	{
		SDIO_DEVICE(SDIO_VENDOR_ID_SMARTCHIP, SDIO_DEVICE_ID_S9082C),
		.driver_data = (kernel_ulong_t)&s9082c_hw_spec,
	},
	{}
};
MODULE_DEVICE_TABLE(sdio, rtw_s9082cs_id_table);

static struct sdio_driver rtw_s9082cs_driver = {
	.name = KBUILD_MODNAME,
	.probe = rtw_sdio_probe,
	.remove = rtw_sdio_remove,
	.shutdown = rtw_sdio_shutdown,
	.id_table = rtw_s9082cs_id_table,
	.drv = {
		.pm = &rtw_sdio_pm_ops,
	}
};
module_sdio_driver(rtw_s9082cs_driver);

MODULE_AUTHOR("Alex Novak <neur-alx@agentmail.to>");
MODULE_DESCRIPTION("SmartChip S9082C SDIO wireless driver");
MODULE_LICENSE("GPL");
