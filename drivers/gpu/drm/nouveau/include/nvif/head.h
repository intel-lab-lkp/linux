/* SPDX-License-Identifier: MIT */
#ifndef __NVIF_HEAD_H__
#define __NVIF_HEAD_H__
#include <nvif/object.h>
#include <nvif/event.h>
struct nvif_disp;

struct nvif_head {
	struct nvif_object object;
};

int nvif_head_ctor(struct nvif_disp *, const char *name, int id, struct nvif_head *);
void nvif_head_dtor(struct nvif_head *);

static inline int
nvif_head_id(struct nvif_head *head)
{
	return head->object.handle;
}

struct nvif_head_state {
	u64 hz;
	u16 htotal;
	u16 hsynce;
	u16 hblanke;
	u16 hblanks;
	u16 vtotal;
	u16 vsynce;
	u16 vblanke;
	u16 vblanks;
	bool interlaced;
	bool sync_valid;
	bool nhsync;
	bool nvsync;
	u8 depth;
	bool depth_valid;
};

int nvif_head_state(struct nvif_head *head, struct nvif_head_state *state);
int nvif_head_vblank_event_ctor(struct nvif_head *, const char *name, nvif_event_func, bool wait,
				struct nvif_event *);
#endif
