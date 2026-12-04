// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2025 Broadcom.
#include <linux/debugfs.h>
#include <linux/pci.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>

#include <rdma/ib_verbs.h>

#include "bng_res.h"
#include "bng_sp.h"
#include "bng_fw.h"
#include "bnge.h"
#include "bnge_auxr.h"
#include "bng_re.h"
#include "bng_debugfs.h"
#include "bng_re_mpc_roce.h"

static struct dentry *bng_re_debugfs_root;

/*
 * Limits for the MPC tunables.  The short timeout is also the poll-mode
 * busy-wait budget: it is capped at 20s because longer values can trigger
 * soft-lockup warnings when a poll-mode caller spins in atomic context.
 */
#define BNG_RE_MPC_SHORT_TMO_MAX_MSECS	20000
#define BNG_RE_MPC_LONG_TMO_MAX_MSECS	60000
#define BNG_RE_MPC_RETRY_SLEEP_MAX_MSECS	1000
#define BNG_RE_MPC_MAX_RETRIES_LIMIT	256

/* MPC tuning parameter read/write functions */
static ssize_t mpc_short_timeout_read(struct file *file, char __user *buf,
				      size_t count, loff_t *ppos)
{
	struct bng_re_dev *rdev = file->private_data;
	char tmp[16];

	if (!rdev || !rdev->mpc_roce_creq.mpc_tune_params)
		return -ENODEV;

	snprintf(tmp, sizeof(tmp), "%u\n", rdev->mpc_roce_creq.mpc_tune_params->short_timeout);
	return simple_read_from_buffer(buf, count, ppos, tmp, strlen(tmp));
}

static ssize_t mpc_short_timeout_write(struct file *file, const char __user *buf,
				       size_t count, loff_t *ppos)
{
	struct bng_re_dev *rdev = file->private_data;
	u32 val;
	int ret;

	if (!rdev || !rdev->mpc_roce_creq.mpc_tune_params)
		return -ENODEV;

	ret = kstrtou32_from_user(buf, count, 0, &val);
	if (ret)
		return ret;

	if (!val || val > BNG_RE_MPC_SHORT_TMO_MAX_MSECS)
		return -EINVAL;

	rdev->mpc_roce_creq.mpc_tune_params->short_timeout = val;
	return count;
}

static const struct file_operations mpc_short_timeout_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.read = mpc_short_timeout_read,
	.write = mpc_short_timeout_write,
};

static ssize_t mpc_long_timeout_read(struct file *file, char __user *buf,
				     size_t count, loff_t *ppos)
{
	struct bng_re_dev *rdev = file->private_data;
	char tmp[16];

	if (!rdev || !rdev->mpc_roce_creq.mpc_tune_params)
		return -ENODEV;

	snprintf(tmp, sizeof(tmp), "%u\n", rdev->mpc_roce_creq.mpc_tune_params->long_timeout);
	return simple_read_from_buffer(buf, count, ppos, tmp, strlen(tmp));
}

static ssize_t mpc_long_timeout_write(struct file *file, const char __user *buf,
				      size_t count, loff_t *ppos)
{
	struct bng_re_dev *rdev = file->private_data;
	u32 val;
	int ret;

	if (!rdev || !rdev->mpc_roce_creq.mpc_tune_params)
		return -ENODEV;

	ret = kstrtou32_from_user(buf, count, 0, &val);
	if (ret)
		return ret;

	if (!val || val > BNG_RE_MPC_LONG_TMO_MAX_MSECS)
		return -EINVAL;

	rdev->mpc_roce_creq.mpc_tune_params->long_timeout = val;
	return count;
}

static const struct file_operations mpc_long_timeout_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.read = mpc_long_timeout_read,
	.write = mpc_long_timeout_write,
};

static ssize_t mpc_max_retries_read(struct file *file, char __user *buf,
				    size_t count, loff_t *ppos)
{
	struct bng_re_dev *rdev = file->private_data;
	char tmp[16];

	if (!rdev || !rdev->mpc_roce_creq.mpc_tune_params)
		return -ENODEV;

	snprintf(tmp, sizeof(tmp), "%u\n", rdev->mpc_roce_creq.mpc_tune_params->max_retries);
	return simple_read_from_buffer(buf, count, ppos, tmp, strlen(tmp));
}

static ssize_t mpc_max_retries_write(struct file *file, const char __user *buf,
				     size_t count, loff_t *ppos)
{
	struct bng_re_dev *rdev = file->private_data;
	u16 val;
	int ret;

	if (!rdev || !rdev->mpc_roce_creq.mpc_tune_params)
		return -ENODEV;

	ret = kstrtou16_from_user(buf, count, 0, &val);
	if (ret)
		return ret;

	if (val > BNG_RE_MPC_MAX_RETRIES_LIMIT)
		return -EINVAL;

	rdev->mpc_roce_creq.mpc_tune_params->max_retries = val;
	return count;
}

static const struct file_operations mpc_max_retries_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.read = mpc_max_retries_read,
	.write = mpc_max_retries_write,
};

static ssize_t mpc_retry_sleep_read(struct file *file, char __user *buf,
				    size_t count, loff_t *ppos)
{
	struct bng_re_dev *rdev = file->private_data;
	char tmp[16];

	if (!rdev || !rdev->mpc_roce_creq.mpc_tune_params)
		return -ENODEV;

	snprintf(tmp, sizeof(tmp), "%u\n", rdev->mpc_roce_creq.mpc_tune_params->retry_sleep);
	return simple_read_from_buffer(buf, count, ppos, tmp, strlen(tmp));
}

static ssize_t mpc_retry_sleep_write(struct file *file, const char __user *buf,
				     size_t count, loff_t *ppos)
{
	struct bng_re_dev *rdev = file->private_data;
	u16 val;
	int ret;

	if (!rdev || !rdev->mpc_roce_creq.mpc_tune_params)
		return -ENODEV;

	ret = kstrtou16_from_user(buf, count, 0, &val);
	if (ret)
		return ret;

	if (!val || val > BNG_RE_MPC_RETRY_SLEEP_MAX_MSECS)
		return -EINVAL;

	rdev->mpc_roce_creq.mpc_tune_params->retry_sleep = val;
	return count;
}

static const struct file_operations mpc_retry_sleep_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.read = mpc_retry_sleep_read,
	.write = mpc_retry_sleep_write,
};

static void bng_re_add_mpctune_knobs(struct bng_re_dev *rdev)
{
	struct dentry *mpctune_dir;

	if (!rdev || !rdev->dbg_root)
		return;

	/* Create mpctune directory under debug root directory */
	mpctune_dir = debugfs_create_dir("mpctune", rdev->dbg_root);
	if (IS_ERR_OR_NULL(mpctune_dir)) {
		dev_dbg(rdev_to_dev(rdev), "Unable to create mpctune debugfs dir\n");
		return;
	}

	/* Create read-write files for each parameter - pass rdev as private_data */
	debugfs_create_file("short_timeout", 0600, mpctune_dir,
			    rdev, &mpc_short_timeout_fops);
	debugfs_create_file("long_timeout", 0600, mpctune_dir,
			    rdev, &mpc_long_timeout_fops);
	debugfs_create_file("max_retries", 0600, mpctune_dir,
			    rdev, &mpc_max_retries_fops);
	debugfs_create_file("retry_sleep", 0600, mpctune_dir,
			    rdev, &mpc_retry_sleep_fops);
}

static int bng_re_mpc_irq_info_show(struct seq_file *s, void *unused)
{
	struct bng_re_dev *rdev = s->private;
	struct bng_mpc_ctx *mpc = rdev->mpc;

	if (!mpc)
		return -ENODEV;

	seq_puts(s, "MPC IRQ info:\n");
	seq_printf(s, "\t MPC IRQ Requested : %s\n\t irq_name : %s\n\t msix_vec: 0x%x\n\t NQ Ring ID: 0x%x\n",
		   mpc->requested ? "YES" : "NO",
		   mpc->irq_name,
		   mpc->msix_vec,
		   mpc->ring_id);

	seq_puts(s, "MPC IRQ Stats:\n");
	seq_printf(s, "\t Num IRQ Started: 0x%x\n\t Num IRQ Stopped : 0x%x\n\t Num IRQ Received : 0x%llx\n",
		   mpc->stats.num_irq_started,
		   mpc->stats.num_irq_stopped,
		   mpc->stats.num_irq_received);
	seq_printf(s, "\t Num NQ Rearmed : 0x%llx\n\t Num tasklet rescheduled : 0x%llx\n",
		   mpc->stats.num_nq_rearm,
		   mpc->stats.num_tasklet_resched);
	seq_printf(s, "\t Num CQ pending/has_more_work: 0x%llx\n",
		   mpc->stats.num_cq_pending);

	seq_puts(s, "MPC NQ Info:\n");
	seq_printf(s, "\t Last Consumer ID: 0x%x\n\t Max elements: 0x%x\n",
		   mpc->hwq.cons,
		   mpc->hwq.max_elements);
	seq_puts(s, "\n");
	return 0;
}

static int bng_re_mpc_irq_info_open(struct inode *inode, struct file *file)
{
	struct bng_re_dev *rdev = inode->i_private;

	return single_open(file, bng_re_mpc_irq_info_show, rdev);
}

static const struct file_operations bng_re_mpc_irq_info_ops = {
	.owner		= THIS_MODULE,
	.open		= bng_re_mpc_irq_info_open,
	.read		= seq_read,
	.llseek		= seq_lseek,
	.release	= single_release,
};

/* MPC performance and statistics display (must precede bng_re_debugfs_add_mpc) */
static int bng_re_mpc_stats_show(struct seq_file *s, void *unused)
{
	struct bng_re_dev *rdev = s->private;

	if (!rdev)
		return -ENODEV;

	seq_puts(s, "=== MPC RoCE Performance Statistics ===\n");
	bng_re_mpc_roce_perf_debugfs_show(rdev, s, 1);

	seq_puts(s, "\n=== MPC RoCE Diagnostic Counters ===\n");
	bng_re_mpc_roce_diag_counters_debugfs_show(rdev, s);

	return 0;
}

static int bng_re_mpc_stats_open(struct inode *inode, struct file *file)
{
	struct bng_re_dev *rdev = inode->i_private;

	return single_open(file, bng_re_mpc_stats_show, rdev);
}

static const struct file_operations bng_re_mpc_stats_ops = {
	.owner		= THIS_MODULE,
	.open		= bng_re_mpc_stats_open,
	.read		= seq_read,
	.llseek		= seq_lseek,
	.release	= single_release,
};

static ssize_t mpc_stats_clear_write(struct file *file, const char __user *buf,
				     size_t count, loff_t *ppos)
{
	struct bng_re_dev *rdev = file->private_data;

	if (!rdev)
		return -ENODEV;

	bng_re_mpc_roce_perf_debugfs_clear(rdev);
	bng_re_mpc_roce_diag_counters_clear(rdev);

	return count;
}

static const struct file_operations mpc_stats_clear_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = mpc_stats_clear_write,
};

void bng_re_debugfs_add_pdev(struct bng_re_dev *rdev)
{
	struct pci_dev *pdev = rdev->aux_dev->pdev;

	rdev->dbg_root =
		debugfs_create_dir(dev_name(&pdev->dev), bng_re_debugfs_root);

	if (IS_ERR_OR_NULL(rdev->dbg_root)) {
		dev_dbg(rdev_to_dev(rdev), "Unable to create debugfs %s",
			dev_name(&pdev->dev));
		return;
	}
}

/*
 * Must run after MPC init succeeds: the handlers only NULL-check MPC state and
 * take no locks, so the files must not be visible while MPC init can still
 * fail and free that state.
 */
void bng_re_debugfs_add_mpc(struct bng_re_dev *rdev)
{
	if (IS_ERR_OR_NULL(rdev->dbg_root))
		return;

	/* Add MPC IRQ info debugfs entry */
	debugfs_create_file("mpc_irq", 0400, rdev->dbg_root,
			    rdev, &bng_re_mpc_irq_info_ops);

	/* Add MPC statistics display */
	debugfs_create_file("mpc_stats", 0400, rdev->dbg_root,
			    rdev, &bng_re_mpc_stats_ops);

	/* Add MPC statistics clear functionality */
	debugfs_create_file("mpc_stats_clear", 0200, rdev->dbg_root,
			    rdev, &mpc_stats_clear_fops);
}

/* Must run after MPC init, which allocates mpc_tune_params */
void bng_re_debugfs_add_mpctune(struct bng_re_dev *rdev)
{
	if (rdev->mpc_roce_creq.mpc_tune_params)
		bng_re_add_mpctune_knobs(rdev);
}

void bng_re_debugfs_rem_pdev(struct bng_re_dev *rdev)
{
	debugfs_remove_recursive(rdev->dbg_root);
	rdev->dbg_root = NULL;
}

void bng_re_register_debugfs(void)
{
	bng_re_debugfs_root = debugfs_create_dir("bng_re", NULL);
}

void bng_re_unregister_debugfs(void)
{
	debugfs_remove(bng_re_debugfs_root);
}
