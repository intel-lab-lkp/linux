// SPDX-License-Identifier: GPL-2.0

#define _GNU_SOURCE /* Required for inline xstate helpers */
#include "xstate.h"

static uint32_t features[] = {
	XFEATURE_YMM,
	XFEATURE_OPMASK,
	XFEATURE_ZMM_Hi256,
	XFEATURE_Hi16_ZMM,
};

int main(void)
{
	return test_xstates(features, ARRAY_SIZE(features));
}
