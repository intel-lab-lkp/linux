// SPDX-License-Identifier: GPL-2.0-only

#include <linux/atomic.h>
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

static ssize_t liveupdate_num_show(struct kobject *kobj,
				   struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%llu\n", luo_liveupdate_num());
}
static struct kobj_attribute liveupdate_num_attr = __ATTR_RO(liveupdate_num);

static struct attribute *incoming_attrs[] = {
	&state_attr.attr,
	&liveupdate_num_attr.attr,
	NULL
};

static const struct attribute_group incoming_group = {
	.attrs	= incoming_attrs,
};

static ssize_t sessions_count_show(struct kobject *kobj,
				   struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%llu\n", luo_incoming.sessions.count);
}
static struct kobj_attribute sessions_count_attr =
	__ATTR(count, 0444, sessions_count_show, NULL);

static struct attribute *incoming_sessions_attrs[] = {
	&sessions_count_attr.attr,
	NULL
};

static const struct attribute_group incoming_sessions_group = {
	.name	= "sessions",
	.attrs	= incoming_sessions_attrs,
};

static ssize_t files_count_show(struct kobject *kobj,
				struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%llu\n", luo_incoming.files.count);
}
static struct kobj_attribute files_count_attr =
	__ATTR(count, 0444, files_count_show, NULL);

#define LUO_INCOMING_FILES_COUNTER(_name)				\
static ssize_t files_##_name##_show(struct kobject *kobj,		\
				    struct kobj_attribute *attr,	\
				    char *buf)				\
{									\
	long val = atomic_long_read(&luo_incoming.files._name);		\
									\
	return sysfs_emit(buf, "%ld\n", val);				\
}									\
static struct kobj_attribute files_##_name##_attr =			\
	__ATTR(_name, 0444, files_##_name##_show, NULL)

LUO_INCOMING_FILES_COUNTER(retrieved);
LUO_INCOMING_FILES_COUNTER(failed);
LUO_INCOMING_FILES_COUNTER(dropped);

static struct attribute *incoming_files_attrs[] = {
	&files_count_attr.attr,
	&files_retrieved_attr.attr,
	&files_failed_attr.attr,
	&files_dropped_attr.attr,
	NULL
};

static const struct attribute_group incoming_files_group = {
	.name	= "files",
	.attrs	= incoming_files_attrs,
};

static const struct attribute_group *incoming_groups[] = {
	&incoming_group,
	&incoming_sessions_group,
	&incoming_files_group,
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
