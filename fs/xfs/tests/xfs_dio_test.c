// SPDX-License-Identifier: GPL-2.0
/* Test-only synchronization for real filesystem DIO selftests. */
#include <linux/debugfs.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/magic.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include "xfs_dio_test.h"

static DEFINE_MUTEX(control_lock);
static DEFINE_SPINLOCK(state_lock);
static DECLARE_WAIT_QUEUE_HEAD(event_wait);
static struct inode *target;
static struct file *target_file;
static unsigned long generation;
static bool opened;
static unsigned long gates, timedout;
static unsigned long hits[XFS_DIO_TEST_NR_EVENTS];
static unsigned long values[XFS_DIO_TEST_NR_EVENTS];

void xfs_dio_test_event(struct inode *inode, enum xfs_dio_test_event event,
		unsigned long value)
{
	bool pause;
	unsigned long current_generation;

	spin_lock(&state_lock);
	if (target != inode) {
		spin_unlock(&state_lock);
		return;
	}
	hits[event]++;
	values[event] = value;
	pause = gates & BIT(event);
	current_generation = generation;
	spin_unlock(&state_lock);
	wake_up_all(&event_wait);
	if (pause && !wait_event_timeout(event_wait,
			READ_ONCE(generation) != current_generation ||
			!(READ_ONCE(gates) & BIT(event)), 10 * HZ)) {
		spin_lock(&state_lock);
		if (generation == current_generation) {
			timedout++;
			gates = 0;
		}
		spin_unlock(&state_lock);
		wake_up_all(&event_wait);
	}
}

static int dio_test_open(struct inode *inode, struct file *file)
{
	int error = 0;

	mutex_lock(&control_lock);
	if (opened)
		error = -EBUSY;
	else
		opened = true;
	mutex_unlock(&control_lock);
	return error;
}

static int dio_test_release(struct inode *inode, struct file *file)
{
	struct file *old;

	mutex_lock(&control_lock);
	spin_lock(&state_lock);
	old = target_file;
	target_file = NULL;
	target = NULL;
	generation++;
	gates = 0;
	spin_unlock(&state_lock);
	wake_up_all(&event_wait);
	if (old)
		fput(old);
	opened = false;
	mutex_unlock(&control_lock);
	return 0;
}

static ssize_t dio_test_read(struct file *file, char __user *buf, size_t len,
		loff_t *ppos)
{
	char result[512];
	unsigned int i, nr;

	spin_lock(&state_lock);
	nr = scnprintf(result, sizeof(result), "%lu %lu\n", gates, timedout);
	for (i = 0; i < XFS_DIO_TEST_NR_EVENTS; i++)
		nr += scnprintf(result + nr, sizeof(result) - nr, "%lu %lu\n",
				hits[i], values[i]);
	spin_unlock(&state_lock);
	return simple_read_from_buffer(buf, len, ppos, result, nr);
}

static ssize_t dio_test_write(struct file *file, const char __user *buf,
		size_t len, loff_t *ppos)
{
	char command[80];
	struct inode *inode;
	unsigned long mask;
	int fd, error = 0;

	if (!len || len >= sizeof(command))
		return -EINVAL;
	if (copy_from_user(command, buf, len))
		return -EFAULT;
	command[len] = 0;
	mutex_lock(&control_lock);
	if (sysfs_streq(command, "release")) {
		spin_lock(&state_lock);
		gates = 0;
		spin_unlock(&state_lock);
		wake_up_all(&event_wait);
		goto out;
	}
	if (sscanf(command, "gate %lu", &mask) == 1) {
		if (mask >= BIT(XFS_DIO_TEST_NR_EVENTS)) {
			error = -EINVAL;
			goto out;
		}
		spin_lock(&state_lock);
		gates = mask;
		spin_unlock(&state_lock);
		wake_up_all(&event_wait);
		goto out;
	}
	if (sscanf(command, "release %lu", &mask) == 1) {
		spin_lock(&state_lock);
		gates &= ~mask;
		spin_unlock(&state_lock);
		wake_up_all(&event_wait);
		goto out;
	}
	if (sscanf(command, "arm %d %lu", &fd, &mask) != 2 ||
	    mask >= BIT(XFS_DIO_TEST_NR_EVENTS)) {
		error = -EINVAL;
		goto out;
	}
	{
		CLASS(fd, f)(fd);

		if (fd_empty(f)) {
			error = -EBADF;
			goto out;
		}
		inode = file_inode(fd_file(f));
		if (inode->i_sb->s_magic != XFS_SUPER_MAGIC || !S_ISREG(inode->i_mode)) {
			error = -EINVAL;
			goto out;
		}
		spin_lock(&state_lock);
		if (target) {
			error = -EBUSY;
		} else {
			target_file = get_file(fd_file(f));
			target = inode;
			generation++;
			gates = mask;
			timedout = 0;
			memset(hits, 0, sizeof(hits));
			memset(values, 0, sizeof(values));
		}
		spin_unlock(&state_lock);
	}
out:
	mutex_unlock(&control_lock);
	return error ? error : len;
}

static const struct file_operations dio_test_fops = {
	.owner = THIS_MODULE,
	.open = dio_test_open,
	.release = dio_test_release,
	.read = dio_test_read,
	.write = dio_test_write,
	.llseek = default_llseek,
};

void xfs_dio_test_init(struct dentry *parent)
{
	debugfs_create_file("dio_test", 0600, parent, NULL, &dio_test_fops);
}
