// SPDX-License-Identifier: GPL-2.0
/*
 * LIO backstore that hands block commands to a userspace server through
 * io_uring commands.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/module.h>
#include <linux/parser.h>
#include <linux/slab.h>
#include <target/target_core_base.h>
#include <target/target_core_backend.h>

#define TCMUR_VERSION		"1.0"
#define TCMUR_MAX_IO_SIZE	(4U << 20)
#define TCMUR_DEF_BLOCK_SIZE	512

struct tcmur_dev {
	struct se_device	se_dev;

	u64			dev_size;
	u32			block_size;
};

static struct tcmur_dev *TCMUR_DEV(struct se_device *dev)
{
	return container_of(dev, struct tcmur_dev, se_dev);
}

static sense_reason_t tcmur_execute_rw(struct se_cmd *se_cmd,
				       struct scatterlist *sgl, u32 sgl_nents,
				       enum dma_data_direction dir)
{
	/* Fail the commands until a server can pick them up */
	return TCM_LOGICAL_UNIT_COMMUNICATION_FAILURE;
}

static void tcmur_dev_call_rcu(struct rcu_head *p)
{
	struct se_device *dev = container_of(p, struct se_device, rcu_head);

	kfree(TCMUR_DEV(dev));
}

static int tcmur_attach_hba(struct se_hba *hba, u32 host_id)
{
	return 0;
}

static void tcmur_detach_hba(struct se_hba *hba)
{
}

static struct se_device *tcmur_alloc_device(struct se_hba *hba,
					    const char *name)
{
	struct tcmur_dev *udev;

	udev = kzalloc_obj(*udev);
	if (!udev)
		return NULL;

	udev->block_size = TCMUR_DEF_BLOCK_SIZE;

	return &udev->se_dev;
}

static int tcmur_configure_device(struct se_device *dev)
{
	struct tcmur_dev *udev = TCMUR_DEV(dev);

	if (!udev->dev_size || (udev->dev_size & (udev->block_size - 1))) {
		pr_err("dev_size must be a multiple of the block size\n");
		return -EINVAL;
	}

	dev->dev_attrib.hw_block_size = udev->block_size;
	dev->dev_attrib.hw_max_sectors = TCMUR_MAX_IO_SIZE / udev->block_size;
	dev->dev_attrib.is_nonrot = 1;

	return 0;
}

static void tcmur_destroy_device(struct se_device *dev)
{
}

static void tcmur_free_device(struct se_device *dev)
{
	call_rcu(&dev->rcu_head, tcmur_dev_call_rcu);
}

enum {
	Opt_dev_size, Opt_block_size, Opt_err,
};

static const match_table_t tcmur_tokens = {
	{ Opt_dev_size,		"dev_size=%s" },
	{ Opt_block_size,	"block_size=%u" },
	{ Opt_err,		NULL }
};

static ssize_t tcmur_set_configfs_dev_params(struct se_device *dev,
					     const char *page, ssize_t count)
{
	struct tcmur_dev *udev = TCMUR_DEV(dev);
	substring_t args[MAX_OPT_ARGS];
	char *orig, *ptr, *opts;
	int ret = 0, token, val;
	u64 size;

	if (target_dev_configured(dev))
		return -EBUSY;

	opts = kstrdup(page, GFP_KERNEL);
	if (!opts)
		return -ENOMEM;
	orig = opts;

	while (!ret && (ptr = strsep(&opts, ",\n")) != NULL) {
		if (!*ptr)
			continue;

		token = match_token(ptr, tcmur_tokens, args);
		if (token == Opt_dev_size) {
			ret = match_u64(&args[0], &size);
			if (!ret)
				udev->dev_size = size;
			continue;
		}
		if (token == Opt_err || match_int(&args[0], &val) || val < 0) {
			ret = -EINVAL;
			break;
		}

		switch (token) {
		case Opt_block_size:
			if (val < 512 || val > PAGE_SIZE || !is_power_of_2(val))
				ret = -EINVAL;
			else
				udev->block_size = val;
			break;
		}
	}

	kfree(orig);
	return ret ? ret : count;
}

static ssize_t tcmur_show_configfs_dev_params(struct se_device *dev, char *b)
{
	struct tcmur_dev *udev = TCMUR_DEV(dev);
	ssize_t bl = 0;

	bl += sprintf(b + bl, "Size: %llu Block size: %u", udev->dev_size,
		      udev->block_size);
	bl += sprintf(b + bl, "\n");
	return bl;
}

static sector_t tcmur_get_blocks(struct se_device *dev)
{
	struct tcmur_dev *udev = TCMUR_DEV(dev);

	return div_u64(udev->dev_size, dev->dev_attrib.block_size) - 1;
}

static struct exec_cmd_ops tcmur_exec_cmd_ops = {
	.execute_rw		= tcmur_execute_rw,
};

static sense_reason_t tcmur_parse_cdb(struct se_cmd *se_cmd)
{
	return sbc_parse_cdb(se_cmd, &tcmur_exec_cmd_ops);
}

static const struct target_backend_ops tcmur_ops = {
	.name			= "uring",
	.inquiry_prod		= "URING",
	.inquiry_rev		= TCMUR_VERSION,
	.owner			= THIS_MODULE,
	.attach_hba		= tcmur_attach_hba,
	.detach_hba		= tcmur_detach_hba,
	.alloc_device		= tcmur_alloc_device,
	.configure_device	= tcmur_configure_device,
	.destroy_device		= tcmur_destroy_device,
	.free_device		= tcmur_free_device,
	.parse_cdb		= tcmur_parse_cdb,
	.set_configfs_dev_params = tcmur_set_configfs_dev_params,
	.show_configfs_dev_params = tcmur_show_configfs_dev_params,
	.get_device_type	= sbc_get_device_type,
	.get_blocks		= tcmur_get_blocks,
	.tb_dev_attrib_attrs	= sbc_attrib_attrs,
};

static int __init tcmur_module_init(void)
{
	return transport_backend_register(&tcmur_ops);
}

static void __exit tcmur_module_exit(void)
{
	target_backend_unregister(&tcmur_ops);
	/* Wait for the devices that tcmur_free_device() frees with RCU */
	rcu_barrier();
}

module_init(tcmur_module_init);
module_exit(tcmur_module_exit);

MODULE_DESCRIPTION("TCM io_uring subsystem plugin");
MODULE_AUTHOR("Qiliang Yuan <qiliang.yuan@linux.dev>");
MODULE_LICENSE("GPL");
