/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * TS3A227E Autonous Audio Accessory Detection and Configureation Switch
 *
 * Copyright (C) 2014 Google, Inc.
 */

#ifndef _TS3A227E_H
#define _TS3A227E_H

#include <linux/types.h>

struct blocking_notifier_head;
struct snd_soc_component;
struct snd_soc_jack;

int ts3a227e_enable_jack_detect(struct snd_soc_component *component,
				struct snd_soc_jack *jack);

/**
 * struct ts3a227e_bias - machine-owned headset button supply
 * @component: supplier valid until jack detach
 * @check: sleepable readiness check under the switch mutex, before and
 *     after settling. The second argument permits repairs only before
 *     settling. Return zero when ready, a positive value to wait for the
 *     supplier, or a negative error for bounded retry. Do not call back
 *     into the switch.
 * @ready: supplier notification after a positive check can be retried
 * @settle_ms: minimum time between successful checks, in milliseconds
 */
struct ts3a227e_bias {
	struct snd_soc_component *component;
	int (*check)(struct snd_soc_component *component, bool repair);
	struct blocking_notifier_head *ready;
	unsigned int settle_ms;
};

int ts3a227e_set_bias_jack(struct snd_soc_component *component,
			   struct snd_soc_jack *jack, const struct ts3a227e_bias *bias);

int ts3a227e_pause_jack(struct snd_soc_component *component, bool pause);

#endif
