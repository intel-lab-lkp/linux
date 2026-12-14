// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2025-2026 Arm Limited
 *
 * Driver for accessing the Arm "Live Firmware Activation" (LFA) services
 * provided via SMCCC by platform firmware. This allows to activate certain
 * updated firmware components at runtime, without a reboot, as described in
 * Arm's DEN0147 specification:
 * https://developer.arm.com/documentation/den0147/latest/
 *
 * An "LFA agent" is running in EL3, providing a list for activate-able
 * firmware components via repeated LFA_GET_INVENTORY SMCCC calls. Those
 * components are identified by a UUID, which this driver uses to name
 * subdirectories under /sys/firmware/lfa. The properties and controls of each
 * firmware component are exposed as sysfs files in this directory, for a list
 * of them see: Documentation/ABI/testing/sysfs-firmware-lfa.
 *
 * Each firmware component sets the "activation pending" bit, if an update
 * image for that component becomes available, either through some host
 * initiated update process (UEFI capsule update), or via some out-of-band,
 * BMC controlled update. The latter can be signalled via an interrupt or
 * an ACPI notification.
 * The actual activation process is split in two phases: LFA_PRIME prepares
 * the activation, it can take longer and might require multiple calls to it.
 * The real handover happens with LFA_ACTIVATE then. Some firmware components'
 * update procedure might require to gather all CPUs in EL3 during the
 * LFA_ACTIVATE call, to prevent them from doing any service calls to the
 * firmware component being updated, but also to allow the updating firmware
 * component to initialise itself on each available CPU. This is called
 * "CPU rendezvous", some firmware components require that for their
 * activation. This driver chooses to do so regardless, to prevent stray
 * firmware accesses from the kernel during the update phase. This can be
 * skipped by setting the force_cpu_rendezvous sysfs file to false.
 */

#define pr_fmt(fmt) "Arm LFA: " fmt

#include <linux/acpi.h>
#include <linux/arm-smccc.h>
#include <linux/arm-smccc-bus.h>
#include <linux/array_size.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/ktime.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/nmi.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/psci.h>
#include <linux/rwsem.h>
#include <linux/stop_machine.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/types.h>
#include <linux/uuid.h>
#include <linux/workqueue.h>

#include <uapi/linux/psci.h>

#define DRIVER_NAME	"ARM_LFA"
#undef pr_fmt
#define pr_fmt(fmt) "Arm LFA: " fmt

/* CALL_AGAIN flags (returned by SMC) */
#define LFA_PRIME_CALL_AGAIN		BIT(0)
#define LFA_ACTIVATE_CALL_AGAIN		BIT(0)

#define LFA_PRIME_BUDGET_MS		30000		/* 30s cap */
#define LFA_PRIME_DELAY_MS		10		/* 10ms between polls */
#define LFA_ACTIVATE_BUDGET_MS		10000		/* 10s cap */
#define LFA_ACTIVATE_DELAY_MS		10		/* 10ms between polls */

/* LFA return values */
#define LFA_SUCCESS			0
#define LFA_NOT_SUPPORTED		-1
#define LFA_BUSY			-2
#define LFA_AUTH_ERROR			-3
#define LFA_NO_MEMORY			-4
#define LFA_CRITICAL_ERROR		-5
#define LFA_DEVICE_ERROR		-6
#define LFA_WRONG_STATE			-7
#define LFA_INVALID_PARAMETERS		-8
#define LFA_COMPONENT_WRONG_STATE	-9
#define LFA_INVALID_ADDRESS		-10
#define LFA_ACTIVATION_FAILED		-11

#define CASE_LFA_ERROR(name)		case name: return #name

static const char *lfa_error_string(s64 error)
{
	switch (error) {
	CASE_LFA_ERROR(LFA_SUCCESS);
	CASE_LFA_ERROR(LFA_NOT_SUPPORTED);
	CASE_LFA_ERROR(LFA_BUSY);
	CASE_LFA_ERROR(LFA_AUTH_ERROR);
	CASE_LFA_ERROR(LFA_NO_MEMORY);
	CASE_LFA_ERROR(LFA_CRITICAL_ERROR);
	CASE_LFA_ERROR(LFA_DEVICE_ERROR);
	CASE_LFA_ERROR(LFA_WRONG_STATE);
	CASE_LFA_ERROR(LFA_INVALID_PARAMETERS);
	CASE_LFA_ERROR(LFA_COMPONENT_WRONG_STATE);
	CASE_LFA_ERROR(LFA_INVALID_ADDRESS);
	CASE_LFA_ERROR(LFA_ACTIVATION_FAILED);
	default:
		return "UNKNOWN";
	}
}

static int lfa_to_linux_errno(s64 lfa_error)
{
	switch (lfa_error) {
	case LFA_SUCCESS:
		return 0;
	case LFA_NOT_SUPPORTED:
		return -EOPNOTSUPP;
	case LFA_BUSY:
		return -EBUSY;
	case LFA_AUTH_ERROR:
		return -EPERM;
	case LFA_NO_MEMORY:
		return -ENOMEM;
	case LFA_CRITICAL_ERROR:
		return -EACCES;
	case LFA_DEVICE_ERROR:
		return -EIO;
	case LFA_WRONG_STATE:
		return -EPROTO;
	case LFA_INVALID_PARAMETERS:
		return -EINVAL;
	case LFA_COMPONENT_WRONG_STATE:
		return -EPROTO;
	case LFA_INVALID_ADDRESS:
		return -ENXIO;
	case LFA_ACTIVATION_FAILED:
		return -EIO;
	default:
		return -EINVAL;
	}
}

enum component_attr_names {
	LFA_ATTR_CURRENT_VERSION,
	LFA_ATTR_PENDING_VERSION,
	LFA_ATTR_ACT_CAPABLE,
	LFA_ATTR_ACT_PENDING,
	LFA_ATTR_MAY_RESET_CPU,
	LFA_ATTR_CPU_RENDEZVOUS,
	LFA_ATTR_FORCE_CPU_RENDEZVOUS,
	LFA_ATTR_ACTIVATE,
	LFA_ATTR_CANCEL,
	LFA_ATTR_AUTO_ACTIVATE,
	LFA_ATTR_NR_ATTRS
};

struct fw_component {
	struct kobject kobj;
	int fw_seq_id;
	u64 current_version;
	u64 pending_version;
	bool activation_capable;
	bool activation_pending;
	bool may_reset_cpu;
	bool cpu_rendezvous;
	bool cpu_rendezvous_forced;
	bool use_cpu_rendezvous;
	bool auto_activate;
};

static struct fw_component *kobj_to_fw_component(struct kobject *kobj)
{
	return container_of(kobj, struct fw_component, kobj);
}

/* A UUID split over two 64-bit registers */
struct uuid_regs {
	u64 uuid_lo;
	u64 uuid_hi;
};

static struct kset *lfa_kset;
static struct workqueue_struct *fw_comps_update_wq;
static struct work_struct fw_comps_update_work;
static struct attribute *component_default_attrs[LFA_ATTR_NR_ATTRS + 1];
static unsigned int lfa_irq;

/*
 * A successful component activation might change the number of available
 * components, leading to a re-order and thus re-assignment of the sequence IDs.
 * The lock protects the connection between a firmware component (through its
 * user visible UUID) and the sequence IDs. Anyone doing an SMC call with
 * a sequence ID needs to take the readers lock. Doing an activation requires
 * the writer lock, as that process might change the assocications.
 */
static struct rw_semaphore smc_lock;

static const struct attribute_group comp_attr_group = {
	.attrs = component_default_attrs,
};

static const struct attribute_group *comp_default_groups[] = {
	&comp_attr_group,
	NULL
};

static void component_release(struct kobject *kobj)
{
	struct fw_component *comp = kobj_to_fw_component(kobj);

	kfree(comp);
}

static const struct kobj_type component_ktype = {
	.release = component_release,
	.sysfs_ops = &kobj_sysfs_ops,
	.default_groups = comp_default_groups,
};

/*
 * After an activation, firmware components might have been removed from the
 * inventory. This workqueue payload function moves those components into a
 * private temporary list, where they can be safely destroyed separately, as
 * kobject_del() would be trying to take the same kset->list_lock.
 */
static void remove_invalid_fw_components(struct work_struct *work)
{
	struct kobject *kobj;
	bool found_item;

	do {
		struct fw_component *comp;

		found_item = false;

		spin_lock(&lfa_kset->list_lock);
		list_for_each_entry(kobj, &lfa_kset->list, entry) {
			comp = kobj_to_fw_component(kobj);
			if (comp->fw_seq_id == -1 &&
			    kobject_get_unless_zero(kobj)) {
				found_item = true;
				break;
			}
		}
		spin_unlock(&lfa_kset->list_lock);
		if (found_item) {
			kobject_del(&comp->kobj);
			kobject_put(&comp->kobj);
			kobject_put(&comp->kobj);
		}
	} while (found_item);
}

static void set_component_flags(struct fw_component *comp, int seq_id,
				u32 comp_flags, u64 reg_current_ver,
				u64 reg_pending_ver)
{
	comp->fw_seq_id = seq_id;
	comp->current_version = reg_current_ver;
	comp->pending_version = reg_pending_ver;
	comp->activation_capable = !!(comp_flags & BIT(0));
	comp->activation_pending = !!(comp_flags & BIT(1));
	comp->may_reset_cpu = !!(comp_flags & BIT(2));
	/* cpu_rendezvous_optional bit has inverse logic in the spec */
	comp->cpu_rendezvous = !(comp_flags & BIT(3));
}

static void update_component_flags(struct fw_component *comp,
				   struct fw_component *update)
{
	comp->fw_seq_id = update->fw_seq_id;
	comp->current_version = update->current_version;
	comp->pending_version = update->pending_version;
	comp->activation_capable = update->activation_capable;
	comp->activation_pending = update->activation_pending;
	comp->may_reset_cpu = update->may_reset_cpu;
	comp->cpu_rendezvous = update->cpu_rendezvous;
}

static int get_nr_lfa_components(void)
{
	struct arm_smccc_1_2_regs regs = {
		.a0 = ARM_SMCCC_LFA_GET_INFO,
		.a1 = 0,		 /* lfa_info_selector = 0 */
	};

	/* No need for the smc_lock, since no sequence IDs are involved. */
	arm_smccc_1_2_invoke(&regs, &regs);
	if (regs.a0 != LFA_SUCCESS)
		return (s64)regs.a0;

	return regs.a1;
}

/*
 * Populate temporary new_list with current firmware components.
 * Also store the respective UUIDs separately.
 */
static int enum_fw_components(int num_of_components, struct list_head *new_list,
			      struct uuid_regs *uuids)
{
	struct arm_smccc_1_2_regs regs = { 0 }, res;
	struct kobject *kobj, *temp;
	struct fw_component *comp = NULL;

	if (!num_of_components)
		return 0;

	regs.a0 = ARM_SMCCC_LFA_GET_INVENTORY;
	for (int i = 0; i < num_of_components; i++) {
		regs.a1 = i; /* fw_seq_id to be queried */
		arm_smccc_1_2_invoke(&regs, &res);
		if (res.a0 == LFA_SUCCESS) {
			comp = kzalloc_obj(*comp);
			if (!comp)
				break;

			comp->cpu_rendezvous_forced = true;
			comp->auto_activate = false;
			set_component_flags(comp, i, res.a3, res.a4, res.a5);
			list_add_tail(&comp->kobj.entry, new_list);

			uuids[i].uuid_lo = res.a1;
			uuids[i].uuid_hi = res.a2;
		}
	}
	if (!comp) {
		list_for_each_entry_safe(kobj, temp, new_list, entry) {
			struct fw_component *cur = kobj_to_fw_component(kobj);

			kfree(cur);
		}
		return -ENOMEM;
	}

	return 0;
}

/*
 * Go over the existing kset list to match components which still exist in the
 * new list. Update their properties in the kset list, but leave them connected
 * there otherwise. After that they will be removed from the new list.
 * Any components in the kset list which don't exist anymore in the new list
 * will be marked as invalid. We cannot remove it yet while the sysfs handler
 * runs, also not with the list lock held.
 */
static bool update_existing_fw_components(struct list_head *new_list,
					  struct uuid_regs *uuids,
					  struct kset *kset)
{
	struct kobject *kobj, *temp;
	bool remove_items = false;

	spin_lock(&kset->list_lock);
	list_for_each_entry_safe(kobj, temp, &kset->list, entry) {
		struct fw_component *comp = NULL;
		struct kobject *new_comp, *temp2;
		char comp_id_str[40];

		list_for_each_entry_safe(new_comp, temp2, new_list, entry) {
			struct fw_component *cur = kobj_to_fw_component(new_comp);

			snprintf(comp_id_str, sizeof(comp_id_str), "%pUb",
				 &uuids[cur->fw_seq_id]);
			if (strcmp(kobject_name(kobj), comp_id_str))
				continue;

			comp = kobj_to_fw_component(kobj);
			update_component_flags(comp, cur);
			list_del(&new_comp->entry);
			kfree(new_comp);

			break;
		}
		/* Entry in old list no longer in list of components. */
		if (!comp) {
			struct fw_component *old = kobj_to_fw_component(kobj);

			old->fw_seq_id = -1;
			remove_items = true;
		}
	}
	spin_unlock(&kset->list_lock);

	return remove_items;
}

/*
 * Iterate over the new list to find any new components, and
 * add them to the kset, to also initialise their kobj.
 */
static int add_new_fw_components(struct list_head *new_list,
				 struct uuid_regs *uuids,
				 struct kset *kset)
{
	struct kobject *kobj, *temp;
	int ret;

	ret = 0;
	list_for_each_entry_safe(kobj, temp, new_list, entry) {
		struct fw_component *cur = kobj_to_fw_component(kobj);
		char comp_id_str[40];

		/* to move to the real list, take it out here first */
		list_del(&kobj->entry);

		if (!ret) {
			kobj->kset = kset;
			snprintf(comp_id_str, sizeof(comp_id_str), "%pUb",
				 &uuids[cur->fw_seq_id]);
			ret = kobject_init_and_add(kobj, &component_ktype, NULL,
						   "%s", comp_id_str);
			if (ret)
				kobject_put(kobj);
			else
				kobject_uevent(kobj, KOBJ_ADD);
		} else {
			kfree(cur);
		}
	}

	return ret;
}

/*
 * Update (or populate initially) the list of firmware components.
 * First iterate through all components advertised by the SMCCC interface,
 * and create a private, temporary list out of them. This can be done without
 * any list lock and independent of any kset locking.
 * Then go through an existing list (if that exists), and update any entries
 * that are still advertised. We cannot use the new list directly, as the
 * sysfs framework knows about the kobj address in the old struct allocation.
 * Any component that is no longer advertised (not in the new list), will
 * be marked with an invalid sequence ID, to be removed later.
 * In a third step we go over any remaining components in the new list (those
 * which didn't exist before), and add them to the kset list, which populates
 * their kobj instance and connects them to the sysfs framework.
 * The no longer valid components will be removed in queued work.
 *
 * Must be called with the smc_lock writers lock held, to prevent SMC calls
 * while the sequence IDs are potentially invalid.
 */
static int update_fw_components(struct kset *kset)
{
	int num_of_components, ret;
	struct uuid_regs *uuids;
	LIST_HEAD(new_list);
	bool remove_items;

	num_of_components = get_nr_lfa_components();
	if (num_of_components <= 0) {
		pr_err("Error getting number of LFA components\n");
		return -ENODEV;
	}

	uuids = kzalloc_objs(struct uuid_regs, num_of_components);
	if (!uuids)
		return -ENOMEM;

	ret = enum_fw_components(num_of_components, &new_list, uuids);
	if (ret) {
		kfree(uuids);
		return ret;
	}

	remove_items = update_existing_fw_components(&new_list, uuids, kset);

	ret = add_new_fw_components(&new_list, uuids, kset);
	kfree(uuids);
	if (ret)
		return ret;

	/*
	 * Removing no longer valid component directories cannot be done from
	 * within a sysfs handler, since the kobject_del() would wait for this
	 * handler here to finish first. So postpone the list cleanup to a
	 * workqueue.
	 */
	if (remove_items)
		queue_work(fw_comps_update_wq, &fw_comps_update_work);

	return 0;
}

static int lfa_cancel(void *data)
{
	struct fw_component *comp = data;
	struct arm_smccc_1_2_regs regs = { 0 };

	down_read(&smc_lock);
	if (comp->fw_seq_id == -1) {
		up_read(&smc_lock);
		return -ENODEV;
	}

	regs.a0 = ARM_SMCCC_LFA_CANCEL;
	regs.a1 = comp->fw_seq_id;
	arm_smccc_1_2_invoke(&regs, &regs);
	up_read(&smc_lock);

	/*
	 * When firmware activation is called with "skip_cpu_rendezvous=1",
	 * LFA_CANCEL can fail with LFA_BUSY if the activation could not be
	 * cancelled.
	 */
	if (regs.a0 != LFA_SUCCESS) {
		pr_err("Activation not cancelled for component %s: %s (%ld)\n",
		       kobject_name(&comp->kobj), lfa_error_string(regs.a0),
		       (long)regs.a0);
		return lfa_to_linux_errno((s64)regs.a0);
	}

	pr_info("Activation cancelled for component %s\n",
		kobject_name(&comp->kobj));

	return 0;
}

/*
 * Try a single activation call. The smc_lock writer lock must be held,
 * and it must be called from inside stop_machine() when CPU rendezvous is
 * required.
 * Returns a Linux error code, not an LFA one.
 */
static int call_lfa_activate(void *data)
{
	/*
	 * Use the cached value of the rendezvous status, to be consistent
	 * with how we were called (via stop_machine() or not).
	 * As we do not support updates requiring a CPU reset (yet),
	 * we can skip the entry point and context ID parameters.
	 */
	struct fw_component *comp = data;
	struct arm_smccc_1_2_regs regs = {
		.a0 = ARM_SMCCC_LFA_ACTIVATE,
		.a1 = comp->fw_seq_id,
		.a2 = !comp->use_cpu_rendezvous,
		.a3 = 0,	/* unused entry point */
		.a4 = 0,	/* unused context ID */
	};

	touch_nmi_watchdog();
	arm_smccc_1_2_invoke(&regs, &regs);
	if ((s64)regs.a0 < 0)
		return lfa_to_linux_errno((s64)regs.a0);

	if (regs.a1 & LFA_ACTIVATE_CALL_AGAIN)
		return -EAGAIN;

	return 0;
}

static int activate_fw_component(struct fw_component *comp)
{
	ktime_t end = ktime_add_ms(ktime_get(), LFA_ACTIVATE_BUDGET_MS);
	int ret, uret;

	do {
		down_write(&smc_lock);
		if (comp->fw_seq_id == -1) {
			up_write(&smc_lock);
			return -ENODEV;
		}
		/*
		 * cpu_rendezvous_forced is set by the administrator, via sysfs,
		 * cpu_rendezvous is dictated by each firmware component.
		 * All cores call into the firmware with the same arguments.
		 */
		comp->use_cpu_rendezvous = comp->cpu_rendezvous_forced ||
					   comp->cpu_rendezvous;
		if (comp->use_cpu_rendezvous)
			ret = stop_machine(call_lfa_activate, comp,
					   cpu_online_mask);
		else
			ret = call_lfa_activate(comp);
		if (!ret)
			uret = update_fw_components(comp->kobj.kset);
		up_write(&smc_lock);

		if (!ret) {
			if (uret)
				pr_err("LFA_ACTIVATE succeeded, but GET_INVENTORY returned %d\n",
				       uret);
			return 0;
		}

		if (ret == -EAGAIN || ret == -EBUSY) {
			if (ktime_before(ktime_get(), end)) {
				if (msleep_interruptible(LFA_ACTIVATE_DELAY_MS))
					ret = -EINTR;
			} else {
				ret = -ETIMEDOUT;
			}
		}
	} while (ret == -EAGAIN || ret == -EBUSY);

	lfa_cancel(comp);

	pr_err("LFA_ACTIVATE for component %s failed\n",
	       kobject_name(&comp->kobj));

	return ret;
}

static int prime_fw_component(struct fw_component *comp)
{
	ktime_t end = ktime_add_ms(ktime_get(), LFA_PRIME_BUDGET_MS);
	bool prime_pending = false;
	bool retry;
	int ret = 0;

	if (comp->may_reset_cpu) {
		pr_err("CPU reset not supported by kernel driver\n");
		return -EINVAL;
	}

	/*
	 * LFA_PRIME will return 1 in regs.a1 if the firmware priming
	 * is still in progress. In that case LFA_PRIME will need to
	 * be called again.
	 * regs.a1 will become 0 once the prime process completes.
	 */
	do {
		struct arm_smccc_1_2_regs regs = {
			.a0 = ARM_SMCCC_LFA_PRIME,
		};

		retry = false;
		touch_nmi_watchdog();
		down_read(&smc_lock);
		if (comp->fw_seq_id == -1) {
			up_read(&smc_lock);
			return -ENODEV;
		}
		regs.a1 = comp->fw_seq_id;
		arm_smccc_1_2_invoke(&regs, &regs);
		up_read(&smc_lock);

		if ((s64)regs.a0 < 0) {
			pr_err("LFA_PRIME for component %s failed: %s (%ld)\n",
			       kobject_name(&comp->kobj),
			       lfa_error_string((s64)regs.a0), (long)regs.a0);
			ret = lfa_to_linux_errno((s64)regs.a0);
			if (!prime_pending)
				return ret;
			break;
		}

		if ((regs.a1 & LFA_PRIME_CALL_AGAIN)) {
			prime_pending = true;
			if (ktime_before(ktime_get(), end)) {
				if (msleep_interruptible(LFA_PRIME_DELAY_MS)) {
					ret = -EINTR;
					break;
				}
			} else {
				pr_err("LFA_PRIME for component %s timed out\n",
				       kobject_name(&comp->kobj));
				ret = -ETIMEDOUT;
				break;
			}
			retry = true;
		}
	} while (retry);

	if (ret)
		lfa_cancel(comp);

	return ret;
}

static ssize_t activation_capable_show(struct kobject *kobj,
				       struct kobj_attribute *attr, char *buf)
{
	struct fw_component *comp = kobj_to_fw_component(kobj);

	return sysfs_emit(buf, "%d\n", comp->activation_capable);
}

/* called with smc_lock held */
static int _update_fw_component_pending(struct fw_component *comp)
{
	struct arm_smccc_1_2_regs regs = {
		.a0 = ARM_SMCCC_LFA_GET_INVENTORY,
		.a1 = comp->fw_seq_id,
	};

	if (comp->fw_seq_id == -1)
		return -ENODEV;

	arm_smccc_1_2_invoke(&regs, &regs);
	if (regs.a0 == LFA_SUCCESS)
		comp->activation_pending = !!(regs.a3 & BIT(1));

	return lfa_to_linux_errno((s64)regs.a0);
}

static int update_fw_component_pending(struct fw_component *comp)
{
	int ret;

	down_read(&smc_lock);
	ret = _update_fw_component_pending(comp);
	up_read(&smc_lock);

	return ret;
}

static ssize_t activation_pending_show(struct kobject *kobj,
				       struct kobj_attribute *attr, char *buf)
{
	struct fw_component *comp = kobj_to_fw_component(kobj);
	bool before = comp->activation_pending;
	int ret;

	/*
	 * Activation pending status can change anytime thus we need to update
	 * and return its current value
	 */
	ret = update_fw_component_pending(comp);
	if (ret)
		return ret;

	if (!before && comp->activation_pending)
		kobject_uevent(kobj, KOBJ_CHANGE);

	return sysfs_emit(buf, "%d\n", comp->activation_pending);
}

static ssize_t may_reset_cpu_show(struct kobject *kobj,
				  struct kobj_attribute *attr, char *buf)
{
	struct fw_component *comp = kobj_to_fw_component(kobj);

	return sysfs_emit(buf, "%d\n", comp->may_reset_cpu);
}

static ssize_t cpu_rendezvous_show(struct kobject *kobj,
				   struct kobj_attribute *attr, char *buf)
{
	struct fw_component *comp = kobj_to_fw_component(kobj);

	return sysfs_emit(buf, "%d\n", comp->cpu_rendezvous);
}

static ssize_t force_cpu_rendezvous_store(struct kobject *kobj,
					  struct kobj_attribute *attr,
					  const char *buf, size_t count)
{
	struct fw_component *comp = kobj_to_fw_component(kobj);
	int ret;

	ret = kstrtobool(buf, &comp->cpu_rendezvous_forced);
	if (ret)
		return ret;

	return count;
}

static ssize_t force_cpu_rendezvous_show(struct kobject *kobj,
					 struct kobj_attribute *attr, char *buf)
{
	struct fw_component *comp = kobj_to_fw_component(kobj);

	return sysfs_emit(buf, "%d\n", comp->cpu_rendezvous_forced);
}

static ssize_t current_version_show(struct kobject *kobj,
				    struct kobj_attribute *attr, char *buf)
{
	struct fw_component *comp = kobj_to_fw_component(kobj);
	u64 current_version = comp->current_version;

	return sysfs_emit(buf, "%u.%u\n",
			  upper_32_bits(current_version),
			  lower_32_bits(current_version));
}

static ssize_t pending_version_show(struct kobject *kobj,
				    struct kobj_attribute *attr, char *buf)
{
	struct fw_component *comp = kobj_to_fw_component(kobj);
	struct arm_smccc_1_2_regs regs = { 0 };

	/*
	 * Similar to activation pending, this value can change following an
	 * update, we need to retrieve fresh info instead of stale information.
	 * Update the activation_pending status on the way.
	 */
	down_read(&smc_lock);
	if (comp->fw_seq_id == -1) {
		up_read(&smc_lock);
		return -ENODEV;
	}
	regs.a0 = ARM_SMCCC_LFA_GET_INVENTORY;
	regs.a1 = comp->fw_seq_id;
	arm_smccc_1_2_invoke(&regs, &regs);
	up_read(&smc_lock);
	if (regs.a0 == LFA_SUCCESS) {
		comp->activation_pending = !!(regs.a3 & BIT(1));
		if (regs.a5 != 0 && comp->activation_pending) {
			u32 maj, min;

			comp->pending_version = regs.a5;
			maj = upper_32_bits(regs.a5);
			min = lower_32_bits(regs.a5);

			return sysfs_emit(buf, "%u.%u\n", maj, min);
		}

		return 0;
	}

	return lfa_to_linux_errno((s64)regs.a0);
}

static ssize_t activate_store(struct kobject *kobj, struct kobj_attribute *attr,
			      const char *buf, size_t count)
{
	struct fw_component *comp = kobj_to_fw_component(kobj);
	bool activate;
	int ret;

	ret = kstrtobool(buf, &activate);
	if (ret)
		return ret;

	if (!activate)
		return count;

	ret = prime_fw_component(comp);
	if (ret)
		return ret;

	ret = activate_fw_component(comp);
	if (ret)
		return ret;

	pr_info("%s: successfully activated\n", kobject_name(&comp->kobj));

	return count;
}

static ssize_t cancel_store(struct kobject *kobj, struct kobj_attribute *attr,
			    const char *buf, size_t count)
{
	struct fw_component *comp = kobj_to_fw_component(kobj);
	bool cancel;
	int ret;

	ret = kstrtobool(buf, &cancel);
	if (ret)
		return ret;

	if (!cancel)
		return count;

	ret = lfa_cancel(comp);
	if (ret != 0)
		return ret;

	return count;
}

static ssize_t auto_activate_store(struct kobject *kobj,
				   struct kobj_attribute *attr,
				   const char *buf, size_t count)
{
	struct fw_component *comp = kobj_to_fw_component(kobj);
	int ret;

	ret = kstrtobool(buf, &comp->auto_activate);
	if (ret)
		return ret;

	return count;
}

static ssize_t auto_activate_show(struct kobject *kobj,
				  struct kobj_attribute *attr, char *buf)
{
	struct fw_component *comp = kobj_to_fw_component(kobj);

	return sysfs_emit(buf, "%d\n", comp->auto_activate);
}

static struct kobj_attribute comp_attrs_group[LFA_ATTR_NR_ATTRS] = {
	[LFA_ATTR_CURRENT_VERSION]	= __ATTR_RO(current_version),
	[LFA_ATTR_PENDING_VERSION]	= __ATTR_RO(pending_version),
	[LFA_ATTR_ACT_CAPABLE]		= __ATTR_RO(activation_capable),
	[LFA_ATTR_ACT_PENDING]		= __ATTR_RO(activation_pending),
	[LFA_ATTR_MAY_RESET_CPU]	= __ATTR_RO(may_reset_cpu),
	[LFA_ATTR_CPU_RENDEZVOUS]	= __ATTR_RO(cpu_rendezvous),
	[LFA_ATTR_FORCE_CPU_RENDEZVOUS]	= __ATTR_RW(force_cpu_rendezvous),
	[LFA_ATTR_ACTIVATE]		= __ATTR_WO(activate),
	[LFA_ATTR_CANCEL]		= __ATTR_WO(cancel),
	[LFA_ATTR_AUTO_ACTIVATE]	= __ATTR_RW(auto_activate),
};

static void init_component_default_attrs(void)
{
	for (int i = 0; i < LFA_ATTR_NR_ATTRS; i++)
		component_default_attrs[i] = &comp_attrs_group[i].attr;
	component_default_attrs[LFA_ATTR_NR_ATTRS] = NULL;
}

static void _clean_fw_components_tree(void)
{
	struct kobject *kobj;

	spin_lock(&lfa_kset->list_lock);
	list_for_each_entry(kobj, &lfa_kset->list, entry) {
		struct fw_component *comp = kobj_to_fw_component(kobj);

		comp->fw_seq_id = -1;
	}
	spin_unlock(&lfa_kset->list_lock);

	queue_work(fw_comps_update_wq, &fw_comps_update_work);
}

static void clean_fw_components_tree(void)
{
	down_write(&smc_lock);
	_clean_fw_components_tree();
	up_write(&smc_lock);
}

/*
 * Iterate over all FW components and trigger activation of all activatible and
 * pending components, but only if automatic activation for that component is
 * allowed. Since we would need to re-enumerate the list of all components
 * after a successful activation, and this could trigger infinite loops if a
 * firmware component still appears as pending, we create an array of update
 * candidates first, then activate each one of them.
 */
static void activate_pending_components(void)
{
	struct fw_component **all_comps;
	struct fw_component *comp;
	struct kobject *kobj;
	bool *need_uevent;
	int nr_comps = 0;
	int ret, i;

	down_read(&smc_lock);
	spin_lock(&lfa_kset->list_lock);
	all_comps = kmalloc_array(list_count_nodes(&lfa_kset->list),
				  sizeof(*all_comps), GFP_NOWAIT);
	need_uevent = kmalloc_array(list_count_nodes(&lfa_kset->list),
				    sizeof(bool), GFP_NOWAIT);
	if (!all_comps || !need_uevent) {
		spin_unlock(&lfa_kset->list_lock);
		up_read(&smc_lock);
		pr_warn("automatic activation failed: -ENOMEM\n");
		return;
	}

	list_for_each_entry(kobj, &lfa_kset->list, entry) {
		bool before;

		comp = kobj_to_fw_component(kobj);

		if (comp->fw_seq_id == -1)
			continue; /* Invalid FW component */

		before = comp->activation_pending;
		ret = _update_fw_component_pending(comp);
		if (!ret && comp->activation_capable &&
		    comp->activation_pending) {
			if (!before || comp->auto_activate) {
				kobject_get(&comp->kobj);
				all_comps[nr_comps] = comp;
				need_uevent[nr_comps] = !before;
				nr_comps++;
			}
		}
	}
	spin_unlock(&lfa_kset->list_lock);
	up_read(&smc_lock);

	for (i = 0; i < nr_comps; i++) {
		comp = all_comps[i];

		if (need_uevent[i])
			kobject_uevent(&comp->kobj, KOBJ_CHANGE);

		if (!comp->auto_activate) {
			kobject_put(&comp->kobj);
			continue;
		}

		ret = prime_fw_component(comp);
		if (ret) {
			pr_warn("LFA: LFA_PRIME failed for component %s\n",
				kobject_name(&comp->kobj));
			kobject_put(&comp->kobj);
			continue;
		}

		ret = activate_fw_component(comp);
		if (ret) {
			pr_warn("LFA_ACTIVATE failed for component %s\n",
				kobject_name(&comp->kobj));
			kobject_put(&comp->kobj);
			continue;
		}

		pr_info("%s: automatic activation succeeded\n",
			kobject_name(&comp->kobj));
		kobject_put(&comp->kobj);
	}

	kfree(need_uevent);
	kfree(all_comps);
}

#ifdef CONFIG_ACPI
static void lfa_acpi_notify_handler(acpi_handle handle, u32 event, void *data)
{
	/* The spec explicitly mentions 0x80 only for the update event. */
	if (event != 0x80)
		return;

	activate_pending_components();
}

static int lfa_register_acpi(struct device *dev)
{
	struct acpi_device *acpi_dev;
	acpi_handle handle;
	acpi_status status;

	acpi_dev = acpi_dev_get_first_match_dev("ARML0003", NULL, -1);
	if (!acpi_dev)
		return -ENODEV;
	handle = acpi_device_handle(acpi_dev);
	if (!handle) {
		acpi_dev_put(acpi_dev);
		return -ENODEV;
	}

	/* Register notify handler that indicates LFA updates are available */
	status = acpi_install_notify_handler(handle, ACPI_DEVICE_NOTIFY,
					     lfa_acpi_notify_handler, NULL);
	if (ACPI_FAILURE(status)) {
		acpi_dev_put(acpi_dev);
		return -EIO;
	}

	ACPI_COMPANION_SET(dev, acpi_dev);

	return 0;
}

static void lfa_remove_acpi(struct device *dev)
{
	struct acpi_device *acpi_dev = ACPI_COMPANION(dev);
	acpi_handle handle = acpi_device_handle(acpi_dev);

	if (handle)
		acpi_remove_notify_handler(handle,
					   ACPI_DEVICE_NOTIFY,
					   lfa_acpi_notify_handler);
	acpi_dev_put(acpi_dev);
}
#else	/* !CONFIG_ACPI */
static int lfa_register_acpi(struct device *dev)
{
	return -ENODEV;
}

static void lfa_remove_acpi(struct device *dev)
{
}
#endif

static irqreturn_t lfa_irq_handler_thread(int irq, void *dev_id)
{
	activate_pending_components();

	return IRQ_HANDLED;
}

static int lfa_register_dt(struct device *dev)
{
	struct device_node *np;
	int ret;

	np = of_find_compatible_node(NULL, NULL, "arm,lfa");
	if (!np)
		return -ENODEV;

	lfa_irq = irq_of_parse_and_map(np, 0);
	of_node_put(np);
	if (!lfa_irq)
		return -ENODEV;

	ret = request_threaded_irq(lfa_irq, NULL, lfa_irq_handler_thread,
				   IRQF_ONESHOT, NULL, NULL);
	if (ret) {
		irq_dispose_mapping(lfa_irq);
		lfa_irq = 0;
	}

	return ret;
}

static bool lfa_smccc_has_all_functions(void)
{
	struct arm_smccc_1_2_regs regs = { 0 }, res;
	u32 fn_id;

	regs.a0 = ARM_SMCCC_LFA_FEATURES;

	for (fn_id = ARM_SMCCC_LFA_GET_INFO;
	     fn_id <= ARM_SMCCC_LFA_CANCEL;
	     fn_id++) {
		regs.a1 = fn_id;
		arm_smccc_1_2_invoke(&regs, &res);
		if (res.a0)
			return false;
	}

	return true;
}

static int lfa_smccc_probe(struct arm_smccc_device *sdev)
{
	struct arm_smccc_1_2_regs regs = { 0 };
	int err;

	/* The LFA spec requires SMCCC v1.2 or higher. */
	if (arm_smccc_get_version() < ARM_SMCCC_VERSION_1_2)
		return -EOPNOTSUPP;

	regs.a0 = ARM_SMCCC_LFA_VERSION;
	arm_smccc_1_2_invoke(&regs, &regs);
	if ((s32)regs.a0 == LFA_NOT_SUPPORTED)
		return -ENODEV;

	if (!lfa_smccc_has_all_functions())
		return -EOPNOTSUPP;

	pr_info("Live Firmware Activation: detected v%d.%d\n",
		upper_16_bits(regs.a0), lower_16_bits(regs.a0));

	fw_comps_update_wq = alloc_workqueue("fw_comps_update_wq",
					     WQ_UNBOUND | WQ_MEM_RECLAIM, 1);
	if (!fw_comps_update_wq) {
		pr_err("Failed to allocate workqueue.\n");
		return -ENOMEM;
	}
	INIT_WORK(&fw_comps_update_work, remove_invalid_fw_components);

	init_component_default_attrs();
	lfa_kset = kset_create_and_add("lfa", NULL, firmware_kobj);
	if (!lfa_kset) {
		destroy_workqueue(fw_comps_update_wq);
		return -ENOMEM;
	}

	init_rwsem(&smc_lock);

	/*
	 * Take the writers lock to prevent userspace accesses until we are
	 * finished with the initialisation.
	 */
	down_write(&smc_lock);
	err = update_fw_components(lfa_kset);
	if (err) {
		_clean_fw_components_tree();
		up_write(&smc_lock);
		flush_workqueue(fw_comps_update_wq);
		destroy_workqueue(fw_comps_update_wq);
		kset_unregister(lfa_kset);
		return err;
	}
	up_write(&smc_lock);

	if (!acpi_disabled) {
		err = lfa_register_acpi(&sdev->dev);
		if (!err)
			pr_info("registered LFA ACPI notification\n");
	} else {
		err = lfa_register_dt(&sdev->dev);
		if (!err)
			pr_info("registered LFA DT notification interrupt\n");
	}

	/*
	 * An ACPI notification or an interrupt are optional, but we must
	 * handle errors that occurred during their setup.
	 */
	if (err && err != -ENODEV) {
		clean_fw_components_tree();
		flush_workqueue(fw_comps_update_wq);
		destroy_workqueue(fw_comps_update_wq);
		kset_unregister(lfa_kset);
		return err;
	}

	return 0;
}

static void lfa_smccc_remove(struct arm_smccc_device *sdev)
{
	if (!acpi_disabled)
		lfa_remove_acpi(&sdev->dev);
	if (lfa_irq) {
		free_irq(lfa_irq, NULL);
		irq_dispose_mapping(lfa_irq);
	}
	clean_fw_components_tree();
	flush_workqueue(fw_comps_update_wq);
	destroy_workqueue(fw_comps_update_wq);
	kset_unregister(lfa_kset);
}

static const struct arm_smccc_device_id lfa_smccc_id_table[] = {
	{ .func_id = ARM_SMCCC_LFA_VERSION },
	{}
};
MODULE_DEVICE_TABLE(arm_smccc, lfa_smccc_id_table);

static struct arm_smccc_driver smccc_lfa_driver = {
	.name		= KBUILD_MODNAME,
	.probe		= lfa_smccc_probe,
	.remove		= lfa_smccc_remove,
	.id_table	= lfa_smccc_id_table,
};

module_arm_smccc_driver(smccc_lfa_driver);

MODULE_DESCRIPTION("ARM Live Firmware Activation (LFA)");
MODULE_LICENSE("GPL");
