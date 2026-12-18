// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2026 Nebula Matrix Limited.
 */
#include <linux/device.h>
#include "nbl_chip.h"

void nbl_res_chip_deinit_module(struct nbl_resource_mgt *res_mgt)
{
	struct nbl_common_info *common = res_mgt->common;

	if (!common->has_ctrl)
		return;
	nbl_hw_deinit_module(res_mgt->hw_mgt);
}

int nbl_res_chip_init_module(struct nbl_resource_mgt *res_mgt)
{
	struct nbl_common_info *common = res_mgt->common;
	u8 eth_speed, eth_num;

	if (!common->has_ctrl)
		return -EINVAL;
	eth_speed = res_mgt->resource_info->board_info.eth_speed;
	eth_num = res_mgt->resource_info->board_info.eth_num;
	return nbl_hw_init_module(res_mgt->hw_mgt, eth_speed, eth_num);
}
