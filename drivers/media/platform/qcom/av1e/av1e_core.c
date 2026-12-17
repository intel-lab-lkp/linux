// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

/*
 * AV1E core bring-up and tear-down.
 *
 * av1e_core_init() is called on first open and brings the core up,
 * av1e_core_deinit() undoes it at remove.
 */

#include "av1e_core.h"
#include "av1e_vpu_common.h"

static int av1e_core_power_on(struct av1e_core *core)
{
	int ret;

	if (core->powered)
		return 0;

	ret = av1e_vpu_power_on(core);
	if (!ret)
		WRITE_ONCE(core->powered, true);

	return ret;
}

static void av1e_core_power_off(struct av1e_core *core)
{
	if (!core->powered)
		return;

	WRITE_ONCE(core->powered, false);
	av1e_vpu_power_off(core);
}

/*
 * Boot the core on first open. Resources and the TZ PAS context are set up
 * at probe.
 */
int av1e_core_init(struct av1e_core *core)
{
	int ret = 0;

	mutex_lock(&core->lock);
	if (core->removed) {
		ret = -ENODEV;
		goto exit;
	} else if (core->state == AV1E_CORE_INIT) {
		goto exit;
	}

	ret = av1e_core_power_on(core);
	if (ret)
		goto exit;

	av1e_vpu_init_top_regs(core);

	core->state = AV1E_CORE_INIT;
exit:
	mutex_unlock(&core->lock);

	return ret;
}

/*
 * Only called at remove. Instances may still be open, they only get to
 * close.
 */
void av1e_core_deinit(struct av1e_core *core)
{
	mutex_lock(&core->lock);
	core->removed = true;
	if (core->state != AV1E_CORE_DEINIT) {
		av1e_core_power_off(core);
		core->state = AV1E_CORE_DEINIT;
	}
	mutex_unlock(&core->lock);
}
