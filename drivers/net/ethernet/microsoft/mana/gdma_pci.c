// SPDX-License-Identifier: GPL-2.0 OR BSD-3-Clause
/* Copyright (c) 2025, Microsoft Corporation. */

#include <linux/bitmap.h>
#include <linux/cpumask.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/msi.h>
#include <linux/numa.h>
#include <linux/pci.h>
#include <linux/slab.h>
#include <linux/topology.h>
#include <linux/xarray.h>

#include <net/mana/mana.h>
#include <net/mana/hw_channel.h>

struct mana_dev_recovery {
	struct list_head list;
	struct pci_dev *pdev;
	enum gdma_eqe_type type;
};

static struct mana_dev_recovery_work {
	struct list_head dev_list;
	struct delayed_work work;

	/* Lock for dev_list above */
	spinlock_t lock;
} mana_dev_recovery_work;

static int mana_gd_suspend(struct pci_dev *pdev, pm_message_t state);
static int mana_gd_resume(struct pci_dev *pdev);
static struct pci_driver mana_driver;

#define MANA_SERVICE_PERIOD 10

/* Retire a non-removing exit.  Wake under the lock: the waitqueue head
 * lives in gc.
 */
static void mana_service_cycle_gc_done(struct gdma_context *gc)
{
	unsigned long flags;

	spin_lock_irqsave(&gc->serv_lock, flags);
	gc->serv_in_flight = false;
	wake_up(&gc->serv_waitq);
	spin_unlock_irqrestore(&gc->serv_lock, flags);
}

/* Close admission and drain an in-flight cycle.  A SERVICE claim is
 * kept only when this task is the executing cycle (gc->serv_worker);
 * any other task is an external teardown and revokes it.
 */
static void mana_service_quiesce(struct gdma_context *gc)
{
	unsigned long flags;

	spin_lock_irqsave(&gc->serv_lock, flags);
	gc->serv_state = MANA_SERV_DEAD;

	if (gc->serv_pci_owner != MANA_SERV_PCI_SERVICE ||
	    current != gc->serv_worker)
		WRITE_ONCE(gc->serv_pci_owner, MANA_SERV_PCI_ABORTED);

	spin_unlock_irqrestore(&gc->serv_lock, flags);

	wait_event(gc->serv_waitq, !READ_ONCE(gc->serv_in_flight));
}

/* Retire the cycle and claim the PCI tail in one serv_lock section (a
 * second cycle admitted in between would race this tail's teardown).
 * Only serv_lock: a teardown waiting for the retire may already hold
 * the device lock.
 */
static bool mana_service_claim_pci_tail(struct gdma_context *gc)
{
	unsigned long flags;
	bool claimed = false;

	/* Skip the lock if teardown already revoked the claim. */
	if (smp_load_acquire(&gc->serv_pci_owner) != MANA_SERV_PCI_NONE)
		return false;

	spin_lock_irqsave(&gc->serv_lock, flags);
	if (gc->serv_state == MANA_SERV_LIVE &&
	    gc->serv_pci_owner == MANA_SERV_PCI_NONE) {
		WRITE_ONCE(gc->serv_pci_owner, MANA_SERV_PCI_SERVICE);
		gc->serv_in_flight = false;
		wake_up(&gc->serv_waitq);
		claimed = true;
	}
	spin_unlock_irqrestore(&gc->serv_lock, flags);

	return claimed;
}

static bool mana_serv_claim_driverless_device(struct pci_dev *pdev)
{
	bool claimed = false;

	device_lock(&pdev->dev);
	if (device_is_registered(&pdev->dev) && !pdev->driver &&
	    !pci_get_drvdata(pdev) && pdev->bus)
		claimed = kill_device(&pdev->dev);
	device_unlock(&pdev->dev);

	return claimed;
}

/* Detach before taking the rescan lock: MANA remove disables SR-IOV,
 * which takes that lock itself.  Nothing can rebind after kill_device().
 */
static void mana_serv_rescan(struct pci_dev *pdev, struct gdma_context *gc,
			     bool fpga)
{
	struct pci_bus *bus;
	unsigned long flags;
	bool claimed = false;

	device_lock(&pdev->dev);
	spin_lock_irqsave(&gc->serv_lock, flags);
	if (gc->serv_pci_owner != MANA_SERV_PCI_SERVICE)
		goto unlock;

	if (!device_is_registered(&pdev->dev) || pdev->driver != &mana_driver ||
	    pci_get_drvdata(pdev) != gc || !pdev->bus) {
		gc->serv_pci_owner = MANA_SERV_PCI_NONE;
	} else if (pci_num_vf(pdev)) {
		/* The VF-disable callback holds this same device lock. */
		gc->serv_tail_fpga = fpga;
		gc->serv_pci_owner = MANA_SERV_PCI_WAIT_VFS;
	} else if (kill_device(&pdev->dev)) {
		gc->serv_worker = current;
		claimed = true;
	} else {
		gc->serv_pci_owner = MANA_SERV_PCI_ABORTED;
	}
unlock:
	spin_unlock_irqrestore(&gc->serv_lock, flags);
	device_unlock(&pdev->dev);
	if (!claimed)
		return;

	device_release_driver(&pdev->dev);
	pci_lock_rescan_remove();
	if (device_is_registered(&pdev->dev)) {
		bus = pdev->bus;
		pci_stop_and_remove_bus_device(pdev);
		if (fpga)
			msleep(MANA_SERVICE_PERIOD * 1000);
		if (READ_ONCE(gc->serv_pci_owner) == MANA_SERV_PCI_SERVICE &&
		    system_state == SYSTEM_RUNNING)
			pci_rescan_bus(bus);
	}
	pci_unlock_rescan_remove();
}

static void mana_serv_remove_function(struct pci_dev *pdev,
				      struct gdma_context *gc, bool fpga)
{
	if (mana_service_claim_pci_tail(gc))
		mana_serv_rescan(pdev, gc, fpga);
	else
		mana_service_cycle_gc_done(gc);
}

static void mana_serv_reset(struct pci_dev *pdev, struct gdma_context *gc)
{
	struct hw_channel_context *hwc;
	int ret;

	hwc = gc->hwc.driver_data;
	if (!hwc) {
		dev_err(&pdev->dev, "MANA service: no HWC\n");
		goto out;
	}

	/* HWC is not responding in this case, so don't wait */
	hwc->hwc_timeout = 0;

	dev_info(&pdev->dev, "MANA reset cycle start\n");

	mana_gd_suspend(pdev, PMSG_SUSPEND);

	msleep(MANA_SERVICE_PERIOD * 1000);

	ret = mana_gd_resume(pdev);
	if (ret == -ETIMEDOUT || ret == -EPROTO) {
		/* A rejected claim must still retire, or the teardown
		 * would wait for this cycle forever.
		 */
		dev_err(&pdev->dev, "MANA service: resume failed, rescanning\n");
		mana_serv_remove_function(pdev, gc, false);
		return;
	}

	if (ret)
		dev_info(&pdev->dev, "MANA reset cycle failed err %d\n", ret);
	else
		dev_info(&pdev->dev, "MANA reset cycle completed\n");

out:
	mana_service_cycle_gc_done(gc);
}

static void mana_do_service(enum gdma_eqe_type type, struct pci_dev *pdev,
			    struct gdma_context *gc)
{
	switch (type) {
	case GDMA_EQE_HWC_FPGA_RECONFIG:
		mana_serv_remove_function(pdev, gc, true);
		break;

	case GDMA_EQE_HWC_RESET_REQUEST:
		mana_serv_reset(pdev, gc);
		break;

	default:
		dev_err(&pdev->dev, "MANA service: unknown type %d\n", type);
		mana_service_cycle_gc_done(gc);
		break;
	}
}

/* Late half of a failed probe: re-request the reset against the
 * current device state - by admission, by claiming the driverless
 * function, or not at all.
 */
static void mana_service_recovery_entry(enum gdma_eqe_type type,
					struct pci_dev *pdev)
{
	struct gdma_context *gc = NULL;
	bool registered, driverless = false;

	device_lock(&pdev->dev);
	registered = device_is_registered(&pdev->dev);
	if (registered && pdev->driver == &mana_driver) {
		gc = pci_get_drvdata(pdev);
		if (gc)
			mana_schedule_serv_work(gc, type);
	} else if (registered && !pdev->driver) {
		driverless = true;
	}
	device_unlock(&pdev->dev);

	if (!registered || !driverless)
		return;

	/* Once killed, no driver-core probe may claim the old pci_dev
	 * before the rescan creates a new one.
	 */
	if (!try_module_get(THIS_MODULE))
		return;

	if (mana_serv_claim_driverless_device(pdev)) {
		struct pci_bus *bus;

		pci_lock_rescan_remove();
		if (!device_is_registered(&pdev->dev))
			goto out_unlock;

		bus = pdev->bus;
		pci_stop_and_remove_bus_device(pdev);

		if (bus && system_state == SYSTEM_RUNNING)
			pci_rescan_bus(bus);

out_unlock:
		pci_unlock_rescan_remove();
	}

	module_put(THIS_MODULE);
}

static void mana_recovery_delayed_func(struct work_struct *w)
{
	struct mana_dev_recovery_work *work;
	struct mana_dev_recovery *dev;
	unsigned long flags;

	work = container_of(w, struct mana_dev_recovery_work, work.work);

	spin_lock_irqsave(&work->lock, flags);

	while (!list_empty(&work->dev_list)) {
		dev = list_first_entry(&work->dev_list,
				       struct mana_dev_recovery, list);
		list_del(&dev->list);
		spin_unlock_irqrestore(&work->lock, flags);

		mana_service_recovery_entry(dev->type, dev->pdev);
		pci_dev_put(dev->pdev);
		kfree(dev);

		spin_lock_irqsave(&work->lock, flags);
	}

	spin_unlock_irqrestore(&work->lock, flags);
}

static void mana_service_tail_work(struct work_struct *work)
{
	struct gdma_context *gc = container_of(work, struct gdma_context,
					       serv_tail_work);
	struct pci_dev *pdev = to_pci_dev(gc->dev);

	mana_serv_rescan(pdev, gc, gc->serv_tail_fpga);
	mana_service_put(gc);
	pci_dev_put(pdev);
	module_put(THIS_MODULE);
}

/* Called with the PF device lock held after disabling its VFs. */
static void mana_service_resume_tail(struct pci_dev *pdev,
				     struct gdma_context *gc)
{
	unsigned long flags;

	device_lock_assert(&pdev->dev);
	spin_lock_irqsave(&gc->serv_lock, flags);
	if (gc->serv_pci_owner == MANA_SERV_PCI_WAIT_VFS &&
	    !pci_num_vf(pdev) && try_module_get(THIS_MODULE)) {
		gc->serv_pci_owner = MANA_SERV_PCI_SERVICE;
		kref_get(&gc->kref);
		pci_dev_get(pdev);
		schedule_work(&gc->serv_tail_work);
	}
	spin_unlock_irqrestore(&gc->serv_lock, flags);
}

static void mana_serv_func(struct work_struct *w)
{
	struct mana_serv_work *mns_wk;
	struct gdma_context *gc;
	struct pci_dev *pdev;

	mns_wk = container_of(w, struct mana_serv_work, serv_work);
	gc = mns_wk->gc;
	pdev = mns_wk->pdev;

	mana_do_service(mns_wk->type, pdev, gc);

	/* The admission reference is the callback's last gc access. */
	mana_service_put(gc);
	pci_dev_put(pdev);
	kfree(mns_wk);
	module_put(THIS_MODULE);
}

static int mana_pci_schedule_serv_work(struct gdma_context *gc,
				       enum gdma_eqe_type type)
{
	struct mana_serv_work *mns_wk;
	struct device *dev = gc->dev;
	struct pci_dev *pdev;
	unsigned long flags;
	bool admit = false;
	bool dead = false;

	spin_lock_irqsave(&gc->serv_lock, flags);
	if (gc->serv_state == MANA_SERV_PROBING ||
	    gc->serv_state == MANA_SERV_PROBE_LATCHED) {
		spin_unlock_irqrestore(&gc->serv_lock, flags);
		return -EAGAIN;
	}
	if (gc->serv_pci_owner == MANA_SERV_PCI_WAIT_VFS &&
	    type == GDMA_EQE_HWC_FPGA_RECONFIG)
		gc->serv_tail_fpga = true;
	if (gc->serv_state == MANA_SERV_LIVE && !gc->serv_in_flight &&
	    READ_ONCE(gc->serv_pci_owner) == MANA_SERV_PCI_NONE) {
		if (kref_get_unless_zero(&gc->kref)) {
			gc->serv_in_flight = true;
			admit = true;
		} else {
			dead = true;
		}
	} else if (gc->serv_state == MANA_SERV_DEAD) {
		dead = true;
	}
	spin_unlock_irqrestore(&gc->serv_lock, flags);

	if (!admit) {
		if (dead)
			return -ENODEV;
		/* A rejection holds no ref: log through the pointer
		 * captured before the critical section.
		 */
		dev_info(dev, "Already in service\n");
		return -EBUSY;
	}

	if (!try_module_get(THIS_MODULE)) {
		dev_info(dev, "Module is unloading\n");
		mana_service_cycle_gc_done(gc);
		mana_service_put(gc);
		return -ENODEV;
	}

	mns_wk = kzalloc_obj(*mns_wk, GFP_ATOMIC);
	if (!mns_wk) {
		mana_service_cycle_gc_done(gc);
		mana_service_put(gc);
		module_put(THIS_MODULE);
		return -ENOMEM;
	}

	pdev = to_pci_dev(dev);
	dev_info(dev, "Start MANA service type:%d\n", type);
	mns_wk->gc = gc;
	mns_wk->pdev = pdev;
	mns_wk->type = type;
	pci_dev_get(pdev);
	INIT_WORK(&mns_wk->serv_work, mana_serv_func);
	schedule_work(&mns_wk->serv_work);
	return 0;
}

static bool mana_pci_msix_can_alloc_dyn(struct gdma_context *gc)
{
	return pci_msix_can_alloc_dyn(to_pci_dev(gc->dev));
}

static int mana_pci_msix_virq(struct gdma_context *gc, int msi)
{
	return pci_irq_vector(to_pci_dev(gc->dev), msi);
}

static int mana_pci_msix_alloc_at(struct gdma_context *gc, int *msi)
{
	struct msi_map irq_map;

	irq_map = pci_msix_alloc_irq_at(to_pci_dev(gc->dev), *msi, NULL);
	if (!irq_map.virq)
		return irq_map.index;

	*msi = irq_map.index;
	return irq_map.virq;
}

static void mana_pci_msix_free(struct gdma_context *gc, int msi, int irq)
{
	struct msi_map irq_map = { .virq = irq, .index = msi };

	pci_msix_free_irq(to_pci_dev(gc->dev), irq_map);
}

static int mana_pci_msix_vec_count(struct gdma_context *gc)
{
	return pci_msix_vec_count(to_pci_dev(gc->dev));
}

static int mana_pci_dev_reset(struct gdma_context *gc)
{
	return pcie_flr(to_pci_dev(gc->dev));
}

/*
 * Spread on CPUs with the following heuristics:
 *
 * 1. No more than one IRQ per CPU, if possible;
 * 2. NUMA locality is the second priority;
 * 3. Sibling dislocality is the last priority.
 *
 * Let's consider this topology:
 *
 * Node            0               1
 * Core        0       1       2       3
 * CPU       0   1   2   3   4   5   6   7
 *
 * The most performant IRQ distribution based on the above topology
 * and heuristics may look like this:
 *
 * IRQ     Nodes   Cores   CPUs
 * 0       1       0       0-1
 * 1       1       1       2-3
 * 2       1       0       0-1
 * 3       1       1       2-3
 * 4       2       2       4-5
 * 5       2       3       6-7
 * 6       2       2       4-5
 * 7       2       3       6-7
 *
 * The heuristics is implemented as follows.
 *
 * The outer for_each() loop resets the 'weight' to the actual number
 * of CPUs in the hop. Then inner for_each() loop decrements it by the
 * number of sibling groups (cores) while assigning first set of IRQs
 * to each group. IRQs 0 and 1 above are distributed this way.
 *
 * Now, because NUMA locality is more important, we should walk the
 * same set of siblings and assign 2nd set of IRQs (2 and 3), and it's
 * implemented by the medium while() loop. We do like this unless the
 * number of IRQs assigned on this hop will not become equal to number
 * of CPUs in the hop (weight == 0). Then we switch to the next hop and
 * do the same thing.
 */

static int mana_irq_setup_numa_aware(unsigned int *irqs, unsigned int len,
				     int node, unsigned int skip)
{
	const struct cpumask *next, *prev = cpu_none_mask;
	cpumask_var_t cpus __free(free_cpumask_var);
	int cpu, weight;

	if (!alloc_cpumask_var(&cpus, GFP_KERNEL))
		return -ENOMEM;

#ifdef CONFIG_NUMA
	if (node >= 0 && node < MAX_NUMNODES && node_online(node) &&
	    !node_state(node, N_CPU))
		node = numa_nearest_node(node, N_CPU);
#endif

	rcu_read_lock();
	for_each_numa_hop_mask(next, node) {
		weight = cpumask_weight_andnot(next, prev);
		while (weight > 0) {
			cpumask_andnot(cpus, next, prev);
			for_each_cpu(cpu, cpus) {
				cpumask_andnot(cpus, cpus, topology_sibling_cpumask(cpu));
				--weight;

				if (skip) {
					skip--;
					continue;
				}

				if (len-- == 0)
					goto done;

				irq_set_affinity_and_hint(*irqs++, topology_sibling_cpumask(cpu));
			}
		}
		prev = next;
	}
done:
	rcu_read_unlock();
	return 0;
}

/* must be called with cpus_read_lock() held */
static void mana_irq_setup_linear(unsigned int *irqs, unsigned int len,
				  unsigned int skip)
{
	int cpu;

	for_each_online_cpu(cpu) {
		if (len == 0)
			break;

		if (skip) {
			skip--;
			continue;
		}

		irq_set_affinity_and_hint(*irqs++, cpumask_of(cpu));
		len--;
	}
}

/*
 * Select NUMA-aware or linear placement using Ethernet and RNIC queue limits.
 * Use the MSI-X index as the position in the selected placement order. The
 * NUMA-aware walk reserves its first slot for HWC; the linear queue walk does not.
 */
static int mana_pci_setup_dyn_affinity(struct gdma_context *gc,
				       unsigned int irq, unsigned int msix_index)
{
	unsigned int num_queue_irqs = gc->max_num_queues_vport;
	unsigned int num_cpus, skip;
	int err = 0;

	if (!gc->msi_sharing)
		num_queue_irqs *= gc->num_ports;

	/* RNIC completion EQs can use more vectors than Ethernet queues. */
	num_queue_irqs = max(num_queue_irqs, gc->max_num_queues);

	cpus_read_lock();
	num_cpus = num_online_cpus();
	if (num_queue_irqs < num_cpus && msix_index < num_cpus) {
		err = mana_irq_setup_numa_aware(&irq, 1, gc->numa_node, msix_index);
	} else {
		skip = msix_index ? msix_index - 1 : 0;
		/* CPU hotplug can leave more queue vectors than online CPUs. */
		if (skip >= num_cpus) {
			dev_dbg(gc->dev, "Wrapping MSI %u affinity over %u CPUs\n",
				msix_index, num_cpus);
			skip %= num_cpus;
		}
		mana_irq_setup_linear(&irq, 1, skip);
	}
	cpus_read_unlock();

	return err;
}

static int mana_gd_setup_irqs(struct pci_dev *pdev, int nvec)
{
	struct gdma_context *gc = pci_get_drvdata(pdev);
	struct gdma_irq_context *gic;
	int *irqs, *start_irqs;
	unsigned int cpu;
	int err, i, msi;

	irqs = kmalloc_objs(int, nvec);
	if (!irqs)
		return -ENOMEM;

	start_irqs = irqs;

	for (i = 0; i < nvec; i++) {
		msi = i;
		gic = mana_gd_get_gic(gc, false, &msi);
		if (IS_ERR(gic)) {
			err = PTR_ERR(gic);
			goto free_irq;
		}

		irqs[i] = gic->irq;
	}

	/* If number of IRQ is one extra than number of online CPUs,
	 * then we need to assign IRQ0 (hwc irq) and IRQ1 to
	 * same CPU.
	 * Else we will use different CPUs for IRQ0 and IRQ1.
	 * Also we are using cpumask_local_spread instead of
	 * cpumask_first for the node, because the node can be
	 * mem only.
	 */
	cpus_read_lock();
	if (nvec > num_online_cpus()) {
		cpu = cpumask_local_spread(0, gc->numa_node);
		irq_set_affinity_and_hint(irqs[0], cpumask_of(cpu));
		irqs++;
		nvec -= 1;
	}

	err = mana_irq_setup_numa_aware(irqs, nvec, gc->numa_node, 0);
	if (err) {
		cpus_read_unlock();
		goto free_irq;
	}

	cpus_read_unlock();
	kfree(start_irqs);
	return 0;

free_irq:
	for (i -= 1; i >= 0; i--)
		mana_gd_put_gic(gc, false, i);

	kfree(start_irqs);
	return err;
}

static int mana_gd_setup_hwc_irqs(struct pci_dev *pdev)
{
	struct gdma_context *gc = pci_get_drvdata(pdev);
	unsigned int max_irqs, min_irqs;
	int nvec, err;

	if (pci_msix_can_alloc_dyn(pdev)) {
		max_irqs = 1;
		min_irqs = 1;
	} else {
		/* Need 1 interrupt for HWC */
		max_irqs = min(num_online_cpus(), MANA_MAX_NUM_QUEUES) + 1;
		min_irqs = 2;
		gc->msi_sharing = true;
	}

	nvec = pci_alloc_irq_vectors(pdev, min_irqs, max_irqs, PCI_IRQ_MSIX);
	if (nvec < 0)
		return nvec;

	err = mana_gd_setup_irqs(pdev, nvec);
	if (err) {
		pci_free_irq_vectors(pdev);
		return err;
	}

	gc->num_msix_usable = nvec;

	return 0;
}

static void mana_gd_remove_irqs(struct pci_dev *pdev)
{
	struct gdma_context *gc = pci_get_drvdata(pdev);
	struct gdma_irq_context *gic;
	unsigned long msi;

	/* Only the vectors an EQ asked for were ever created */
	xa_for_each(&gc->irq_contexts, msi, gic)
		mana_gd_put_gic(gc, false, msi);

	WARN_ON(!xa_empty(&gc->irq_contexts));

	pci_free_irq_vectors(pdev);

	bitmap_free(gc->msi_bitmap);
	gc->msi_bitmap = NULL;
	gc->num_msix_usable = 0;
}

static int mana_pci_setup_hwc_irqs(struct gdma_context *gc)
{
	return mana_gd_setup_hwc_irqs(to_pci_dev(gc->dev));
}

static int mana_pci_setup_remaining_irqs(struct gdma_context *gc)
{
	if (!gc->msi_sharing) {
		gc->msi_bitmap = bitmap_zalloc(gc->num_msix_usable, GFP_KERNEL);
		if (!gc->msi_bitmap)
			return -ENOMEM;
		/* Set bit for HWC */
		set_bit(0, gc->msi_bitmap);
	}

	return 0;
}

static void mana_pci_remove_irqs(struct gdma_context *gc)
{
	mana_gd_remove_irqs(to_pci_dev(gc->dev));
}

static const struct gdma_bus_ops mana_pci_bus_ops = {
	.bus_name		= "pci",
	.adev_prefix		= "mana",
	.msix_can_alloc_dyn	= mana_pci_msix_can_alloc_dyn,
	.msix_virq		= mana_pci_msix_virq,
	.msix_alloc_at		= mana_pci_msix_alloc_at,
	.msix_free		= mana_pci_msix_free,
	.setup_dyn_affinity	= mana_pci_setup_dyn_affinity,
	.msix_vec_count		= mana_pci_msix_vec_count,
	.setup_hwc_irqs		= mana_pci_setup_hwc_irqs,
	.setup_remaining_irqs	= mana_pci_setup_remaining_irqs,
	.remove_irqs		= mana_pci_remove_irqs,
	.dev_reset		= mana_pci_dev_reset,
	.schedule_serv_work	= mana_pci_schedule_serv_work,
	.drv_cap_flags1		= GDMA_DRV_CAP_FLAGS1_PCI,
};

static bool mana_is_pf(unsigned short dev_id)
{
	return dev_id == MANA_PF_DEVICE_ID || dev_id == MANA_PF2_DEVICE_ID;
}

static int mana_gd_probe(struct pci_dev *pdev, const struct pci_device_id *ent)
{
	struct gdma_context *gc;
	void __iomem *bar0_va;
	int bar = 0;
	int err;

	/* Each port has 2 CQs, each CQ has at most 1 EQE at a time */
	BUILD_BUG_ON(2 * MAX_PORTS_IN_MANA_DEV * GDMA_EQE_SIZE > EQ_SIZE);

	err = pci_enable_device(pdev);
	if (err) {
		dev_err(&pdev->dev, "Failed to enable pci device (err=%d)\n", err);
		return -ENXIO;
	}

	pci_set_master(pdev);

	err = pci_request_regions(pdev, "mana");
	if (err)
		goto disable_dev;

	err = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));
	if (err) {
		dev_err(&pdev->dev, "DMA set mask failed: %d\n", err);
		goto release_region;
	}
	dma_set_max_seg_size(&pdev->dev, UINT_MAX);

	err = -ENOMEM;
	gc = vzalloc(sizeof(*gc));
	if (!gc)
		goto release_region;

	mutex_init(&gc->eq_test_event_mutex);
	mutex_init(&gc->gic_mutex);
	kref_init(&gc->kref);
	spin_lock_init(&gc->serv_lock);
	init_waitqueue_head(&gc->serv_waitq);
	INIT_WORK(&gc->serv_tail_work, mana_service_tail_work);
	gc->serv_state = MANA_SERV_PROBING;
	pci_set_drvdata(pdev, gc);
	gc->bar0_pa = pci_resource_start(pdev, 0);
	gc->bar0_size = pci_resource_len(pdev, 0);

	bar0_va = pci_iomap(pdev, bar, 0);
	if (!bar0_va)
		goto free_gc;

	gc->numa_node = dev_to_node(&pdev->dev);
	gc->is_pf = mana_is_pf(pdev->device);
	gc->is_pf2 = (pdev->device == MANA_PF2_DEVICE_ID);

	gc->bar0_va = bar0_va;
	gc->dev = &pdev->dev;
	gc->bus_ops = &mana_pci_bus_ops;
	xa_init(&gc->irq_contexts);

	err = mana_gd_setup(gc);
	if (err)
		goto unmap_bar;

	err = mana_probe(&gc->mana, false);
	if (err)
		goto cleanup_gd;

	err = mana_rdma_probe(&gc->mana_ib);
	if (err)
		goto cleanup_mana;

	/*
	 * If a hardware reset event has occurred over HWC during probe,
	 * rollback and perform hardware reset procedure.
	 */
	if (mana_service_probe_complete(gc)) {
		err = -EPROTO;
		goto cleanup_mana_rdma;
	}

	return 0;

cleanup_mana_rdma:
	mana_rdma_remove(&gc->mana_ib);
cleanup_mana:
	mana_remove(&gc->mana, false);
cleanup_gd:
	mana_gd_cleanup(gc);
unmap_bar:
	xa_destroy(&gc->irq_contexts);
	pci_iounmap(pdev, bar0_va);
free_gc:
	mana_service_quiesce(gc);
	pci_set_drvdata(pdev, NULL);
	mana_service_put(gc);
release_region:
	pci_release_regions(pdev);
disable_dev:
	pci_disable_device(pdev);
	dev_err(&pdev->dev, "gdma probe failed: err = %d\n", err);

	/*
	 * Hardware could be in recovery mode and the HWC returns TIMEDOUT or
	 * EPROTO from mana_gd_setup(), mana_probe() or mana_rdma_probe(), or
	 * we received a hardware reset event over HWC interrupt. In this case,
	 * perform the device recovery procedure after MANA_SERVICE_PERIOD
	 * seconds.
	 */
	if (err == -ETIMEDOUT || err == -EPROTO) {
		struct mana_dev_recovery *dev;
		unsigned long flags;

		dev_info(&pdev->dev, "Start MANA recovery mode\n");

		dev = kzalloc_obj(*dev);
		if (!dev)
			return err;

		dev->pdev = pci_dev_get(pdev);
		dev->type = GDMA_EQE_HWC_RESET_REQUEST;

		spin_lock_irqsave(&mana_dev_recovery_work.lock, flags);
		list_add_tail(&dev->list, &mana_dev_recovery_work.dev_list);
		spin_unlock_irqrestore(&mana_dev_recovery_work.lock, flags);

		schedule_delayed_work(&mana_dev_recovery_work.work,
				      secs_to_jiffies(MANA_SERVICE_PERIOD));
	}

	return err;
}

static void mana_gd_remove(struct pci_dev *pdev)
{
	struct gdma_context *gc = pci_get_drvdata(pdev);

	/* NULL: a teardown already completed; shutdown quiesced but
	 * kept gc attached for this final cleanup.
	 */
	if (!gc)
		return;

	mana_service_quiesce(gc);

	pci_disable_sriov(pdev);

	mana_rdma_remove(&gc->mana_ib);
	mana_remove(&gc->mana, false);

	mana_gd_cleanup(gc);

	xa_destroy(&gc->irq_contexts);

	pci_iounmap(pdev, gc->bar0_va);

	/* After the drain and the drvdata clear: an in-flight worker may
	 * still hold its own reference; its epilogue is what frees gc.
	 */
	pci_set_drvdata(pdev, NULL);
	mana_service_put(gc);

	pci_release_regions(pdev);

	/* Shutdown may already have disabled the device (it keeps the gc
	 * attached so this final cleanup still runs); disabling twice
	 * would trip the enable_cnt warning without changing state.
	 */
	if (pci_is_enabled(pdev))
		pci_disable_device(pdev);

	dev_dbg(&pdev->dev, "mana gdma remove successful\n");
}

/* The 'state' parameter is not used. */
static int mana_gd_suspend(struct pci_dev *pdev, pm_message_t state)
{
	struct gdma_context *gc = pci_get_drvdata(pdev);

	mana_rdma_remove(&gc->mana_ib);
	mana_remove(&gc->mana, true);

	mana_gd_cleanup(gc);

	return 0;
}

static int mana_gd_resume(struct pci_dev *pdev)
{
	struct gdma_context *gc = pci_get_drvdata(pdev);
	int err;

	err = mana_gd_setup(gc);
	if (err)
		return err;

	err = mana_probe(&gc->mana, true);
	if (err)
		goto cleanup_gd;

	err = mana_rdma_probe(&gc->mana_ib);
	if (err)
		mana_rdma_remove(&gc->mana_ib);

	return err;

cleanup_gd:
	mana_gd_cleanup(gc);
	return err;
}

/* Quiesce the device for kexec. This is also called upon reboot/shutdown. */
static void mana_gd_shutdown(struct pci_dev *pdev)
{
	struct gdma_context *gc = pci_get_drvdata(pdev);

	if (!gc)
		return;

	dev_info(&pdev->dev, "Shutdown was called\n");

	/* The suspend-style teardown below keeps netdevs and mana_context
	 * alive (both reference gc): final cleanup belongs to
	 * mana_gd_remove(), which the core can still run later.
	 */
	mana_service_quiesce(gc);

	mana_rdma_remove(&gc->mana_ib);
	mana_remove(&gc->mana, true);

	mana_gd_cleanup(gc);

	pci_disable_device(pdev);
}

static int mana_sriov_configure(struct pci_dev *pdev, int numvfs)
{
	struct gdma_context *gc = pci_get_drvdata(pdev);
	int err = 0;

	dev_info(&pdev->dev, "Requested num VFs: %d\n", numvfs);

	if (numvfs > 0) {
		/* A late VF enable would make remove re-enter the
		 * rescan lock via sriov_del_vfs().
		 */
		if (gc && mana_service_active(gc))
			return -EBUSY;
		err = pci_enable_sriov(pdev, numvfs);
	} else {
		if (pci_vfs_assigned(pdev)) {
			dev_warn(&pdev->dev,
				 "Cannot disable SR-IOV while VFs are assigned\n");
			return -EPERM;
		}

		pci_disable_sriov(pdev);
		if (gc)
			mana_service_resume_tail(pdev, gc);
	}

	return err ? err : numvfs;
}

static const struct pci_device_id mana_id_table[] = {
	{ PCI_DEVICE(PCI_VENDOR_ID_MICROSOFT, MANA_PF_DEVICE_ID) },
	{ PCI_DEVICE(PCI_VENDOR_ID_MICROSOFT, MANA_PF2_DEVICE_ID) },
	{ PCI_DEVICE(PCI_VENDOR_ID_MICROSOFT, MANA_VF_DEVICE_ID) },
	{ }
};

static struct pci_driver mana_driver = {
	.name		= "mana",
	.id_table	= mana_id_table,
	.probe		= mana_gd_probe,
	.remove		= mana_gd_remove,
	.suspend	= mana_gd_suspend,
	.resume		= mana_gd_resume,
	.shutdown	= mana_gd_shutdown,
	.sriov_configure = mana_sriov_configure,
};

MODULE_DEVICE_TABLE(pci, mana_id_table);

static int __init mana_driver_init(void)
{
	INIT_LIST_HEAD(&mana_dev_recovery_work.dev_list);
	spin_lock_init(&mana_dev_recovery_work.lock);
	INIT_DELAYED_WORK(&mana_dev_recovery_work.work,
			  mana_recovery_delayed_func);

	return pci_register_driver(&mana_driver);
}

static void __exit mana_driver_exit(void)
{
	struct mana_dev_recovery *dev;
	unsigned long flags;

	disable_delayed_work_sync(&mana_dev_recovery_work.work);

	spin_lock_irqsave(&mana_dev_recovery_work.lock, flags);
	while (!list_empty(&mana_dev_recovery_work.dev_list)) {
		dev = list_first_entry(&mana_dev_recovery_work.dev_list,
				       struct mana_dev_recovery, list);
		list_del(&dev->list);
		pci_dev_put(dev->pdev);
		kfree(dev);
	}
	spin_unlock_irqrestore(&mana_dev_recovery_work.lock, flags);

	pci_unregister_driver(&mana_driver);
}

module_init(mana_driver_init);
module_exit(mana_driver_exit);

MODULE_LICENSE("Dual BSD/GPL");
MODULE_DESCRIPTION("Microsoft Azure Network Adapter driver");
MODULE_IMPORT_NS("NET_MANA");
