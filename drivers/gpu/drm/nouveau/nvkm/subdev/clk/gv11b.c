// SPDX-License-Identifier: MIT
#include <subdev/clk.h>
#include <subdev/timer.h>
#include <core/device.h>
#include <core/tegra.h>

#include "priv.h"
#include "gk20a_devfreq.h"
#include "gk20a.h"
#include "gp10b.h"

static struct nvkm_pstate
gv11b_pstates[] = {
	{
		.base = {
			.domain[nv_clk_src_gpc] = 114750,
		},
	},
	{
		.base = {
			.domain[nv_clk_src_gpc] = 204000,
		},
	},
	{
		.base = {
			.domain[nv_clk_src_gpc] = 306000,
		},
	},
	{
		.base = {
			.domain[nv_clk_src_gpc] = 408000,
		},
	},
	{
		.base = {
			.domain[nv_clk_src_gpc] = 510000,
		},
	},
	{
		.base = {
			.domain[nv_clk_src_gpc] = 599250,
		},
	},
	{
		.base = {
			.domain[nv_clk_src_gpc] = 701250,
		},
	},
	{
		.base = {
			.domain[nv_clk_src_gpc] = 752250,
		},
	},
	{
		.base = {
			.domain[nv_clk_src_gpc] = 803250,
		},
	},
	{
		.base = {
			.domain[nv_clk_src_gpc] = 905250,
		},
	},
	{
		.base = {
			.domain[nv_clk_src_gpc] = 956250,
		},
	},
	{
		.base = {
			.domain[nv_clk_src_gpc] = 1007250,
		},
	},
	{
		.base = {
			.domain[nv_clk_src_gpc] = 1058250,
		},
	},
	{
		.base = {
			.domain[nv_clk_src_gpc] = 1109250,
		},
	},
	/* Only available on AGX sku's */
	{
		.base = {
			.domain[nv_clk_src_gpc] = 1198500,
		},
	},
	{
		.base = {
			.domain[nv_clk_src_gpc] = 1287750,
		},
	},
	{
		.base = {
			.domain[nv_clk_src_gpc] = 1377000,
		},
	},
};

static const struct nvkm_clk_func
gv11b_clk = {
	.init = gp10b_clk_init,
	.read = gp10b_clk_read,
	.calc = gp10b_clk_calc,
	.prog = gp10b_clk_prog,
	.tidy = gk20a_clk_tidy,
	.pstates = gv11b_pstates,
	.nr_pstates = ARRAY_SIZE(gv11b_pstates),
	.domains = {
		{ nv_clk_src_gpc, 0xff, 0, "core", GK20A_CLK_GPC_MDIV },
		{ nv_clk_src_max }
	}
};

static const struct nvkm_clk_func
gv11b_p3668_clk = {
	.init = gp10b_clk_init,
	.read = gp10b_clk_read,
	.calc = gp10b_clk_calc,
	.prog = gp10b_clk_prog,
	.tidy = gk20a_clk_tidy,
	.pstates = gv11b_pstates,
	/* P3668 caps at 1109.25 MHz */
	.nr_pstates = ARRAY_SIZE(gv11b_pstates) - 3,
	.domains = {
		{ nv_clk_src_gpc, 0xff, 0, "core", GK20A_CLK_GPC_MDIV },
		{ nv_clk_src_max }
	}
};

int
gv11b_clk_new(struct nvkm_device *device, enum nvkm_subdev_type type, int inst,
	      struct nvkm_clk **pclk)
{
	struct nvkm_device_tegra *tdev = device->func->tegra(device);
	const struct nvkm_clk_func *func;
	struct gp10b_clk *clk;
	int ret, i;

	/* BPMP default is max clock, so this effectively gets max frequency */
	switch (clk_get_rate(tdev->clk) / GK20A_CLK_GPC_MDIV) {
	/* P2888, full spec */
	case 1377000:
		func = &gv11b_clk;
		break;
	/* P3668, lower max clock */
	case 1109250:
		func = &gv11b_p3668_clk;
		break;
	default:
		return -EOPNOTSUPP;
	}

	clk = kzalloc_obj(*clk);
	if (!clk)
		return -ENOMEM;
	*pclk = &clk->base;
	clk->clk = tdev->clk;

	/* Finish initializing the pstates */
	for (i = 0; i < func->nr_pstates; i++) {
		INIT_LIST_HEAD(&func->pstates[i].list);
		func->pstates[i].pstate = i + 1;
	}

	ret = nvkm_clk_ctor(func, device, type, inst, true, &clk->base);
	if (ret)
		return ret;

	return 0;
}
