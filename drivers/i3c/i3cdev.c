// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2020 Synopsys, Inc. and/or its affiliates.
 * Copyright (c) 2026 Google LLC
 *
 * Author: Vitor Soares <soares@synopsys.com>
 * Author: Sam Agazaryan <samagazaryan@google.com>
 */

#include <linux/bits.h>
#include <linux/cdev.h>
#include <linux/cleanup.h>
#include <linux/container_of.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/i3c/device.h>
#include <linux/idr.h>
#include <linux/init.h>
#include <linux/ioctl.h>
#include <linux/kdev_t.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/overflow.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/sprintf.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/uaccess.h>
#include <linux/util_macros.h>

#include <uapi/linux/i3c/i3cdev.h>

/* DCR assigned to OCP Secure Firmware Recovery targets (OCP spec 8.4) */
#define I3C_DCR_OCP_RECOVERY	0xbd

/* Transfer modes that I3C_IOC_XFER accepts */
#define I3CDEV_XFER_MODES	(BIT(I3C_SDR) | BIT(I3C_HDR_DDR) | \
				 BIT(I3C_HDR_TSP) | BIT(I3C_HDR_TSL))

/* Limits on one I3C_IOC_XFER call, reported by I3C_IOC_GET_CAPS */
#define I3CDEV_MAX_XFERS	64
#define I3CDEV_MAX_TOTAL_LEN	SZ_64K

#define I3C_MINORS		(MINORMASK + 1)

struct i3cdev_data {
	struct i3c_device *i3c;
	struct device dev;
	struct cdev cdev;
	struct mutex xfer_lock; /* serializes transfers against remove() */
	int id;
};

static DEFINE_IDA(i3cdev_ida);
static dev_t i3cdev_number;

static char *i3cdev_devnode(const struct device *dev, umode_t *mode)
{
	return kasprintf(GFP_KERNEL, "bus/i3c/%s", dev_name(dev));
}

static const struct class i3cdev_class = {
	.name = "i3cdev",
	.devnode = i3cdev_devnode,
};

/*
 * Reject SDR transfers longer than the target and its controller can handle
 * in one transfer. The target is not required to accept writes longer than
 * its maximum write length (MWL), it never sends more than its maximum read
 * length (MRL), and the controller cannot move more than its buffers hold.
 * A limit of 0 means neither side reported one.
 */
static int i3cdev_check_len(struct i3c_device *i3c,
			    const struct i3c_xfer *xfers, unsigned int nxfers)
{
	u16 max_read = i3c_device_get_max_read_xfer_bytes(i3c);
	u16 max_write = i3c_device_get_max_write_xfer_bytes(i3c);
	unsigned int i;

	for (i = 0; i < nxfers; i++) {
		u16 limit = xfers[i].rnw ? max_read : max_write;

		if (limit && xfers[i].len > limit)
			return -EMSGSIZE;
	}

	return 0;
}

static int i3cdev_do_xfers(struct i3cdev_data *i3cdev, struct i3c_xfer *xfers,
			   unsigned int nxfers, enum i3c_xfer_mode mode)
{
	int ret;

	guard(mutex)(&i3cdev->xfer_lock);

	if (!i3cdev->i3c)
		return -ENODEV;

	if (mode == I3C_SDR) {
		ret = i3cdev_check_len(i3cdev->i3c, xfers, nxfers);
		if (ret)
			return ret;
	}

	return i3c_device_do_xfers(i3cdev->i3c, xfers, nxfers, mode);
}

static ssize_t
i3cdev_read(struct file *file, char __user *buf, size_t count, loff_t *f_pos)
{
	struct i3cdev_data *i3cdev = file->private_data;
	struct i3c_xfer xfer = {
		.rnw = true,
	};
	u16 max_len;
	int ret;

	if (!count)
		return 0;

	/*
	 * read() may return fewer bytes than requested, so rather than fail a
	 * read longer than the target and controller allow, ask for no more
	 * than that, and size the buffer to match.
	 */
	scoped_guard(mutex, &i3cdev->xfer_lock) {
		if (!i3cdev->i3c)
			return -ENODEV;

		max_len = i3c_device_get_max_read_xfer_bytes(i3cdev->i3c);
	}

	count = min_t(size_t, count, max_len ?: type_max(xfer.len));

	char *tmp __free(kfree) = kzalloc(count, GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;

	xfer.data.in = tmp;

	scoped_guard(mutex, &i3cdev->xfer_lock) {
		if (!i3cdev->i3c)
			return -ENODEV;

		/* The limit shrinks if the target rejoins with a smaller one */
		max_len = i3c_device_get_max_read_xfer_bytes(i3cdev->i3c);
		xfer.len = min_t(size_t, count, max_len ?: count);
		ret = i3c_device_do_xfers(i3cdev->i3c, &xfer, 1, I3C_SDR);
	}
	if (ret)
		return ret;

	if (copy_to_user(buf, tmp, xfer.actual_len))
		return -EFAULT;

	return xfer.actual_len;
}

static ssize_t
i3cdev_write(struct file *file, const char __user *buf, size_t count,
	     loff_t *f_pos)
{
	struct i3cdev_data *i3cdev = file->private_data;
	struct i3c_xfer xfer = {
		.rnw = false,
	};
	int ret;

	if (!count)
		return 0;

	/* A shortened write would deliver a truncated message to the target */
	if (count > type_max(xfer.len))
		return -EMSGSIZE;

	xfer.len = count;

	void *tmp __free(kfree) = memdup_user(buf, count);
	if (IS_ERR(tmp))
		return PTR_ERR(tmp);

	xfer.data.out = tmp;

	ret = i3cdev_do_xfers(i3cdev, &xfer, 1, I3C_SDR);
	if (ret)
		return ret;

	return count;
}

static bool i3cdev_xfer_is_read(const struct i3c_ioc_xfer *xfer)
{
	if (xfer->mode == I3C_SDR)
		return xfer->direction == I3C_DEV_DIR_READ;

	return xfer->cmd & I3C_HDR_CMD_RNW;
}

static void i3cdev_free_bufs(u8 **bufs, unsigned int n)
{
	while (n--)
		kfree(bufs[n]);
}

/* Validate the transfers passed by userspace before allocating anything */
static int i3cdev_check_xfers(const struct i3c_ioc_xfer *xfers,
			      unsigned int nxfers)
{
	enum i3c_xfer_mode mode = xfers[0].mode;
	unsigned int i, total_len = 0;

	switch (mode) {
	case I3C_SDR:
	case I3C_HDR_DDR:
	case I3C_HDR_TSP:
	case I3C_HDR_TSL:
		break;
	default:
		return -EINVAL;
	}

	for (i = 0; i < nxfers; i++) {
		const struct i3c_ioc_xfer *xfer = &xfers[i];

		if (xfer->mode != mode || !xfer->len ||
		    memchr_inv(xfer->pad, 0, sizeof(xfer->pad)) ||
		    (mode == I3C_SDR && xfer->direction != I3C_DEV_DIR_WRITE &&
		     xfer->direction != I3C_DEV_DIR_READ))
			return -EINVAL;

		total_len += xfer->len;
	}

	if (total_len > I3CDEV_MAX_TOTAL_LEN)
		return -EMSGSIZE;

	return 0;
}

/*
 * Set up the kernel transfers and their buffers. On error, the buffers
 * allocated so far are freed.
 */
static int i3cdev_prep_xfers(const struct i3c_ioc_xfer *xfers,
			     struct i3c_xfer *k_xfers, u8 **bufs,
			     unsigned int nxfers)
{
	unsigned int i;
	int ret;

	for (i = 0; i < nxfers; i++) {
		const struct i3c_ioc_xfer *xfer = &xfers[i];

		if (i3cdev_xfer_is_read(xfer)) {
			bufs[i] = kzalloc(xfer->len, GFP_KERNEL);
			if (!bufs[i]) {
				ret = -ENOMEM;
				goto err_free_bufs;
			}
			k_xfers[i].data.in = bufs[i];
		} else {
			bufs[i] = memdup_user(u64_to_user_ptr(xfer->data),
					      xfer->len);
			if (IS_ERR(bufs[i])) {
				ret = PTR_ERR(bufs[i]);
				goto err_free_bufs;
			}
			k_xfers[i].data.out = bufs[i];
		}

		/* direction (SDR) and cmd (HDR) share the same byte */
		k_xfers[i].cmd = xfer->cmd;
		k_xfers[i].len = xfer->len;
	}

	return 0;

err_free_bufs:
	i3cdev_free_bufs(bufs, i);
	return ret;
}

static int i3cdev_ioc_xfer(struct i3cdev_data *i3cdev, unsigned int cmd,
			   struct i3c_ioc_xfer __user *u_xfers)
{
	unsigned int nxfers, i;
	u8 **bufs;
	int ret;

	if (_IOC_SIZE(cmd) % sizeof(*u_xfers))
		return -EINVAL;

	nxfers = _IOC_SIZE(cmd) / sizeof(*u_xfers);
	if (!nxfers || nxfers > I3CDEV_MAX_XFERS)
		return -EINVAL;

	struct i3c_ioc_xfer *xfers __free(kfree) =
		memdup_user(u_xfers, nxfers * sizeof(*u_xfers));
	if (IS_ERR(xfers))
		return PTR_ERR(xfers);

	ret = i3cdev_check_xfers(xfers, nxfers);
	if (ret)
		return ret;

	/* Allocate the kernel transfers and their buffer pointers together */
	struct i3c_xfer *k_xfers __free(kfree) =
		kcalloc(nxfers, sizeof(*k_xfers) + sizeof(*bufs), GFP_KERNEL);
	if (!k_xfers)
		return -ENOMEM;

	bufs = (u8 **)(k_xfers + nxfers);

	ret = i3cdev_prep_xfers(xfers, k_xfers, bufs, nxfers);
	if (ret)
		return ret;

	ret = i3cdev_do_xfers(i3cdev, k_xfers, nxfers, xfers[0].mode);
	if (!ret) {
		for (i = 0; i < nxfers; i++) {
			if (!i3cdev_xfer_is_read(&xfers[i]))
				continue;

			if (copy_to_user(u64_to_user_ptr(xfers[i].data),
					 bufs[i], k_xfers[i].actual_len) ||
			    put_user(k_xfers[i].actual_len,
				     &u_xfers[i].actual_len)) {
				ret = -EFAULT;
				break;
			}
		}
	}

	i3cdev_free_bufs(bufs, nxfers);
	return ret;
}

static int i3cdev_ioc_get_caps(struct i3cdev_data *i3cdev,
			       struct i3c_ioc_caps __user *ucaps)
{
	struct i3c_ioc_caps caps = {
		.features = I3C_CAP_XFER,
		.max_xfers = I3CDEV_MAX_XFERS,
		.max_total_len = I3CDEV_MAX_TOTAL_LEN,
	};
	u32 usize, modes;

	if (get_user(usize, &ucaps->size))
		return -EFAULT;

	if (usize < I3C_IOC_CAPS_SIZE_VER0)
		return -EINVAL;

	if (usize > PAGE_SIZE)
		return -E2BIG;

	scoped_guard(mutex, &i3cdev->xfer_lock) {
		struct i3c_device *i3c = i3cdev->i3c;

		if (!i3c)
			return -ENODEV;

		modes = i3c_device_get_supported_xfer_mode(i3c);
		caps.max_write_len = i3c_device_get_max_write_xfer_bytes(i3c);
		caps.max_read_len = i3c_device_get_max_read_xfer_bytes(i3c);
	}

	caps.xfer_modes = modes & I3CDEV_XFER_MODES;
	caps.size = min_t(u32, usize, sizeof(caps));

	return copy_struct_to_user(ucaps, usize, &caps, sizeof(caps), NULL);
}

static long
i3cdev_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct i3cdev_data *i3cdev = file->private_data;
	void __user *uarg = (void __user *)arg;

	/*
	 * Match on the command number and ignore the size encoded in the
	 * command: I3C_IOC_XFER(N) encodes the number of transfers there, and
	 * a newer struct i3c_ioc_caps may be larger, with its size field
	 * saying how much to fill in.
	 */
	if (_IOC_TYPE(cmd) != I3C_DEV_IOC_MAGIC ||
	    _IOC_DIR(cmd) != (_IOC_READ | _IOC_WRITE))
		return -ENOTTY;

	if (_IOC_NR(cmd) == _IOC_NR(I3C_IOC_GET_CAPS))
		return i3cdev_ioc_get_caps(i3cdev, uarg);

	if (_IOC_NR(cmd) == _IOC_NR(I3C_IOC_XFER(0)))
		return i3cdev_ioc_xfer(i3cdev, cmd, uarg);

	return -ENOTTY;
}

static int i3cdev_open(struct inode *inode, struct file *file)
{
	file->private_data = container_of(inode->i_cdev, struct i3cdev_data,
					  cdev);

	/* Transfers have no file position, so refuse pread() and pwrite() */
	return stream_open(inode, file);
}

static const struct file_operations i3cdev_fops = {
	.owner		= THIS_MODULE,
	.read		= i3cdev_read,
	.write		= i3cdev_write,
	.unlocked_ioctl	= i3cdev_ioctl,
	.compat_ioctl	= compat_ptr_ioctl,
	.open		= i3cdev_open,
};

static void i3cdev_dev_release(struct device *dev)
{
	struct i3cdev_data *i3cdev = container_of(dev, struct i3cdev_data, dev);

	ida_free(&i3cdev_ida, i3cdev->id);
	kfree(i3cdev);
}

static int i3cdev_probe(struct i3c_device *i3c)
{
	struct device *parent = i3cdev_to_dev(i3c);
	struct i3cdev_data *i3cdev;
	int ret;

	i3cdev = kzalloc_obj(*i3cdev, GFP_KERNEL);
	if (!i3cdev)
		return -ENOMEM;

	ret = ida_alloc_max(&i3cdev_ida, MINORMASK, GFP_KERNEL);
	if (ret < 0) {
		kfree(i3cdev);
		return ret;
	}

	i3cdev->id = ret;
	i3cdev->i3c = i3c;
	mutex_init(&i3cdev->xfer_lock);
	cdev_init(&i3cdev->cdev, &i3cdev_fops);
	i3cdev->cdev.owner = THIS_MODULE;

	device_initialize(&i3cdev->dev);
	i3cdev->dev.devt = MKDEV(MAJOR(i3cdev_number), i3cdev->id);
	i3cdev->dev.class = &i3cdev_class;
	i3cdev->dev.parent = parent;
	i3cdev->dev.release = i3cdev_dev_release;

	ret = dev_set_name(&i3cdev->dev, "%s", dev_name(parent));
	if (ret)
		goto err_put_dev;

	ret = cdev_device_add(&i3cdev->cdev, &i3cdev->dev);
	if (ret) {
		/*
		 * The cdev may have become visible, and been opened, before
		 * cdev_device_add() failed. Make further calls fail, as
		 * remove() does.
		 */
		mutex_lock(&i3cdev->xfer_lock);
		i3cdev->i3c = NULL;
		mutex_unlock(&i3cdev->xfer_lock);
		goto err_put_dev;
	}

	i3cdev_set_drvdata(i3c, i3cdev);

	return 0;

err_put_dev:
	put_device(&i3cdev->dev);
	return ret;
}

static void i3cdev_remove(struct i3c_device *i3c)
{
	struct i3cdev_data *i3cdev = i3cdev_get_drvdata(i3c);

	/* Wait for any ongoing transfer, then make new ones fail */
	scoped_guard(mutex, &i3cdev->xfer_lock)
		i3cdev->i3c = NULL;

	cdev_device_del(&i3cdev->cdev, &i3cdev->dev);
	put_device(&i3cdev->dev);
}

static const struct i3c_device_id i3cdev_ids[] = {
	I3C_CLASS(I3C_DCR_OCP_RECOVERY, NULL),
	{ }
};
MODULE_DEVICE_TABLE(i3c, i3cdev_ids);

static struct i3c_driver i3cdev_driver = {
	.driver = {
		.name = "i3cdev",
	},
	.probe = i3cdev_probe,
	.remove = i3cdev_remove,
	.id_table = i3cdev_ids,
};

static int __init i3cdev_init(void)
{
	int ret;

	ret = alloc_chrdev_region(&i3cdev_number, 0, I3C_MINORS, "i3c");
	if (ret)
		return ret;

	ret = class_register(&i3cdev_class);
	if (ret)
		goto err_unreg_chrdev;

	ret = i3c_driver_register(&i3cdev_driver);
	if (ret)
		goto err_unreg_class;

	return 0;

err_unreg_class:
	class_unregister(&i3cdev_class);
err_unreg_chrdev:
	unregister_chrdev_region(i3cdev_number, I3C_MINORS);
	return ret;
}

static void __exit i3cdev_exit(void)
{
	i3c_driver_unregister(&i3cdev_driver);
	class_unregister(&i3cdev_class);
	unregister_chrdev_region(i3cdev_number, I3C_MINORS);
}

MODULE_AUTHOR("Vitor Soares <soares@synopsys.com>");
MODULE_AUTHOR("Sam Agazaryan <samagazaryan@google.com>");
MODULE_DESCRIPTION("I3C /dev entries driver");
MODULE_LICENSE("GPL");

module_init(i3cdev_init);
module_exit(i3cdev_exit);
