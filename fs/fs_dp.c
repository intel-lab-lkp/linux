// SPDX-License-Identifier: GPL-2.0
/*
 * BPF struct_ops for file data placement policies.
 *
 * A fs_dp_ops struct_ops program picks the data placement hint of a file.
 * A filesystem looks up a registered policy by name with
 * fs_dp_ops_get() and attaches it to a mount/directory/file.
 *
 * Copyright (C) 2025 Western Digital Corporation or its affiliates.
 */

#include <linux/bpf_verifier.h>
#include <linux/bpf.h>
#include <linux/btf.h>
#include <linux/cleanup.h>
#include <linux/fs.h>
#include <linux/fs_dp.h>
#include <linux/list.h>
#include <linux/slab.h>
#include <linux/spinlock.h>

/* A registered fs_dp_ops. */
struct fs_dp_ops_reg {
	struct list_head	list;
	struct fs_dp_ops	*ops;
	struct bpf_link		*link;
};

static DEFINE_SPINLOCK(fs_dp_ops_lock);
static LIST_HEAD(fs_dp_ops_list);

static int bpf_fs_dp_btf_struct_access(struct bpf_verifier_log *log,
				       const struct bpf_reg_state *reg, int off, int size)
{
	const struct btf_type *t;
	s32 res_type_id;
	const struct btf_type *res_type;

	res_type_id = btf_find_by_name_kind(reg->btf, "fs_dp_file_open_res",
					    BTF_KIND_STRUCT);
	if (res_type_id < 0)
		return -EINVAL;
	res_type = btf_type_by_id(reg->btf, res_type_id);

	t = btf_type_by_id(reg->btf, reg->btf_id);
	if (t != res_type)
		return -EACCES;

	if (off != offsetof(struct fs_dp_file_open_res, i_write_hint) ||
	    size != sizeof_field(struct fs_dp_file_open_res, i_write_hint))
		return -EACCES;

	return SCALAR_VALUE;
}

static const struct bpf_verifier_ops bpf_fs_dp_verifier_ops = {
	.get_func_proto = bpf_base_func_proto,
	.is_valid_access = bpf_tracing_btf_ctx_access,
	.btf_struct_access = bpf_fs_dp_btf_struct_access,
};

static int bpf_fs_dp_init(struct btf *btf)
{
	return 0;
}

static int bpf_fs_dp_check_member(const struct btf_type *t,
				  const struct btf_member *member,
				  const struct bpf_prog *prog)
{
	if (prog->sleepable)
		return -EINVAL;
	return 0;
}

static int bpf_fs_dp_init_member(const struct btf_type *t,
				 const struct btf_member *member, void *kdata,
				 const void *udata)
{
	const struct fs_dp_ops *uops = udata;
	struct fs_dp_ops *ops = kdata;
	u32 moff = __btf_member_bit_offset(t, member) / 8;

	switch (moff) {
	case offsetof(struct fs_dp_ops, name):
		if (bpf_obj_name_cpy(ops->name, uops->name, sizeof(ops->name)) <= 0)
			return -EINVAL;
		return 1;
	}
	return 0;
}

static int bpf_fs_dp_validate(void *kdata)
{
	struct fs_dp_ops *ops = kdata;

	if (!ops->file_open)
		return -EINVAL;
	return 0;
}

static struct fs_dp_ops_reg *fs_dp_ops_find(const char *name)
{
	struct fs_dp_ops_reg *reg;

	lockdep_assert_held(&fs_dp_ops_lock);

	list_for_each_entry(reg, &fs_dp_ops_list, list) {
		if (!strcmp(reg->ops->name, name))
			return reg;
	}
	return NULL;
}

static int bpf_fs_dp_reg(void *kdata, struct bpf_link *link)
{
	struct fs_dp_ops *ops = kdata;
	struct fs_dp_ops_reg *reg;

	reg = kzalloc_obj(*reg, GFP_KERNEL_ACCOUNT);
	if (!reg)
		return -ENOMEM;
	reg->ops = ops;
	reg->link = link;

	guard(spinlock)(&fs_dp_ops_lock);
	if (fs_dp_ops_find(ops->name)) {
		kfree(reg);
		return -EEXIST;
	}
	list_add(&reg->list, &fs_dp_ops_list);
	return 0;
}

static void bpf_fs_dp_unreg(void *kdata, struct bpf_link *link)
{
	struct fs_dp_ops_reg *reg;

	guard(spinlock)(&fs_dp_ops_lock);
	list_for_each_entry(reg, &fs_dp_ops_list, list) {
		if (reg->ops == kdata && reg->link == link) {
			list_del(&reg->list);
			kfree(reg);
			return;
		}
	}
}

/* Look up a registered ops by name and take a reference on it. */
struct fs_dp_ops *fs_dp_ops_get(const char *name)
{
	struct fs_dp_ops_reg *reg;

	guard(spinlock)(&fs_dp_ops_lock);
	reg = fs_dp_ops_find(name);
	if (!reg)
		return NULL;
	if (!bpf_struct_ops_get(reg->ops))
		return NULL;
	return reg->ops;
}
EXPORT_SYMBOL_GPL(fs_dp_ops_get);

void fs_dp_ops_put(struct fs_dp_ops *ops)
{
	bpf_struct_ops_put(ops);
}
EXPORT_SYMBOL_GPL(fs_dp_ops_put);

static int __fs_dp_file_open(const struct file *file, unsigned long parent_ino,
			     const struct file_kattr *fa,
			     struct fs_dp_file_open_res *res)
{
	return 0;
}

static struct fs_dp_ops __bpf_ops_fs_dp_ops = {
	.file_open = __fs_dp_file_open,
};

static struct bpf_struct_ops bpf_fs_dp_ops = {
	.verifier_ops = &bpf_fs_dp_verifier_ops,
	.init = bpf_fs_dp_init,
	.check_member = bpf_fs_dp_check_member,
	.init_member = bpf_fs_dp_init_member,
	.validate = bpf_fs_dp_validate,
	.reg = bpf_fs_dp_reg,
	.unreg = bpf_fs_dp_unreg,
	.name = "fs_dp_ops",
	.cfi_stubs = &__bpf_ops_fs_dp_ops,
	.owner = THIS_MODULE,
};

bool bpf_prog_is_fs_dp_ops(const struct bpf_prog *prog)
{
	return prog->type == BPF_PROG_TYPE_STRUCT_OPS &&
	       prog->aux->st_ops == &bpf_fs_dp_ops;
}

static int __init fs_dp_init(void)
{
	int ret;

	ret = register_bpf_struct_ops(&bpf_fs_dp_ops, fs_dp_ops);
	if (ret)
		pr_err("fs_dp: failed to register struct_ops (%d)\n", ret);
	return ret;
}
late_initcall(fs_dp_init);
