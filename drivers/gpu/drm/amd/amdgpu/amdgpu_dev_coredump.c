// SPDX-License-Identifier: MIT
/*
 * Copyright 2024 Advanced Micro Devices, Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE COPYRIGHT HOLDER(S) OR AUTHOR(S) BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 *
 */

#include <linux/devcoredump.h>
#include <linux/pm_runtime.h>
#include <linux/utsname.h>
#include <drm/drm_drv.h>
#include <drm/drm_exec.h>
#include <drm/ttm/ttm_tt.h>
#include "amdgpu_dev_coredump.h"
#include "atom.h"

#ifndef CONFIG_DEV_COREDUMP
void amdgpu_coredump(struct amdgpu_device *adev, bool skip_vram_check,
		     bool vram_lost, struct amdgpu_job *job)
{
}
void amdgpu_coredump_queue(struct amdgpu_device *adev)
{
}
void amdgpu_coredump_init(struct amdgpu_device *adev)
{
}
void amdgpu_coredump_fini(struct amdgpu_device *adev)
{
}
void amdgpu_coredump_suspend(struct amdgpu_device *adev)
{
}
int amdgpu_coredump_module_init(void)
{
	return 0;
}
void amdgpu_coredump_module_fini(void)
{
}
#else

#define AMDGPU_CORE_DUMP_SIZE_MAX (256 * 1024 * 1024)

/* Unloading the module waits for the workers; device teardown doesn't. */
static struct workqueue_struct *amdgpu_coredump_wq;

const char *hw_ip_names[MAX_HWIP] = {
	[GC_HWIP]		= "GC",
	[HDP_HWIP]		= "HDP",
	[SDMA0_HWIP]		= "SDMA0",
	[SDMA1_HWIP]		= "SDMA1",
	[SDMA2_HWIP]		= "SDMA2",
	[SDMA3_HWIP]		= "SDMA3",
	[SDMA4_HWIP]		= "SDMA4",
	[SDMA5_HWIP]		= "SDMA5",
	[SDMA6_HWIP]		= "SDMA6",
	[SDMA7_HWIP]		= "SDMA7",
	[LSDMA_HWIP]		= "LSDMA",
	[MMHUB_HWIP]		= "MMHUB",
	[ATHUB_HWIP]		= "ATHUB",
	[NBIO_HWIP]		= "NBIO",
	[MP0_HWIP]		= "MP0",
	[MP1_HWIP]		= "MP1",
	[UVD_HWIP]		= "UVD/JPEG/VCN",
	[VCN1_HWIP]		= "VCN1",
	[VCE_HWIP]		= "VCE",
	[VPE_HWIP]		= "VPE",
	[UMSCH_HWIP]		= "UMSCH",
	[DF_HWIP]		= "DF",
	[DCE_HWIP]		= "DCE",
	[OSSSYS_HWIP]		= "OSSSYS",
	[SMUIO_HWIP]		= "SMUIO",
	[PWR_HWIP]		= "PWR",
	[NBIF_HWIP]		= "NBIF",
	[THM_HWIP]		= "THM",
	[CLK_HWIP]		= "CLK",
	[UMC_HWIP]		= "UMC",
	[RSMU_HWIP]		= "RSMU",
	[XGMI_HWIP]		= "XGMI",
	[DCI_HWIP]		= "DCI",
	[PCIE_HWIP]		= "PCIE",
};

static void amdgpu_devcoredump_fw_info(struct amdgpu_device *adev,
				       struct drm_printer *p)
{
	uint32_t version;
	uint32_t feature;
	uint8_t smu_program, smu_major, smu_minor, smu_debug;
	struct atom_context *ctx = adev->mode_info.atom_context;

	drm_printf(p, "VCE feature version: %u, fw version: 0x%08x\n",
		   adev->vce.fb_version, adev->vce.fw_version);
	drm_printf(p, "UVD feature version: %u, fw version: 0x%08x\n", 0,
		   adev->uvd.fw_version);
	drm_printf(p, "GMC feature version: %u, fw version: 0x%08x\n", 0,
		   adev->gmc.fw_version);
	drm_printf(p, "ME feature version: %u, fw version: 0x%08x\n",
		   adev->gfx.me_feature_version, adev->gfx.me_fw_version);
	drm_printf(p, "PFP feature version: %u, fw version: 0x%08x\n",
		   adev->gfx.pfp_feature_version, adev->gfx.pfp_fw_version);
	drm_printf(p, "CE feature version: %u, fw version: 0x%08x\n",
		   adev->gfx.ce_feature_version, adev->gfx.ce_fw_version);
	drm_printf(p, "RLC feature version: %u, fw version: 0x%08x\n",
		   adev->gfx.rlc_feature_version, adev->gfx.rlc_fw_version);

	drm_printf(p, "RLC SRLC feature version: %u, fw version: 0x%08x\n",
		   adev->gfx.rlc_srlc_feature_version,
		   adev->gfx.rlc_srlc_fw_version);
	drm_printf(p, "RLC SRLG feature version: %u, fw version: 0x%08x\n",
		   adev->gfx.rlc_srlg_feature_version,
		   adev->gfx.rlc_srlg_fw_version);
	drm_printf(p, "RLC SRLS feature version: %u, fw version: 0x%08x\n",
		   adev->gfx.rlc_srls_feature_version,
		   adev->gfx.rlc_srls_fw_version);
	drm_printf(p, "RLCP feature version: %u, fw version: 0x%08x\n",
		   adev->gfx.rlcp_ucode_feature_version,
		   adev->gfx.rlcp_ucode_version);
	drm_printf(p, "RLCV feature version: %u, fw version: 0x%08x\n",
		   adev->gfx.rlcv_ucode_feature_version,
		   adev->gfx.rlcv_ucode_version);
	drm_printf(p, "MEC feature version: %u, fw version: 0x%08x\n",
		   adev->gfx.mec_feature_version, adev->gfx.mec_fw_version);

	if (adev->gfx.mec2_fw)
		drm_printf(p, "MEC2 feature version: %u, fw version: 0x%08x\n",
			   adev->gfx.mec2_feature_version,
			   adev->gfx.mec2_fw_version);

	drm_printf(p, "IMU feature version: %u, fw version: 0x%08x\n", 0,
		   adev->gfx.imu_fw_version);
	drm_printf(p, "PSP SOS feature version: %u, fw version: 0x%08x\n",
		   adev->psp.sos.feature_version, adev->psp.sos.fw_version);
	drm_printf(p, "PSP ASD feature version: %u, fw version: 0x%08x\n",
		   adev->psp.asd_context.bin_desc.feature_version,
		   adev->psp.asd_context.bin_desc.fw_version);

	drm_printf(p, "TA XGMI feature version: 0x%08x, fw version: 0x%08x\n",
		   adev->psp.xgmi_context.context.bin_desc.feature_version,
		   adev->psp.xgmi_context.context.bin_desc.fw_version);
	drm_printf(p, "TA RAS feature version: 0x%08x, fw version: 0x%08x\n",
		   adev->psp.ras_context.context.bin_desc.feature_version,
		   adev->psp.ras_context.context.bin_desc.fw_version);
	drm_printf(p, "TA HDCP feature version: 0x%08x, fw version: 0x%08x\n",
		   adev->psp.hdcp_context.context.bin_desc.feature_version,
		   adev->psp.hdcp_context.context.bin_desc.fw_version);
	drm_printf(p, "TA DTM feature version: 0x%08x, fw version: 0x%08x\n",
		   adev->psp.dtm_context.context.bin_desc.feature_version,
		   adev->psp.dtm_context.context.bin_desc.fw_version);
	drm_printf(p, "TA RAP feature version: 0x%08x, fw version: 0x%08x\n",
		   adev->psp.rap_context.context.bin_desc.feature_version,
		   adev->psp.rap_context.context.bin_desc.fw_version);
	drm_printf(p,
		   "TA SECURE DISPLAY feature version: 0x%08x, fw version: 0x%08x\n",
		   adev->psp.securedisplay_context.context.bin_desc.feature_version,
		   adev->psp.securedisplay_context.context.bin_desc.fw_version);

	/* SMC firmware */
	version = adev->pm.fw_version;

	smu_program = (version >> 24) & 0xff;
	smu_major = (version >> 16) & 0xff;
	smu_minor = (version >> 8) & 0xff;
	smu_debug = (version >> 0) & 0xff;
	drm_printf(p,
		   "SMC feature version: %u, program: %d, fw version: 0x%08x (%d.%d.%d)\n",
		   0, smu_program, version, smu_major, smu_minor, smu_debug);

	/* SDMA firmware */
	for (int i = 0; i < adev->sdma.num_instances; i++) {
		drm_printf(p,
			   "SDMA%d feature version: %u, firmware version: 0x%08x\n",
			   i, adev->sdma.instance[i].feature_version,
			   adev->sdma.instance[i].fw_version);
	}

	drm_printf(p, "VCN feature version: %u, fw version: 0x%08x\n", 0,
		   adev->vcn.fw_version);
	drm_printf(p, "DMCU feature version: %u, fw version: 0x%08x\n", 0,
		   adev->dm.dmcu_fw_version);
	drm_printf(p, "DMCUB feature version: %u, fw version: 0x%08x\n", 0,
		   adev->dm.dmcub_fw_version);
	drm_printf(p, "PSP TOC feature version: %u, fw version: 0x%08x\n",
		   adev->psp.toc.feature_version, adev->psp.toc.fw_version);

	version = adev->mes.kiq_version & AMDGPU_MES_VERSION_MASK;
	feature = (adev->mes.kiq_version & AMDGPU_MES_FEAT_VERSION_MASK) >>
		  AMDGPU_MES_FEAT_VERSION_SHIFT;
	drm_printf(p, "MES_KIQ feature version: %u, fw version: 0x%08x\n",
		   feature, version);

	version = adev->mes.sched_version & AMDGPU_MES_VERSION_MASK;
	feature = (adev->mes.sched_version & AMDGPU_MES_FEAT_VERSION_MASK) >>
		  AMDGPU_MES_FEAT_VERSION_SHIFT;
	drm_printf(p, "MES feature version: %u, fw version: 0x%08x\n", feature,
		   version);

	drm_printf(p, "VPE feature version: %u, fw version: 0x%08x\n",
		   adev->vpe.feature_version, adev->vpe.fw_version);

	if (adev->bios) {
		drm_printf(p, "\nVBIOS Information\n");
		drm_printf(p, "vbios name       : %s\n", ctx->name);
		drm_printf(p, "vbios pn         : %s\n", ctx->vbios_pn);
		drm_printf(p, "vbios version    : %d\n", ctx->version);
		drm_printf(p, "vbios ver_str    : %s\n", ctx->vbios_ver_str);
		drm_printf(p, "vbios date       : %s\n", ctx->date);
	}else {
		drm_printf(p, "\nVBIOS Information: NA\n");
	}
}

static struct amdgpu_bo *
amdgpu_devcoredump_mapping_bo(struct amdgpu_bo_va_mapping *mapping)
{
	/* PRT mappings have a bo_va with no BO behind it. */
	return mapping ? mapping->bo_va->base.bo : NULL;
}

/*
 * Read VRAM into dwords in host byte order. On big endian hosts the CP and
 * SDMA swap the dwords of an IB as they fetch it, so an IB is stored in host
 * byte order, which the CPU visible aperture gives as is. MM_DATA reads a
 * dword as the GPU sees it, and readl() swaps that again, so swap it back.
 */
static void amdgpu_devcoredump_read_vram(struct amdgpu_device *adev,
					 loff_t pos, u32 *buf, size_t size)
{
	size_t count = amdgpu_device_aper_access(adev, pos, buf, size, false);

	if (count == size)
		return;

	amdgpu_device_mm_access(adev, pos + count, buf + count / 4,
				size - count, false);
	for (size_t i = count / 4; i < size / 4; i++)
		le32_to_cpus(&buf[i]);
}

/* Not if the last reset failed, or RAS recovery has yet to reset the GPU. */
static bool amdgpu_devcoredump_can_read_vram(struct amdgpu_device *adev)
{
	return !atomic_read(&adev->reset_domain->reset_res) &&
	       !amdgpu_ras_is_err_state(adev, AMDGPU_RAS_BLOCK__ANY);
}

/* @adev is being suspended, or its hardware has been torn down. */
static bool amdgpu_devcoredump_vram_blocked(struct amdgpu_device *adev)
{
	lockdep_assert_held(&adev->coredump_vram_lock);
	return READ_ONCE(adev->in_suspend) || adev->coredump_hw_fini;
}

/* Each dword takes 11 bytes ("0x%08x\n") in the dump. */
#define AMDGPU_DEVCOREDUMP_IBS_MAX_BYTES (AMDGPU_CORE_DUMP_SIZE_MAX / 11 * 4)

/* An IB of the hung job, as read by amdgpu_devcoredump_print_ibs(). */
struct amdgpu_devcoredump_ib {
	u32			*content;
	/* The BO holding the IB if it is in VRAM, read separately. */
	struct amdgpu_bo	*vram_bo;
	u64			offset;
	bool			valid;
};

static bool amdgpu_devcoredump_alloc_ib(struct amdgpu_devcoredump_ib *ib,
					u64 size, u64 *budget)
{
	if (size > *budget)
		return false;

	/* amdgpu_device_mm_access() can fail without telling us. */
	ib->content = kvzalloc(size, GFP_KERNEL);
	if (!ib->content)
		return false;

	*budget -= size;
	return true;
}

static void amdgpu_devcoredump_free_ib(struct amdgpu_devcoredump_ib *ib,
				       u64 size, u64 *budget)
{
	kvfree(ib->content);
	ib->content = NULL;
	*budget += size;
}

/* Each device of an XGMI hive can lose its VRAM in a reset independently. */
static bool
amdgpu_devcoredump_vram_lost(struct amdgpu_coredump_info *coredump,
			     struct amdgpu_device *bo_adev)
{
	if (bo_adev == coredump->adev)
		return atomic_read(&bo_adev->vram_lost_counter) !=
		       coredump->vram_lost_counter;

	for (u32 i = 0; i < coredump->num_peers; i++) {
		if (coredump->peers[i].adev == bo_adev)
			return atomic_read(&bo_adev->vram_lost_counter) !=
			       coredump->peers[i].vram_lost_counter;
	}

	/* Allocating the peers failed when the hang was detected. */
	return true;
}

/* The BOs are still reserved, so they are still in VRAM. */
static void
amdgpu_devcoredump_read_vram_ibs(struct amdgpu_coredump_info *coredump,
				 struct amdgpu_devcoredump_ib *ibs)
{
	struct amdgpu_reset_domain *reset_domain = coredump->adev->reset_domain;

	/*
	 * Don't wait for a reset with the reservations held, which it can need.
	 * Nothing may allocate memory under this lock: reclaim can wait for a
	 * reset through the MMU notifiers.
	 */
	if (!down_read_trylock(&reset_domain->sem))
		return;

	for (int i = 0; i < coredump->num_ibs; i++) {
		struct amdgpu_devcoredump_ib *ib = &ibs[i];
		u64 size = (u64)coredump->ibs[i].ib_size_dw * 4;
		struct amdgpu_bo *abo = ib->vram_bo;
		struct amdgpu_res_cursor cursor;
		struct amdgpu_device *bo_adev;
		bool aborted = false;
		u32 off = 0;
		int idx, pm;

		if (!abo)
			continue;

		bo_adev = amdgpu_ttm_adev(abo->tbo.bdev);

		if (!amdgpu_devcoredump_can_read_vram(bo_adev) ||
		    amdgpu_devcoredump_vram_lost(coredump, bo_adev))
			continue;

		/* The aperture path doesn't check for unplug itself. */
		if (!drm_dev_enter(adev_to_drm(bo_adev), &idx))
			continue;

		/*
		 * A failed resume sets no_hw_access without unplugging the
		 * device.
		 */
		if (bo_adev->no_hw_access)
			goto exit;

		/*
		 * Without CONFIG_PM this always returns -EINVAL. With it,
		 * -EINVAL means system suspend has disabled runtime PM.
		 */
		pm = pm_runtime_get_if_active(bo_adev->dev);
		if (!pm || (pm < 0 && IS_ENABLED(CONFIG_PM)))
			goto exit;

		/*
		 * The PM reference doesn't cover system suspend, which disables
		 * runtime PM only after the IPs are suspended.
		 * amdgpu_coredump_suspend() waits for the reads instead.
		 */
		mutex_lock(&bo_adev->coredump_vram_lock);
		amdgpu_res_first(abo->tbo.resource, ib->offset, size, &cursor);
		while (cursor.remaining) {
			/*
			 * The MM_INDEX/MM_DATA fallback for CPU invisible VRAM
			 * keeps interrupts disabled for the whole call, so read
			 * 4 KiB at a time.
			 */
			u64 len = min_t(u64, cursor.size, SZ_4K);

			/*
			 * Reading through MM_DATA is slow; don't hold up a
			 * reset or a suspend.
			 */
			if (amdgpu_reset_pending(reset_domain) ||
			    amdgpu_devcoredump_vram_blocked(bo_adev)) {
				aborted = true;
				break;
			}

			amdgpu_devcoredump_read_vram(bo_adev, cursor.start,
						     &ib->content[off], len);
			off += len / 4;
			amdgpu_res_next(&cursor, len);
			cond_resched();
		}
		mutex_unlock(&bo_adev->coredump_vram_lock);
		ib->valid = !aborted;

		if (pm > 0)
			pm_runtime_put_autosuspend(bo_adev->dev);
exit:
		drm_dev_exit(idx);
		if (aborted)
			break;
	}

	up_read(&reset_domain->sem);
}

/* On the sizing pass, print placeholders the size of the contents. */
static void amdgpu_devcoredump_print_ib(struct drm_printer *p, int i,
					const struct amdgpu_coredump_ib_info *info,
					const u32 *content, bool sizing_pass)
{
	drm_printf(p, "\nIB #%d 0x%llx %d dw\n", i, info->gpu_addr,
		   info->ib_size_dw);

	if (!content && !sizing_pass)
		return;

	for (u32 j = 0; j < info->ib_size_dw; j++) {
		drm_printf(p, "0x%08x\n", sizing_pass ? 0xffffffff : content[j]);

		/* An IB can take millions of lines. */
		if (!((j + 1) % SZ_4K))
			cond_resched();
	}
}

static void
amdgpu_devcoredump_print_ibs(struct drm_printer *p,
			     struct amdgpu_coredump_info *coredump,
			     bool sizing_pass)
{
	u64 budget = AMDGPU_DEVCOREDUMP_IBS_MAX_BYTES;
	struct amdgpu_device *adev = coredump->adev;
	struct amdgpu_devcoredump_ib *ibs;
	struct amdgpu_bo_va_mapping *mapping;
	struct amdgpu_bo *abo;
	struct drm_exec exec;
	struct amdgpu_vm *vm;
	u64 va_start, offset;
	u8 *kptr;
	int r;

	/*
	 * On the sizing pass there is no VM to look up and no BO to lock; the
	 * size estimate doesn't depend on whether the IB BOs are reachable.
	 * Just emit the per-IB headers (the content is not written anywhere).
	 */
	if (sizing_pass) {
		for (int i = 0; i < coredump->num_ibs; i++)
			amdgpu_devcoredump_print_ib(p, i, &coredump->ibs[i],
						    NULL, true);
		return;
	}

	/* Without the array, still print the headers. */
	ibs = kvcalloc(coredump->num_ibs, sizeof(*ibs), GFP_KERNEL);
	if (!ibs)
		goto print;

	/*
	 * Lock the VM root PD and every IB BO together in a single drm_exec
	 * ticket. Reserving the IB BOs one by one while the root PD is held
	 * would be a recursive reservation_ww_class_mutex acquire without a
	 * ww_acquire_ctx, which trips lockdep and self-deadlocks for IB BOs
	 * that share their dma_resv with the root PD (always-valid BOs).
	 */
	drm_exec_init(&exec, DRM_EXEC_IGNORE_DUPLICATES, 1 + coredump->num_ibs);
	drm_exec_until_all_locked(&exec) {
		vm = amdgpu_vm_lock_by_pasid(adev, coredump->pasid, &exec);
		if (!vm)
			goto unlock;

		for (int i = 0; i < coredump->num_ibs; i++) {
			u64 addr = coredump->ibs[i].gpu_addr & AMDGPU_GMC_HOLE_MASK;

			mapping = amdgpu_vm_bo_lookup_mapping(vm, addr);
			abo = amdgpu_devcoredump_mapping_bo(mapping);
			if (!abo)
				continue;

			r = drm_exec_lock_obj(&exec, &abo->tbo.base);
			drm_exec_retry_on_contention(&exec);
			if (r)
				goto unlock;
		}
	}

	/*
	 * Copy the IBs that aren't in VRAM, and allocate the buffers for those
	 * that are, which are read afterwards with the reset domain locked.
	 */
	for (int i = 0; i < coredump->num_ibs; i++) {
		struct amdgpu_devcoredump_ib *ib = &ibs[i];
		u64 size = (u64)coredump->ibs[i].ib_size_dw * 4;

		va_start = coredump->ibs[i].gpu_addr & AMDGPU_GMC_HOLE_MASK;
		mapping = amdgpu_vm_bo_lookup_mapping(vm, va_start);
		abo = amdgpu_devcoredump_mapping_bo(mapping);
		if (!abo || !abo->tbo.resource)
			continue;

		if (va_start + size >
		    (mapping->last + 1) * AMDGPU_GPU_PAGE_SIZE)
			continue;

		offset = va_start - mapping->start * AMDGPU_GPU_PAGE_SIZE +
			 mapping->offset;

		/*
		 * Userspace can submit an IB at an address that isn't dword
		 * aligned, which the VRAM access helpers refuse to read.
		 */
		if (!IS_ALIGNED(offset, 4))
			continue;

		switch (abo->tbo.resource->mem_type) {
		case TTM_PL_VRAM: {
			/*
			 * The BO can be in the VRAM of another device in the
			 * XGMI hive, which KFD maps into this VM directly.
			 */
			struct amdgpu_device *bo_adev =
				amdgpu_ttm_adev(abo->tbo.bdev);

			/*
			 * Checked again with the reset domain locked, except
			 * the domain itself: SR-IOV VFs in a hive have their
			 * own, which that lock doesn't cover.
			 */
			if (!amdgpu_devcoredump_can_read_vram(bo_adev) ||
			    amdgpu_devcoredump_vram_lost(coredump, bo_adev) ||
			    bo_adev->reset_domain != adev->reset_domain)
				break;

			if (!amdgpu_devcoredump_alloc_ib(ib, size, &budget))
				break;
			ib->vram_bo = abo;
			ib->offset = offset;
			break;
		}
		case TTM_PL_SYSTEM:
			/* Don't allocate the pages of a BO just to dump them. */
			if (!abo->tbo.ttm || !ttm_tt_is_populated(abo->tbo.ttm))
				break;
			fallthrough;
		case TTM_PL_TT:
		case AMDGPU_PL_PREEMPT: {
			struct ttm_bo_kmap_obj map;
			unsigned long first = offset >> PAGE_SHIFT;
			bool is_iomem;

			if (!amdgpu_devcoredump_alloc_ib(ib, size, &budget))
				break;

			/*
			 * A local map leaves a kernel mapping in abo->kmap
			 * alone. None of these placements is iomem.
			 */
			r = ttm_bo_kmap(&abo->tbo, first,
					PFN_UP(offset + size) - first, &map);
			if (r) {
				amdgpu_devcoredump_free_ib(ib, size, &budget);
				break;
			}

			kptr = ttm_kmap_obj_virtual(&map, &is_iomem);
			memcpy(ib->content, kptr + offset_in_page(offset), size);

			ttm_bo_kunmap(&map);
			ib->valid = true;
			break;
		}
		default:
			/*
			 * GDS, GWS and OA have no CPU view, and doorbell and
			 * MMIO remap BOs are registers.
			 */
			break;
		}
	}

	amdgpu_devcoredump_read_vram_ibs(coredump, ibs);

unlock:
	drm_exec_fini(&exec);

print:
	for (int i = 0; i < coredump->num_ibs; i++)
		amdgpu_devcoredump_print_ib(p, i, &coredump->ibs[i],
					    ibs && ibs[i].valid ?
					    ibs[i].content : NULL, false);

	if (!ibs)
		return;

	for (int i = 0; i < coredump->num_ibs; i++)
		kvfree(ibs[i].content);
	kvfree(ibs);
}

static ssize_t
amdgpu_devcoredump_format(char *buffer, size_t count, struct amdgpu_coredump_info *coredump)
{
	struct drm_printer p;
	struct drm_print_iterator iter;
	struct amdgpu_vm_fault_info *fault_info;
	struct amdgpu_ip_block *ip_block;
	struct amdgpu_ring *ring;
	int ver, i, j;
	u32 ring_idx;
	bool sizing_pass;

	sizing_pass = buffer == NULL;
	iter.data = buffer;
	iter.start = 0;
	iter.offset = 0;
	iter.remain = count;

	p = drm_coredump_printer(&iter);

	drm_printf(&p, "**** AMDGPU Device Coredump ****\n");
	drm_printf(&p, "version: " AMDGPU_COREDUMP_VERSION "\n");
	drm_printf(&p, "kernel: %s\n", init_utsname()->release);
	drm_printf(&p, "module: " KBUILD_MODNAME "\n");
	drm_printf(&p, "time: %ptSp\n", &coredump->reset_time);
	drm_printf(&p, "pasid: %u\n", coredump->pasid);
	drm_printf(&p, "vmid: %u\n", coredump->vmid);

	if (coredump->reset_task_info.task.pid)
		drm_printf(&p, "process_name: %s TGID: %d thread: %s PID: %d\n",
			   coredump->reset_task_info.process_name,
			   coredump->reset_task_info.tgid,
			   coredump->reset_task_info.task.comm,
			   coredump->reset_task_info.task.pid);

	/* SOC Information */
	drm_printf(&p, "\nSOC Information\n");
	drm_printf(&p, "SOC Device id: %d\n", coredump->adev->pdev->device);
	drm_printf(&p, "SOC PCI Revision id: %d\n", coredump->adev->pdev->revision);
	drm_printf(&p, "SOC Family: %d\n", coredump->adev->family);
	drm_printf(&p, "SOC Revision id: %d\n", coredump->adev->rev_id);
	drm_printf(&p, "SOC External Revision id: %d\n", coredump->adev->external_rev_id);

	/* Memory Information */
	drm_printf(&p, "\nSOC Memory Information\n");
	drm_printf(&p, "real vram size: %llu\n", coredump->adev->gmc.real_vram_size);
	drm_printf(&p, "visible vram size: %llu\n", coredump->adev->gmc.visible_vram_size);
	drm_printf(&p, "gtt size: %llu\n", coredump->adev->mman.gtt_mgr.manager.size);

	/* GDS Config */
	drm_printf(&p, "\nGDS Config\n");
	drm_printf(&p, "gds: total size: %d\n", coredump->adev->gds.gds_size);
	drm_printf(&p, "gds: compute partition size: %d\n", coredump->adev->gds.gds_size);
	drm_printf(&p, "gds: gws per compute partition: %d\n", coredump->adev->gds.gws_size);
	drm_printf(&p, "gds: os per compute partition: %d\n", coredump->adev->gds.oa_size);

	/* HWIP Version Information */
	drm_printf(&p, "\nHW IP Version Information\n");
	for (int i = 1; i < MAX_HWIP; i++) {
		for (int j = 0; j < HWIP_MAX_INSTANCE; j++) {
			ver = coredump->adev->ip_versions[i][j];
			if (ver)
				drm_printf(&p, "HWIP: %s[%d][%d]: v%d.%d.%d.%d.%d\n",
					   hw_ip_names[i], i, j,
					   IP_VERSION_MAJ(ver),
					   IP_VERSION_MIN(ver),
					   IP_VERSION_REV(ver),
					   IP_VERSION_VARIANT(ver),
					   IP_VERSION_SUBREV(ver));
		}
	}

	amdgpu_discovery_dump(coredump->adev, &p);

	/* IP firmware information */
	drm_printf(&p, "\nIP Firmwares\n");
	amdgpu_devcoredump_fw_info(coredump->adev, &p);

	if (coredump->ring) {
		drm_printf(&p, "\nRing timed out details\n");
		drm_printf(&p, "IP Type: %d Ring Name: %s\n",
			   coredump->ring->funcs->type,
			   coredump->ring->name);
	}

	/* Add page fault information */
	fault_info = &coredump->adev->vm_manager.fault_info;
	drm_printf(&p, "\n[%s] Page fault observed\n",
		   fault_info->vmhub ? "mmhub" : "gfxhub");
	drm_printf(&p, "Faulty page starting at address: 0x%016llx\n", fault_info->addr);
	drm_printf(&p, "Protection fault status register: 0x%x\n\n", fault_info->status);

	/* dump the ip state for each ip */
	drm_printf(&p, "IP Dump\n");
	for (int i = 0; i < coredump->adev->num_ip_blocks; i++) {
		ip_block = &coredump->adev->ip_blocks[i];
		if (ip_block->version->funcs->print_ip_state) {
			drm_printf(&p, "IP: %s\n", ip_block->version->funcs->name);
			ip_block->version->funcs->print_ip_state(ip_block, &p);
			drm_printf(&p, "\n");
		}
	}

	/* Add ring buffer information */
	drm_printf(&p, "Ring buffer information\n");
	if (coredump->num_rings) {
		for (i = 0; i < coredump->num_rings; i++) {
			ring_idx = coredump->rings[i].ring_index;
			ring = coredump->adev->rings[ring_idx];

			drm_printf(&p, "ring name: %s\n", ring->name);
			drm_printf(&p, "Rptr: 0x%llx Wptr: 0x%llx RB mask: %x\n",
				   coredump->rings[i].rptr,
				   coredump->rings[i].wptr,
				   ring->buf_mask);
			drm_printf(&p, "Ring size in dwords: %d\n",
				ring->ring_size / 4);

			if (!coredump->rings[i].ring_dw) {
				drm_printf(&p, "Ring contents unavailable\n");
				continue;
			}

			drm_printf(&p, "Ring contents\n");
			drm_printf(&p, "Offset \t Value\n");

			for (j = 0; j < ring->ring_size; j += 4)
				drm_printf(&p, "0x%x \t 0x%x\n", j,
					   coredump->rings[i].ring_dw[j / 4]);
		}
	}

	if (coredump->skip_vram_check)
		drm_printf(&p, "VRAM lost check is skipped!\n");
	else if (coredump->reset_vram_lost)
		drm_printf(&p, "VRAM is lost due to GPU reset!\n");

	if (coredump->num_ibs)
		amdgpu_devcoredump_print_ibs(&p, coredump, sizing_pass);

	return count - iter.remain;
}

static ssize_t
amdgpu_devcoredump_read(char *buffer, loff_t offset, size_t count,
			void *data, size_t datalen)
{
	struct amdgpu_coredump_info *coredump = data;
	ssize_t byte_copied;

	if (!coredump)
		return -ENODEV;

	if (!coredump->formatted)
		return -ENODEV;

	if (offset >= coredump->formatted_size)
		return 0;

	byte_copied = count < coredump->formatted_size - offset ? count :
		coredump->formatted_size - offset;
	memcpy(buffer, coredump->formatted + offset, byte_copied);

	return byte_copied;
}

static void amdgpu_devcoredump_free(void *data)
{
	struct amdgpu_coredump_info *coredump = data;
	u32 i;

	kvfree(coredump->formatted);
	for (i = 0; i < coredump->num_rings; i++)
		kvfree(coredump->rings[i].ring_dw);
	kvfree(coredump->rings);
	kvfree(coredump->peers);
	kvfree(data);
}

static void amdgpu_devcoredump_deferred_work(struct work_struct *work)
{
	struct amdgpu_device *adev = container_of(work, typeof(*adev), coredump_work);
	struct amdgpu_coredump_info *coredump;

	/*
	 * Take the coredump, so that queueing the worker again while it runs
	 * finds nothing to do. Until the worker returns, work_busy() keeps
	 * amdgpu_coredump() from capturing another one.
	 */
	coredump = xchg(&adev->coredump, NULL);
	if (!coredump)
		goto put;

	/* Do a one-time preparation of the coredump output because
	 * repeatingly calling drm_coredump_printer is very slow.
	 */
	coredump->formatted_size = amdgpu_devcoredump_format(
		NULL, AMDGPU_CORE_DUMP_SIZE_MAX, coredump);
	coredump->formatted = kvzalloc(coredump->formatted_size, GFP_KERNEL);
	if (!coredump->formatted) {
		amdgpu_devcoredump_free(coredump);
		goto put;
	}

	amdgpu_devcoredump_format(coredump->formatted, coredump->formatted_size, coredump);

	/* If there's an existing coredump for this device, the free function will be
	 * called immediately so coredump might be invalid after the call to dev_coredumpm.
	 */
	dev_coredumpm(coredump->adev->dev, THIS_MODULE, coredump, 0, GFP_NOWAIT,
		      amdgpu_devcoredump_read, amdgpu_devcoredump_free);

put:
	/* This can free adev, and this work item with it. */
	drm_dev_put(adev_to_drm(adev));
}

/*
 * Record the VRAM lost counters, so that the worker can tell whether a reset
 * lost the VRAM holding an IB since the hang.
 */
static void amdgpu_coredump_save_vram_lost(struct amdgpu_device *adev,
					   struct amdgpu_coredump_info *coredump)
{
	struct amdgpu_hive_info *hive = adev->hive;
	struct amdgpu_device *tmp_adev;
	u32 i = 0;

	coredump->vram_lost_counter = atomic_read(&adev->vram_lost_counter);

	if (!hive || adev->gmc.xgmi.num_physical_nodes <= 1)
		return;

	/*
	 * The callers hold the hive lock, which keeps the device list stable.
	 * Count it rather than trust number_devices, which a device being
	 * removed only decrements after leaving the list.
	 */
	lockdep_assert_held(&hive->hive_lock);

	coredump->peers = kvcalloc(list_count_nodes(&hive->device_list),
				   sizeof(*coredump->peers), GFP_NOWAIT);
	if (!coredump->peers)
		return;

	list_for_each_entry(tmp_adev, &hive->device_list, gmc.xgmi.head) {
		if (tmp_adev == adev)
			continue;

		coredump->peers[i].adev = tmp_adev;
		coredump->peers[i].vram_lost_counter =
			atomic_read(&tmp_adev->vram_lost_counter);
		i++;
	}
	coredump->num_peers = i;
}

void amdgpu_coredump(struct amdgpu_device *adev, bool skip_vram_check,
		     bool vram_lost, struct amdgpu_job *job)
{
	struct drm_device *dev = adev_to_drm(adev);
	struct amdgpu_coredump_info *coredump;
	size_t size = sizeof(*coredump);
	struct drm_sched_job *s_job;
	u64 ring_count;
	struct amdgpu_ring *ring;
	int i, idx, dev_idx;

	/*
	 * amdgpu_coredump_fini() frees a coredump that is never queued once
	 * the device is unplugged, so don't capture one after that.
	 */
	if (!drm_dev_enter(dev, &dev_idx))
		return;

	/*
	 * No need to generate a new coredump if there's one in progress
	 * already, either waiting for the recovery to finish or being
	 * formatted.
	 */
	if (READ_ONCE(adev->coredump) || work_busy(&adev->coredump_work))
		goto exit;

	if (job && job->pasid)
		size += sizeof(struct amdgpu_coredump_ib_info) * job->num_ibs;

	coredump = kvzalloc(size, GFP_NOWAIT);
	if (!coredump)
		goto exit;

	coredump->skip_vram_check = skip_vram_check;
	coredump->reset_vram_lost = vram_lost;
	amdgpu_coredump_save_vram_lost(adev, coredump);

	if (job && job->pasid) {
		struct amdgpu_task_info *ti;

		ti = amdgpu_vm_get_task_info_pasid(adev, job->pasid);
		if (ti) {
			coredump->reset_task_info = *ti;
			amdgpu_vm_put_task_info(ti);
		}
		coredump->pasid = job->pasid;
		coredump->vmid = job->vmid;
		coredump->num_ibs = job->num_ibs;
		for (i = 0; i < job->num_ibs; ++i) {
			coredump->ibs[i].gpu_addr = job->ibs[i].gpu_addr;
			coredump->ibs[i].ib_size_dw = job->ibs[i].length_dw;
		}
	}

	if (job) {
		s_job = &job->base;
		coredump->ring = to_amdgpu_ring(s_job->sched);
	}

	/* Dump ring content if memory allocation succeeds. */
	ring_count = 0;
	for (i = 0; i < adev->num_rings; i++) {
		ring = adev->rings[i];

		/* Only dump rings with unsignalled fences. */
		if (atomic_read(&ring->fence_drv.last_seq) == ring->fence_drv.sync_seq &&
		    coredump->ring != ring)
			continue;

		ring_count++;
	}
	if (ring_count)
		coredump->rings = kvzalloc_objs(struct amdgpu_coredump_ring,
						ring_count, GFP_NOWAIT);
	if (coredump->rings) {
		for (i = 0, idx = 0; i < adev->num_rings && idx < ring_count; i++) {
			struct amdgpu_coredump_ring *cdump_ring;

			ring = adev->rings[i];

			if (atomic_read(&ring->fence_drv.last_seq) == ring->fence_drv.sync_seq &&
			    coredump->ring != ring)
				continue;

			cdump_ring = &coredump->rings[idx];

			cdump_ring->ring_dw = kvzalloc(ring->ring_size, GFP_NOWAIT);
			if (cdump_ring->ring_dw)
				memcpy(cdump_ring->ring_dw, ring->ring, ring->ring_size);

			cdump_ring->ring_index = ring->idx;
			cdump_ring->rptr = amdgpu_ring_get_rptr(ring);
			cdump_ring->wptr = amdgpu_ring_get_wptr(ring);
			idx++;
		}
		coredump->num_rings = idx;
	}

	coredump->adev = adev;

	ktime_get_ts64(&coredump->reset_time);

	/* Update the current coredump pointer (no lock needed, this function can only be called
	 * from a single thread)
	 */
	WRITE_ONCE(adev->coredump, coredump);

	drm_info(dev, "AMDGPU device coredump file has been created\n");
	drm_info(dev, "Check your /sys/class/drm/card%d/device/devcoredump/data\n",
		 dev->primary->index);
exit:
	drm_dev_exit(dev_idx);
}

/**
 * amdgpu_coredump_queue - format a captured coredump
 * @adev: amdgpu_device pointer
 *
 * The worker that formats the coredump reads the GPU, so it is only queued
 * once the recovery from the hang has finished. Called after that recovery,
 * whether or not a coredump was captured.
 */
void amdgpu_coredump_queue(struct amdgpu_device *adev)
{
	struct drm_device *dev = adev_to_drm(adev);
	int idx;

	/* Once unplugged, amdgpu_coredump_fini() frees it instead. */
	if (!drm_dev_enter(dev, &idx))
		return;

	/*
	 * Nothing waits for the worker at teardown, so keep adev alive until it
	 * is done.
	 */
	if (READ_ONCE(adev->coredump)) {
		drm_dev_get(dev);
		if (!queue_work(amdgpu_coredump_wq, &adev->coredump_work))
			drm_dev_put(dev);
	}

	drm_dev_exit(idx);
}

void amdgpu_coredump_init(struct amdgpu_device *adev)
{
	INIT_WORK(&adev->coredump_work, amdgpu_devcoredump_deferred_work);
	mutex_init(&adev->coredump_vram_lock);
}

void amdgpu_coredump_fini(struct amdgpu_device *adev)
{
	struct amdgpu_coredump_info *coredump;

	/*
	 * Don't flush the worker: it waits for reservations whose holders can
	 * wait for a reset that needs the device lock held here. It holds a
	 * device reference, and stops reading VRAM once coredump_hw_fini is
	 * set.
	 */
	mutex_lock(&adev->coredump_vram_lock);
	adev->coredump_hw_fini = true;
	mutex_unlock(&adev->coredump_vram_lock);

	/* A queued worker frees the coredump itself. */
	if (work_pending(&adev->coredump_work))
		return;

	coredump = xchg(&adev->coredump, NULL);
	if (coredump)
		amdgpu_devcoredump_free(coredump);
}

/**
 * amdgpu_coredump_suspend - wait for the coredump worker to stop reading VRAM
 * @adev: amdgpu device pointer
 *
 * Called by amdgpu_device_suspend() once adev->in_suspend is set. The worker
 * checks that flag with adev->coredump_vram_lock held before each read of the
 * VRAM of @adev, so once the lock has been taken here, it doesn't read the
 * VRAM again until the device has resumed.
 */
void amdgpu_coredump_suspend(struct amdgpu_device *adev)
{
	mutex_lock(&adev->coredump_vram_lock);
	mutex_unlock(&adev->coredump_vram_lock);
}

int amdgpu_coredump_module_init(void)
{
	amdgpu_coredump_wq = alloc_workqueue("amdgpu-coredump", WQ_UNBOUND, 0);
	return amdgpu_coredump_wq ? 0 : -ENOMEM;
}

/* Wait for the coredump workers before the module text goes away. */
void amdgpu_coredump_module_fini(void)
{
	destroy_workqueue(amdgpu_coredump_wq);
}
#endif
