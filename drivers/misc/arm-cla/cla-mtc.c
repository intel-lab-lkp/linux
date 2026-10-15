// SPDX-License-Identifier: GPL-2.0-only
/*
 * Arm CLA driver - memory translation context
 *
 * Copyright 2026 Arm Limited.
 */

#include <asm/kvm_arm.h>
#include <linux/mmu_context.h>
#include <linux/kvm_host.h>

#include "arm-cla.h"

#define cla_kernel_mtc \
	(cla_kernel_pl == 2 ? CLA_MTC_REGIDX_PL2 : CLA_MTC_REGIDX_PL1)

/**
 * struct cla_mtc_s2 - Stage 2 MTC configuration for the host or a VM.
 * @hcr: HCR_EL2 register value.
 * @vttbr: VTTBR_EL2 register value.
 * @vtcr: VTCR_EL2 register value.
 */
struct cla_mtc_s2 {
	u64 hcr;
	u64 vttbr;
	u64 vtcr;
};

#if IS_ENABLED(CONFIG_KVM)
static void cla_mtc_prep_s2(struct cla_mtc_s2 *s2, struct cla_ctx *ctx)
{
	/* See comment in cla_mtc_setup() about MTC register definitions. */
	s2->hcr = ctx->guest_mmu->hcr;
	s2->vtcr = ctx->guest_mmu->vtcr;
	s2->vttbr = ctx->guest_mmu->vttbr;
}

static int cla_mtc_get_s2_ctx(struct cla_ctx *ctx)
{
	struct kvm_arch_guest_mmu *mmu = kvm_arch_get_guest_mmu(ctx->key.kvm);

	if (IS_ERR(mmu))
		return PTR_ERR(mmu);
	ctx->guest_mmu = mmu;

	return 0;
}

static void cla_mtc_put_s2_ctx(struct cla_ctx *ctx)
{
	kvm_arch_put_guest_mmu(ctx->key.kvm, ctx->guest_mmu);
}

static void cla_mtc_leak_s2_ctx(struct cla_ctx *ctx)
{
	kvm_get_kvm(ctx->key.kvm);
}
#else
static void cla_mtc_prep_s2(struct cla_mtc_s2 *s2, struct cla_ctx *ctx) {}
static int cla_mtc_get_s2_ctx(struct cla_ctx *ctx)
{
	return -EOPNOTSUPP;
}
static void cla_mtc_put_s2_ctx(struct cla_ctx *ctx) {}
static void cla_mtc_leak_s2_ctx(struct cla_ctx *ctx) {}
#endif

/**
 * cla_mtc_setup - initialize the memory translation context
 * @dev: CLA device
 *
 * Return: 0 on success, or a negative error code.
 */
int cla_mtc_setup(struct cla_dev *dev)
{
	int ret;
	u64 tcr;
	u64 regs[2 * CLA_MTC_PL_SIZE] = {};
	u64 *kregs = &regs[cla_kernel_mtc];
	size_t regs_size = cla_kernel_pl * CLA_MTC_PL_SIZE;
	u64 reserved_ttbr = phys_to_ttbr(page_to_phys(ZERO_PAGE(0)));

	/*
	 * The MTC registers deliberately have the same layout as their arm64
	 * sysreg counterparts. Where MTC registers don't define a particular
	 * field, it is specified as "reserved RAZ/WI", so we can safely copy
	 * the whole arm64 register value to the MTC register without needing to
	 * do any masking. That just leaves the possibility of the CPU
	 * supporting a VMSA feature which is necessary for correct sharing of
	 * pgtables that the MTC doesn't support (e.g. MTE, PIE, POE);
	 * Fortunately, CLA is part of the CPU implementation so this is
	 * guaranteed never to happen.
	 */

	/* The accelerator always runs as EL0 */
	kregs[CLA_MTC_PSTATE] = FIELD_PREP(CLA_MTC_PSTATE_EL, 0) |
				FIELD_PREP(CLA_MTC_PSTATE_PAN,
					   system_uses_hw_pan());
	kregs[CLA_MTC_TTBR0] = reserved_ttbr;
	kregs[CLA_MTC_TTBR1] = reserved_ttbr;
	kregs[CLA_MTC_SCTLR] = read_sysreg(sctlr_el1);
	kregs[CLA_MTC_MAIR] = read_sysreg(mair_el1);

	if (cpus_have_final_cap(ARM64_HAS_TCR2))
		kregs[CLA_MTC_TCR2] = read_sysreg_s(SYS_TCR2_EL1);

	tcr = read_sysreg(tcr_el1);
	/*
	 * Put ASID in TTBR0, so that we only have one reg to update when
	 * switching context.
	 */
	FIELD_MODIFY(TCR_EL1_A1, &tcr, 0);
	/*
	 * We never map anything in the TTBR1 VA range so explicitly disable
	 * translations via TTBR1.
	 */
	FIELD_MODIFY(TCR_EL1_EPD1_MASK, &tcr, 1);
	kregs[CLA_MTC_TCR] = tcr;

	if (cla_kernel_pl == 2) {
		/* E2H and TGE */
		regs[CLA_MTC_HCR_EL2] = HCR_HOST_VHE_FLAGS;
	}

	/*
	 * All accelerators are idle, meaning there can't be any memory
	 * transactions happening. So it is safe to setup the MTC in any order.
	 * i.e. there is no issue with setting SCTLR.M=1 before we have
	 * configured MAIR or TCR2.
	 */
	ret = cla_op_setctx(dev, CLA_MTC_REGIDX_PL1, regs_size, regs);
	if (ret) {
		WARN_ON(cla_mtc_clear(dev));
		return ret;
	}

	return 0;
}

static int __cla_mtc_clear(struct cla_dev *dev, bool include_s2)
{
	/* Don't set the RES1 bit in VTCR_EL2 because in MTC they are RAZ/WI. */
	u64 regs[2 * CLA_MTC_PL_SIZE] = {};
	size_t regs_size;

	/* SETCTX fails if there is no ACCID */
	if (!dev->accelerators)
		return 0;

	if (include_s2)
		regs_size = cla_kernel_pl * CLA_MTC_PL_SIZE;
	else
		regs_size = CLA_MTC_PL_SIZE;

	/*
	 * All accelerators are idle, meaning there can't be any memory
	 * transactions happening. So it is safe to clear the MTC in any order.
	 * i.e. there is no issue with clearing TTBRx before setting SCTLR.M=0.
	 */
	return cla_op_setctx(dev, CLA_MTC_REGIDX_PL1, regs_size, regs);
}

/**
 * cla_mtc_clear - clear the whole memory translation context
 * @dev: CLA device
 *
 * Return: 0 on success, or a negative error code.
 */
int cla_mtc_clear(struct cla_dev *dev)
{
	return __cla_mtc_clear(dev, true);
}

/* Clear the EL1&0 stage 1 MTC config */
static int cla_mtc_clear_s1(struct cla_dev *dev)
{
	return __cla_mtc_clear(dev, false);
}

static int cla_mtc_install_s1(struct cla_dev *dev, struct cla_ctx *ctx)
{
	u64 ttbr0;

	/* SETCTX fails if there is no ACCID */
	if (!dev->accelerators)
		return 0;

	ttbr0 = phys_to_ttbr(virt_to_phys(ctx->key.mm->pgd)) |
		FIELD_PREP(TTBRx_EL1_ASID_MASK, ctx->asid);

	if (system_supports_cnp())
		ttbr0 |= TTBRx_EL1_CnP;

	return cla_op_setctx(dev, cla_kernel_mtc + CLA_MTC_TTBR0, 1, &ttbr0);
}

static int cla_mtc_uninstall_s1(struct cla_dev *dev)
{
	u64 ttbr0 = phys_to_ttbr(page_to_phys(ZERO_PAGE(0)));

	/* SETCTX fails if there is no ACCID */
	if (!dev->accelerators)
		return 0;

	return cla_op_setctx(dev, cla_kernel_mtc + CLA_MTC_TTBR0, 1, &ttbr0);
}

static int cla_mtc_install_s2(struct cla_dev *dev, struct cla_ctx *ctx)
{
	struct cla_mtc_s2 s2 = {};
	const size_t num_regs = sizeof(s2) / sizeof(u64);

	if (WARN_ON(cla_kernel_pl != 2))
		return -EINVAL;

	/* GETCTX/SETCTX fail if there is no ACCID */
	if (!dev->accelerators)
		return 0;

	cla_mtc_prep_s2(&s2, ctx);

	return cla_op_setctx(dev, CLA_MTC_HCR_EL2, num_regs, (u64 *)&s2);
}

static int cla_mtc_uninstall_s2(struct cla_dev *dev)
{
	struct cla_mtc_s2 s2 = {
		.hcr = HCR_HOST_VHE_FLAGS,
	};
	const size_t num_regs = sizeof(s2) / sizeof(u64);
	int ret;

	if (WARN_ON(cla_kernel_pl != 2))
		return -EINVAL;

	/* GETCTX/SETCTX fail if there is no ACCID */
	if (!dev->accelerators)
		return 0;

	/*
	 * The accelerators are idle and there is no pending memory transaction,
	 * so we can change the MTC config in any order.
	 */
	ret = cla_mtc_clear_s1(dev);
	if (ret)
		return ret;

	return cla_op_setctx(dev, CLA_MTC_HCR_EL2, num_regs, (u64 *)&s2);
}

/**
 * cla_mtc_install - enable a translation context
 * @dev: CLA device
 * @ctx: context to install
 *
 * Return: 0 on success, or a negative error code.
 */
int cla_mtc_install(struct cla_dev *dev, struct cla_ctx *ctx)
{
	return cla_ctx_is_pl0(ctx) ?
		cla_mtc_install_s1(dev, ctx) : cla_mtc_install_s2(dev, ctx);
}

/**
 * cla_mtc_uninstall - disable the translation context
 * @dev: CLA device
 * @ctx: context to remove
 *
 * Return: 0 on success, or a negative error code.
 */
int cla_mtc_uninstall(struct cla_dev *dev, struct cla_ctx *ctx)
{
	return cla_ctx_is_pl0(ctx) ?
		cla_mtc_uninstall_s1(dev) : cla_mtc_uninstall_s2(dev);
}

/**
 * cla_mtc_get_ctx - Get translation information
 * @ctx: context to get
 *
 * Grab the information needed for installing this context.
 * For stage 1 MTC, pin the ASID. For stage 2 MTC, pin the VMID and get the
 * translation configuration registers.
 *
 * Return: 0 on success, or a negative error code.
 */
int cla_mtc_get_ctx(struct cla_ctx *ctx)
{
	if (cla_ctx_is_pl0(ctx)) {
		ctx->asid = arm64_mm_context_get(ctx->key.mm);
		if (ctx->asid == 0)
			return -ENOSPC;
	} else {
		int ret = cla_mtc_get_s2_ctx(ctx);

		if (ret)
			return ret;
	}

	return 0;
}

/**
 * cla_mtc_put_ctx - Release translation information
 * @ctx: context to release
 *
 * Undo cla_mtc_get_ctx().
 */
void cla_mtc_put_ctx(struct cla_ctx *ctx)
{
	if (cla_ctx_is_pl0(ctx))
		arm64_mm_context_put(ctx->key.mm);
	else
		cla_mtc_put_s2_ctx(ctx);
}

/**
 * cla_mtc_leak_ctx - Leak the memory translation config
 * @ctx: the stuck context
 *
 * On catastrophic hardware failure, when we lose control of the device and
 * cannot uninstall the context, take a reference to the memory context so that
 * it doesn't get freed. The page directory may be accessed by the hardware
 * sometime in the future and must not be reallocated.
 */
void cla_mtc_leak_ctx(struct cla_ctx *ctx)
{
	if (cla_ctx_is_pl0(ctx)) {
		WARN(1, "leaking PL0 context\n");
		mmgrab(ctx->key.mm);
	} else {
		WARN(1, "leaking PL1 context\n");
		cla_mtc_leak_s2_ctx(ctx);
	}
}
