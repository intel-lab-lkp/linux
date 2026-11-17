// SPDX-License-Identifier: GPL-2.0-only
#include <asm/mach/arch.h>

static const char *const at550_dt_compat[] __initconst = {
	"sirf,at550",
	NULL,
};

DT_MACHINE_START(AT550_DT, "SiRF AT550")
	.dt_compat = at550_dt_compat,
MACHINE_END
