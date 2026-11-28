// SPDX-License-Identifier: GPL-2.0-only
/*
 * kho_sysfs.c - kexec handover sysfs interfaces
 */

#include <linux/init.h>
#include <linux/kobject.h>
#include <linux/sysfs.h>
#include "kexec_handover_internal.h"

static const char * const kho_incoming_state_names[] = {
	[KHO_INCOMING_NONE]	= "none",
	[KHO_INCOMING_REVIVED]	= "revived",
	[KHO_INCOMING_FAILED]	= "failed",
};

static ssize_t state_show(struct kobject *kobj, struct kobj_attribute *attr,
			  char *buf)
{
	return sysfs_emit(buf, "%s\n", kho_incoming_state_names[kho_in_state()]);
}
static struct kobj_attribute state_attr = __ATTR_RO(state);

static ssize_t preserved_size_show(struct kobject *kobj,
				   struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%llu\n", kho_in_preserved_size());
}
static struct kobj_attribute preserved_size_attr = __ATTR_RO(preserved_size);

static ssize_t restored_size_show(struct kobject *kobj,
				  struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%llu\n", kho_in_restored_size());
}
static struct kobj_attribute restored_size_attr = __ATTR_RO(restored_size);

static struct attribute *incoming_attrs[] = {
	&state_attr.attr,
	&preserved_size_attr.attr,
	&restored_size_attr.attr,
	NULL
};

static const struct attribute_group incoming_group = {
	.name	= "incoming",
	.attrs	= incoming_attrs,
};

/*
 * Set up separately from kho_init(), because kho_init() returns early
 * when KHO is disabled, and a rejected handover still needs to be
 * reported then.
 */
static int __init kho_sysfs_init(void)
{
	struct kobject *kho_kobj;
	int err;

	kho_kobj = kobject_create_and_add("kho", kernel_kobj);
	if (!kho_kobj)
		return -ENOMEM;

	err = sysfs_create_group(kho_kobj, &incoming_group);
	if (err)
		kobject_put(kho_kobj);

	return err;
}
late_initcall(kho_sysfs_init);
