// SPDX-License-Identifier: GPL-2.0-only
/*
 * Arm CLA driver - probing and initialization
 *
 * Copyright 2026 Arm Limited.
 */

#include <linux/cpuhotplug.h>
#include <linux/cpuhplock.h>
#include <linux/math.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/overflow.h>
#include <linux/platform_device.h>
#include <linux/smp.h>

#include <asm/virt.h>

#include "arm-cla.h"

static int cla_cpuhp_state = -1;

static int cla_reset_ts(struct cla_dev *dev, unsigned int accid)
{
	int ret;
	u64 reg;

	ret = cla_op_regread(dev, accid, CLA_REG_ACAP, 1, &reg);
	if (ret)
		return ret;
	if (!FIELD_GET(CLA_ACAP_TS, reg))
		return 0;

	/*
	 * Disable TS control from userspace, provide TS from CNTP. If we do
	 * have to provide a timer to userspace or a virtual offset to a guest,
	 * we'll need to make sure we have access to both TSCTRLOWNER and
	 * TSOFFOWNER. For now best effort.
	 */
	reg = FIELD_PREP(CLA_TSCTRLOWNER_PL, cla_kernel_pl);
	ret = cla_op_regwrite(dev, accid, CLA_REG_TSCTRLOWNER, 1, &reg);
	if (!ret) {
		reg = FIELD_PREP(CLA_TSCTRL_TS, CLA_TSCTRL_PHYSICAL);
		ret = cla_op_regwrite(dev, accid, CLA_REG_TSCTRL, 1, &reg);
		if (ret)
			return ret;
	}

	reg = FIELD_PREP(CLA_TSOFFOWNER_PL, cla_kernel_pl);
	ret = cla_op_regwrite(dev, accid, CLA_REG_TSOFFOWNER, 1, &reg);
	if (!ret) {
		reg = 0;
		ret = cla_op_regwrite(dev, accid, CLA_REG_TSVOFF, 1, &reg);
		if (ret)
			return ret;
		ret = cla_op_regwrite(dev, accid, CLA_REG_TSPOFF, 1, &reg);
		if (ret)
			return ret;
	}
	return 0;
}

static int cla_reset_pmu(struct cla_dev *dev, unsigned int accid)
{
	int ret;
	u64 reg;

	/* Disable PMU access */
	reg = FIELD_PREP(CLA_PMUOWNER_PL, cla_kernel_pl);
	ret = cla_op_regwrite(dev, accid, CLA_REG_PMUOWNER, 1, &reg);
	if (!ret) {
		reg = 0;
		ret = cla_op_regwrite(dev, accid, CLA_REG_PMURESET, 1, &reg);
		if (ret)
			return ret;
	}
	return 0;
}

/*
 * Discover immutable accelerator properties the first time the CPU comes
 * online. Return: 0 on success, 1 if the accelerator is not usable, or an
 * error.
 */
static int cla_dev_discover_accel(struct cla_dev *dev, unsigned int accid)
{
	struct cla_accel_desc *desc = &dev->accel_descs[accid];
	unsigned long iassizes;
	u64 iassize;
	u64 acap;
	int ret;

	/*
	 * This driver supports context switching with REGREAD and REGWRITE.
	 * SROP (SAVE and RESTORE ops) requires DMA-backed state storage, which
	 * is not implemented here.
	 */
	ret = cla_op_regread(dev, accid, CLA_REG_ACAP, 1, &acap);
	if (ret)
		return ret;
	if (FIELD_GET(CLA_ACAP_SROP, acap)) {
		cla_err(dev, "[%u] SROP not supported\n", accid);
		return 1;
	}

	/*
	 * Cache some standard accelerator registers that user space may query
	 * via ioctl from a remote CPU.
	 */
	ret = cla_op_regread(dev, accid, CLA_REG_IIDR, 1, &desc->iidr);
	if (ret)
		return ret;
	ret = cla_op_regread(dev, accid, CLA_REG_DEVARCH, 1, &desc->devarch);
	if (ret)
		return ret;
	ret = cla_op_regread(dev, accid, CLA_REG_REVIDR, 1, &desc->revidr);
	if (ret)
		return ret;

	ret = cla_op_regread(dev, accid, CLA_REG_IASSIZE, 1, &iassize);
	if (ret)
		return ret;
	if (FIELD_GET(CLA_ACAP_REGSTATE, acap)) {
		/* Reserve whole u64 entries for each accelerator's state. */
		if (check_add_overflow(iassize, sizeof(u64) - 1, &iassize) ||
		    check_add_overflow(dev->iassizes, round_down(iassize,
				       sizeof(u64)), &iassizes)) {
			cla_err(dev, "[%u] IASSIZE total overflows\n", accid);
			return -EOVERFLOW;
		}
		dev->iassizes = iassizes;
	}

	dev->accelerators |= (1 << accid);

	return 0;
}

/*
 * Reset hardware on every online, but discover its properties only once.
 * Return: 0 on success, 1 if the accelerator is not attached or not usable, or
 * an error.
 */
static int cla_dev_setup_accel(struct cla_dev *dev, unsigned int accid)
{
	u64 status;
	int ret;

	/*
	 * Reset even accelerators excluded during discovery, so that they cannot
	 * issue memory transactions when we set up the shared MTC. Only skip
	 * absent accelerators that were not previously discovered. Fail if a
	 * higher PL has masked access.
	 */
	ret = cla_op_reset(dev, accid);
	if (ret > 0 && (dev->accelerators & (1 << accid))) {
		cla_err(dev, "[%u] previously discovered accelerator is absent\n",
			accid);
		return -ENODEV;
	}
	if (ret)
		return ret;

	status = cla_reg_read(dev, CLA_REG_STATUS(accid));
	if ((status & CLA_STATUS_STATE_MASK) != CLA_STATUS_STATE_IDLE) {
		cla_err(dev, "unexpected status 0x%llx for accelerator %d\n",
			status, accid);
		return -EIO;
	}

	/*
	 * The following are nice to have, but the accelerator should work
	 * without them.
	 */
	ret = cla_reset_ts(dev, accid);
	if (ret)
		cla_err(dev, "[%u] could not reset TS: %d\n", accid, ret);

	ret = cla_reset_pmu(dev, accid);
	if (ret)
		cla_err(dev, "[%u] could not reset PMU: %d\n", accid, ret);

	if (!dev->discovered) {
		ret = cla_dev_discover_accel(dev, accid);
		if (ret)
			return ret;
	} else if (!(dev->accelerators & (1 << accid))) {
		return 1;
	}

	return 0;
}

/* Clean the device before releasing it */
static void cla_dev_reinit(struct cla_dev *dev)
{
	int i;

	if (dev->broken)
		return;

	if (WARN_ON(cla_op_reset_all(dev)) ||
	    WARN_ON(cla_mtc_clear(dev))) {
		mutex_lock(&dev->domain->lock);
		dev->broken = true;
		cla_domain_set_broken(dev->domain);
		mutex_unlock(&dev->domain->lock);
		return;
	}

	if (is_kernel_in_hyp_mode())
		cla_reg_write(dev, CLA_REG_PL1CTRL, ~0ULL);
	cla_reg_write(dev, CLA_REG_PL0CTRL, ~0ULL);
	for (i = 0; i < CLA_NUM_DATA_REGS; i++)
		cla_reg_write(dev, CLA_REG_DATA(i), 0);
	cla_reg_write(dev, CLA_REG_LRESP, 0);
}

static int cla_dev_worker_init(struct cla_dev *dev, int cpu)
{
	struct kthread_worker *worker;

	worker = kthread_run_worker_on_cpu(cpu, 0, "cla-dev-worker/%u");
	if (IS_ERR(worker))
		return PTR_ERR(worker);

	WARN_ON(dev->worker);
	dev->worker = worker;

	return 0;
}

static void cla_dev_worker_destroy(struct cla_dev *dev)
{
	if (!dev->worker)
		return;

	/*
	 * CPU offlining excludes submitters holding cpus_read_lock(). During
	 * module removal, submitters are stopped before removing the hotplug
	 * callbacks, which only takes the hotplug read lock.
	 */
	kthread_destroy_worker(dev->worker);
	dev->worker = NULL;

	/* Clear work->worker before any later flush or reuse with a new worker. */
	kthread_init_work(&dev->call.switch_ctx, cla_dev_switch_ctx_work);
}

static int cla_dev_setup(unsigned int cpu)
{
	int i;
	int ret;
	unsigned int accid;
	struct cla_dev *dev;
	u64 plxctrl_val = 0;

	dev = cla_lut_cpu[cpu];
	if (!dev || dev->broken)
		return 0;

	if (WARN_ON(smp_processor_id() != cpu || dev->cpu != cpu))
		return -EINVAL;

	if (!dev->discovered) {
		dev->aidr = cla_reg_read(dev, CLA_REG_CLAAIDR);

		/* Check for supported CLA architecture version. */
		if (dev->aidr != CLA_AIDR_PREP(2, 0))
			return -EPROTONOSUPPORT;

		/* Discard partial results from an earlier, failed discovery. */
		dev->accelerators = 0;
		dev->iassizes = 0;
	}

	/* Clear DATA and LRESP_DATANZ */
	for (i = 0; i < CLA_NUM_DATA_REGS; i++)
		cla_reg_write(dev, CLA_REG_DATA(i), 0);

	/*
	 * Reset all accelerators. We restrict PLxCTRL to the accelerators that
	 * are attached and well behaved.
	 */
	for (accid = 0; accid < CLA_NUM_ACC; accid++) {
		ret = cla_dev_setup_accel(dev, accid);
		if (ret > 0)
			continue;
		else if (ret < 0)
			goto err;

		plxctrl_val |= CLA_PLxCTRL_PREP(accid,
						FIELD_PREP(CLA_PLxCTRL_AVAIL, 1));
	}

	if (is_kernel_in_hyp_mode())
		cla_reg_write(dev, CLA_REG_PL1CTRL, plxctrl_val);

	cla_reg_write(dev, CLA_REG_PL0CTRL, plxctrl_val);

	if (dev->accelerators) {
		ret = cla_mtc_setup(dev);
		if (ret)
			goto err;

		cla_info(dev, "available accelerators: 0x%02x\n",
			 dev->accelerators);
	}

	ret = cla_dev_worker_init(dev, cpu);
	if (ret)
		goto err;

	/* Restore context if domain has an assigned context. */
	mutex_lock(&dev->domain->lock);
	ret = cla_dev_switch_ctx(dev, NULL, dev->domain->assigned_ctx);
	if (ret)
		cla_domain_set_broken(dev->domain);
	mutex_unlock(&dev->domain->lock);
	if (ret)
		goto err_worker;

	dev->discovered = true;
	return 0;
err_worker:
	cla_dev_worker_destroy(dev);
err:
	cla_dev_reinit(dev);
	return ret;
}

static int cla_dev_teardown(unsigned int cpu)
{
	struct cla_dev *dev;
	int ret;

	/*
	 * Careful what we return here, the teardown path isn't really allowed
	 * to fail (BUG_ON in kernel/cpu.c)
	 */
	dev = cla_lut_cpu[cpu];
	if (!dev)
		return 0;

	cla_dev_worker_destroy(dev);

	/* Save context if domain has an assigned context. */
	mutex_lock(&dev->domain->lock);
	ret = cla_dev_switch_ctx(dev, dev->domain->assigned_ctx, NULL);
	if (ret)
		cla_domain_set_broken(dev->domain);
	mutex_unlock(&dev->domain->lock);

	cla_dev_reinit(dev);

	return 0;
}

static int cla_of_to_cpu(struct device_node *of_node)
{
	int cpu;
	int ret;
	u32 cpu_phandle;
	struct device_node *cpu_node;

	if (!of_node)
		return -ENODEV;

	ret = of_property_read_u32(of_node, "cpu", &cpu_phandle);
	if (WARN_ON(ret))
		return -EINVAL;

	cpu_node = of_find_node_by_phandle(cpu_phandle);
	if (WARN_ON(!cpu_node))
		return -EINVAL;

	cpu = of_cpu_node_to_id(cpu_node);
	of_node_put(cpu_node);

	return cpu;
}

static struct cla_dev *cla_dev_alloc(struct device *parent, int cpu,
				     void __iomem *regs, phys_addr_t base)
{
	struct cla_dev *dev;

	dev = devm_kzalloc(parent, sizeof(*dev), GFP_KERNEL);
	if (!dev)
		return ERR_PTR(-ENOMEM);

	dev->pfn = __phys_to_pfn(base);
	dev->regs = cla_get_regs(regs, cla_kernel_pl);
	dev->cpu = cpu;
	dev->dev = parent;
	dev_set_drvdata(parent, dev);

	kthread_init_work(&dev->call.switch_ctx, cla_dev_switch_ctx_work);

	/* Attempt to find device domain, or allocate a new one */
	dev->domain = cla_dev_domain_get(dev);
	if (IS_ERR(dev->domain))
		return ERR_CAST(dev->domain);

	cla_nr_devs++;

	return dev;
}

static int cla_probe(struct platform_device *pdev)
{
	int cpu;
	void __iomem *reg;
	size_t reg_size;
	struct cla_dev *dev;
	struct resource *res;

	/*
	 * TODO: the firmware maps this as well to access PL3, and the guest
	 * will map PL1 and PL0. Avoid TLB attr mismatches by only mapping what
	 * we need.
	 */
	reg = devm_platform_get_and_ioremap_resource(pdev, 0, &res);
	if (IS_ERR(reg)) {
		dev_err(&pdev->dev, "could not map CLA registers\n");
		return PTR_ERR(reg);
	}

	if (!IS_ALIGNED(res->start, SZ_256K)) {
		dev_err(&pdev->dev, "invalid CLA registers alignment\n");
		return -EINVAL;
	}

	/*
	 * As a guest we may not get PL3 or PL2. Tolerate CLAs smaller
	 * than 4*CLA_REG_SIZE.
	 */
	reg_size = resource_size(res);
	if (reg_size > CLA_FRAME_SIZE ||
	    reg_size < (cla_kernel_pl + 1) * CLA_REG_SIZE) {
		dev_err(&pdev->dev, "unexpected CLA registers size\n");
		return -EINVAL;
	}

	cpu = cla_of_to_cpu(pdev->dev.of_node);
	if (cpu < 0)
		return cpu;

	/* Reject CLAs for offline CPUs. See cla_module_init(). */
	if (!cpu_online(cpu))
		return -ENODEV;

	dev = cla_dev_alloc(&pdev->dev, cpu, reg, res->start);
	if (IS_ERR(dev))
		return PTR_ERR(dev);

	return 0;
}

static const struct of_device_id cla_of_match[] = {
	{.compatible = "arm,cla",},
	{},
};
MODULE_DEVICE_TABLE(of, cla_of_match);

static struct platform_driver cla_driver = {
	.driver	= {
		.name			= "arm-cla",
		.of_match_table		= cla_of_match,
	},
};

static int __init cla_module_init(void)
{
	bool driver_registered = false;
	int ret;

	/*
	 * For now, we reject any CLAs discovered via FW tables, whose CPU is
	 * offline during init. This keeps things simple by allowing us to probe
	 * all HW at init time. Keep the online CPU set stable so that the
	 * cpu_online() check in cla_probe() is consistent with the online cpus
	 * when we call cpuhp_setup_state().
	 */
	scoped_guard(cpus_read_lock) {
		/*
		 * CPUs may be hotplugged, but all CLAs are described by
		 * firmware so the probe can be synchronous. This only sets up
		 * the resources, and CPUHP callbacks do the actual peeking and
		 * poking. This returns an error when no CLA has an online CPU.
		 */
		ret = platform_driver_probe(&cla_driver, cla_probe);
		if (ret) {
			if (ret != -ENODEV)
				pr_err("arm-cla: probe failed with %d\n", ret);
			/* Some domains may have been created during probe. */
			goto err_hardware;
		}
		driver_registered = true;

		ret = cla_domains_finalise();
		if (ret) {
			pr_err("arm-cla: failed to finalise domains: %d", ret);
			goto err_hardware;
		}

		/*
		 * Each CPU initializes their own CLA. CPUHP uses a pair of
		 * smp_mb() when calling the startup callback, ensuring that
		 * cla_dev_setup() reads fully initialized cla_lut_cpu and
		 * cla_dev structures.
		 */
		ret = cpuhp_setup_state_cpuslocked(CPUHP_AP_ONLINE_DYN,
						   "arm-cla", cla_dev_setup,
						   cla_dev_teardown);
		if (ret < 0) {
			pr_err("arm-cla: failed to setup cpuhp: %d", ret);
			goto err_hardware;
		}
		cla_cpuhp_state = ret;
	}

	ret = cla_mdev_init();
	if (ret)
		goto err_hardware;

	/* Must be last fallible step; see cla_user_init(). */
	ret = cla_user_init();
	if (ret)
		goto err_mdev_exit;

	cla_mdev_enable();
	return 0;

err_mdev_exit:
	cla_mdev_exit();
err_hardware:
	cla_domains_sched_exit();
	if (cla_cpuhp_state >= 0)
		cpuhp_remove_state(cla_cpuhp_state);
	cla_domains_free();
	if (driver_registered)
		platform_driver_unregister(&cla_driver);
	return ret;
}

static void __exit cla_module_exit(void)
{
	cla_user_exit();
	cla_mdev_exit();
	cla_domains_sched_exit();
	cpuhp_remove_state(cla_cpuhp_state);
	cla_domains_free();
	platform_driver_unregister(&cla_driver);
}

module_init(cla_module_init);
module_exit(cla_module_exit);

MODULE_DESCRIPTION("Arm Core Local Accelerator");
MODULE_AUTHOR("Arm Limited");
MODULE_LICENSE("GPL");
