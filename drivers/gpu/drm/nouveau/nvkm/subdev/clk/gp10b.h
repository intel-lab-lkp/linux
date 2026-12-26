/* SPDX-License-Identifier: MIT */
#ifndef __NVKM_CLK_GP10B_H__
#define __NVKM_CLK_GP10B_H__

struct gp10b_clk {
	/* currently applied parameters */
	struct nvkm_clk base;
	struct gk20a_devfreq *devfreq;
	struct clk *clk;
	u32 rate;

	/* new parameters to apply */
	u32 new_rate;
};

#define gp10b_clk(p) container_of((p), struct gp10b_clk, base)

int gp10b_clk_init(struct nvkm_clk *);
int gp10b_clk_read(struct nvkm_clk *, enum nv_clk_src);
int gp10b_clk_calc(struct nvkm_clk *, struct nvkm_cstate *);
int gp10b_clk_prog(struct nvkm_clk *);

#endif
