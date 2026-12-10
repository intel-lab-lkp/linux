// SPDX-License-Identifier: GPL-2.0-only
/*
 * PTP hardware clock shared-memory mmap (physical PHC).
 *
 * Adds a per-PHC miscdevice exposing a single read-only page in the
 * phc_mmap_abi layout, refreshed periodically by the PTP core using the
 * clock's cross-timestamp callback.  Userspace maps the page once and reads
 * the PHC time without a system call, interpolating via the CPU counter.
 */

#include <linux/hrtimer.h>
#include <linux/kref.h>
#include <linux/math64.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/timekeeping.h>
#include <linux/phc_mmap.h>

#include "ptp_private.h"
#include "ptp_mmap.h"

#define PTP_MMAP_PERIOD_MS 10

static int ptp_mmap_period_ms = PTP_MMAP_PERIOD_MS;
module_param_named(ptp_mmap_period_ms, ptp_mmap_period_ms, int, 0644);
MODULE_PARM_DESC(ptp_mmap_period_ms,
		 "PHC shared-memory refresh period in ms (default 10)");

struct ptp_mmap {
	struct ptp_clock *ptp;
	struct miscdevice miscdev;
	struct hrtimer timer;
	struct page *page;
	struct phc_mmap_abi *abi;
	struct kref kref;
	struct mutex timer_lock;	/* serializes map/unmap against exit() */
	atomic_t map_count;
	bool removed;
	char name[32];
};

static void ptp_mmap_free(struct kref *kref)
{
	struct ptp_mmap *m = container_of(kref, struct ptp_mmap, kref);

	if (m->page)
		__free_page(m->page);
	kfree(m);
}

static void ptp_mmap_refresh(struct ptp_mmap *m)
{
	struct system_device_crosststamp xtstamp = { };
	struct phc_mmap_abi *abi = m->abi;
	struct timespec64 ts;
	u32 seq;
	int ret;

	if (!abi || !m->ptp->info->getcrosststamp)
		return;

	ret = m->ptp->info->getcrosststamp(m->ptp->info, &xtstamp);
	if (ret) {
		WRITE_ONCE(abi->clock_status, PHC_MMAP_STATUS_UNKNOWN);
		return;
	}

	ts = ktime_to_timespec64(xtstamp.device);

	/* seqlock write: even -> odd (update in progress) -> even */
	seq = le32_to_cpu(READ_ONCE(abi->seq_count)) + 1;
	WRITE_ONCE(abi->seq_count, cpu_to_le32(seq));
	smp_wmb();	/* publish seq_count before the data below */

	WRITE_ONCE(abi->counter_value, cpu_to_le64(xtstamp.sys_counter.cycles));
	WRITE_ONCE(abi->time_sec, cpu_to_le64(ts.tv_sec));
	WRITE_ONCE(abi->time_frac_sec,
		   cpu_to_le64(mul_u64_u64_div_u64(ts.tv_nsec, 1ULL << 63,
						   NSEC_PER_SEC) << 1));
	WRITE_ONCE(abi->clock_status, PHC_MMAP_STATUS_SYNCHRONIZED);
	smp_wmb();	/* publish the data before clearing seq_count */
	WRITE_ONCE(abi->seq_count, cpu_to_le32(seq + 1));
}

static enum hrtimer_restart ptp_mmap_tick(struct hrtimer *t)
{
	struct ptp_mmap *m = container_of(t, struct ptp_mmap, timer);

	ptp_mmap_refresh(m);
	hrtimer_forward_now(t, ms_to_ktime(ptp_mmap_period_ms));

	return HRTIMER_RESTART;
}

/* Start the refresh timer on the first mapping and stop it on the last
 * unmapping.  The mutex serializes the start/stop against ptp_mmap_exit()
 * and against concurrent map/unmap, so the timer is never armed after it
 * has been cancelled.
 */
static void ptp_mmap_timer_start(struct ptp_mmap *m)
{
	mutex_lock(&m->timer_lock);
	if (atomic_inc_return(&m->map_count) == 1 && !m->removed) {
		ptp_mmap_refresh(m);
		hrtimer_start(&m->timer, ms_to_ktime(ptp_mmap_period_ms),
			      HRTIMER_MODE_REL_SOFT);
	}
	mutex_unlock(&m->timer_lock);
}

static void ptp_mmap_timer_stop(struct ptp_mmap *m)
{
	mutex_lock(&m->timer_lock);
	if (atomic_dec_and_test(&m->map_count))
		hrtimer_cancel(&m->timer);
	mutex_unlock(&m->timer_lock);
}

static void ptp_mmap_vma_open(struct vm_area_struct *vma)
{
	struct ptp_mmap *m = vma->vm_private_data;

	kref_get(&m->kref);
}

static void ptp_mmap_vma_close(struct vm_area_struct *vma)
{
	struct ptp_mmap *m = vma->vm_private_data;

	ptp_mmap_timer_stop(m);
	kref_put(&m->kref, ptp_mmap_free);
}

static const struct vm_operations_struct ptp_mmap_vm_ops = {
	.open = ptp_mmap_vma_open,
	.close = ptp_mmap_vma_close,
};

static int ptp_mmap_mmap(struct file *fp, struct vm_area_struct *vma)
{
	struct ptp_mmap *m = fp->private_data;
	int ret;

	if (READ_ONCE(m->removed))
		return -ENODEV;

	/* Read-only only; forbid upgrading to writable via mprotect(). */
	if ((vma->vm_flags & (VM_READ | VM_WRITE)) != VM_READ)
		return -EROFS;
	vm_flags_clear(vma, VM_MAYWRITE);

	if (vma->vm_end - vma->vm_start != PAGE_SIZE || vma->vm_pgoff)
		return -EINVAL;

	ret = vm_insert_page(vma, vma->vm_start, m->page);
	if (ret)
		return ret;

	vma->vm_ops = &ptp_mmap_vm_ops;
	vma->vm_private_data = m;
	kref_get(&m->kref);
	ptp_mmap_timer_start(m);

	return 0;
}

static int ptp_mmap_open(struct inode *inode, struct file *fp)
{
	struct miscdevice *misc = fp->private_data;
	struct ptp_mmap *m = container_of(misc, struct ptp_mmap, miscdev);

	if (READ_ONCE(m->removed))
		return -ENODEV;

	fp->private_data = m;
	kref_get(&m->kref);

	return 0;
}

static int ptp_mmap_release(struct inode *inode, struct file *fp)
{
	struct ptp_mmap *m = fp->private_data;

	kref_put(&m->kref, ptp_mmap_free);

	return 0;
}

static const struct file_operations ptp_mmap_fops = {
	.owner = THIS_MODULE,
	.open = ptp_mmap_open,
	.release = ptp_mmap_release,
	.mmap = ptp_mmap_mmap,
};

/* Return true if the monotonic clocksource counter can be read directly
 * from userspace for interpolation.
 */
static bool ptp_mmap_counter_valid(enum clocksource_ids cs_id)
{
	switch (cs_id) {
	case CSID_ARM_ARCH_COUNTER:
	case CSID_X86_TSC:
		return true;
	default:
		return false;
	}
}

/* Fill in the PHC mmap counter period fields so the reader can interpolate
 * the stale counter_value up to "now" using the system counter.  Returns
 * false if the system counter cannot be read from userspace.
 */
static bool ptp_mmap_set_counter(struct phc_mmap_abi *abi)
{
	struct system_time_snapshot snap;
	u64 freq_hz;

	ktime_get_snapshot_id(CLOCK_MONOTONIC, &snap);
	if (!snap.valid)
		return false;

	freq_hz = ktime_get_system_counter_freq_hz(snap.mult, snap.shift);
	if (!ptp_mmap_counter_valid(snap.cs_id) || !freq_hz)
		return false;

	WRITE_ONCE(abi->counter_period_shift, 0);
	WRITE_ONCE(abi->counter_period_frac_sec,
		   cpu_to_le64(div64_u64(1ULL << 63, freq_hz) << 1));

	return true;
}

int ptp_mmap_init(struct ptp_clock *ptp)
{
	struct ptp_mmap *m;
	struct phc_mmap_abi *abi;
	int ret;

	if (!ptp->info->getcrosststamp) {
		dev_warn(&ptp->dev,
			 "has_mmap set but no getcrosststamp callback\n");
		return 0;
	}

	m = kzalloc(sizeof(*m), GFP_KERNEL);
	if (!m)
		return -ENOMEM;

	m->ptp = ptp;
	kref_init(&m->kref);
	mutex_init(&m->timer_lock);
	atomic_set(&m->map_count, 0);

	m->page = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!m->page) {
		ret = -ENOMEM;
		goto err_free_m;
	}
	abi = page_address(m->page);
	m->abi = abi;

	/* Constant phc_mmap_abi fields, set once at init. */
	WRITE_ONCE(abi->version, cpu_to_le16(1));
	if (!ptp_mmap_set_counter(abi)) {
		/* No system counter the PHC mmap reader can interpolate from;
		 * don't expose a page that would stay UNKNOWN forever.
		 */
		ret = 0;
		goto err_free_page;
	}
	/* Downgraded to SYNCHRONIZED only after a successful refresh. */
	WRITE_ONCE(abi->clock_status, PHC_MMAP_STATUS_UNKNOWN);

	hrtimer_setup(&m->timer, ptp_mmap_tick, CLOCK_MONOTONIC, HRTIMER_MODE_REL_SOFT);

	scnprintf(m->name, sizeof(m->name), "ptp_mmap%d", ptp->index);
	m->miscdev.name = m->name;
	m->miscdev.minor = MISC_DYNAMIC_MINOR;
	m->miscdev.fops = &ptp_mmap_fops;

	ret = misc_register(&m->miscdev);
	if (ret)
		goto err_free_page;

	ptp->mmap = m;

	return 0;

err_free_page:
	__free_page(m->page);
err_free_m:
	kfree(m);
	return ret;
}

void ptp_mmap_exit(struct ptp_clock *ptp)
{
	struct ptp_mmap *m = ptp->mmap;

	if (!m)
		return;

	ptp->mmap = NULL;

	mutex_lock(&m->timer_lock);
	WRITE_ONCE(m->removed, true);
	hrtimer_cancel(&m->timer);
	mutex_unlock(&m->timer_lock);

	misc_deregister(&m->miscdev);

	kref_put(&m->kref, ptp_mmap_free);
}
