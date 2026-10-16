/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * This header provides constants specific to DM816X pinctrl bindings.
 */

#ifndef _DT_BINDINGS_PINCTRL_DM816X_H
#define _DT_BINDINGS_PINCTRL_DM816X_H

#include <dt-bindings/pinctrl/omap.h>

#undef PULL_UP
#undef PULL_ENA

/* DM81xx mux bit defines */
#define PULL_ENA		(0 << 3)  /* Pullup enabled  => 0 */
#define PULL_DIS		(1 << 3)  /* Pullup disabled => 1 */
#define PULL_DN			(0 << 4)
#define PULL_UP			(1 << 4)

#endif
