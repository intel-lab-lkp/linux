// SPDX-License-Identifier: GPL-2.0-only

#include <linux/errno.h>
#include <linux/init.h>
#include <linux/kobject.h>
#include <linux/sysfs.h>
#include "luo_internal.h"

static const char * const luo_incoming_state_names[] = {
	[LUO_INCOMING_NONE]		= "none",
	[LUO_INCOMING_PENDING]		= "pending",
	[LUO_INCOMING_DESERIALIZED]	= "deserialized",
	[LUO_INCOMING_FAILED]		= "failed",
};

static ssize_t state_show(struct kobject *kobj, struct kobj_attribute *attr,
			  char *buf)
{
	enum luo_incoming_state state = READ_ONCE(luo_incoming.state);

	return sysfs_emit(buf, "%s\n", luo_incoming_state_names[state]);
}
static struct kobj_attribute state_attr = __ATTR_RO(state);

static struct attribute *incoming_attrs[] = {
	&state_attr.attr,
	NULL
};

static const struct attribute_group incoming_group = {
	.attrs	= incoming_attrs,
};

static const struct attribute_group *incoming_groups[] = {
	&incoming_group,
	NULL
};

int __init luo_sysfs_init(void)
{
	struct kobject *luo_kobj, *incoming_kobj;
	int err;

	luo_kobj = kobject_create_and_add("liveupdate", kernel_kobj);
	if (!luo_kobj)
		return -ENOMEM;

	incoming_kobj = kobject_create_and_add("incoming", luo_kobj);
	if (!incoming_kobj) {
		err = -ENOMEM;
		goto err_put_luo;
	}

	err = sysfs_create_groups(incoming_kobj, incoming_groups);
	if (err)
		goto err_put_incoming;

	return 0;

err_put_incoming:
	kobject_put(incoming_kobj);
err_put_luo:
	kobject_put(luo_kobj);
	return err;
}
