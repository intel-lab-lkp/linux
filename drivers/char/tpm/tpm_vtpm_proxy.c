// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2015, 2016 IBM Corporation
 * Copyright (C) 2016 Intel Corporation
 *
 * Author: Stefan Berger <stefanb@us.ibm.com>
 *
 * Maintained by: <tpmdd-devel@lists.sourceforge.net>
 *
 * Device driver for vTPM (vTPM proxy driver)
 */

#include <linux/types.h>
#include <linux/bitops.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/miscdevice.h>
#include <linux/vtpm_proxy.h>
#include <linux/file.h>
#include <linux/anon_inodes.h>
#include <linux/poll.h>
#include <linux/compat.h>
#include <linux/efi.h>
#include <linux/fs_struct.h>
#include <linux/init_syscalls.h>
#include <linux/major.h>
#include <linux/mount.h>
#include <linux/umh.h>

#include "tpm.h"

enum {
	STATE_OPENED_FLAG,
	STATE_WAIT_RESPONSE_FLAG,
	STATE_REGISTERED_FLAG,
	STATE_DRIVER_COMMAND,		/* sending a driver specific command */
};

struct proxy_dev {
	struct tpm_chip *chip;

	u32 flags;                   /* public API flags */

	wait_queue_head_t wq;

	struct mutex buf_lock;       /* protect buffer and flags */

	unsigned long state;

	size_t req_len;              /* length of queued TPM request */
	size_t resp_len;             /* length of queued TPM response */
	u8 buffer[TPM_BUFSIZE];      /* request/response buffer */

	struct work_struct work;     /* task that retrieves TPM timeouts */
};

/* all supported flags */
#define VTPM_PROXY_FLAGS_ALL  (VTPM_PROXY_FLAG_TPM2)

static struct workqueue_struct *workqueue;

static void vtpm_proxy_delete_device(struct proxy_dev *proxy_dev);

/*
 * Functions related to 'server side'
 */

/**
 * vtpm_proxy_fops_read - Read TPM commands on 'server side'
 *
 * @filp: file pointer
 * @buf: read buffer
 * @count: number of bytes to read
 * @off: offset
 *
 * Return:
 *	Number of bytes read or negative error code
 */
static ssize_t vtpm_proxy_fops_read(struct file *filp, char __user *buf,
				    size_t count, loff_t *off)
{
	struct proxy_dev *proxy_dev = filp->private_data;
	size_t len;
	int sig;

	for (;;) {
		mutex_lock(&proxy_dev->buf_lock);

		if (!test_bit(STATE_OPENED_FLAG, &proxy_dev->state)) {
			mutex_unlock(&proxy_dev->buf_lock);
			return -EPIPE;
		}

		len = proxy_dev->req_len;
		if (len)
			break;

		mutex_unlock(&proxy_dev->buf_lock);
		if (filp->f_flags & O_NONBLOCK)
			return -EAGAIN;

		sig = wait_event_interruptible(proxy_dev->wq,
					       READ_ONCE(proxy_dev->req_len) != 0 ||
					       !test_bit(STATE_OPENED_FLAG, &proxy_dev->state));
		if (sig)
			return -EINTR;
	}

	if (count < len || len > sizeof(proxy_dev->buffer)) {
		mutex_unlock(&proxy_dev->buf_lock);
		pr_debug("Invalid size in recv: count=%zd, req_len=%zd\n",
			 count, len);
		return -EIO;
	}

	if (copy_to_user(buf, proxy_dev->buffer, len)) {
		mutex_unlock(&proxy_dev->buf_lock);
		return -EFAULT;
	}

	memset(proxy_dev->buffer, 0, len);
	WRITE_ONCE(proxy_dev->req_len, 0);
	set_bit(STATE_WAIT_RESPONSE_FLAG, &proxy_dev->state);

	mutex_unlock(&proxy_dev->buf_lock);
	wake_up_interruptible_poll(&proxy_dev->wq, EPOLLOUT | EPOLLWRNORM);

	return len;
}

/**
 * vtpm_proxy_fops_write - Write TPM responses on 'server side'
 *
 * @filp: file pointer
 * @buf: write buffer
 * @count: number of bytes to write
 * @off: offset
 *
 * Return:
 *	Number of bytes read or negative error value
 */
static ssize_t vtpm_proxy_fops_write(struct file *filp, const char __user *buf,
				     size_t count, loff_t *off)
{
	struct proxy_dev *proxy_dev = filp->private_data;

	mutex_lock(&proxy_dev->buf_lock);

	if (!test_bit(STATE_OPENED_FLAG, &proxy_dev->state)) {
		mutex_unlock(&proxy_dev->buf_lock);
		return -EPIPE;
	}

	if (count > sizeof(proxy_dev->buffer) ||
	    !test_bit(STATE_WAIT_RESPONSE_FLAG, &proxy_dev->state)) {
		mutex_unlock(&proxy_dev->buf_lock);
		return -EIO;
	}

	if (!count) {
		mutex_unlock(&proxy_dev->buf_lock);
		return 0;
	}

	if (copy_from_user(proxy_dev->buffer, buf, count)) {
		mutex_unlock(&proxy_dev->buf_lock);
		return -EFAULT;
	}

	clear_bit(STATE_WAIT_RESPONSE_FLAG, &proxy_dev->state);
	WRITE_ONCE(proxy_dev->req_len, 0);
	WRITE_ONCE(proxy_dev->resp_len, count);

	mutex_unlock(&proxy_dev->buf_lock);

	wake_up(&proxy_dev->wq);

	return count;
}

/*
 * vtpm_proxy_fops_poll - Poll status on 'server side'
 *
 * @filp: file pointer
 * @wait: poll table
 *
 * Return: Poll flags
 */
static __poll_t vtpm_proxy_fops_poll(struct file *filp, poll_table *wait)
{
	struct proxy_dev *proxy_dev = filp->private_data;

	poll_wait(filp, &proxy_dev->wq, wait);

	guard(mutex)(&proxy_dev->buf_lock);
	if (!test_bit(STATE_OPENED_FLAG, &proxy_dev->state))
		return EPOLLHUP | EPOLLERR;
	if (proxy_dev->req_len)
		return EPOLLIN | EPOLLRDNORM;
	if (test_bit(STATE_WAIT_RESPONSE_FLAG, &proxy_dev->state))
		return EPOLLOUT | EPOLLWRNORM;

	return 0;
}

/*
 * vtpm_proxy_fops_open - Open vTPM device on 'server side'
 *
 * @filp: file pointer
 *
 * Called when setting up the anonymous file descriptor
 */
static void vtpm_proxy_fops_open(struct file *filp)
{
	struct proxy_dev *proxy_dev = filp->private_data;

	set_bit(STATE_OPENED_FLAG, &proxy_dev->state);
}

/**
 * vtpm_proxy_fops_undo_open - counter-part to vtpm_fops_open
 *       Call to undo vtpm_proxy_fops_open
 *
 *@proxy_dev: tpm proxy device
 */
static void vtpm_proxy_fops_undo_open(struct proxy_dev *proxy_dev)
{
	mutex_lock(&proxy_dev->buf_lock);

	clear_bit(STATE_OPENED_FLAG, &proxy_dev->state);

	mutex_unlock(&proxy_dev->buf_lock);

	/* no more TPM responses -- wake up anyone waiting for them */
	wake_up_all(&proxy_dev->wq);
}

/*
 * vtpm_proxy_fops_release - Close 'server side'
 *
 * @inode: inode
 * @filp: file pointer
 * Return:
 *      Always returns 0.
 */
static int vtpm_proxy_fops_release(struct inode *inode, struct file *filp)
{
	struct proxy_dev *proxy_dev = filp->private_data;

	filp->private_data = NULL;

	vtpm_proxy_delete_device(proxy_dev);

	return 0;
}

static const struct file_operations vtpm_proxy_fops = {
	.owner = THIS_MODULE,
	.read = vtpm_proxy_fops_read,
	.write = vtpm_proxy_fops_write,
	.poll = vtpm_proxy_fops_poll,
	.release = vtpm_proxy_fops_release,
};

/*
 * Functions invoked by the core TPM driver to send TPM commands to
 * 'server side' and receive responses from there.
 */

static int vtpm_proxy_is_driver_command(struct tpm_chip *chip,
					u8 *buf, size_t count)
{
	struct tpm_header *hdr = (struct tpm_header *)buf;

	if (count < sizeof(struct tpm_header))
		return 0;

	if (chip->flags & TPM_CHIP_FLAG_TPM2) {
		switch (be32_to_cpu(hdr->ordinal)) {
		case TPM2_CC_SET_LOCALITY:
			return 1;
		}
	} else {
		switch (be32_to_cpu(hdr->ordinal)) {
		case TPM_ORD_SET_LOCALITY:
			return 1;
		}
	}
	return 0;
}

/*
 * Called when core TPM driver forwards TPM requests to 'server side'.
 *
 * @chip: tpm chip to use
 * @buf: command and response buffer
 * @bufsiz: size of the buffer
 * @count: bytes to send
 *
 * Return:
 *      Number of response bytes or a negative error code.
 */
static int vtpm_proxy_tpm_op_send(struct tpm_chip *chip, u8 *buf, size_t bufsiz,
				  size_t count)
{
	struct proxy_dev *proxy_dev = dev_get_drvdata(&chip->dev);
	const struct tpm_header *header = (const void *)buf;
	unsigned long duration;
	size_t len;

	if (count > sizeof(proxy_dev->buffer)) {
		dev_err(&chip->dev,
			"Invalid size in send: count=%zd, buffer size=%zd\n",
			count, sizeof(proxy_dev->buffer));
		return -EIO;
	}

	if (!test_bit(STATE_DRIVER_COMMAND, &proxy_dev->state) &&
	    vtpm_proxy_is_driver_command(chip, buf, count))
		return -EFAULT;

	duration = tpm_calc_ordinal_duration(chip, be32_to_cpu(header->ordinal));
	scoped_guard(mutex, &proxy_dev->buf_lock) {
		if (!test_bit(STATE_OPENED_FLAG, &proxy_dev->state))
			return -EPIPE;

		WRITE_ONCE(proxy_dev->resp_len, 0);
		memcpy(proxy_dev->buffer, buf, count);
		WRITE_ONCE(proxy_dev->req_len, count);
		clear_bit(STATE_WAIT_RESPONSE_FLAG, &proxy_dev->state);
	}
	wake_up_interruptible(&proxy_dev->wq);

	if (!wait_event_idle_timeout(proxy_dev->wq,
				     READ_ONCE(proxy_dev->resp_len) ||
				     !test_bit(STATE_OPENED_FLAG, &proxy_dev->state),
				     duration))
		return -ETIME;

	guard(mutex)(&proxy_dev->buf_lock);
	len = proxy_dev->resp_len;
	if (!test_bit(STATE_OPENED_FLAG, &proxy_dev->state))
		return len ? -EPIPE : -ECANCELED;
	if (len > bufsiz)
		return -EIO;

	memcpy(buf, proxy_dev->buffer, len);
	WRITE_ONCE(proxy_dev->resp_len, 0);
	return len;
}

static void vtpm_proxy_tpm_op_cancel(struct tpm_chip *chip)
{
	/* not supported */
}

static int vtpm_proxy_request_locality(struct tpm_chip *chip, int locality)
{
	int rc;
	const struct tpm_header *header;
	struct proxy_dev *proxy_dev = dev_get_drvdata(&chip->dev);

	struct tpm_buf *buf __free(kfree) = kzalloc(TPM_BUFSIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	tpm_buf_init(buf, TPM_BUFSIZE);
	if (chip->flags & TPM_CHIP_FLAG_TPM2)
		tpm_buf_reset(buf, TPM2_ST_SESSIONS, TPM2_CC_SET_LOCALITY);
	else
		tpm_buf_reset(buf, TPM_TAG_RQU_COMMAND, TPM_ORD_SET_LOCALITY);

	tpm_buf_append_u8(buf, locality);

	set_bit(STATE_DRIVER_COMMAND, &proxy_dev->state);

	rc = tpm_transmit_cmd(chip, buf, 0, "attempting to set locality");

	clear_bit(STATE_DRIVER_COMMAND, &proxy_dev->state);

	if (rc < 0)
		return rc;

	header = (const struct tpm_header *)buf->data;
	rc = be32_to_cpu(header->return_code);
	if (rc)
		locality = -1;

	return locality;
}

static const struct tpm_class_ops vtpm_proxy_tpm_ops = {
	.flags = TPM_OPS_AUTO_STARTUP,
	.send = vtpm_proxy_tpm_op_send,
	.cancel = vtpm_proxy_tpm_op_cancel,
	.request_locality = vtpm_proxy_request_locality,
};

/*
 * Code related to the startup of the TPM 2 and startup of TPM 1.2 +
 * retrieval of timeouts and durations.
 */

static void vtpm_proxy_work(struct work_struct *work)
{
	struct proxy_dev *proxy_dev = container_of(work, struct proxy_dev,
						   work);
	int rc;

	rc = tpm_chip_register(proxy_dev->chip);
	if (rc)
		vtpm_proxy_fops_undo_open(proxy_dev);
	else
		set_bit(STATE_REGISTERED_FLAG, &proxy_dev->state);
}

/*
 * Code related to creation and deletion of device pairs
 */
static struct proxy_dev *vtpm_proxy_create_proxy_dev(void)
{
	struct proxy_dev *proxy_dev;
	struct tpm_chip *chip;
	int err;

	proxy_dev = kzalloc_obj(*proxy_dev);
	if (proxy_dev == NULL)
		return ERR_PTR(-ENOMEM);

	init_waitqueue_head(&proxy_dev->wq);
	mutex_init(&proxy_dev->buf_lock);
	INIT_WORK(&proxy_dev->work, vtpm_proxy_work);

	chip = tpm_chip_alloc(NULL, &vtpm_proxy_tpm_ops);
	if (IS_ERR(chip)) {
		err = PTR_ERR(chip);
		goto err_proxy_dev_free;
	}
	chip->flags |= TPM_CHIP_FLAG_SYNC;
	dev_set_drvdata(&chip->dev, proxy_dev);

	proxy_dev->chip = chip;

	return proxy_dev;

err_proxy_dev_free:
	kfree(proxy_dev);

	return ERR_PTR(err);
}

/*
 * Undo what has been done in vtpm_create_proxy_dev
 */
static inline void vtpm_proxy_delete_proxy_dev(struct proxy_dev *proxy_dev)
{
	put_device(&proxy_dev->chip->dev); /* frees chip */
	kfree(proxy_dev);
}

/*
 * Create a /dev/tpm%d and 'server side' file descriptor pair
 *
 * Return:
 *      Returns file pointer on success, an error value otherwise
 */
static struct file *vtpm_proxy_create_device(
				 struct vtpm_proxy_new_dev *vtpm_new_dev)
{
	struct proxy_dev *proxy_dev;
	int rc, fd;
	struct file *file;

	if (vtpm_new_dev->flags & ~VTPM_PROXY_FLAGS_ALL)
		return ERR_PTR(-EOPNOTSUPP);

	proxy_dev = vtpm_proxy_create_proxy_dev();
	if (IS_ERR(proxy_dev))
		return ERR_CAST(proxy_dev);

	proxy_dev->flags = vtpm_new_dev->flags;

	/* setup an anonymous file for the server-side */
	fd = get_unused_fd_flags(O_RDWR);
	if (fd < 0) {
		rc = fd;
		goto err_delete_proxy_dev;
	}

	file = anon_inode_getfile("[vtpms]", &vtpm_proxy_fops, proxy_dev,
				  O_RDWR);
	if (IS_ERR(file)) {
		rc = PTR_ERR(file);
		goto err_put_unused_fd;
	}

	/* from now on we can unwind with put_unused_fd() + fput() */
	/* simulate an open() on the server side */
	vtpm_proxy_fops_open(file);

	if (proxy_dev->flags & VTPM_PROXY_FLAG_TPM2)
		proxy_dev->chip->flags |= TPM_CHIP_FLAG_TPM2;

	vtpm_new_dev->fd = fd;
	vtpm_new_dev->major = MAJOR(proxy_dev->chip->dev.devt);
	vtpm_new_dev->minor = MINOR(proxy_dev->chip->dev.devt);
	vtpm_new_dev->tpm_num = proxy_dev->chip->dev_num;

	return file;

err_put_unused_fd:
	put_unused_fd(fd);

err_delete_proxy_dev:
	vtpm_proxy_delete_proxy_dev(proxy_dev);

	return ERR_PTR(rc);
}

/*
 * Counter part to vtpm_create_device.
 */
static void vtpm_proxy_delete_device(struct proxy_dev *proxy_dev)
{
	/*
	 * Wake up anyone waiting for a response before waiting for
	 * tpm_chip_register() to finish or taking chip->ops_sem for write
	 * in tpm_chip_unregister().
	 */
	vtpm_proxy_fops_undo_open(proxy_dev);
	cancel_work_sync(&proxy_dev->work);

	if (test_bit(STATE_REGISTERED_FLAG, &proxy_dev->state))
		tpm_chip_unregister(proxy_dev->chip);

	vtpm_proxy_delete_proxy_dev(proxy_dev);
}

/*
 * Code related to the control device /dev/vtpmx
 */

/**
 * vtpmx_ioc_new_dev - handler for the %VTPM_PROXY_IOC_NEW_DEV ioctl
 * @file:	/dev/vtpmx
 * @ioctl:	the ioctl number
 * @arg:	pointer to the struct vtpmx_proxy_new_dev
 *
 * Creates an anonymous file that is used by the process acting as a TPM to
 * communicate with the client processes. The function will also add a new TPM
 * device through which data is proxied to this TPM acting process. The caller
 * will be provided with a file descriptor to communicate with the clients and
 * major and minor numbers for the TPM device.
 */
static long vtpmx_ioc_new_dev(struct file *file, unsigned int ioctl,
			      unsigned long arg)
{
	void __user *argp = (void __user *)arg;
	struct vtpm_proxy_new_dev __user *vtpm_new_dev_p;
	struct vtpm_proxy_new_dev vtpm_new_dev;
	struct proxy_dev *proxy_dev;
	struct file *vtpm_file;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	vtpm_new_dev_p = argp;

	if (copy_from_user(&vtpm_new_dev, vtpm_new_dev_p,
			   sizeof(vtpm_new_dev)))
		return -EFAULT;

	vtpm_file = vtpm_proxy_create_device(&vtpm_new_dev);
	if (IS_ERR(vtpm_file))
		return PTR_ERR(vtpm_file);

	if (copy_to_user(vtpm_new_dev_p, &vtpm_new_dev,
			 sizeof(vtpm_new_dev))) {
		put_unused_fd(vtpm_new_dev.fd);
		fput(vtpm_file);
		return -EFAULT;
	}

	proxy_dev = vtpm_file->private_data;
	queue_work(workqueue, &proxy_dev->work);
	fd_install(vtpm_new_dev.fd, vtpm_file);
	return 0;
}

/*
 * vtpmx_fops_ioctl: ioctl on /dev/vtpmx
 *
 * Return:
 *      Returns 0 on success, a negative error code otherwise.
 */
static long vtpmx_fops_ioctl(struct file *f, unsigned int ioctl,
			     unsigned long arg)
{
	switch (ioctl) {
	case VTPM_PROXY_IOC_NEW_DEV:
		return vtpmx_ioc_new_dev(f, ioctl, arg);
	default:
		return -ENOIOCTLCMD;
	}
}

static const struct file_operations vtpmx_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = vtpmx_fops_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
	.llseek = noop_llseek,
};

static struct miscdevice vtpmx_miscdev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "vtpmx",
	.fops = &vtpmx_fops,
};

#ifdef CONFIG_TCG_VTPM_PROXY_EFI
struct vtpm_proxy_helper {
	struct file *server;
	struct pid *pid;
	struct delayed_work timeout;
};

static int __init vtpm_proxy_prepare_root(const char *path)
{
	const struct linux_efi_vtpm *table = __va(efi_vtpm.base);
	struct file_system_type *type;
	struct path root;
	struct file *file;
	loff_t pos = 0;
	ssize_t len;
	int rc;

	type = get_fs_type("ramfs");
	if (!type)
		return -ENODEV;
	root.mnt = vfs_kern_mount(type, SB_KERNMOUNT, "ramfs", NULL);
	put_filesystem(type);
	if (IS_ERR(root.mnt))
		return PTR_ERR(root.mnt);
	root.dentry = root.mnt->mnt_root;
	set_fs_root(current->fs, &root);
	set_fs_pwd(current->fs, &root);
	mntput(root.mnt);

	rc = init_mkdir("/dev", 0755);
	if (rc)
		return rc;
	rc = init_mknod("/dev/null", S_IFCHR | 0666,
			new_encode_dev(MKDEV(MEM_MAJOR, 3)));
	if (rc)
		return rc;

	file = filp_open(path, O_WRONLY | O_CREAT | O_EXCL, 0500);
	if (IS_ERR(file))
		return PTR_ERR(file);
	len = kernel_write(file, table->data, efi_vtpm.size, &pos);
	/* Drop write access before kernel_execve() opens the executable. */
	__fput_sync(file);
	if (len < 0)
		return len;
	return len == efi_vtpm.size ? 0 : -EIO;
}

static int __init vtpm_proxy_init_helper(struct subprocess_info *info,
					 struct cred *cred)
{
	struct vtpm_proxy_new_dev dev = { .flags = VTPM_PROXY_FLAG_TPM2 };
	struct vtpm_proxy_helper *helper = info->data;
	struct file *file;
	int rc;

	rc = vtpm_proxy_prepare_root(info->path);
	if (rc)
		return rc;

	file = vtpm_proxy_create_device(&dev);
	if (IS_ERR(file))
		return PTR_ERR(file);
	if (dev.fd || dev.tpm_num) {
		put_unused_fd(dev.fd);
		fput(file);
		return -EBUSY;
	}

	/* Pin the proxy until registration finishes even if the helper exits. */
	helper->server = get_file(file);
	fd_install(dev.fd, file);
	cred->cap_bset = CAP_EMPTY_SET;
	cred->cap_inheritable = CAP_EMPTY_SET;
	helper->pid = get_task_pid(current, PIDTYPE_PID);
	return 0;
}

static void __init vtpm_proxy_timeout(struct work_struct *work)
{
	struct vtpm_proxy_helper *helper = container_of(to_delayed_work(work),
						       struct vtpm_proxy_helper, timeout);

	vtpm_proxy_fops_undo_open(helper->server->private_data);
}

static int __init vtpm_proxy_register_efi_chip(struct vtpm_proxy_helper *helper)
{
	struct proxy_dev *proxy_dev = helper->server->private_data;
	struct tpm_chip *chip = proxy_dev->chip;
	bool timed_out;
	int rc;

	INIT_DELAYED_WORK_ONSTACK(&helper->timeout, vtpm_proxy_timeout);
	schedule_delayed_work(&helper->timeout, 10 * HZ);
	rc = tpm_chip_register(chip);
	timed_out = !cancel_delayed_work_sync(&helper->timeout);
	destroy_delayed_work_on_stack(&helper->timeout);
	if (!rc && !timed_out && chip->nr_allocated_banks) {
		set_bit(STATE_REGISTERED_FLAG, &proxy_dev->state);
		dev_info(&chip->dev, "Registered EFI vTPM emulator\n");
		return 0;
	}

	vtpm_proxy_fops_undo_open(proxy_dev);
	if (!rc)
		tpm_chip_unregister(chip);
	kill_pid(helper->pid, SIGKILL, 1);
	if (timed_out)
		return -ETIMEDOUT;
	return rc ?: -ENODEV;
}

static int __init vtpm_proxy_start_helper(struct vtpm_proxy_helper *helper)
{
	static char *argv[] __initdata = { "/vtpm", NULL };
	struct subprocess_info *info;

	info = call_usermodehelper_setup(argv[0], argv, NULL, GFP_KERNEL,
					 vtpm_proxy_init_helper, NULL, helper);
	if (!info)
		return -ENOMEM;
	return call_usermodehelper_exec(info, UMH_WAIT_EXEC);
}
#endif

static int __init vtpm_module_init(void)
{
	int rc;

	workqueue = create_workqueue("tpm-vtpm");
	if (!workqueue) {
		pr_err("couldn't create workqueue\n");
		rc = -ENOMEM;
		goto out;
	}

	rc = misc_register(&vtpmx_miscdev);
	if (rc) {
		pr_err("couldn't create vtpmx device\n");
		destroy_workqueue(workqueue);
	}
out:
#ifdef CONFIG_TCG_VTPM_PROXY_EFI
	if (efi_vtpm.size) {
		struct linux_efi_vtpm *table = __va(efi_vtpm.base);
		size_t len = PAGE_ALIGN(struct_size(table, data, efi_vtpm.size));
		struct vtpm_proxy_helper helper = {};
		int err = rc ?: vtpm_proxy_start_helper(&helper);

		/* UMH_WAIT_EXEC has finished copying the executable to ramfs. */
		free_reserved_area(table, (void *)table + len, -1, "vTPM");
		if (!err)
			err = vtpm_proxy_register_efi_chip(&helper);
		if (err)
			pr_err("Cannot start EFI vTPM emulator: %d\n", err);
		if (helper.server)
			fput(helper.server);
		put_pid(helper.pid);
	}
#endif

	return rc;
}

static void __exit vtpm_module_exit(void)
{
	destroy_workqueue(workqueue);
	misc_deregister(&vtpmx_miscdev);
}

module_init(vtpm_module_init);
module_exit(vtpm_module_exit);

MODULE_AUTHOR("Stefan Berger <stefanb@us.ibm.com>");
MODULE_DESCRIPTION("vTPM Driver");
MODULE_VERSION("0.1");
MODULE_LICENSE("GPL");
