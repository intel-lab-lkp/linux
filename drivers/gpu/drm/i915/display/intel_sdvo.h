/* SPDX-License-Identifier: MIT */
/*
 * Copyright © 2019 Intel Corporation
 */

#ifndef __INTEL_SDVO_H__
#define __INTEL_SDVO_H__

#include <linux/types.h>

#include "intel_display_reg_defs.h"

enum pipe;
enum port;
struct intel_display;

bool intel_sdvo_port_enabled(struct intel_display *display,
			     intel_reg_t sdvo_reg, enum pipe *pipe);
bool intel_sdvo_init(struct intel_display *display,
		     intel_reg_t reg, enum port port);

#endif /* __INTEL_SDVO_H__ */
