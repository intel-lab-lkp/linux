// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2022-2026 Texas Instruments Incorporated - https://www.ti.com/
 */

#include "ps.h"
#include "debug.h"

int cc33xx_ps_set_mode(struct cc33xx *cc, struct cc33xx_vif *wlvif,
		       enum cc33xx_cmd_ps_mode_e mode)
{
	int ret;
	u16 timeout = cc->conf.host_conf.conn.dynamic_ps_timeout;

	switch (mode) {
	case STATION_AUTO_PS_MODE:
	case STATION_POWER_SAVE_MODE:
		ret = cc33xx_cmd_ps_mode(cc, wlvif, mode, timeout);
		if (ret < 0)
			return ret;

		set_bit(WLVIF_FLAG_IN_PS, &wlvif->flags);
		break;

	case STATION_ACTIVE_MODE:
		ret = cc33xx_cmd_ps_mode(cc, wlvif, mode, 0);
		if (ret < 0)
			return ret;

		clear_bit(WLVIF_FLAG_IN_PS, &wlvif->flags);
		break;

	default:
		dev_warn(cc->dev, "trying to set ps to unsupported mode %d\n", mode);
		ret = -EINVAL;
	}

	return ret;
}
