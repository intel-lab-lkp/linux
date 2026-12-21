// SPDX-License-Identifier: GPL-2.0+
/*
 * Copyright (C) 2026 IBM Corporation <ssrish@linux.ibm.com>
 *
 * This code exposes wrapping key management options to the user via the
 * sysfs
 */

#define pr_fmt(fmt) "wrapkey-sysfs: " fmt

#include <linux/capability.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/ctype.h>
#include <linux/kobject.h>
#include <linux/mutex.h>
#include <linux/sysfs.h>
#include <linux/unaligned.h>
#include <asm/machdep.h>
#include <asm/plpks.h>

/* Serialize wrapping key create/delete with their sysfs directories */
static DEFINE_MUTEX(wrapkey_lock);

static struct kobject *wrapkey_kobj;
static struct kset *wrapkey_keys_kset;

static bool is_wrapkey_label_alnum(const char *key_label, size_t len)
{
	size_t i;

	for (i = 0; i < len; i++) {
		if (!isascii(key_label[i]) || !isalnum(key_label[i])) {
			pr_err("key label <%*pE> is not alphanumeric\n",
			       (int)len, key_label);
			return false;
		}
	}

	return true;
}

static ssize_t state_show(struct kobject *kobj, struct kobj_attribute *attr,
			  char *buf)
{
	struct plpks_var var = { 0 };
	int rc;

	var.name = (u8 *)kobject_name(kobj);
	var.namelen = strlen(kobject_name(kobj));
	var.os = PLPKS_VAR_LINUX;
	var.component = PLPKS_WRAPKEY_COMPONENT;

	rc = plpks_is_wrapping_key_revoked(&var);
	if (rc < 0)
		return rc;

	return sysfs_emit(buf, "%s\n", rc ? "revoked" : "active");
}

static ssize_t state_store(struct kobject *kobj, struct kobj_attribute *attr,
			   const char *buf, size_t count)
{
	struct plpks_var var = { 0 };
	bool revoke;
	int rc;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	if (sysfs_streq(buf, "revoked"))
		revoke = true;
	else if (sysfs_streq(buf, "active"))
		revoke = false;
	else
		return -EINVAL;

	var.name = (u8 *)kobject_name(kobj);
	var.namelen = strlen(kobject_name(kobj));
	var.os = PLPKS_VAR_LINUX;
	var.component = PLPKS_WRAPKEY_COMPONENT;

	if (revoke)
		rc = plpks_revoke_wrapping_key(&var);
	else
		rc = plpks_unrevoke_wrapping_key(&var);

	return rc ? rc : count;
}

static struct kobj_attribute state_attr = __ATTR_RW(state);

static struct attribute *wrapkey_state_attrs[] = {
	&state_attr.attr,
	NULL,
};

static const struct attribute_group wrapkey_state_group = {
	.attrs = wrapkey_state_attrs,
};
__ATTRIBUTE_GROUPS(wrapkey_state);

static void wrapkey_key_kobj_release(struct kobject *kobj)
{
	kfree(kobj);
}

static const struct kobj_type wrapkey_key_ktype = {
	.release	= wrapkey_key_kobj_release,
	.sysfs_ops	= &kobj_sysfs_ops,
	.default_groups = wrapkey_state_groups,
};

static int wrapkey_key_add(const char *label, int len)
{
	struct kobject *kobj;
	int rc;

	kobj = kzalloc_obj(*kobj);
	if (!kobj)
		return -ENOMEM;

	kobj->kset = wrapkey_keys_kset;
	rc = kobject_init_and_add(kobj, &wrapkey_key_ktype, NULL, "%.*s", len,
				  label);
	if (rc)
		kobject_put(kobj);

	return rc;
}

/*
 * Add a directory for each user-created wrapping key that already exists in
 * the PLPKS. The default wrapping key is not managed through this interface.
 */
static int wrapkey_populate_keys(void)
{
	u8 *obj_labels_buf = NULL, *entry;
	u64 obj_labels_count = 0, i;
	u16 obj_label_len, namelen;
	const char *label;
	int rc;

	rc = plpks_get_object_labels(&obj_labels_buf, &obj_labels_count,
				     PLPKS_WRAPKEY_COMPONENT, PLPKS_VAR_LINUX);
	if (rc) {
		pr_err("Retrieving object labels failed. rc=%d\n", rc);
		return rc;
	}

	entry = obj_labels_buf;
	for (i = 0; i < obj_labels_count; i++) {
		obj_label_len = get_unaligned_be16(entry);
		namelen = obj_label_len - PLPKS_MAX_LABEL_ATTR_SIZE;
		label = (const char *)entry + PLPKS_OBJLABEL_LEN_FIELD_SIZE +
			PLPKS_MAX_LABEL_ATTR_SIZE;
		entry += PLPKS_OBJLABEL_LEN_FIELD_SIZE + obj_label_len;

		if (!namelen)
			continue;

		if (namelen == strlen(PLPKS_DEFAULT_WRAPKEY_LABEL) &&
		    !memcmp(label, PLPKS_DEFAULT_WRAPKEY_LABEL, namelen))
			continue;

		if (!is_wrapkey_label_alnum(label, namelen))
			continue;

		rc = wrapkey_key_add(label, namelen);
		if (rc)
			pr_err("Failed to add <%.*s>. rc=%d\n", namelen, label,
			       rc);
	}

	kvfree(obj_labels_buf);
	return 0;
}

/*
 * Validate a label written to create or delete and set up @var. On success
 * var->name is allocated and must be freed by the caller.
 */
static int wrapkey_prepare_var(const char *buf, size_t count,
			       struct plpks_var *var)
{
	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	if (!count)
		return -EINVAL;

	if (count > PLPKS_MAX_NAME_SIZE)
		return -ENAMETOOLONG;

	if (!strcmp(buf, PLPKS_DEFAULT_WRAPKEY_LABEL))
		return -EPERM;

	if (!is_wrapkey_label_alnum(buf, count))
		return -EINVAL;

	var->name = kstrndup(buf, count, GFP_KERNEL);
	if (!var->name)
		return -ENOMEM;

	var->namelen = count;
	var->os = PLPKS_VAR_LINUX;
	var->component = PLPKS_WRAPKEY_COMPONENT;

	return 0;
}

/*
 * Revoke and delete a key that has no sysfs entry, so that it is not left
 * active and unmanageable.
 */
static void wrapkey_rollback(struct plpks_var *var)
{
	int rc;

	rc = plpks_revoke_wrapping_key(var);
	if (rc) {
		pr_err("rollback: revoking wrapping key <%s> failed. rc = %d\n",
		       (char *)var->name, rc);
		return;
	}

	rc = plpks_del_wrapping_key(var);
	if (rc && rc != -ETIMEDOUT)
		pr_err("rollback: deleting wrapping key <%s> failed. rc = %d\n",
		       (char *)var->name, rc);
}

static ssize_t create_store(struct kobject *kobj, struct kobj_attribute *attr,
			    const char *buf, size_t count)
{
	struct plpks_var var = { 0 };
	struct kobject *exists;
	bool created;
	int rc;

	rc = wrapkey_prepare_var(buf, count, &var);
	if (rc)
		goto out;

	var.policy = PLPKS_WRAPPINGKEY;

	mutex_lock(&wrapkey_lock);

	exists = kset_find_obj(wrapkey_keys_kset, (char *)var.name);
	if (exists) {
		kobject_put(exists);
		rc = -EEXIST;
		goto out_unlock;
	}

	rc = plpks_gen_wrapping_key(&var, &created);
	if (rc) {
		pr_err("creation of wrapping key <%s> failed. rc = %d\n",
		       (char *)var.name, rc);
		if (created)
			wrapkey_rollback(&var);
		goto out_unlock;
	}

	rc = wrapkey_key_add((char *)var.name, var.namelen);
	if (rc) {
		pr_err("adding sysfs entry for wrapping key <%s> failed. rc = %d\n",
		       (char *)var.name, rc);
		wrapkey_rollback(&var);
		goto out_unlock;
	}

	rc = count;
out_unlock:
	mutex_unlock(&wrapkey_lock);
out:
	kfree(var.name);
	return rc;
}

static ssize_t delete_store(struct kobject *kobj, struct kobj_attribute *attr,
			    const char *buf, size_t count)
{
	struct plpks_var var = { 0 };
	struct kobject *key_kobj = NULL;
	int rc;

	rc = wrapkey_prepare_var(buf, count, &var);
	if (rc)
		goto out;

	mutex_lock(&wrapkey_lock);

	rc = plpks_del_wrapping_key(&var);
	if (rc) {
		pr_err("deletion of wrapping key <%s> failed. rc = %d\n",
		       (char *)var.name, rc);

		/*
		 * On -ETIMEDOUT the key was removed and only the flush is
		 * unconfirmed. On -ENOENT there is no such key. In both
		 * cases drop the directory.
		 */
		if (rc != -ETIMEDOUT && rc != -ENOENT)
			goto out_unlock;
	}

	key_kobj = kset_find_obj(wrapkey_keys_kset, (char *)var.name);

	/*
	 * kobject_del() is safe under wrapkey_lock:
	 * no keys/<label> attribute takes it.
	 */
	if (key_kobj) {
		kobject_del(key_kobj);

		/* reference from kset_find_obj() */
		kobject_put(key_kobj);

		/* reference from kobject_init() */
		kobject_put(key_kobj);
	}

out_unlock:
	mutex_unlock(&wrapkey_lock);

	if (rc)
		goto out;

	rc = count;
out:
	kfree(var.name);
	return rc;
}

static void wrapkey_kobj_release(struct kobject *kobj)
{
	kfree(kobj);
}

static struct kobj_attribute create_attr = __ATTR_WO(create);

static struct kobj_attribute delete_attr = __ATTR_WO(delete);

static struct attribute *wrapkey_attrs[] = {
	&create_attr.attr,
	&delete_attr.attr,
	NULL,
};

static const struct attribute_group wrapkey_attr_group = {
	.attrs = wrapkey_attrs,
};
__ATTRIBUTE_GROUPS(wrapkey_attr);

static const struct kobj_type wrapkey_ktype = {
	.release	= wrapkey_kobj_release,
	.sysfs_ops	= &kobj_sysfs_ops,
	.default_groups = wrapkey_attr_groups,
};

static __init int wrapkey_sysfs_init(void)
{
	int rc;

	if (!plpks_is_available())
		return -ENODEV;

	if (!plpks_wrapping_is_supported()) {
		pr_err("H_PKS_{UN}WRAP_OBJECT interfaces not supported\n");
		return -ENODEV;
	}

	if (!plpks_revoke_is_supported()) {
		pr_err("H_PKS_{UN}REVOKE_OBJECT interfaces not supported\n");
		return -ENODEV;
	}

	wrapkey_kobj = kzalloc_obj(*wrapkey_kobj);
	if (!wrapkey_kobj)
		return -ENOMEM;

	rc = plpks_init_child_kobj(wrapkey_kobj, &wrapkey_ktype, "wrapkey");
	if (rc)
		goto out_put;

	wrapkey_keys_kset = kset_create_and_add("keys", NULL, wrapkey_kobj);
	if (!wrapkey_keys_kset) {
		rc = -ENOMEM;
		goto out_del;
	}

	rc = wrapkey_populate_keys();
	if (rc)
		goto out_unregister;

	return 0;

out_unregister:
	kset_unregister(wrapkey_keys_kset);
	wrapkey_keys_kset = NULL;
out_del:
	kobject_del(wrapkey_kobj);
out_put:
	kobject_put(wrapkey_kobj);
	wrapkey_kobj = NULL;
	return rc;
}

machine_late_initcall(pseries, wrapkey_sysfs_init);
