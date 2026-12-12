// SPDX-License-Identifier: GPL-2.0-only

#define pr_fmt(fmt) "%s:%s: " fmt, KBUILD_MODNAME, __func__

#include <linux/bitfield.h>
#include <linux/cacheinfo.h>
#include <linux/cleanup.h>
#include <linux/cpu.h>
#include <linux/cpuhotplug.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/rculist.h>
#include <linux/resctrl.h>
#include <linux/riscv_cbqri.h>
#include <linux/slab.h>
#include <linux/types.h>

#include <asm/cpufeature-macros.h>
#include <asm/csr.h>
#include <asm/qos.h>

#include "cbqri_internal.h"

struct cbqri_resctrl_res {
	/*
	 * Capacity controllers picked for this resource at late_initcall,
	 * one per cache instance at its level. cbqri_resctrl_pick_caches()
	 * only accepts a set that agrees on the capabilities resctrl exposes
	 * once per resource, so ctrls[0] speaks for all of them.
	 */
	struct cbqri_controller **ctrls;
	unsigned int            nr_ctrls;
	struct rdt_resource     resctrl_res;
	bool                    cdp_enabled;
};

struct cbqri_resctrl_dom {
	struct rdt_ctrl_domain  resctrl_ctrl_dom;
	struct cbqri_controller *hw_ctrl;
};

static struct cbqri_resctrl_res cbqri_resctrl_resources[RDT_NUM_RESOURCES];

/* Protects ctrl_domain list mutations across CPU hotplug. */
static DEFINE_MUTEX(cbqri_domain_list_lock);

/*
 * Look up the ctrl_domain with this id. When there is none and pos is
 * given, pos receives the list position a new domain with this id has to
 * be inserted before, so the caller can add it without a second walk.
 */
static struct rdt_ctrl_domain *
cbqri_find_ctrl_domain(struct list_head *h, int id, struct list_head **pos)
{
	struct rdt_domain_hdr *hdr = resctrl_find_domain(h, id, pos);

	return hdr ? container_of(hdr, struct rdt_ctrl_domain, hdr) : NULL;
}

/* The picked controller backing cache instance cache_id, or NULL. */
static struct cbqri_controller *
cbqri_resctrl_find_ctrl(const struct cbqri_resctrl_res *hw_res, u32 cache_id)
{
	unsigned int i;

	for (i = 0; i < hw_res->nr_ctrls; i++) {
		if (hw_res->ctrls[i]->cache.cache_id == cache_id)
			return hw_res->ctrls[i];
	}

	return NULL;
}

/* Map a hardware cache level to its resctrl resource id, or -ENODEV. */
static int cbqri_cache_level_to_rid(u32 cache_level)
{
	switch (cache_level) {
	case 2:
		return RDT_RESOURCE_L2;
	case 3:
		return RDT_RESOURCE_L3;
	default:
		return -ENODEV;
	}
}

static int cbqri_apply_cache_config_dom(struct cbqri_resctrl_dom *hw_dom,
					struct rdt_resource *r,
					u32 closid, enum resctrl_conf_type t,
					u64 cbm)
{
	struct cbqri_resctrl_res *hw_res =
		container_of(r, struct cbqri_resctrl_res, resctrl_res);
	struct cbqri_cc_config cfg = {
		.cbm = cbm,
		.at = (t == CDP_CODE) ? CBQRI_CONTROL_REGISTERS_AT_CODE :
					CBQRI_CONTROL_REGISTERS_AT_DATA,
		.cdp_enabled = hw_res->cdp_enabled,
	};

	return cbqri_apply_cache_config(hw_dom->hw_ctrl, closid, &cfg);
}

/* True while at least one picked resource offers capacity allocation. */
static bool cbqri_resctrl_any_alloc_capable(void)
{
	int rid;

	for (rid = 0; rid < RDT_NUM_RESOURCES; rid++) {
		if (cbqri_resctrl_resources[rid].resctrl_res.alloc_capable)
			return true;
	}

	return false;
}

bool resctrl_arch_alloc_capable(void)
{
	return cbqri_resctrl_any_alloc_capable();
}

bool resctrl_arch_mon_capable(void)
{
	return false;
}

bool resctrl_arch_get_cdp_enabled(enum resctrl_res_level rid)
{
	if (rid != RDT_RESOURCE_L2 && rid != RDT_RESOURCE_L3)
		return false;
	return cbqri_resctrl_resources[rid].cdp_enabled;
}

int resctrl_arch_set_cdp_enabled(enum resctrl_res_level rid, bool enable)
{
	struct cbqri_resctrl_res *cbqri_res;

	if (rid != RDT_RESOURCE_L2 && rid != RDT_RESOURCE_L3)
		return -ENODEV;

	cbqri_res = &cbqri_resctrl_resources[rid];
	if (!cbqri_res->resctrl_res.cdp_capable)
		return -ENODEV;

	cbqri_res->cdp_enabled = enable;
	return 0;
}

struct rdt_resource *resctrl_arch_get_resource(enum resctrl_res_level l)
{
	if (l >= RDT_NUM_RESOURCES)
		return NULL;

	return &cbqri_resctrl_resources[l].resctrl_res;
}

bool resctrl_arch_is_evt_configurable(enum resctrl_event_id evt)
{
	return false;
}

void *resctrl_arch_mon_ctx_alloc(struct rdt_resource *r,
				 enum resctrl_event_id evtid)
{
	return NULL;
}

void resctrl_arch_mon_ctx_free(struct rdt_resource *r,
			       enum resctrl_event_id evtid, void *arch_mon_ctx)
{
}

void resctrl_arch_config_cntr(struct rdt_resource *r, struct rdt_l3_mon_domain *d,
			      enum resctrl_event_id evtid, u32 rmid, u32 closid,
			      u32 cntr_id, bool assign)
{
}

int resctrl_arch_cntr_read(struct rdt_resource *r, struct rdt_l3_mon_domain *d,
			   u32 unused, u32 rmid, int cntr_id,
			   enum resctrl_event_id eventid, u64 *val)
{
	return -EOPNOTSUPP;
}

bool resctrl_arch_mbm_cntr_assign_enabled(struct rdt_resource *r)
{
	return false;
}

int resctrl_arch_mbm_cntr_assign_set(struct rdt_resource *r, bool enable)
{
	return -EOPNOTSUPP;
}

void resctrl_arch_reset_cntr(struct rdt_resource *r, struct rdt_l3_mon_domain *d,
			     u32 unused, u32 rmid, int cntr_id,
			     enum resctrl_event_id eventid)
{
}

bool resctrl_arch_get_io_alloc_enabled(struct rdt_resource *r)
{
	return false;
}

int resctrl_arch_io_alloc_enable(struct rdt_resource *r, bool enable)
{
	return -EOPNOTSUPP;
}

void resctrl_arch_mon_event_config_read(void *info)
{
}

void resctrl_arch_mon_event_config_write(void *info)
{
}

void resctrl_arch_reset_rmid_all(struct rdt_resource *r, struct rdt_l3_mon_domain *d)
{
}

void resctrl_arch_reset_rmid(struct rdt_resource *r, struct rdt_l3_mon_domain *d,
			     u32 unused, u32 rmid, enum resctrl_event_id eventid)
{
}

int resctrl_arch_rmid_read(struct rdt_resource *r, struct rdt_domain_hdr *hdr,
			   u32 closid, u32 rmid, enum resctrl_event_id eventid,
			   void *arch_priv, u64 *val, void *arch_mon_ctx)
{
	return -ENODATA;
}

/*
 * Note about terminology between x86 (Intel RDT/AMD QoS) and RISC-V:
 *   CLOSID on x86 is RCID on RISC-V
 *     RMID on x86 is MCID on RISC-V
 *
 * schemata_list_add() halves this count when CDP is enabled because a
 * CDP CLOSID takes two hardware IDs on x86. CBQRI selects the code or
 * data allocation with the AT field next to the RCID, so every CLOSID
 * resctrl hands out under CDP is already a distinct RCID and the RCIDs
 * from rcid_count/2 upward sit idle. Skipping the halving would need a
 * resctrl change, so it is left as is.
 */
u32 resctrl_arch_get_num_closid(struct rdt_resource *res)
{
	struct cbqri_resctrl_res *hw_res;

	hw_res = container_of(res, struct cbqri_resctrl_res, resctrl_res);

	if (!hw_res->nr_ctrls)
		return 0;

	return hw_res->ctrls[0]->rcid_count;
}

u32 resctrl_arch_system_num_rmid_idx(void)
{
	return 1;
}

u32 resctrl_arch_rmid_idx_encode(u32 closid, u32 rmid)
{
	return rmid;
}

void resctrl_arch_rmid_idx_decode(u32 idx, u32 *closid, u32 *rmid)
{
	*closid = RISCV_RESCTRL_EMPTY_CLOSID;
	*rmid = idx;
}

void resctrl_arch_set_cpu_default_closid_rmid(int cpu, u32 closid, u32 rmid)
{
	u32 srmcfg = FIELD_PREP(SRMCFG_RCID_MASK, closid) |
		     FIELD_PREP(SRMCFG_MCID_MASK, rmid);

	WRITE_ONCE(per_cpu(cpu_srmcfg_default, cpu), srmcfg);
}

void resctrl_arch_sched_in(struct task_struct *tsk)
{
	__switch_to_srmcfg(tsk);
}

void resctrl_arch_set_closid_rmid(struct task_struct *tsk, u32 closid, u32 rmid)
{
	u32 srmcfg = FIELD_PREP(SRMCFG_RCID_MASK, closid) |
		     FIELD_PREP(SRMCFG_MCID_MASK, rmid);

	WRITE_ONCE(tsk->thread.srmcfg, srmcfg);
}

void resctrl_arch_sync_cpu_closid_rmid(void *info)
{
	struct resctrl_cpu_defaults *r = info;

	lockdep_assert_preemption_disabled();

	if (r) {
		resctrl_arch_set_cpu_default_closid_rmid(smp_processor_id(),
							 r->closid, r->rmid);
	}

	resctrl_arch_sched_in(current);
}

bool resctrl_arch_match_closid(struct task_struct *tsk, u32 closid)
{
	return FIELD_GET(SRMCFG_RCID_MASK, READ_ONCE(tsk->thread.srmcfg)) == closid;
}

bool resctrl_arch_match_rmid(struct task_struct *tsk, u32 closid, u32 rmid)
{
	return FIELD_GET(SRMCFG_MCID_MASK, READ_ONCE(tsk->thread.srmcfg)) == rmid;
}

void resctrl_arch_pre_mount(void)
{
	/* All controllers are picked at boot in late_initcall. Nothing to do. */
}

/* No MB resource is exposed, so there is no bandwidth value to convert. */
u32 resctrl_arch_preconvert_bw(const struct rdt_resource *r, u32 val)
{
	return val;
}

int resctrl_arch_update_one(struct rdt_resource *r, struct rdt_ctrl_domain *d,
			    u32 closid, enum resctrl_conf_type t, u32 cfg_val)
{
	struct cbqri_resctrl_dom *dom;

	dom = container_of(d, struct cbqri_resctrl_dom, resctrl_ctrl_dom);

	if (!r->alloc_capable)
		return -EINVAL;

	switch (r->rid) {
	case RDT_RESOURCE_L2:
	case RDT_RESOURCE_L3:
		return cbqri_apply_cache_config_dom(dom, r, closid, t, cfg_val);
	default:
		return -EINVAL;
	}
}

int resctrl_arch_update_domains(struct rdt_resource *r, u32 closid)
{
	struct resctrl_staged_config *cfg;
	enum resctrl_conf_type t;
	struct rdt_ctrl_domain *d;
	int err = 0;

	/* Walking r->ctrl_domains, ensure it can't race with cpuhp */
	lockdep_assert_cpus_held();

	list_for_each_entry(d, &r->ctrl_domains, hdr.list) {
		for (t = 0; t < CDP_NUM_TYPES; t++) {
			cfg = &d->staged_config[t];
			if (!cfg->have_new_ctrl)
				continue;
			err = resctrl_arch_update_one(r, d, closid, t, cfg->new_ctrl);
			if (err)
				return err;
		}
	}
	return err;
}

u32 resctrl_arch_get_config(struct rdt_resource *r, struct rdt_ctrl_domain *d,
			    u32 closid, enum resctrl_conf_type type)
{
	struct cbqri_resctrl_dom *hw_dom;
	struct cbqri_controller *ctrl;
	u32 at;
	u32 val;
	int err;

	hw_dom = container_of(d, struct cbqri_resctrl_dom, resctrl_ctrl_dom);
	ctrl = hw_dom->hw_ctrl;
	val = resctrl_get_default_ctrl(r);

	if (!r->alloc_capable)
		return val;

	switch (r->rid) {
	case RDT_RESOURCE_L2:
	case RDT_RESOURCE_L3:
		at = (type == CDP_CODE) ? CBQRI_CONTROL_REGISTERS_AT_CODE :
					  CBQRI_CONTROL_REGISTERS_AT_DATA;
		err = cbqri_read_cache_config(ctrl, closid, at, &val);
		if (err < 0)
			val = resctrl_get_default_ctrl(r);
		break;
	default:
		break;
	}

	return val;
}

static int cbqri_init_domain_ctrlval(struct rdt_resource *r, struct rdt_ctrl_domain *d)
{
	u32 num_closid = resctrl_arch_get_num_closid(r);
	enum resctrl_conf_type t;
	int err = 0;
	u32 i;

	/*
	 * resctrl does not write group configuration into a domain that
	 * comes back after hotplug, so every RCID starts at the default mask.
	 */
	for (i = 0; i < num_closid; i++) {
		/*
		 * Program the default mask into both AT halves, CDP_CODE and
		 * CDP_DATA. With CDP on each write reaches one half only, so
		 * both passes are needed for a domain that is created while
		 * resctrl is mounted with -o cdp. CDP_NONE selects the same
		 * half as CDP_DATA, so it is skipped. With CDP off
		 * cbqri_apply_cache_config() mirrors each write into the other
		 * half, and non-AT controllers take AT=0 for both, so the
		 * second pass is redundant there but harmless.
		 */
		for (t = CDP_CODE; t < CDP_NUM_TYPES; t++) {
			err = resctrl_arch_update_one(r, d, i, t,
						      resctrl_get_default_ctrl(r));
			if (err)
				return err;
		}
	}
	return 0;
}

void resctrl_arch_reset_all_ctrls(struct rdt_resource *r)
{
	struct rdt_ctrl_domain *d;
	int err;

	lockdep_assert_cpus_held();

	list_for_each_entry(d, &r->ctrl_domains, hdr.list) {
		err = cbqri_init_domain_ctrlval(r, d);
		if (err)
			pr_err_ratelimited("rid=%d reset of domain %d failed (%d)\n",
					   r->rid, d->hdr.id, err);
	}
}

static struct rdt_ctrl_domain *cbqri_new_domain(struct cbqri_controller *ctrl)
{
	struct cbqri_resctrl_dom *hw_dom;
	struct rdt_ctrl_domain *domain;

	hw_dom = kzalloc_obj(*hw_dom, GFP_KERNEL);
	if (!hw_dom)
		return NULL;

	hw_dom->hw_ctrl = ctrl;
	domain = &hw_dom->resctrl_ctrl_dom;

	INIT_LIST_HEAD(&domain->hdr.list);

	return domain;
}

/*
 * Two capacity controllers at the same cache level are interchangeable to
 * resctrl only if they expose identical caps, since resctrl publishes one
 * set of caps per rid but any of the level's controllers may service a
 * given RCID.
 */
static bool cbqri_cc_caps_agree(const struct cbqri_controller *a,
				const struct cbqri_controller *b)
{
	return a->rcid_count == b->rcid_count &&
	       a->cc.ncblks == b->cc.ncblks &&
	       a->cc.supports_alloc_at_code == b->cc.supports_alloc_at_code &&
	       a->alloc_capable == b->alloc_capable;
}

/* An alloc-capable capacity controller at the cache level rid stands for. */
static bool cbqri_ctrl_backs_rid(const struct cbqri_controller *ctrl, int rid)
{
	return ctrl->type == CBQRI_CONTROLLER_TYPE_CAPACITY &&
	       ctrl->alloc_capable &&
	       cbqri_cache_level_to_rid(ctrl->cache.cache_level) == rid;
}

/*
 * True when another capacity controller is registered for the cache of
 * ctrl. Programming several controllers of one cache is not supported.
 */
static bool cbqri_cache_is_shared(struct cbqri_controller **all, int nr_all,
				  const struct cbqri_controller *ctrl)
{
	int i;

	for (i = 0; i < nr_all; i++) {
		if (all[i] != ctrl &&
		    all[i]->type == CBQRI_CONTROLLER_TYPE_CAPACITY &&
		    all[i]->cache.cache_level == ctrl->cache.cache_level &&
		    all[i]->cache.cache_id == ctrl->cache.cache_id)
			return true;
	}

	return false;
}

/*
 * Fetch the registered controllers once and keep, per cache level
 * (L2/L3), every capacity controller (CC) that backs the corresponding
 * RDT_RESOURCE_L*. When more than one CC sits at the same level (e.g. one
 * per socket) they must agree on rcid_count / ncblks /
 * supports_alloc_at_code, since resctrl exposes a single set of caps per
 * rid. A level whose controllers disagree is dropped, but the other level
 * is still picked. A cache with more than one CC is left out. Controllers
 * registered after this point are not part of any set and resctrl never
 * sees them.
 */
static int cbqri_resctrl_pick_caches(void)
{
	struct cbqri_controller *ctrl;
	int nr_all, i, rid;
	struct cbqri_controller **all __free(kfree) =
		cbqri_get_controllers(&nr_all);

	if (!all)
		return -ENOMEM;

	for (rid = 0; rid < RDT_NUM_RESOURCES; rid++) {
		struct cbqri_resctrl_res *hw_res = &cbqri_resctrl_resources[rid];
		unsigned int n = 0;

		for (i = 0; i < nr_all; i++) {
			if (cbqri_ctrl_backs_rid(all[i], rid))
				n++;
		}
		if (!n)
			continue;

		hw_res->ctrls = kcalloc(n, sizeof(*hw_res->ctrls), GFP_KERNEL);
		if (!hw_res->ctrls)
			return -ENOMEM;

		for (i = 0; i < nr_all; i++) {
			ctrl = all[i];
			if (!cbqri_ctrl_backs_rid(ctrl, rid))
				continue;

			if (cbqri_cache_is_shared(all, nr_all, ctrl)) {
				pr_warn("CC at %pa shares L%u cache id %u with another controller, skipping\n",
					&ctrl->addr, ctrl->cache.cache_level,
					ctrl->cache.cache_id);
				continue;
			}

			if (hw_res->nr_ctrls &&
			    !cbqri_cc_caps_agree(hw_res->ctrls[0], ctrl)) {
				pr_err("L%u controllers have mismatched capabilities, skipping this level\n",
				       ctrl->cache.cache_level);
				kfree(hw_res->ctrls);
				hw_res->ctrls = NULL;
				hw_res->nr_ctrls = 0;
				break;
			}

			hw_res->ctrls[hw_res->nr_ctrls++] = ctrl;
		}

		/* Nothing was picked for this level. */
		if (!hw_res->nr_ctrls) {
			kfree(hw_res->ctrls);
			hw_res->ctrls = NULL;
		}
	}

	return 0;
}

/*
 * Fill the rdt_resource fields for one picked rid. An rid with no picked
 * controller keeps alloc_capable clear, so resctrl treats it as a dummy,
 * not-capable resource and skips it.
 */
static void cbqri_resctrl_control_init(struct cbqri_resctrl_res *cbqri_res)
{
	struct rdt_resource *res = &cbqri_res->resctrl_res;
	struct cbqri_controller *ctrl;

	if (!cbqri_res->nr_ctrls)
		return;
	ctrl = cbqri_res->ctrls[0];

	switch (res->rid) {
	case RDT_RESOURCE_L2:
	case RDT_RESOURCE_L3:
		res->name = (res->rid == RDT_RESOURCE_L2) ? "L2" : "L3";
		res->schema_fmt = RESCTRL_SCHEMA_BITMAP;
		res->ctrl_scope = (res->rid == RDT_RESOURCE_L2) ?
				    RESCTRL_L2_CACHE : RESCTRL_L3_CACHE;
		res->cache.cbm_len = ctrl->cc.ncblks;
		res->cache.shareable_bits = 0;
		res->cache.min_cbm_bits = 1;
		/*
		 * cc_block_mask is one bit per capacity block with no
		 * contiguity rule.
		 */
		res->cache.arch_has_sparse_bitmasks = true;
		res->cdp_capable = ctrl->cc.supports_alloc_at_code;
		res->alloc_capable = ctrl->alloc_capable;
		break;
	default:
		break;
	}
}

/*
 * Create, online, and list-insert a fresh ctrl_domain backing ctrl on
 * resource res, seeded with cpu and identified by dom_id. Caller must
 * hold cbqri_domain_list_lock, must have already verified that no
 * existing ctrl_domain on res carries this id, and passes the list
 * position cbqri_find_ctrl_domain() returned for it as pos.
 */
static struct rdt_ctrl_domain *cbqri_create_ctrl_domain(struct cbqri_controller *ctrl,
							struct rdt_resource *res,
							unsigned int cpu, int dom_id,
							struct list_head *pos)
{
	struct rdt_ctrl_domain *domain;
	int err;

	domain = cbqri_new_domain(ctrl);
	if (!domain)
		return ERR_PTR(-ENOMEM);

	cpumask_set_cpu(cpu, &domain->hdr.cpu_mask);
	domain->hdr.id = dom_id;
	domain->hdr.type = RESCTRL_CTRL_DOMAIN;
	domain->hdr.rid = res->rid;

	err = cbqri_init_domain_ctrlval(res, domain);
	if (err)
		goto free;

	err = resctrl_online_ctrl_domain(res, domain);
	if (err)
		goto free;

	/*
	 * Publish only after the domain is fully initialized and online, so a
	 * reader walking the RCU list never sees a half-built domain.
	 */
	list_add_tail_rcu(&domain->hdr.list, pos);

	return domain;
free:
	kfree(container_of(domain, struct cbqri_resctrl_dom, resctrl_ctrl_dom));
	return ERR_PTR(err);
}

/*
 * Remove a CPU from the domain at each level whose cache it shares. The
 * domain is looked up by the CPU's own cache id and the lookup returns NULL
 * if that level has no domain with this id. Caller holds
 * cbqri_domain_list_lock.
 */
static void cbqri_detach_cpu_from_all_ctrls(unsigned int cpu)
{
	static const u32 levels[] = { 2, 3 };
	struct cbqri_resctrl_res *hw_res;
	struct rdt_ctrl_domain *d;
	struct rdt_resource *res;
	struct cacheinfo *ci;
	int i, rid;

	lockdep_assert_held(&cbqri_domain_list_lock);

	for (i = 0; i < ARRAY_SIZE(levels); i++) {
		ci = get_cpu_cacheinfo_level(cpu, levels[i]);
		if (!ci)
			continue;

		rid = cbqri_cache_level_to_rid(levels[i]);
		hw_res = &cbqri_resctrl_resources[rid];
		if (!hw_res->nr_ctrls)
			continue;

		res = &hw_res->resctrl_res;
		d = cbqri_find_ctrl_domain(&res->ctrl_domains, ci->id, NULL);
		if (!d)
			continue;

		cpumask_clear_cpu(cpu, &d->hdr.cpu_mask);
		if (cpumask_empty(&d->hdr.cpu_mask)) {
			list_del_rcu(&d->hdr.list);
			synchronize_rcu();
			resctrl_offline_ctrl_domain(res, d);
			kfree(container_of(d, struct cbqri_resctrl_dom,
					   resctrl_ctrl_dom));
		}
	}
}

/*
 * Attach a CPU to the picked capacity controller at each cache level whose
 * cache the CPU shares. A missing controller or a failed domain creation
 * does not fail the CPU online. The CPU is left out of that level with a
 * warning, since bringing the CPU up matters more than controlling its
 * cache traffic. Caller holds cbqri_domain_list_lock.
 */
static void cbqri_attach_cpu_to_all_ctrls(unsigned int cpu)
{
	static const u32 levels[] = { 2, 3 };
	struct cbqri_resctrl_res *hw_res;
	struct cbqri_controller *ctrl;
	struct rdt_ctrl_domain *d;
	struct list_head *pos;
	struct cacheinfo *ci;
	int i, rid;

	lockdep_assert_held(&cbqri_domain_list_lock);

	for (i = 0; i < ARRAY_SIZE(levels); i++) {
		ci = get_cpu_cacheinfo_level(cpu, levels[i]);
		if (!ci)
			continue;

		rid = cbqri_cache_level_to_rid(levels[i]);
		hw_res = &cbqri_resctrl_resources[rid];
		if (!hw_res->nr_ctrls)
			continue;

		ctrl = cbqri_resctrl_find_ctrl(hw_res, ci->id);
		if (!ctrl) {
			pr_warn_once("no L%u controller for cache id %u, CPU %u is not controlled at this level\n",
				     levels[i], ci->id, cpu);
			continue;
		}

		d = cbqri_find_ctrl_domain(&hw_res->resctrl_res.ctrl_domains,
					   ci->id, &pos);
		if (d) {
			cpumask_set_cpu(cpu, &d->hdr.cpu_mask);
			continue;
		}

		d = cbqri_create_ctrl_domain(ctrl, &hw_res->resctrl_res, cpu,
					     ci->id, pos);
		if (IS_ERR(d))
			pr_warn("L%u domain for cache id %u failed (%pe), CPU %u is not in a resctrl domain at this level\n",
				levels[i], ci->id, d, cpu);
	}
}

/* Undo cbqri_resctrl_setup(). Only reached before resctrl_init() succeeded. */
static void cbqri_resctrl_teardown(void)
{
	int rid;

	for (rid = 0; rid < RDT_NUM_RESOURCES; rid++) {
		struct cbqri_resctrl_res *hw_res = &cbqri_resctrl_resources[rid];

		kfree(hw_res->ctrls);
		hw_res->ctrls = NULL;
		hw_res->nr_ctrls = 0;
		hw_res->cdp_enabled = false;
		hw_res->resctrl_res.alloc_capable = false;
		hw_res->resctrl_res.cdp_capable = false;
	}
}

static int cbqri_resctrl_setup(void)
{
	int rid;
	int err;

	for (rid = 0; rid < RDT_NUM_RESOURCES; rid++) {
		struct rdt_resource *res = &cbqri_resctrl_resources[rid].resctrl_res;

		res->rid = rid;
		INIT_LIST_HEAD(&res->ctrl_domains);
		INIT_LIST_HEAD(&res->mon_domains);
	}

	err = cbqri_resctrl_pick_caches();
	if (err)
		goto teardown;

	for (rid = 0; rid < RDT_NUM_RESOURCES; rid++)
		cbqri_resctrl_control_init(&cbqri_resctrl_resources[rid]);

	if (!cbqri_resctrl_any_alloc_capable()) {
		pr_debug("no resctrl-capable CBQRI controllers found\n");
		err = -ENODEV;
		goto teardown;
	}

	return 0;

teardown:
	cbqri_resctrl_teardown();
	return err;
}

static int cbqri_resctrl_online_cpu(unsigned int cpu)
{
	mutex_lock(&cbqri_domain_list_lock);
	cbqri_attach_cpu_to_all_ctrls(cpu);
	mutex_unlock(&cbqri_domain_list_lock);

	/*
	 * Seed the per-CPU default RCID/MCID to the reserved (0, 0) pair and
	 * notify the resctrl core so it tracks this CPU in the default group.
	 */
	resctrl_arch_set_cpu_default_closid_rmid(cpu, 0, 0);
	resctrl_online_cpu(cpu);
	return 0;
}

static int cbqri_resctrl_offline_cpu(unsigned int cpu)
{
	resctrl_offline_cpu(cpu);

	mutex_lock(&cbqri_domain_list_lock);
	cbqri_detach_cpu_from_all_ctrls(cpu);
	mutex_unlock(&cbqri_domain_list_lock);

	/* The CPU comes back in the default group. */
	resctrl_arch_set_cpu_default_closid_rmid(cpu, 0, 0);
	return 0;
}

/*
 * Same order as x86: the cpuhp callbacks build the domains first and
 * resctrl_init() runs last, so a failure here has no filesystem state
 * to unwind and cpuhp_remove_state() takes the domains down again.
 */
static int __init cbqri_arch_late_init(void)
{
	int err, state;

	if (!riscv_isa_extension_available(NULL, SSQOSID))
		return -ENODEV;

	err = cbqri_resctrl_setup();
	if (err)
		return err;

	state = cpuhp_setup_state(CPUHP_AP_ONLINE_DYN, "cbqri:online",
				  cbqri_resctrl_online_cpu,
				  cbqri_resctrl_offline_cpu);
	if (state < 0) {
		err = state;
		goto teardown;
	}

	err = resctrl_init();
	if (err) {
		cpuhp_remove_state(state);
		goto teardown;
	}

	return 0;

teardown:
	cbqri_resctrl_teardown();
	return err;
}
late_initcall(cbqri_arch_late_init);
