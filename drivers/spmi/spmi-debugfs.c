// SPDX-License-Identifier: GPL-2.0-only
/*
 * SPMI core DebugFS interface
 *
 * Copyright (C) 2026 Google LLC
 */

#include <linux/ctype.h>
#include <linux/debugfs.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/panic.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spmi.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#include "spmi-internal.h"

/*
 * Raw writes and commands to PMICs can damage hardware and bypass
 * client drivers. Keep them disabled by default.
 */
#undef SPMI_ALLOW_WRITE_DEBUGFS

struct spmi_xfer_ctx {
	struct spmi_controller *ctrl;
	struct mutex lock; /* protects xfer_buf and xfer_len */
	char xfer_buf[64];
	size_t xfer_len;
};

/* Top-level SPMI debugfs directory (/sys/kernel/debug/spmi) */
static struct dentry *spmi_debugfs_root;

static int spmi_calc_read_opcode(u16 addr, size_t len, u8 *opc)
{
	if (len == 0)
		return -EINVAL;

	if (addr <= 0x1f && len == 1)
		*opc = SPMI_CMD_READ;
	else if (addr <= 0xff && len <= 16)
		*opc = SPMI_CMD_EXT_READ;
	else if (len <= 8)
		*opc = SPMI_CMD_EXT_READL;
	else
		return -EINVAL;

	return 0;
}

#ifdef SPMI_ALLOW_WRITE_DEBUGFS
static int spmi_calc_write_opcode(u16 addr, const u8 *data, size_t len, u8 *opc)
{
	if (len == 0)
		return -EINVAL;

	if (addr == 0 && len == 1 && data[0] <= 0x7f)
		*opc = SPMI_CMD_ZERO_WRITE;
	else if (addr <= 0x1f && len == 1)
		*opc = SPMI_CMD_WRITE;
	else if (addr <= 0xff && len <= 16)
		*opc = SPMI_CMD_EXT_WRITE;
	else if (len <= 8)
		*opc = SPMI_CMD_EXT_WRITEL;
	else
		return -EINVAL;

	return 0;
}
#endif

static int spmi_debugfs_name_show(struct seq_file *s, void *data)
{
	struct spmi_controller *ctrl = s->private;
	struct device *parent = ctrl->dev.parent;

	if (!parent)
		return -ENODEV;

	if (dev_of_node(parent))
		seq_printf(s, "%s (%pOF)\n", dev_name(parent), dev_of_node(parent));
	else
		seq_printf(s, "%s\n", dev_name(parent));

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(spmi_debugfs_name);

static int spmi_debugfs_xfer_open(struct inode *inode, struct file *file)
{
	struct spmi_xfer_ctx *ctx;

	ctx = kzalloc_obj(*ctx);
	if (!ctx)
		return -ENOMEM;

	ctx->ctrl = inode->i_private;
	mutex_init(&ctx->lock);
	file->private_data = ctx;

	return 0;
}

static int spmi_debugfs_xfer_release(struct inode *inode, struct file *file)
{
	struct spmi_xfer_ctx *ctx = file->private_data;

	mutex_destroy(&ctx->lock);
	kfree(ctx);

	return 0;
}

static ssize_t spmi_debugfs_xfer_read(struct file *file, char __user *user_buf,
				      size_t count, loff_t *ppos)
{
	struct spmi_xfer_ctx *ctx = file->private_data;
	ssize_t ret;

	mutex_lock(&ctx->lock);
	ret = simple_read_from_buffer(user_buf, count, ppos, ctx->xfer_buf, ctx->xfer_len);
	if (ret > 0 && *ppos >= ctx->xfer_len)
		ctx->xfer_len = 0;
	mutex_unlock(&ctx->lock);

	return ret;
}

static char *spmi_debugfs_next_tok(char **str)
{
	char *tok;

	*str = skip_spaces(*str);
	if (!**str)
		return NULL;

	tok = *str;
	while (**str && !isspace(**str))
		(*str)++;

	if (**str) {
		**str = '\0';
		(*str)++;
	}

	return tok;
}

static ssize_t spmi_debugfs_xfer_write(struct file *file, const char __user *user_buf,
				       size_t count, loff_t *ppos)
{
	struct spmi_xfer_ctx *ctx = file->private_data;
	struct spmi_controller *ctrl = ctx->ctrl;
	unsigned int sid, len;
	char *str, *tok;
	char kbuf[256];
	int ret = 0, i;
	u8 data[16];
	size_t off;
	u8 opcode;
	u16 addr;
	char type;

	if (count == 0 || count >= sizeof(kbuf))
		return -EINVAL;

	if (copy_from_user(kbuf, user_buf, count))
		return -EFAULT;
	kbuf[count] = '\0';

	str = strim(kbuf);
	type = tolower(*str);
	if (type != 'r' && type != 'w' && type != 'c')
		return -EINVAL;
	str = skip_spaces(str + 1);

	tok = spmi_debugfs_next_tok(&str);
	if (!tok || kstrtouint(tok, 0, &sid) || sid >= SPMI_MAX_SLAVE_ID)
		return -EINVAL;

	mutex_lock(&ctx->lock);
	ctx->xfer_len = 0;

	if (type == 'r') {
		tok = spmi_debugfs_next_tok(&str);
		if (!tok || kstrtou16(tok, 16, &addr)) {
			ret = -EINVAL;
			goto out;
		}

		len = 1;
		tok = spmi_debugfs_next_tok(&str);
		if (tok) {
			if (kstrtouint(tok, 0, &len) || len == 0 || len > sizeof(data)) {
				ret = -EINVAL;
				goto out;
			}
			if (spmi_debugfs_next_tok(&str)) {
				ret = -EINVAL;
				goto out;
			}
		}

		if (!ctrl->read_cmd) {
			ret = -EOPNOTSUPP;
			goto out;
		}

		ret = spmi_calc_read_opcode(addr, len, &opcode);
		if (ret)
			goto out;

		ret = spmi_read_cmd(ctrl, opcode, sid, addr, data, len);
		if (!ret) {
			off = scnprintf(ctx->xfer_buf, sizeof(ctx->xfer_buf),
					"0x%04x:", addr);

			for (i = 0; i < len; i++)
				off += scnprintf(ctx->xfer_buf + off, sizeof(ctx->xfer_buf) - off,
						 " %02x", data[i]);
			off += scnprintf(ctx->xfer_buf + off, sizeof(ctx->xfer_buf) - off, "\n");
			ctx->xfer_len = off;
			*ppos = 0;
		}
#ifdef SPMI_ALLOW_WRITE_DEBUGFS
	} else if (type == 'w') {
		unsigned int val;

		tok = spmi_debugfs_next_tok(&str);
		if (!tok || kstrtou16(tok, 16, &addr)) {
			ret = -EINVAL;
			goto out;
		}

		len = 0;
		while ((tok = spmi_debugfs_next_tok(&str)) != NULL) {
			if (len >= sizeof(data) || kstrtouint(tok, 16, &val) || val > 0xff) {
				ret = -EINVAL;
				goto out;
			}
			data[len++] = val;
		}

		if (len == 0) {
			ret = -EINVAL;
			goto out;
		}

		if (!ctrl->write_cmd) {
			ret = -EOPNOTSUPP;
			goto out;
		}

		ret = spmi_calc_write_opcode(addr, data, len, &opcode);
		if (ret)
			goto out;

		add_taint(TAINT_USER, LOCKDEP_STILL_OK);

		ret = spmi_write_cmd(ctrl, opcode, sid, addr, data, len);
	} else if (type == 'c') {
		unsigned int cmd_opc;

		tok = spmi_debugfs_next_tok(&str);
		if (!tok || kstrtouint(tok, 16, &cmd_opc) || cmd_opc > 0xff) {
			ret = -EINVAL;
			goto out;
		}

		if (spmi_debugfs_next_tok(&str)) {
			ret = -EINVAL;
			goto out;
		}

		if (!ctrl->cmd) {
			ret = -EOPNOTSUPP;
			goto out;
		}

		add_taint(TAINT_USER, LOCKDEP_STILL_OK);

		ret = spmi_cmd(ctrl, cmd_opc, sid);
#else
	} else {
		ret = -EOPNOTSUPP;
#endif
	}

out:
	mutex_unlock(&ctx->lock);

	return ret ? ret : count;
}

static const struct file_operations spmi_debugfs_xfer_fops = {
	.open		= spmi_debugfs_xfer_open,
	.release	= spmi_debugfs_xfer_release,
	.read		= spmi_debugfs_xfer_read,
	.write		= spmi_debugfs_xfer_write,
	.llseek		= default_llseek,
};

void spmi_controller_debugfs_init(struct spmi_controller *ctrl)
{
	struct dentry *dentry;
	char name[32];

	if (IS_ERR_OR_NULL(spmi_debugfs_root))
		return;

	snprintf(name, sizeof(name), "spmi-%u", ctrl->nr);
	dentry = debugfs_create_dir(name, spmi_debugfs_root);
	if (IS_ERR_OR_NULL(dentry))
		return;

	debugfs_create_file("name", 0444, dentry, ctrl, &spmi_debugfs_name_fops);
	debugfs_create_file("xfer", 0600, dentry, ctrl, &spmi_debugfs_xfer_fops);

	ctrl->debugfs = dentry;
}

void spmi_controller_debugfs_remove(struct spmi_controller *ctrl)
{
	debugfs_remove(ctrl->debugfs);
	ctrl->debugfs = NULL;
}

void spmi_debugfs_init(void)
{
	if (!spmi_debugfs_root)
		spmi_debugfs_root = debugfs_create_dir("spmi", NULL);
}

void spmi_debugfs_exit(void)
{
	debugfs_remove(spmi_debugfs_root);
	spmi_debugfs_root = NULL;
}
