// SPDX-License-Identifier: GPL-2.0-only
/*
 * Arm CLA driver - save/restore accelerator context
 *
 * Copyright 2026 Arm Limited.
 */

#include <linux/io.h>
#include <linux/overflow.h>

#include "arm-cla.h"

static int cla_regs_save_accel(struct cla_dev *dev, unsigned int accid,
			       struct cla_regs_pl0 *regs, size_t *regstate_off)
{
	int ret;
	u64 status;
	size_t regstate_size;
	u64 *srstate = regs->srstate[accid];
	size_t nr_regstate = dev->iassizes / sizeof(u64);

	ret = cla_op_entersr(dev, accid, srstate);
	if (ret) {
		/*
		 * Note that we don't expect the accelerator to return an error.
		 * Implementations that don't support context switch cancel the
		 * work and write an error in SRSTATE_STATUS, but don't fail
		 * ENTERSR.
		 */
		return ret;
	}

	status = cla_reg_read(dev, CLA_REG_STATUS(accid));
	if ((status & CLA_STATUS_STATE_MASK) != CLA_STATUS_STATE_SRMODE) {
		cla_err(dev, "unexpected SR status 0x%llx\n", status);
		return -EIO;
	}

	/*
	 * A device that supports SROP fails device probe. Others should not
	 * report SROP here, we don't support it.
	 */
	WARN_ON(FIELD_GET(CLA_SRSTATE_0_SROP, srstate[0]));

	regstate_size = FIELD_GET(CLA_SRSTATE_0_REGSTATE, srstate[0]);
	if (WARN_ON(*regstate_off > nr_regstate ||
		    regstate_size > nr_regstate - *regstate_off))
		return -ENOSPC;

	if (regstate_size) {
		ret = cla_op_regread(dev, accid, CLA_REG_IASn, regstate_size,
				     regs->regstate + *regstate_off);
		if (ret) {
			cla_err(dev, "failed to save regstate: %d\n", ret);
			return ret;
		}
	}

	*regstate_off += regstate_size;

	return 0;
}

/*
 * Errors are very unlikely, but if they happen the device is left in SRMODE.
 */
static int cla_regs_restore_accel(struct cla_dev *dev, unsigned int accid,
				  struct cla_regs_pl0 *regs,
				  size_t *regstate_off)
{
	int ret;
	u64 status;
	size_t regstate_size;
	u64 *srstate = regs->srstate[accid];
	size_t nr_regstate = dev->iassizes / sizeof(u64);

	/*
	 * The accelerator was reset and isn't in SRMODE. Later we could support
	 * coming directly from cla_regs_save_accel() in SRMODE, but at the
	 * moment we always need a RESET.
	 */
	status = cla_reg_read(dev, CLA_REG_STATUS(accid));
	if ((status & CLA_STATUS_STATE_MASK) != CLA_STATUS_STATE_IDLE) {
		cla_err(dev, "unexpected status 0x%llx\n", status);
		return -EIO;
	}

	ret = cla_op_entersr(dev, accid, NULL);
	if (ret)
		return ret;

	WARN_ON(FIELD_GET(CLA_SRSTATE_0_SROP, srstate[0]));

	regstate_size = FIELD_GET(CLA_SRSTATE_0_REGSTATE, srstate[0]);
	if (WARN_ON(*regstate_off > nr_regstate ||
		    regstate_size > nr_regstate - *regstate_off))
		return -ENOSPC;

	if (regstate_size) {
		ret = cla_op_regwrite(dev, accid, CLA_REG_IASn, regstate_size,
				      regs->regstate + *regstate_off);
		if (ret) {
			cla_err(dev, "failed to restore regstate: %d\n", ret);
			return ret;
		}
	}

	*regstate_off += regstate_size;

	return cla_op_exitsr(dev, accid, srstate);
}

static int cla_regs_uninstall_pl0(struct cla_dev *dev, struct cla_ctx *ctx,
				  unsigned int ctx_id)
{
	int i;
	int ret;
	unsigned int accid;
	size_t regstate_off = 0;
	struct cla_regs_pl0 *regs = ctx->regs[ctx_id];

	/*
	 * When we interrupt the user process in the middle of launching a
	 * command, we have to wait for LRESP_PENDING to clear before we can
	 * launch a new command or save the DATA registers.
	 */
	ret = cla_op_wait_lresp(dev, &regs->lresp);
	if (ret)
		return ret;

	/*
	 * No need to save a dying context. Note that we're not holding the
	 * domain lock during this check and the context might be about to die,
	 * but it's only an optimisation.
	 */
	if (!cla_ctx_is_dying(ctx)) {
		for (i = 0; i < CLA_NUM_DATA_REGS; i++)
			regs->data[i] = cla_reg_read(dev, CLA_REG_DATA(i));

		cla_for_each_accid(dev, accid) {
			ret = cla_regs_save_accel(dev, accid, regs, &regstate_off);
			if (ret)
				return ret;
		}

		regs->accel_valid = true;
	}

	/*
	 * "If the accelerator is non idle when ENTERSR is launched, then a
	 * RESET operation is required after the internal accelerator state has
	 * been saved"
	 *
	 * Reset unconditionally to establish a clean state before assigning
	 * the next context.
	 */
	return cla_op_reset_all(dev);
}

static int cla_regs_install_pl0(struct cla_dev *dev, struct cla_ctx *ctx,
				unsigned int ctx_id)
{
	int i;
	int ret;
	u64 pl0ctrl = 0;
	u8 accelerators;
	unsigned int accid;
	size_t regstate_off = 0;
	struct cla_regs_pl0 *regs = ctx->regs[ctx_id];

	cla_for_each_accid(dev, accid) {
		if (regs->accel_valid) {
			ret = cla_regs_restore_accel(dev, accid, regs, &regstate_off);
			if (ret)
				return ret;
			/*
			 * At this point we must not read STATUS because that
			 * would clear EVENT. Userspace always gets a spurious
			 * EVENT on restore, because we have no way to
			 * save/restore EVENT and userspace missing an event
			 * would be worse than getting a spurious one.
			 */
		} else {
			/*
			 * If this context has never been scheduled, then we
			 * just clean the CLA regs. Also clear EVENT by reading
			 * STATUS, to provide a pristine context.
			 */
			cla_reg_read(dev, CLA_REG_STATUS(accid));
		}
	}

	for (i = 0; i < CLA_NUM_DATA_REGS; i++)
		cla_reg_write(dev, CLA_REG_DATA(i), regs->data[i]);
	cla_reg_write(dev, CLA_REG_LRESP, regs->lresp);

	/* Restrict which accelerators this context can access at PL0. */
	accelerators = cla_user_accels(dev, ctx->key.file);
	cla_for_each_accid(dev, accid) {
		if (accelerators & BIT(accid))
			pl0ctrl |= CLA_PLxCTRL_PREP(accid, CLA_PLxCTRL_AVAIL);
	}
	cla_reg_write(dev, CLA_REG_PL0CTRL, pl0ctrl);

	return 0;
}

static int cla_regs_uninstall_pl1(struct cla_dev *dev, struct cla_ctx *ctx,
				  unsigned int ctx_id)
{
	int ret;
	u64 lresp;
	struct cla_regs_pl1 *regs = ctx->regs[ctx_id];

	/* VM may have been killed while it was launching ops */
	ret = cla_op_wait_lresp(dev, &lresp);
	if (ret)
		return ret;

	/*
	 * TODO: PL1 context save/restore is not supported. Reset the VM state
	 * even when the context remains live across CPU hotplug or a VFIO
	 * reset.
	 */
	ret = cla_op_reset_all(dev);
	if (ret)
		return ret;

	/* Restore kernel PL0CTRL */
	cla_reg_write(dev, CLA_REG_PL0CTRL, regs->pl0ctrl);

	return 0;
}

static int cla_regs_install_pl1(struct cla_dev *dev, struct cla_ctx *ctx,
				unsigned int ctx_id)
{
	int i;
	unsigned int accid;
	struct cla_regs_pl1 *regs = ctx->regs[ctx_id];

	/* Save PL0CTRL and initialize it as all-enabled */
	regs->pl0ctrl = cla_reg_read(dev, CLA_REG_PL0CTRL);
	cla_reg_write(dev, CLA_REG_PL0CTRL, CLA_PLxCTRL_MASK);

	/* Clear EVENT by reading STATUS, to provide a pristine context */
	cla_for_each_accid(dev, accid)
		cla_reg_read(dev, CLA_REG_STATUS(accid));

	for (i = 0; i < CLA_NUM_DATA_REGS; i++)
		cla_reg_write(dev, CLA_REG_DATA(i), 0);
	cla_reg_write(dev, CLA_REG_LRESP, 0);

	return 0;
}

/**
 * cla_regs_install - Install and/or restore CLA context
 * @dev: CLA device
 * @ctx: CLA context to install
 * @ctx_id: CLA context number within the domain
 *
 * Save the kernel context if necessary, and install a user context.
 *
 * PL0 context: Restore the DATA and LRESP registers, and accelerator state if
 * one has been saved.
 * PL1 context: Save host kernel registers. Reset all PL1 and PL0 state.
 *
 * This function is called with all accelerators idle and no trace of previous
 * work.
 *
 * Return: 0 on success, or an error
 */
int cla_regs_install(struct cla_dev *dev, struct cla_ctx *ctx,
		     unsigned int ctx_id)
{
	return cla_ctx_is_pl0(ctx) ?
		cla_regs_install_pl0(dev, ctx, ctx_id) :
		cla_regs_install_pl1(dev, ctx, ctx_id);
}

/**
 * cla_regs_uninstall - Remove and/or save CLA context
 * @dev: CLA device
 * @ctx: CLA context to remove
 * @ctx_id: CLA context number within the domain
 *
 * Uninstall a user context, and restore the kernel context if necessary.
 *
 * PL0 context: Save the DATA registers and accelerator state unless
 * cla_ctx_is_dying() is true, since a dying context will not be restored.
 * PL1 context: Restore host kernel registers.
 *
 * When this completes, all accelerators are idle. If this fails, some
 * accelerators may still be running.
 *
 * Return: 0 on success, or an error.
 */
int cla_regs_uninstall(struct cla_dev *dev, struct cla_ctx *ctx,
		       unsigned int ctx_id)
{
	return cla_ctx_is_pl0(ctx) ?
		cla_regs_uninstall_pl0(dev, ctx, ctx_id) :
		cla_regs_uninstall_pl1(dev, ctx, ctx_id);
}

/**
 * cla_ctx_alloc_regs - Allocate register state for a CLA context
 * @domain: CLA domain
 * @ctx: CLA context
 *
 * Allocate register state to save and restore every device in @domain, store it
 * in @ctx.
 *
 * Return: 0 on success, or an error
 */
int cla_ctx_alloc_regs(struct cla_domain *domain, struct cla_ctx *ctx)
{
	void **regs_ptrs;
	size_t size;
	int i;

	regs_ptrs = kmalloc_objs(*regs_ptrs, domain->nr_devs,
				 GFP_KERNEL_ACCOUNT);
	if (!regs_ptrs)
		return -ENOMEM;

	for (i = 0; i < domain->nr_devs; i++) {
		struct cla_dev *dev = domain->devs[i];
		size_t nr_regstate = dev->iassizes / sizeof(u64);
		void *regs;

		/*
		 * The regs structures are only ever accessed from the CLA
		 * device's CPU, so try to allocate them on the right NUMA node
		 */
		size = cla_ctx_is_pl0(ctx) ?
			struct_size_t(struct cla_regs_pl0, regstate, nr_regstate) :
			sizeof(struct cla_regs_pl1);
		regs = kvzalloc_node(size, GFP_KERNEL_ACCOUNT,
				     cpu_to_node(dev->cpu));
		if (!regs)
			goto err_free;

		regs_ptrs[i] = regs;
	}

	ctx->regs = regs_ptrs;
	return 0;

err_free:
	for (i--; i >= 0; i--)
		kvfree(regs_ptrs[i]);
	kfree(regs_ptrs);
	return -ENOMEM;
}

/**
 * cla_ctx_free_regs - Free register state for a CLA context
 * @domain: CLA domain
 * @ctx: CLA context
 */
void cla_ctx_free_regs(struct cla_domain *domain, struct cla_ctx *ctx)
{
	int i;

	for (i = 0; i < domain->nr_devs; i++)
		kvfree(ctx->regs[i]);
	kfree(ctx->regs);
}
