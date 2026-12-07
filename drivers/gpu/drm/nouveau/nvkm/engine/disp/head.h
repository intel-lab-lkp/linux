/* SPDX-License-Identifier: MIT */
#ifndef __NVKM_DISP_HEAD_H__
#define __NVKM_DISP_HEAD_H__
#include <nvif/object.h>
#include "priv.h"

struct nvkm_head {
	const struct nvkm_head_func *func;
	struct nvkm_disp *disp;
	int id;

	struct list_head head;

	struct nvkm_head_state {
		u16 htotal;
		u16 hsynce;
		u16 hblanke;
		u16 hblanks;
		u16 vtotal;
		u16 vsynce;
		u16 vblanke;
		u16 vblanks;
		u64 hz;
		bool interlaced;

		/* Prior to GF119, these are set by the OR and are not read
		 * back by head->func->state(); they are left zeroed.
		 */
		struct {
			u8 depth;
			bool depth_valid;
			bool sync_valid;
			bool nhsync;
			bool nvsync;
		} or;
	} arm, asy;

	struct nvkm_object object;
};

int nvkm_head_new_(const struct nvkm_head_func *, struct nvkm_disp *, int id);
void nvkm_head_del(struct nvkm_head **);
struct nvkm_head *nvkm_head_find(struct nvkm_disp *, int id);

struct nvkm_head_func {
	void (*timing)(struct nvkm_head *head, struct nvkm_head_state *state);
	void (*state)(struct nvkm_head *, struct nvkm_head_state *);
	void (*rgpos)(struct nvkm_head *, u16 *hline, u16 *vline);
	void (*rgclk)(struct nvkm_head *, int div);
	void (*vblank_get)(struct nvkm_head *);
	void (*vblank_put)(struct nvkm_head *);
};

/* The pixel clock MODE field selects CLK_25 (0), CLK_28 (1) or CLK_CUSTOM (2).
 * The fixed VGA presets make the FREQUENCY field meaningless.  A head without
 * a raster (htotal or vtotal of zero) is inactive, so report 0 Hz for it
 * rather than a preset, as nv50_disp_super_2_1() relies on that.
 * Must be called after htotal and vtotal have been read into @state.
 * @custom_hz is the decoded FREQUENCY field, used for CLK_CUSTOM.
 */
static inline u64
nvkm_head_clk_hz(const struct nvkm_head_state *state, u32 mode, u64 custom_hz)
{
	const bool active = state->htotal && state->vtotal;

	switch (mode) {
	case 0:
		return active ? 25175000 : 0;
	case 1:
		return active ? 28322000 : 0;
	default:
		return custom_hz;
	}
}

static inline u8
nvkm_disp_pixel_depth(u32 enc)
{
	static const u8 depths[] = {
		[1] = 16,
		[2] = 18,
		[3] = 20,
		[4] = 24,
		[5] = 24,
		[6] = 30,
		[7] = 32,
		[8] = 36,
		[9] = 48,
	};

	return enc < ARRAY_SIZE(depths) ? depths[enc] : 0;
}

static inline void
nvkm_ior_state_depth(u32 ctrl, u8 *depth_out, bool *valid_out)
{
	u32 enc = (ctrl & 0x000f0000) >> 16;
	u8 depth = nvkm_disp_pixel_depth(enc);

	*depth_out = enc == 4 ? 0 : depth;
	*valid_out = !!depth || enc > 9;
}

int nv50_head_cnt(struct nvkm_disp *, unsigned long *);
int nv50_head_new(struct nvkm_disp *, int id);
void nv50_head_rgpos(struct nvkm_head *, u16 *, u16 *);

int gf119_head_cnt(struct nvkm_disp *, unsigned long *);
int gf119_head_new(struct nvkm_disp *, int id);
void gf119_head_rgclk(struct nvkm_head *, int);

int gv100_head_cnt(struct nvkm_disp *, unsigned long *);
int gv100_head_new(struct nvkm_disp *, int id);
void gv100_head_timing(struct nvkm_head *head, struct nvkm_head_state *state);
void gv100_head_state(struct nvkm_head *head, struct nvkm_head_state *state);
void gv100_head_rgpos(struct nvkm_head *head, u16 *hline, u16 *vline);

extern const struct nvkm_head_func tu102_gsp_head;

#define HEAD_MSG(h,l,f,a...) do {                                              \
	struct nvkm_head *_h = (h);                                            \
	nvkm_##l(&_h->disp->engine.subdev, "head-%d: "f"\n", _h->id, ##a);     \
} while(0)
#define HEAD_WARN(h,f,a...) HEAD_MSG((h), warn, f, ##a)
#define HEAD_DBG(h,f,a...) HEAD_MSG((h), debug, f, ##a)
#endif
