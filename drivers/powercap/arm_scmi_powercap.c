// SPDX-License-Identifier: GPL-2.0
/*
 * SCMI Powercap support.
 *
 * Copyright (C) 2022-2026 ARM Ltd.
 */

#include <linux/cleanup.h>
#include <linux/device.h>
#include <linux/kref.h>
#include <linux/math.h>
#include <linux/limits.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/powercap.h>
#include <linux/scmi_protocol.h>
#include <linux/slab.h>

#define to_scmi_powercap_zone(z)		\
	container_of(z, struct scmi_powercap_zone, zone)

#define to_scmi_powercap_root(z)		\
	container_of(z, struct scmi_powercap_root, instance_root.zone)

static const struct scmi_powercap_proto_ops *powercap_ops;

struct scmi_powercap_zone {
	bool registered;
	bool invalid;
	unsigned int height;
	struct device *dev;
	struct scmi_protocol_handle *ph;
	const struct scmi_powercap_info *info;
	struct scmi_powercap_root *root;
	struct scmi_powercap_zone *spzones;
	struct powercap_zone zone;
	struct list_head node;
};

struct scmi_powercap_root {
	bool ready;
	bool removing;
	struct kref kref;
	unsigned int num_zones;
	bool enabled;
	struct list_head node;
	struct scmi_powercap_zone *spzones;
	struct list_head *registered_zones;
	struct list_head scmi_zones;
	struct scmi_powercap_zone instance_root;
};

static void scmi_powercap_root_release(struct kref *kref)
{
	struct scmi_powercap_root *pr;

	pr = container_of(kref, struct scmi_powercap_root, kref);

	kfree(pr->registered_zones);
	kfree(pr->spzones);
	kfree(pr);
}

static LIST_HEAD(scmi_powercap_roots);
static DEFINE_MUTEX(scmi_powercap_roots_lock);

static struct powercap_control_type *scmi_top_pcntrl;

static bool scmi_powercap_is_control_type_child(const struct scmi_powercap_zone *spz)
{
	return spz->registered && !spz->invalid &&
	       spz->info->parent_id == SCMI_POWERCAP_ROOT_ZONE_ID;
}

static int
scmi_powercap_read_root_children_enable_state(struct scmi_powercap_root *pr, bool *mode)
{
	struct scmi_powercap_zone *spz;
	bool enabled;
	int i, ret;

	*mode = false;

	for (i = 0; i < pr->num_zones; i++) {
		spz = &pr->spzones[i];

		if (!scmi_powercap_is_control_type_child(spz))
			continue;

		ret = powercap_ops->cap_enable_get(spz->ph, spz->info->id, &enabled);
		if (ret)
			return ret;

		if (enabled) {
			*mode = true;
			return 0;
		}
	}

	return 0;
}

struct scmi_powercap_zone_state {
	struct scmi_powercap_zone *spz;
	bool prev_enabled;
	bool changed;
};

static int
scmi_powercap_control_type_set_enable(struct powercap_control_type *pct, bool mode)
{
	struct scmi_powercap_zone_state *states __free(kfree) = NULL;
	struct scmi_powercap_root *pr;
	struct scmi_powercap_zone *spz;
	int num_zones = 0, nr_states = 0;
	int i, ret = 0;

	guard(mutex)(&scmi_powercap_roots_lock);
	list_for_each_entry(pr, &scmi_powercap_roots, node) {
		for (i = 0; i < pr->num_zones; i++) {
			spz = &pr->spzones[i];

			if (scmi_powercap_is_control_type_child(spz))
				num_zones++;
		}
	}

	states = kcalloc(num_zones, sizeof(*states), GFP_KERNEL);
	if (!states)
		return -ENOMEM;

	list_for_each_entry(pr, &scmi_powercap_roots, node) {
		for (i = 0; i < pr->num_zones; i++) {
			spz = &pr->spzones[i];

			if (!scmi_powercap_is_control_type_child(spz))
				continue;

			if (!spz->info->cpli[0].cap_config)
				return -EOPNOTSUPP;

			states[nr_states].spz = spz;

			ret = powercap_ops->cap_enable_get(spz->ph, spz->info->id,
							   &states[nr_states].prev_enabled);

			if (ret)
				return ret;

			nr_states++;
		}
	}

	for (i = 0; i < nr_states; i++) {
		spz = states[i].spz;

		if (states[i].prev_enabled == mode)
			continue;

		ret = powercap_ops->cap_enable_set(spz->ph, spz->info->id, mode);
		if (ret)
			break;

		states[i].changed = true;
	}

	if (!ret)
		return 0;

	while (i--) {
		spz = states[i].spz;

		if (!states[i].changed)
			continue;

		powercap_ops->cap_enable_set(spz->ph, spz->info->id,
					     states[i].prev_enabled);
	}

	return ret;
}

static int
scmi_powercap_control_type_get_enable(struct powercap_control_type *pct, bool *mode)
{
	struct scmi_powercap_root *pr;
	int ret = 0;

	*mode = false;

	guard(mutex)(&scmi_powercap_roots_lock);

	list_for_each_entry(pr, &scmi_powercap_roots, node) {
		ret = scmi_powercap_read_root_children_enable_state(pr, &pr->enabled);

		if (ret)
			return ret;

		if (pr->enabled) {
			*mode = true;
			return 0;
		}
	}

	return 0;
}

static const struct powercap_control_type_ops scmi_powercap_control_type_ops = {
	.set_enable = scmi_powercap_control_type_set_enable,
	.get_enable = scmi_powercap_control_type_get_enable,
};

static int scmi_powercap_zone_release(struct powercap_zone *pz)
{
	struct scmi_powercap_zone *spz = to_scmi_powercap_zone(pz);

	kref_put(&spz->root->kref, scmi_powercap_root_release);
	return 0;
}

static int scmi_powercap_get_max_power_range_uw(struct powercap_zone *pz,
						u64 *max_power_range_uw)
{
	*max_power_range_uw = U32_MAX;
	return 0;
}

static int scmi_powercap_get_power_uw(struct powercap_zone *pz,
				      u64 *power_uw)
{
	struct scmi_powercap_zone *spz = to_scmi_powercap_zone(pz);
	u32 avg_power, pai;
	int ret;

	if (!spz->info->powercap_monitoring)
		return -EINVAL;

	ret = powercap_ops->measurements_get(spz->ph, spz->info->id, &avg_power,
					     &pai);
	if (ret)
		return ret;

	*power_uw = avg_power;
	if (spz->info->powercap_scale_mw)
		*power_uw *= 1000;

	return 0;
}

static int scmi_powercap_zone_enable_set(struct powercap_zone *pz, bool mode)
{
	struct scmi_powercap_zone *spz = to_scmi_powercap_zone(pz);

	return powercap_ops->cap_enable_set(spz->ph, spz->info->id, mode);
}

static int scmi_powercap_zone_enable_get(struct powercap_zone *pz, bool *mode)
{
	struct scmi_powercap_zone *spz = to_scmi_powercap_zone(pz);

	return powercap_ops->cap_enable_get(spz->ph, spz->info->id, mode);
}

static const struct powercap_zone_ops zone_ops = {
	.get_max_power_range_uw = scmi_powercap_get_max_power_range_uw,
	.get_power_uw = scmi_powercap_get_power_uw,
	.release = scmi_powercap_zone_release,
	.set_enable = scmi_powercap_zone_enable_set,
	.get_enable = scmi_powercap_zone_enable_get,
};

static void scmi_powercap_normalize_cap(const struct scmi_powercap_zone *spz,
					u64 power_limit_uw, int cid, u32 *norm)
{
	bool scale_mw = spz->info->powercap_scale_mw;
	u64 val;

	val = scale_mw ? DIV_ROUND_UP_ULL(power_limit_uw, 1000) : power_limit_uw;
	/*
	 * This cast is lossless since here @req_power is certain to be within
	 * the range [min_power_cap, max_power_cap] whose bounds are assured to
	 * be two unsigned 32bits quantities.
	 */
	*norm = clamp_t(u32, val, spz->info->cpli[cid].min_power_cap,
			spz->info->cpli[cid].max_power_cap);
	*norm = rounddown(*norm, spz->info->cpli[cid].power_cap_step);

	val = (scale_mw) ? *norm * 1000 : *norm;
	if (power_limit_uw != val)
		dev_dbg(spz->dev,
			"Normalized %s:CAP - requested:%llu - normalized:%llu\n",
			spz->info->name, power_limit_uw, val);
}

static int scmi_powercap_set_power_limit_uw(struct powercap_zone *pz, int cid,
					    u64 power_uw)
{
	struct scmi_powercap_zone *spz = to_scmi_powercap_zone(pz);
	u32 norm_power;

	if (!spz->info->cpli[cid].cap_config)
		return -EINVAL;

	scmi_powercap_normalize_cap(spz, power_uw, cid, &norm_power);

	return powercap_ops->cap_set(spz->ph, spz->info->id, cid, norm_power, false);
}

static int scmi_powercap_get_power_limit_uw(struct powercap_zone *pz, int cid,
					    u64 *power_limit_uw)
{
	struct scmi_powercap_zone *spz = to_scmi_powercap_zone(pz);
	u32 power;
	int ret;

	ret = powercap_ops->cap_get(spz->ph, spz->info->id, cid, &power);
	if (ret)
		return ret;

	*power_limit_uw = power;
	if (spz->info->powercap_scale_mw)
		*power_limit_uw *= 1000;

	return 0;
}

static void scmi_powercap_normalize_time(const struct scmi_powercap_zone *spz,
					 u64 time_us, int cid, u32 *norm)
{
	/*
	 * This cast is lossless since here @time_us is certain to be within the
	 * range [min_avg_ivl, max_avg_ivl] whose bounds are assured to be two
	 * unsigned 32bits quantities.
	 */
	*norm = clamp_t(u32, time_us, spz->info->cpli[cid].min_avg_ivl,
			spz->info->cpli[cid].max_avg_ivl);
	*norm = rounddown(*norm, spz->info->cpli[cid].avg_ivl_step);

	if (time_us != *norm)
		dev_dbg(spz->dev,
			"Normalized %s:AVG_IVL - requested:%llu - normalized:%u\n",
			spz->info->name, time_us, *norm);
}

static int scmi_powercap_set_time_window_us(struct powercap_zone *pz, int cid,
					    u64 time_window_us)
{
	struct scmi_powercap_zone *spz = to_scmi_powercap_zone(pz);
	u32 norm_pai;

	if (!spz->info->cpli[cid].avg_ivl_config)
		return -EINVAL;

	scmi_powercap_normalize_time(spz, time_window_us, cid, &norm_pai);

	return powercap_ops->avg_interval_set(spz->ph, spz->info->id,
					      cid, norm_pai);
}

static int scmi_powercap_get_time_window_us(struct powercap_zone *pz, int cid,
					    u64 *time_window_us)
{
	struct scmi_powercap_zone *spz = to_scmi_powercap_zone(pz);
	int ret;
	u32 pai;

	ret = powercap_ops->avg_interval_get(spz->ph, spz->info->id, cid, &pai);
	if (ret)
		return ret;

	*time_window_us = pai;

	return 0;
}

static int scmi_powercap_get_max_power_uw(struct powercap_zone *pz, int cid,
					  u64 *max_power_uw)
{
	struct scmi_powercap_zone *spz = to_scmi_powercap_zone(pz);

	*max_power_uw = spz->info->cpli[cid].max_power_cap;
	if (spz->info->powercap_scale_mw)
		*max_power_uw *= 1000;

	return 0;
}

static int scmi_powercap_get_min_power_uw(struct powercap_zone *pz, int cid,
					  u64 *min_power_uw)
{
	struct scmi_powercap_zone *spz = to_scmi_powercap_zone(pz);

	*min_power_uw = spz->info->cpli[cid].min_power_cap;
	if (spz->info->powercap_scale_mw)
		*min_power_uw *= 1000;

	return 0;
}

static int scmi_powercap_get_max_time_window_us(struct powercap_zone *pz,
						int cid, u64 *time_window_us)
{
	struct scmi_powercap_zone *spz = to_scmi_powercap_zone(pz);

	*time_window_us = spz->info->cpli[cid].max_avg_ivl;

	return 0;
}

static int scmi_powercap_get_min_time_window_us(struct powercap_zone *pz,
						int cid, u64 *time_window_us)
{
	struct scmi_powercap_zone *spz = to_scmi_powercap_zone(pz);

	*time_window_us = (u64)spz->info->cpli[cid].min_avg_ivl;

	return 0;
}

static const char *scmi_powercap_get_name(struct powercap_zone *pz, int cid)
{
	struct scmi_powercap_zone *spz = to_scmi_powercap_zone(pz);

	return spz->info->cpli[cid].name;
}

static const struct powercap_zone_constraint_ops constraint_ops  = {
	.set_power_limit_uw = scmi_powercap_set_power_limit_uw,
	.get_power_limit_uw = scmi_powercap_get_power_limit_uw,
	.set_time_window_us = scmi_powercap_set_time_window_us,
	.get_time_window_us = scmi_powercap_get_time_window_us,
	.get_max_power_uw = scmi_powercap_get_max_power_uw,
	.get_min_power_uw = scmi_powercap_get_min_power_uw,
	.get_max_time_window_us = scmi_powercap_get_max_time_window_us,
	.get_min_time_window_us = scmi_powercap_get_min_time_window_us,
	.get_name = scmi_powercap_get_name,
};

/*
 * Multi-instance constraints to meet driver requirements due to the fact
 * that full zone semantics aren't available for the synthetic zone.
 */
static int instance_root_release(struct powercap_zone *pz)
{
	struct scmi_powercap_root *pr = to_scmi_powercap_root(pz);

	kref_put(&pr->kref, scmi_powercap_root_release);
	return 0;
}

static int instance_root_get_power_uw(struct powercap_zone *pz, u64 *power_uw)
{
	struct scmi_powercap_root *pr = to_scmi_powercap_root(pz);
	struct scmi_powercap_zone *child;

	u64 p, acc = 0;
	int i, ret;
	bool measured = false;

	if (!pz || !power_uw)
		return -EINVAL;

	for (i = 0; i < pr->num_zones; i++) {
		child = &pr->spzones[i];

		if (!child->registered || child->invalid)
			continue;

		if (child->info->parent_id != SCMI_POWERCAP_ROOT_ZONE_ID)
			continue;

		/*
		 * The synthetic root reports the sum of measurable immediate children.
		 * Control-only children do not contribute to the sum.
		 */
		if (!child->info->powercap_monitoring)
			continue;

		ret = scmi_powercap_get_power_uw(&child->zone, &p);
		if (ret) {
			dev_dbg(child->dev, "Failed to read child power: %d\n", ret);
			return ret;
		}

		acc += p;
		measured = true;
	}

	if (!measured)
		return -ENODATA;

	*power_uw = acc;
	return 0;
}

static int instance_root_set_constraint(struct powercap_zone *pz, int cid, u64 v)
{
	return -EOPNOTSUPP;
}

static int instance_root_get_constraint(struct powercap_zone *pz, int cid, u64 *v)
{
	return -EOPNOTSUPP;
}

static int scmi_powercap_set_root_children_enable_state(struct scmi_powercap_root *pr,
							bool mode)
{
	struct scmi_powercap_zone_state *states;
	struct scmi_powercap_zone *spz;
	int nr_states = 0;
	int i, ret = 0;

	states = kcalloc(pr->num_zones, sizeof(*states), GFP_KERNEL);
	if (!states)
		return -ENOMEM;

	for (i = 0; i < pr->num_zones; i++) {
		spz = &pr->spzones[i];

		if (!scmi_powercap_is_control_type_child(spz))
			continue;

		if (!spz->info->cpli[0].cap_config) {
			ret = -EOPNOTSUPP;
			goto out_free;
		}

		states[nr_states].spz = spz;

		ret = powercap_ops->cap_enable_get(spz->ph, spz->info->id,
						   &states[nr_states].prev_enabled);

		if (ret)
			goto out_free;

		nr_states++;
	}

	for (i = 0; i < nr_states; i++) {
		spz = states[i].spz;

		if (states[i].prev_enabled == mode)
			continue;

		ret = powercap_ops->cap_enable_set(spz->ph, spz->info->id, mode);
		if (ret)
			goto revert;

		states[i].changed = true;
	}

	pr->enabled = mode;
	goto out_free;

revert:
	while (i--) {
		spz = states[i].spz;

		if (!states[i].changed)
			continue;

		powercap_ops->cap_enable_set(spz->ph, spz->info->id,
					     states[i].prev_enabled);
	}

out_free:
	kfree(states);
	return ret;
}

static int instance_root_set_enable(struct powercap_zone *pz, bool mode)
{
	struct scmi_powercap_root *pr = to_scmi_powercap_root(pz);
	int ret;

	mutex_lock(&scmi_powercap_roots_lock);
	if (!pr->ready || pr->removing) {
		ret = -EBUSY;
		goto out_unlock;
	}

	ret = scmi_powercap_set_root_children_enable_state(pr, mode);

out_unlock:
	mutex_unlock(&scmi_powercap_roots_lock);
	return ret;
}

static int instance_root_get_enable(struct powercap_zone *pz, bool *mode)
{
	struct scmi_powercap_root *pr = to_scmi_powercap_root(pz);
	int ret;

	if (!mode)
		return -EINVAL;

	mutex_lock(&scmi_powercap_roots_lock);

	if (!pr->ready || pr->removing) {
		ret = -EBUSY;
		goto out_unlock;
	}
	ret = scmi_powercap_read_root_children_enable_state(pr, mode);
	if (!ret)
		pr->enabled = *mode;

out_unlock:
	mutex_unlock(&scmi_powercap_roots_lock);
	return ret;
}

static const struct powercap_zone_ops instance_root_ops = {
	.get_max_power_range_uw = scmi_powercap_get_max_power_range_uw,
	.get_power_uw = instance_root_get_power_uw,
	.release = instance_root_release,
	.set_enable = instance_root_set_enable,
	.get_enable = instance_root_get_enable,
};

static const struct powercap_zone_constraint_ops instance_root_const_ops = {
	.set_power_limit_uw = instance_root_set_constraint,
	.get_power_limit_uw = instance_root_get_constraint,
	.set_time_window_us = instance_root_set_constraint,
	.get_time_window_us = instance_root_get_constraint,
};

static void scmi_powercap_unregister_all_zones(struct scmi_powercap_root *pr)
{
	int i;

	/* Un-register children zones first starting from the leaves */
	for (i = pr->num_zones; i >= 0; i--) {
		if (!list_empty(&pr->registered_zones[i])) {
			struct scmi_powercap_zone *spz;

			list_for_each_entry(spz, &pr->registered_zones[i], node) {
				if (!spz->registered)
					continue;

				spz->registered = false;
				powercap_unregister_zone(scmi_top_pcntrl,
							 &spz->zone);
			}
		}
	}
}

static const char *scmi_powercap_parent_name(struct scmi_powercap_root *pr,
					     struct scmi_powercap_zone *parent)
{
	if (!parent)
		return "ROOT";

	if (parent == &pr->instance_root)
		return "INSTANCE ROOT";

	return parent->info->name;
}

static inline struct scmi_powercap_zone *
scmi_powercap_get_parent_zone(struct scmi_powercap_zone *spz)
{
	if (spz->info->parent_id == SCMI_POWERCAP_ROOT_ZONE_ID)
		return NULL;

	return &spz->spzones[spz->info->parent_id];
}

static int scmi_powercap_register_zone(struct scmi_powercap_root *pr,
				       struct scmi_powercap_zone *spz,
				       struct scmi_powercap_zone *parent)
{
	int ret = 0;
	struct powercap_zone *z;
	unsigned int nr_constraints;

	if (spz->invalid) {
		list_del(&spz->node);
		return -EINVAL;
	}

	nr_constraints = min_t(unsigned int, spz->info->num_cpli,
			       MAX_CONSTRAINTS_PER_ZONE);

	if (spz->info->num_cpli > MAX_CONSTRAINTS_PER_ZONE)
		dev_warn(spz->dev, "Powercap domain %s advertises %u CPLs, exposing only %u constraints\n",
			 spz->info->name, spz->info->num_cpli, nr_constraints);

	z = powercap_register_zone(&spz->zone, scmi_top_pcntrl, spz->info->name,
				   parent ? &parent->zone : NULL,
				   &zone_ops, nr_constraints, &constraint_ops);
	if (!IS_ERR(z)) {
		kref_get(&pr->kref);
		spz->height = parent ? parent->height + 1 : 0;
		spz->registered = true;
		list_move(&spz->node, &pr->registered_zones[spz->height]);
		dev_dbg(spz->dev, "Registered node %s - parent %s - height:%d\n",
			spz->info->name, scmi_powercap_parent_name(pr, parent),
			spz->height);
	} else {
		list_del(&spz->node);
		ret = PTR_ERR(z);
		dev_err(spz->dev,
			"Error registering node:%s - parent:%s - h:%d - ret:%d\n",
			spz->info->name,
			scmi_powercap_parent_name(pr, parent),
			spz->height, ret);
	}

	return ret;
}

/**
 * scmi_zones_register- Register SCMI powercap zones starting from parent zones
 *
 * @dev: A reference to the SCMI device
 * @pr: A reference to the root powercap zones descriptors
 *
 * When registering SCMI powercap zones with the powercap framework we should
 * take care to always register zones starting from the root ones and to
 * deregister starting from the leaves.
 *
 * Unfortunately we cannot assume that the array of available SCMI powercap
 * zones provided by the SCMI platform firmware is built to comply with such
 * requirement.
 *
 * This function, given the set of SCMI powercap zones to register, takes care
 * to walk the SCMI powercap zones trees up to the root registering any
 * unregistered parent zone before registering the child zones; at the same
 * time each registered-zone height in such a tree is accounted for and each
 * zone, once registered, is stored in the @registered_zones array that is
 * indexed by zone height: this way will be trivial, at unregister time, to walk
 * the @registered_zones array backward and unregister all the zones starting
 * from the leaves, removing children zones before parents.
 *
 * While doing this, we prune away any zone marked as invalid (like the ones
 * sporting an SCMI abstract power scale) as long as they are positioned as
 * leaves in the SCMI powercap zones hierarchy: any non-leaf invalid zone causes
 * the entire process to fail since we cannot assume the correctness of an SCMI
 * powercap zones hierarchy if some of the internal nodes are missing.
 *
 * Note that the array of SCMI powercap zones as returned by the SCMI platform
 * is known to be sane, i.e. zones relationships have been validated at the
 * protocol layer.
 *
 * Return: 0 on Success
 */
static int scmi_zones_register(struct device *dev,
			       struct scmi_powercap_root *pr)
{
	int ret = 0;
	unsigned int sp = 0, reg_zones = 0;
	struct scmi_powercap_zone *spz, **zones_stack;

	zones_stack = kzalloc_objs(spz, pr->num_zones);
	if (!zones_stack)
		return -ENOMEM;

	spz = list_first_entry_or_null(&pr->scmi_zones,
				       struct scmi_powercap_zone, node);
	while (spz) {
		struct scmi_powercap_zone *parent;

		parent = scmi_powercap_get_parent_zone(spz);
		if (!parent)
			parent = &pr->instance_root;
		if (parent && !parent->registered) {
			zones_stack[sp++] = spz;
			spz = parent;
		} else {
			ret = scmi_powercap_register_zone(pr, spz, parent);
			if (!ret) {
				reg_zones++;
			} else if (sp) {
				/* Failed to register a non-leaf zone.
				 * Bail-out.
				 */
				dev_err(dev,
					"Failed to register non-leaf zone - ret:%d\n",
					ret);
				scmi_powercap_unregister_all_zones(pr);
				reg_zones = 0;
				goto out;
			}
			/* Pick next zone to process */
			if (sp)
				spz = zones_stack[--sp];
			else
				spz = list_first_entry_or_null(&pr->scmi_zones,
							       struct scmi_powercap_zone,
							       node);
		}
	}

out:
	kfree(zones_stack);
	dev_info(dev, "Registered %d SCMI Powercap domains !\n", reg_zones);

	return ret;
}

static int scmi_powercap_probe(struct scmi_device *sdev)
{
	int ret, i;
	struct scmi_powercap_root *pr;
	struct scmi_powercap_zone *spz;
	struct scmi_powercap_zone *ir;
	struct scmi_protocol_handle *ph;
	struct device *dev = &sdev->dev;
	char *instance_name;
	struct powercap_zone *z;

	if (!sdev->handle)
		return -ENODEV;

	powercap_ops = sdev->handle->devm_protocol_get(sdev,
						       SCMI_PROTOCOL_POWERCAP,
						       &ph);
	if (IS_ERR(powercap_ops))
		return PTR_ERR(powercap_ops);

	pr = kzalloc_obj(*pr, GFP_KERNEL);
	if (!pr)
		return -ENOMEM;

	kref_init(&pr->kref);

	ret = powercap_ops->num_domains_get(ph);
	if (ret < 0) {
		dev_err(dev, "number of powercap domains not found\n");
		goto err_put_root;
	}
	pr->num_zones = ret;

	pr->spzones = kcalloc(pr->num_zones, sizeof(*pr->spzones), GFP_KERNEL);
	if (!pr->spzones) {
		ret = -ENOMEM;
		goto err_put_root;
	}

	/* Allocate for worst possible scenario of maximum tree height. */
	pr->registered_zones = kcalloc(pr->num_zones + 1,
				       sizeof(*pr->registered_zones),
				       GFP_KERNEL);
	if (!pr->registered_zones) {
		ret = -ENOMEM;
		goto err_put_root;
	}

	for (i = 0; i <= pr->num_zones; i++)
		INIT_LIST_HEAD(&pr->registered_zones[i]);

	INIT_LIST_HEAD(&pr->scmi_zones);

	for (i = 0, spz = pr->spzones; i < pr->num_zones; i++, spz++) {
		/*
		 * Powercap domains are validate by the protocol layer, i.e.
		 * when only non-NULL domains are returned here, whose
		 * parent_id is assured to point to another valid domain.
		 */
		spz->info = powercap_ops->info_get(ph, i);

		spz->dev = dev;
		spz->ph = ph;
		spz->root = pr;
		spz->spzones = pr->spzones;
		INIT_LIST_HEAD(&spz->node);

		list_add_tail(&spz->node, &pr->scmi_zones);
		/*
		 * Forcibly skip powercap domains using an abstract scale.
		 * Note that only leaves domains can be skipped, so this could
		 * lead later to a global failure.
		 */
		if (!spz->info->powercap_scale_uw &&
		    !spz->info->powercap_scale_mw) {
			dev_warn(dev,
				 "Abstract power scale not supported. Skip %s.\n",
				 spz->info->name);
			spz->invalid = true;
			continue;
		}
	}

	ir = &pr->instance_root;
	ir->dev = dev;
	ir->root = pr;
	ir->spzones = pr->spzones;
	INIT_LIST_HEAD(&ir->node);
	instance_name = devm_kasprintf(dev, GFP_KERNEL, "instance_%s", dev_name(dev));
	if (!instance_name) {
		ret = -ENOMEM;
		goto err_put_root;
	}

	z = powercap_register_zone(&ir->zone, scmi_top_pcntrl,
				   instance_name, NULL, &instance_root_ops, 0,
				   &instance_root_const_ops);

	if (IS_ERR(z)) {
		ret = PTR_ERR(z);
		dev_err(dev, "Failed to register synthetic instance root: %d\n", ret);
		goto err_put_root;
	}

	kref_get(&pr->kref);
	ir->registered = true;
	ir->height = 0;
	list_add_tail(&ir->node, &pr->registered_zones[0]);

	/*
	 * Scan array of retrieved SCMI powercap domains and register them
	 * recursively starting from the root domains.
	 */
	INIT_LIST_HEAD(&pr->node);

	mutex_lock(&scmi_powercap_roots_lock);

	ret = scmi_zones_register(dev, pr);
	if (ret)
		goto err_unlock_unregister;

	ret = scmi_powercap_read_root_children_enable_state(pr, &pr->enabled);
	if (ret)
		goto err_unlock_unregister;

	pr->ready = true;

	list_add_tail(&pr->node, &scmi_powercap_roots);
	mutex_unlock(&scmi_powercap_roots_lock);

	dev_set_drvdata(dev, pr);

	return 0;

err_unlock_unregister:
	scmi_powercap_unregister_all_zones(pr);
	mutex_unlock(&scmi_powercap_roots_lock);
err_put_root:
	kref_put(&pr->kref, scmi_powercap_root_release);
	return ret;
}

static void scmi_powercap_remove(struct scmi_device *sdev)
{
	struct device *dev = &sdev->dev;
	struct scmi_powercap_root *pr = dev_get_drvdata(dev);

	mutex_lock(&scmi_powercap_roots_lock);
	pr->removing = true;
	pr->ready = false;
	list_del(&pr->node);
	scmi_powercap_unregister_all_zones(pr);
	mutex_unlock(&scmi_powercap_roots_lock);

	kref_put(&pr->kref, scmi_powercap_root_release);
}

static const struct scmi_device_id scmi_id_table[] = {
	{ SCMI_PROTOCOL_POWERCAP, "powercap" },
	{ },
};
MODULE_DEVICE_TABLE(scmi, scmi_id_table);

static struct scmi_driver scmi_powercap_driver = {
	.name = "scmi-powercap",
	.probe = scmi_powercap_probe,
	.remove = scmi_powercap_remove,
	.id_table = scmi_id_table,
};

static int __init scmi_powercap_init(void)
{
	int ret;

	scmi_top_pcntrl = powercap_register_control_type(NULL, "arm-scmi",
							 &scmi_powercap_control_type_ops);
	if (IS_ERR(scmi_top_pcntrl))
		return PTR_ERR(scmi_top_pcntrl);

	ret = scmi_register(&scmi_powercap_driver);
	if (ret)
		powercap_unregister_control_type(scmi_top_pcntrl);

	return ret;
}
module_init(scmi_powercap_init);

static void __exit scmi_powercap_exit(void)
{
	scmi_unregister(&scmi_powercap_driver);

	powercap_unregister_control_type(scmi_top_pcntrl);
}
module_exit(scmi_powercap_exit);

MODULE_AUTHOR("Cristian Marussi <cristian.marussi@arm.com>");
MODULE_DESCRIPTION("ARM SCMI Powercap driver");
MODULE_LICENSE("GPL");
