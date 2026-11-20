// SPDX-License-Identifier: GPL-2.0-only
/*
 * EDAC driver for the MPC7448 on-chip L2 cache.
 *
 * Single-bit ECC errors are corrected by the hardware and only counted in
 * L2ERRCTL[L2CCOUNT], so they are found by polling.  Multi-bit ECC and tag
 * parity errors raise a machine check (arch/powerpc/kernel/mpc7448_l2.c)
 * and are reported here at the next poll, if the system survived it.
 * Errors latched in L2ERRDET without a machine check are reported as
 * uncorrectable too.
 */

#include <linux/bitfield.h>
#include <linux/cpu.h>
#include <linux/device/faux.h>
#include <linux/edac.h>
#include <linux/module.h>
#include <linux/smp.h>
#include <linux/sprintf.h>

#include <asm/mpc7448_l2.h>
#include <asm/reg.h>

#include "edac_module.h"

#define DRV_NAME	"mpc7448_l2_edac"

static struct faux_device *mpc7448_l2_fdev;

struct mpc7448_l2_poll {
	struct mpc7448_l2_err err;
	u32 ctl;
	unsigned int mce_ue;
};

static void mpc7448_l2_poll_cpu(void *info)
{
	struct mpc7448_l2_poll *p = info;

	p->ctl = mfspr(SPRN_L2ERRCTL);
	if (p->ctl & L2ERRCTL_L2CCOUNT)
		mtspr(SPRN_L2ERRCTL, p->ctl & ~L2ERRCTL_L2CCOUNT);

	mpc7448_l2_err_capture(&p->err);

	p->mce_ue = mpc7448_l2_mce_take();
}

static void mpc7448_l2_report(struct edac_device_ctl_info *edac_dev,
			      unsigned int cpu, const struct mpc7448_l2_poll *p)
{
	unsigned int ce, ue;
	char msg[64];

	ce = FIELD_GET(L2ERRCTL_L2CCOUNT, p->ctl) ?:
	     !!(p->err.det & L2ERR_SBECCERR);
	if (ce) {
		if (p->err.det & L2ERR_SBECCERR)
			snprintf(msg, sizeof(msg), "single-bit ECC at 0x%09llx",
				 mpc7448_l2_err_paddr(&p->err));
		else
			snprintf(msg, sizeof(msg), "single-bit ECC");
		edac_device_handle_ce_count(edac_dev, ce, cpu, 0, msg);
	}

	/* Errors latched without a machine check */
	ue = !!(p->err.det & L2ERR_MBECCERR) + !!(p->err.det & L2ERR_TPARERR);
	if (ue) {
		mpc7448_l2_err_print(&p->err);
		snprintf(msg, sizeof(msg), "%s at 0x%09llx",
			 p->err.det & L2ERR_TPARERR ? "tag parity" : "multi-bit ECC",
			 mpc7448_l2_err_paddr(&p->err));
		edac_device_handle_ue_count(edac_dev, ue, cpu, 0, msg);
	}

	/* The machine check handler has already printed the details */
	if (p->mce_ue)
		edac_device_handle_ue_count(edac_dev, p->mce_ue, cpu, 0,
					    "machine check");
}

static void mpc7448_l2_check_cpu(struct edac_device_ctl_info *edac_dev,
				 unsigned int cpu)
{
	struct mpc7448_l2_poll p;

	if (!smp_call_function_single(cpu, mpc7448_l2_poll_cpu, &p, 1))
		mpc7448_l2_report(edac_dev, cpu, &p);
}

static void mpc7448_l2_check(struct edac_device_ctl_info *edac_dev)
{
	unsigned int cpu;

	cpus_read_lock();
	for_each_online_cpu(cpu)
		mpc7448_l2_check_cpu(edac_dev, cpu);
	cpus_read_unlock();
}

static int mpc7448_l2_probe(struct faux_device *fdev)
{
	struct edac_device_ctl_info *edac_dev;

	edac_dev = edac_device_alloc_ctl_info(0, "cpu", nr_cpu_ids, "L", 1, 2,
					      edac_device_alloc_index());
	if (!edac_dev)
		return -ENOMEM;

	edac_dev->dev = &fdev->dev;
	edac_dev->mod_name = DRV_NAME;
	edac_dev->ctl_name = "MPC7448_L2";
	edac_dev->dev_name = dev_name(&fdev->dev);
	edac_dev->edac_check = mpc7448_l2_check;

	if (edac_device_add_device(edac_dev)) {
		edac_device_free_ctl_info(edac_dev);
		return -ENXIO;
	}

	faux_device_set_drvdata(fdev, edac_dev);
	return 0;
}

static void mpc7448_l2_remove(struct faux_device *fdev)
{
	struct edac_device_ctl_info *edac_dev = faux_device_get_drvdata(fdev);

	edac_device_del_device(&fdev->dev);
	edac_device_free_ctl_info(edac_dev);
}

static const struct faux_device_ops mpc7448_l2_ops = {
	.probe = mpc7448_l2_probe,
	.remove = mpc7448_l2_remove,
};

static int __init mpc7448_l2_edac_init(void)
{
	if (PVR_VER(mfspr(SPRN_PVR)) != PVR_VER_7448)
		return -ENODEV;

	opstate_init();

	mpc7448_l2_fdev = faux_device_create(DRV_NAME, NULL, &mpc7448_l2_ops);
	if (!mpc7448_l2_fdev)
		return -ENODEV;

	return 0;
}
module_init(mpc7448_l2_edac_init);

static void __exit mpc7448_l2_edac_exit(void)
{
	faux_device_destroy(mpc7448_l2_fdev);
}
module_exit(mpc7448_l2_edac_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("MPC7448 L2 cache EDAC driver");
