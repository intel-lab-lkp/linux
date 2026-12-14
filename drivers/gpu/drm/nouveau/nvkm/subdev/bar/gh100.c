// SPDX-License-Identifier: MIT
#include "gf100.h"

#include <nvhw/ref/gh100/pri_nv_xal_ep.h>
#include <subdev/gsp.h>
#include <subdev/timer.h>

static void
gh100_bar_flush(struct nvkm_bar *bar)
{
	struct nvkm_device *device = bar->subdev.device;
	unsigned long flags;
	u32 token;

	spin_lock_irqsave(&bar->lock, flags);
	token = nvkm_rd32(device, NV_XAL_EP_UFLUSH_FB_FLUSH) & 0x7fffffff;
	nvkm_msec(device, 2000,
		u32 done = nvkm_rd32(device, NV_XAL_EP_UFLUSH_FB_FLUSH_COMPLETED);

		if (!(done & BIT(31)) ||
		    ((token - (done & 0x7fffffff)) & 0x7fffffff) >
		    NV_XAL_EP_MEMOP_MAX_OUTSTANDING)
			break;
	);
	spin_unlock_irqrestore(&bar->lock, flags);
}

static const struct nvkm_bar_func
gh100_bar = {
	.dtor = gf100_bar_dtor,
	.oneinit = gf100_bar_oneinit,
	.bar1.vmm = gf100_bar_bar1_vmm,
	.bar2.vmm = gf100_bar_bar2_vmm,
	.flush = gh100_bar_flush,
};

int
gh100_bar_new(struct nvkm_device *device, enum nvkm_subdev_type type, int inst,
	      struct nvkm_bar **pbar)
{
	if (!nvkm_gsp_rm(device->gsp))
		return -ENODEV;

	return r535_bar_new_(&gh100_bar, device, type, inst, pbar);
}
