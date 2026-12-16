/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 BayLibre, SAS
 */

#ifndef __MTK_MFG_H
#define __MTK_MFG_H

struct auxiliary_device;

int mtk_mfg_get_temp(struct auxiliary_device *adev, int *temp);

#endif /* __MTK_MFG_H */
