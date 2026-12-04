// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Lenovo TLMI configuration WMI Data Block driver.
 *
 * Main controller for the tlmi-* suite of drivers.
 * Provides ability to set and save BIOS settings.
 *
 * This driver supports the "Common WMI" approach implemented on
 * Thinkpad, ThinkStation & ThinkCenter from 2027 onwards.
 */

#include <linux/component.h>
#include <linux/device.h>
#include <linux/dev_printk.h>
#include <linux/err.h>
#include <linux/firmware_attributes.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/mutex_types.h>
#include <linux/stddef.h>
#include <linux/string_helpers.h>
#include <linux/types.h>
#include <linux/wmi.h>
#include "think-lmi.h"
#include "wmi-helpers.h"

#define TLMI_CONFIG_GUID "816E5C9E-3E99-4385-AA5A-7353E14B781B"

/* Method IDS for configuration GUID */
#define SET_ID          1
#define SAVE_ID         2
#define SET_PLATFORM_ID 7
#define SET_FUNCTION_ID 8

static DEFINE_MUTEX(tlmi_config_lock);

/* ---- Helper functions---- */

static ssize_t common_type_show(char *possible_values, char *buf)
{
	if (possible_values) {
		/* Figure out what setting type is as BIOS does not return this */
		if (strchr(possible_values, ';'))
			return sysfs_emit(buf, "enumeration\n");
	}
	/* Anything else is going to be a string */
	return sysfs_emit(buf, "string\n");
}

static ssize_t common_current_value_store(char *name, const char *buf, int wmi_id,
					  struct think_lmi *td)
{
	char *new_setting __free(kfree) = NULL;
	char *wmidata __free(kfree) = NULL;
	size_t namelen, valuelen, siglen;
	struct wmi_buffer wmibuf;
	char *start;
	int ix = 0;

	/* If a save has been done then a reboot is needed */
	if (td->reboot_required)
		return -EPERM;

	/* Strip out CR if one is present */
	new_setting = kstrdup_and_replace(buf, '\n', '\0', GFP_KERNEL);
	if (!new_setting)
		return -ENOMEM;

	guard(mutex)(&td->tlmi_auth_lock);

	/* Calculate and alloc buffer for command string */
	namelen = struct_size_t(struct wmi_string, chars, strlen(name) + 1);
	valuelen = struct_size_t(struct wmi_string, chars, strlen(new_setting) + 1);
	if (td->pwd_admin && td->pwd_admin->signature)
		siglen = struct_size_t(struct wmi_string, chars,
				       strlen(td->pwd_admin->signature) + 1);
	else
		siglen = struct_size_t(struct wmi_string, chars, 1 + 1);
	wmibuf.length = namelen + valuelen + siglen;
	wmidata = kzalloc(wmibuf.length, GFP_KERNEL);
	wmibuf.data = wmidata;
	if (!wmibuf.data)
		return -ENOMEM;

	/* build argument buffer from inputs */
	start = wmibuf.data;
	ix = tlmi_populate_string_buffer(start, namelen, name);
	if (ix < 0)
		return ix;

	start += ix;
	ix = tlmi_populate_string_buffer(start, valuelen, new_setting);
	if (ix < 0)
		return ix;
	start += ix;
	if (td->pwd_admin && td->pwd_admin->signature)
		ix = tlmi_populate_string_buffer(start, siglen,
						 td->pwd_admin->signature);
	else
		ix = tlmi_populate_string_buffer(start, siglen, "\0");
	if (ix < 0)
		return ix;

	return tlmi_request(td->config_wdev, 0, wmi_id, &wmibuf);
}

/* ---- Function settings sysfs ---- */
static inline struct tlmi_function_setting *to_tlmi_function_setting(struct kobject *kobj)
{
	return container_of(kobj, struct tlmi_function_setting, kobj);
}

static ssize_t function_display_name_show(struct kobject *kobj, struct kobj_attribute *f,
					  char *buf)
{
	struct tlmi_function_setting *setting = to_tlmi_function_setting(kobj);

	return sysfs_emit(buf, "%s\n", setting->name);
}

static ssize_t function_current_value_show(struct kobject *kobj, struct kobj_attribute *f,
					   char *buf)
{
	struct tlmi_function_setting *setting = to_tlmi_function_setting(kobj);

	guard(mutex)(&tlmi_config_lock);

	if (!setting->current_value)
		return sysfs_emit(buf, "unknown\n");
	return sysfs_emit(buf, "%s\n", setting->current_value);
}

static ssize_t function_possible_values_show(struct kobject *kobj, struct kobj_attribute *f,
					     char *buf)
{
	struct tlmi_function_setting *setting = to_tlmi_function_setting(kobj);

	return sysfs_emit(buf, "%s\n", setting->possible_values);
}

static ssize_t function_type_show(struct kobject *kobj, struct kobj_attribute *attr,
				  char *buf)
{
	struct tlmi_function_setting *setting = to_tlmi_function_setting(kobj);

	return common_type_show(setting->possible_values, buf);
}

static ssize_t function_method_show(struct kobject *kobj, struct kobj_attribute *f,
				    char *buf)
{
	return sysfs_emit(buf, "function\n");
}

static ssize_t function_current_value_store(struct kobject *kobj,
					    struct kobj_attribute *f,
					    const char *buf, size_t count)
{
	struct tlmi_function_setting *setting = to_tlmi_function_setting(kobj);
	struct think_lmi *td = dev_get_drvdata(&setting->wdev->dev);
	int ret;

	guard(mutex)(&tlmi_config_lock);

	ret = common_current_value_store(setting->name, buf, SET_FUNCTION_ID, td);
	if (!ret) {
		char *s;

		/* Update setting so read back shows correctly */
		s = kstrdup_and_replace(buf, '\n', '\0', GFP_KERNEL);
		kfree(setting->current_value);
		/* if kstrdup fails, we'll handle it in the show */
		setting->current_value = s;
		return count;
	}
	return ret;
}

static struct kobj_attribute function_display_name = __ATTR(display_name, 0444,
							    function_display_name_show, NULL);

static struct kobj_attribute function_possible_values = __ATTR(possible_values, 0444,
							       function_possible_values_show,
							       NULL);

static struct kobj_attribute function_current_val = __ATTR(current_value, 0600,
							   function_current_value_show,
							   function_current_value_store);
static struct kobj_attribute function_type = __ATTR(type, 0444, function_type_show, NULL);
static struct kobj_attribute function_method = __ATTR(method, 0444,
						      function_method_show, NULL);

static struct attribute *tlmi_function[] = {
	&function_display_name.attr,
	&function_current_val.attr,
	&function_possible_values.attr,
	&function_type.attr,
	&function_method.attr,
	NULL
};

static const struct attribute_group tlmi_function_group = {
	.attrs = tlmi_function,
};
__ATTRIBUTE_GROUPS(tlmi_function);

static void tlmi_function_setting_release(struct kobject *kobj)
{
	struct tlmi_function_setting *setting = to_tlmi_function_setting(kobj);

	tlmi_function_release_setting(setting);
}

static const struct kobj_type tlmi_function_setting_ktype = {
	.release        = &tlmi_function_setting_release,
	.sysfs_ops	= &kobj_sysfs_ops,
	.default_groups = tlmi_function_groups,
};

/* ---- Platform settings sysfs ---- */
static inline struct tlmi_platform_setting *to_tlmi_platform_setting(struct kobject *kobj)
{
	return container_of(kobj, struct tlmi_platform_setting, kobj);
}

static ssize_t platform_display_name_show(struct kobject *kobj, struct kobj_attribute *p,
					  char *buf)
{
	struct tlmi_platform_setting *setting = to_tlmi_platform_setting(kobj);

	return sysfs_emit(buf, "%s\n", setting->display_name);
}

static ssize_t platform_current_value_show(struct kobject *kobj, struct kobj_attribute *p,
					   char *buf)
{
	struct tlmi_platform_setting *setting = to_tlmi_platform_setting(kobj);

	guard(mutex)(&tlmi_config_lock);

	if (!setting->current_value)
		return sysfs_emit(buf, "unknown\n");
	return sysfs_emit(buf, "%s\n", setting->current_value);
}

static ssize_t platform_possible_values_show(struct kobject *kobj, struct kobj_attribute *p,
					     char *buf)
{
	struct tlmi_platform_setting *setting = to_tlmi_platform_setting(kobj);

	return sysfs_emit(buf, "%s\n", setting->possible_values);
}

static ssize_t platform_type_show(struct kobject *kobj, struct kobj_attribute *attr,
				  char *buf)
{
	struct tlmi_platform_setting *setting = to_tlmi_platform_setting(kobj);

	return common_type_show(setting->possible_values, buf);
}

static ssize_t platform_onreboot_show(struct kobject *kobj, struct kobj_attribute *p,
				      char *buf)
{
	struct tlmi_platform_setting *setting = to_tlmi_platform_setting(kobj);

	return sysfs_emit(buf, "%d\n", setting->on_reboot);
}

static ssize_t platform_method_show(struct kobject *kobj, struct kobj_attribute *f,
				    char *buf)
{
	return sysfs_emit(buf, "platform\n");
}

static ssize_t platform_current_value_store(struct kobject *kobj,
					    struct kobj_attribute *p,
					    const char *buf, size_t count)
{
	struct tlmi_platform_setting *setting = to_tlmi_platform_setting(kobj);
	struct think_lmi *td = dev_get_drvdata(&setting->wdev->dev);
	int ret;

	guard(mutex)(&tlmi_config_lock);

	ret = common_current_value_store(setting->name, buf, SET_PLATFORM_ID, td);
	if (!ret) {
		char *s;

		td->save_required = true;
		/* Update setting so read back shows correctly */
		s = kstrdup_and_replace(buf, '\n', '\0', GFP_KERNEL);
		kfree(setting->current_value);
		/* if kstrdup fails, we'll handle it in the show */
		setting->current_value = s;
		return count;
	}
	return ret;
}

static struct kobj_attribute platform_display_name = __ATTR(display_name, 0444,
							    platform_display_name_show, NULL);

static struct kobj_attribute platform_possible_values = __ATTR(possible_values, 0444,
							       platform_possible_values_show,
							       NULL);

static struct kobj_attribute platform_current_val = __ATTR(current_value, 0600,
							   platform_current_value_show,
							   platform_current_value_store);
static struct kobj_attribute platform_type = __ATTR(type, 0444, platform_type_show, NULL);
static struct kobj_attribute platform_onreboot = __ATTR(onreboot, 0444, platform_onreboot_show,
							NULL);
static struct kobj_attribute platform_method = __ATTR(method, 0444,
						      platform_method_show, NULL);

static struct attribute *tlmi_platform[] = {
	&platform_display_name.attr,
	&platform_current_val.attr,
	&platform_possible_values.attr,
	&platform_type.attr,
	&platform_onreboot.attr,
	&platform_method.attr,
	NULL
};

static const struct attribute_group tlmi_platform_group = {
	.attrs = tlmi_platform,
};
__ATTRIBUTE_GROUPS(tlmi_platform);

static void tlmi_platform_setting_release(struct kobject *kobj)
{
	struct tlmi_platform_setting *setting = to_tlmi_platform_setting(kobj);

	tlmi_platform_release_setting(setting);
}

static const struct kobj_type tlmi_platform_setting_ktype = {
	.release        = &tlmi_platform_setting_release,
	.sysfs_ops	= &kobj_sysfs_ops,
	.default_groups = tlmi_platform_groups,
};

/* ---- Attribute sysfs ---- */
static inline struct tlmi_attr_setting *to_tlmi_attr_setting(struct kobject *kobj)
{
	return container_of(kobj, struct tlmi_attr_setting, kobj);
}

static ssize_t display_name_show(struct kobject *kobj, struct kobj_attribute *attr,
				 char *buf)
{
	struct tlmi_attr_setting *setting = to_tlmi_attr_setting(kobj);

	return sysfs_emit(buf, "%s\n", setting->display_name);
}

static ssize_t current_value_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct tlmi_attr_setting *setting = to_tlmi_attr_setting(kobj);

	guard(mutex)(&tlmi_config_lock);

	if (!setting->current_value)
		return sysfs_emit(buf, "unknown\n");
	return sysfs_emit(buf, "%s\n", setting->current_value);
}

static ssize_t possible_values_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct tlmi_attr_setting *setting = to_tlmi_attr_setting(kobj);

	return sysfs_emit(buf, "%s\n", setting->possible_values);
}

static ssize_t type_show(struct kobject *kobj, struct kobj_attribute *attr,
			 char *buf)
{
	struct tlmi_attr_setting *setting = to_tlmi_attr_setting(kobj);

	return common_type_show(setting->possible_values, buf);
}

static ssize_t method_show(struct kobject *kobj, struct kobj_attribute *f,
			   char *buf)
{
	return sysfs_emit(buf, "setting\n");
}

static ssize_t current_value_store(struct kobject *kobj,
				   struct kobj_attribute *attr,
				   const char *buf, size_t count)
{
	struct tlmi_attr_setting *setting = to_tlmi_attr_setting(kobj);
	struct think_lmi *td = dev_get_drvdata(&setting->wdev->dev);
	int ret;

	guard(mutex)(&tlmi_config_lock);

	ret = common_current_value_store(setting->name, buf, SET_ID, td);
	if (!ret) {
		char *s;

		td->save_required = true;
		/* Update setting so read back shows correctly */
		s = kstrdup_and_replace(buf, '\n', '\0', GFP_KERNEL);
		kfree(setting->current_value);
		/* if kstrdup fails, we'll handle it in the show */
		setting->current_value = s;
		return count;
	}
	return ret;
}

static struct kobj_attribute attr_display_name = __ATTR_RO(display_name);

static struct kobj_attribute attr_possible_values = __ATTR_RO(possible_values);

static struct kobj_attribute attr_current_val = __ATTR_RW_MODE(current_value, 0600);

static struct kobj_attribute attr_type = __ATTR_RO(type);
static struct kobj_attribute attr_method = __ATTR_RO(method);

static struct attribute *tlmi_attrs[] = {
	&attr_display_name.attr,
	&attr_current_val.attr,
	&attr_possible_values.attr,
	&attr_type.attr,
	&attr_method.attr,
	NULL
};

static const struct attribute_group tlmi_attr_group = {
	.attrs = tlmi_attrs,
};
__ATTRIBUTE_GROUPS(tlmi_attr);

static void tlmi_attr_setting_release(struct kobject *kobj)
{
	struct tlmi_attr_setting *setting = to_tlmi_attr_setting(kobj);

	tlmi_attr_release_setting(setting);
}

static const struct kobj_type tlmi_attr_setting_ktype = {
	.release        = &tlmi_attr_setting_release,
	.sysfs_ops	= &kobj_sysfs_ops,
	.default_groups = tlmi_attr_groups,
};

/* ---- sysfs entries --------------------------------------------------------- */
static ssize_t pending_reboot_show(struct kobject *kobj, struct kobj_attribute *attr,
				   char *buf)
{
	struct think_lmi *td = dev_get_drvdata(kobj_to_dev(kobj->parent));

	return sysfs_emit(buf, "%d\n", td->pending_changes);
}

static struct kobj_attribute pending_reboot = __ATTR_RO(pending_reboot);

static ssize_t save_settings_show(struct kobject *kobj, struct kobj_attribute *attr,
				  char *buf)
{
	struct think_lmi *td = dev_get_drvdata(kobj_to_dev(kobj->parent));

	return sysfs_emit(buf, "%d\n", td->save_required);
}

static ssize_t save_settings_store(struct kobject *kobj, struct kobj_attribute *attr,
				   const char *buf, size_t count)
{
	struct think_lmi *td = dev_get_drvdata(kobj_to_dev(kobj->parent));
	struct tlmi_pwd_setting *pwd_admin = td->pwd_admin;
	char *wmidata __free(kfree) = NULL;
	struct wmi_buffer wmibuf;
	size_t siglen;
	int ret = 0;

	/* save command triggered by writing 'save' */
	if (!sysfs_streq(buf, "save"))
		return -EINVAL;

	/* Use lock in case multiple WMI operations needed */
	guard(mutex)(&tlmi_config_lock);

	/* Check there is actually something to save */
	if (!td->save_required)
		return -ENOENT;

	guard(mutex)(&td->tlmi_auth_lock);

	/* Authorisation (if needed) is done just before save */
	ret = tlmi_auth_authenticate_user(td);
	/* Ignore most errors. We might be in deployment mode */
	if (ret == -ENOMEM)
		return ret;

	if (td->pwd_admin && td->pwd_admin->save_signature)
		siglen = struct_size_t(struct wmi_string, chars,
				       strlen(td->pwd_admin->save_signature) + 1);
	else
		siglen = struct_size_t(struct wmi_string, chars, 1 + 1);
	wmibuf.length = siglen;
	wmidata = kzalloc(wmibuf.length, GFP_KERNEL);
	wmibuf.data = wmidata;
	if (!wmibuf.data)
		return -ENOMEM;

	if (pwd_admin && pwd_admin->save_signature)
		ret = tlmi_populate_string_buffer(wmibuf.data, wmibuf.length,
						  pwd_admin->save_signature);
	else
		ret = tlmi_populate_string_buffer(wmibuf.data, siglen, "\0");
	if (ret < 0)
		return ret;

	ret = tlmi_request(td->config_wdev, 0, SAVE_ID, &wmibuf);
	if (ret < 0)
		return ret;

	td->save_required = false;
	td->reboot_required = true;

	if (!td->pending_changes) {
		td->pending_changes = true;
		/* let userland know it may need to check reboot pending again */
		kobject_uevent(&td->class_dev->kobj, KOBJ_CHANGE);
	}
	return count;
}

static struct kobj_attribute save_settings = __ATTR_RW(save_settings);

static void tlmi_config_sysfs_release(struct think_lmi *td)
{
	struct kobject *pos, *n;

	if (!td->attribute_kset)
		return;

	sysfs_remove_file(&td->attribute_kset->kobj, &pending_reboot.attr);
	sysfs_remove_file(&td->attribute_kset->kobj, &save_settings.attr);

	list_for_each_entry_safe(pos, n, &td->attribute_kset->list, entry)
		kobject_put(pos);

	kset_unregister(td->attribute_kset);
	td->attribute_kset = NULL;
}

static int tlmi_validate_setting_name(struct kset *attribute_kset, char *name)
{
	struct kobject *duplicate;

	if (!strcmp(name, ""))
		return -EINVAL;
	if (!strcmp(name, "Reserved"))
		return -EINVAL;

	duplicate = kset_find_obj(attribute_kset, name);
	if (duplicate) {
		/* kset_find_obj() returns a reference */
		kobject_put(duplicate);
		return -EBUSY;
	}

	return 0;
}

static int tlmi_config_sysfs_init(struct think_lmi *td)
{
	struct tlmi_attr_setting *attr, *na;
	struct tlmi_platform_setting *p, *np;
	struct tlmi_function_setting *f, *nf;
	int ret;

	/* Create sysfs entries */
	td->attribute_kset = kset_create_and_add("attributes", NULL,
						 &td->class_dev->kobj);
	if (!td->attribute_kset)
		return -ENOMEM;

	list_for_each_entry_safe(attr, na, &td->settings, node) {
		/* check for duplicate or reserved values */
		if (tlmi_validate_setting_name(td->attribute_kset,
					       attr->name) < 0)
			continue;

		/* Build attribute */
		attr->kobj.kset = td->attribute_kset;
		ret = kobject_init_and_add(&attr->kobj, &tlmi_attr_setting_ktype,
					   NULL, "%s", attr->name);
		if (ret) {
			kobject_put(&attr->kobj);
			goto out;
		}
	}

	if (td->platform_settings_support) {
		list_for_each_entry_safe(p, np, &td->platform_settings, node) {
			/* check for duplicate or reserved values */
			if (tlmi_validate_setting_name(td->attribute_kset,
						       p->name) < 0)
				continue;

			/* Build platform setting */
			p->kobj.kset = td->attribute_kset;
			ret = kobject_init_and_add(&p->kobj, &tlmi_platform_setting_ktype,
						   NULL, "%s", p->name);
			if (ret) {
				kobject_put(&p->kobj);
				goto out;
			}
		}
	}

	if (td->function_settings_support) {
		list_for_each_entry_safe(f, nf, &td->function_settings, node) {
			/* check for duplicate or reserved values */
			if (tlmi_validate_setting_name(td->attribute_kset,
						       f->name) < 0)
				continue;

			/* Build function setting */
			f->kobj.kset = td->attribute_kset;
			ret = kobject_init_and_add(&f->kobj, &tlmi_function_setting_ktype,
						   NULL, "%s", f->name);
			if (ret) {
				kobject_put(&f->kobj);
				goto out;
			}
		}
	}

	ret = sysfs_create_file(&td->attribute_kset->kobj, &pending_reboot.attr);
	if (ret)
		goto out;

	ret = sysfs_create_file(&td->attribute_kset->kobj, &save_settings.attr);

out:
	if (ret) /* Clean up if any failures */
		tlmi_config_sysfs_release(td);
	return ret;
}

static int tlmi_config_bind(struct device *dev)
{
	struct think_lmi *td = dev_get_drvdata(dev);
	int ret;

	/* Triggers the bind callbacks for registered sub-components */
	ret = component_bind_all(dev, td);
	if (ret)
		return ret;
	/* Create sysfs entries */
	ret = tlmi_config_sysfs_init(td);
	if (ret)
		component_unbind_all(dev, td);

	return ret;
}

static void tlmi_config_unbind(struct device *dev)
{
	struct think_lmi *td = dev_get_drvdata(dev);

	tlmi_config_sysfs_release(td);
	component_unbind_all(dev, td);
}

static const struct component_master_ops aggregate_ops = {
	.bind   = tlmi_config_bind,
	.unbind = tlmi_config_unbind,
};

static int tlmi_config_probe(struct wmi_device *wdev, const void *context)
{
	struct component_match *match = NULL;
	guid_t tlmi_attr_guid, tlmi_authdata_guid, tlmi_auth_guid;
	guid_t tlmi_platform_guid;
	guid_t tlmi_function_guid;
	struct think_lmi *td;
	int ret;

	guid_parse(TLMI_ATTRIBUTE_GUID, &tlmi_attr_guid);
	guid_parse(TLMI_AUTHENTICATION_DATA_GUID, &tlmi_authdata_guid);
	guid_parse(TLMI_AUTHENTICATION_GUID, &tlmi_auth_guid);
	guid_parse(TLMI_PLATFORM_GUID, &tlmi_platform_guid);
	guid_parse(TLMI_FUNCTION_GUID, &tlmi_function_guid);

	/* At minimum need to support BIOS and authentication settings */
	if (!wmidev_exists(&tlmi_attr_guid) ||
	    !wmidev_exists(&tlmi_authdata_guid) ||
	    !wmidev_exists(&tlmi_auth_guid))
		return -EOPNOTSUPP;

	td = devm_kzalloc(&wdev->dev, sizeof(struct think_lmi), GFP_KERNEL);
	if (!td)
		return -ENOMEM;

	td->config_wdev = wdev;
	dev_set_drvdata(&wdev->dev, td);

	td->class_dev = device_create(&firmware_attributes_class, NULL, MKDEV(0, 0),
				      NULL, "%s", "tlmi");
	if (IS_ERR(td->class_dev))
		return PTR_ERR(td->class_dev);
	dev_set_drvdata(td->class_dev, td);

	/* Register the other components */
	tlmi_attr_match_add(&wdev->dev, &match);
	tlmi_authdata_match_add(&wdev->dev, &match);
	tlmi_auth_match_add(&wdev->dev, &match);
	if (wmidev_exists(&tlmi_platform_guid))
		tlmi_platform_match_add(&wdev->dev, &match);
	if (wmidev_exists(&tlmi_function_guid))
		tlmi_function_match_add(&wdev->dev, &match);

	ret = component_master_add_with_match(&wdev->dev, &aggregate_ops, match);
	if (ret)
		device_unregister(td->class_dev);

	return ret;
}

static void tlmi_config_remove(struct wmi_device *wdev)
{
	struct think_lmi *td = dev_get_drvdata(&wdev->dev);

	component_master_del(&wdev->dev, &aggregate_ops);
	device_unregister(td->class_dev);
}

static const struct wmi_device_id tlmi_config_id_table[] = {
	{ TLMI_CONFIG_GUID, NULL },
	{}
};

static struct wmi_driver tlmi_config_driver = {
	.driver = {
		.name = "tlmi-config",
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	},
	.id_table = tlmi_config_id_table,
	.probe = tlmi_config_probe,
	.remove = tlmi_config_remove,
	.no_singleton = true,
};

module_wmi_driver(tlmi_config_driver);

MODULE_IMPORT_NS("LENOVO_WMI_HELPERS");
MODULE_IMPORT_NS("TLMI-ATTR");
MODULE_IMPORT_NS("TLMI-AUTHDATA");
MODULE_IMPORT_NS("TLMI-AUTH");
MODULE_IMPORT_NS("TLMI-PLATFORM");
MODULE_IMPORT_NS("TLMI-FUNCTION");
MODULE_DEVICE_TABLE(wmi, tlmi_config_id_table);
MODULE_AUTHOR("Mark Pearson <mpearson-lenovo@squebb.ca>");
MODULE_DESCRIPTION("TLMI Config WMI Driver");
MODULE_LICENSE("GPL");
