// SPDX-License-Identifier: GPL-2.0-only
/*
 * Stream classification service (SCS) and mirrored SCS (MSCS)
 *
 * Copyright (C) 2026 Felix Fietkau <nbd@nbd.name>
 */
#include <linux/export.h>
#include <linux/ieee80211.h>
#include <net/cfg80211.h>
#include "driver-ops.h"
#include "ieee80211_i.h"
#include "sta_info.h"

/* An hour, in TUs of 1024 microseconds */
#define IEEE80211_MSCS_TIMEOUT_MAX_TU	3515625

#define IEEE80211_MSCS_MAX		16
#define IEEE80211_MSCS_ENTRIES_MAX	64

/* The hashed bytes must hold no padding between the MSCS and the key */
static_assert(offsetofend(struct ieee80211_flow_hkey, key) ==
	      sizeof(struct ieee80211_mscs_sta *) +
	      sizeof(struct cfg80211_flow_key));

static const struct rhashtable_params flow_rht_params = {
	.head_offset = offsetof(struct ieee80211_flow_entry, node),
	.key_offset = offsetof(struct ieee80211_flow_entry, hkey),
	.key_len = offsetofend(struct ieee80211_flow_hkey, key),
	.automatic_shrinking = true,
};

static size_t ieee80211_scs_rule_size(const struct cfg80211_scs_desc *desc)
{
	return ALIGN(struct_size(desc, tclas, desc->n_tclas) +
		     desc->qos_char_len, __alignof__(*desc));
}

static void *ieee80211_scs_rule_copy(const struct cfg80211_scs_desc *src,
				     void *pos)
{
	size_t len = struct_size(src, tclas, src->n_tclas);
	struct cfg80211_scs_desc *dst = pos;

	memcpy(dst, src, len);
	/* A restart replays the stored rule to the driver as an add */
	dst->req_type = NL80211_SCS_REQ_ADD;
	pos += len;

	if (src->qos_char_len) {
		memcpy(pos, src->qos_char, src->qos_char_len);
		dst->qos_char = pos;
	} else {
		dst->qos_char = NULL;
	}

	return PTR_ALIGN(pos + src->qos_char_len, __alignof__(*dst));
}

static u8 ieee80211_scs_rule_find(struct cfg80211_scs_desc * const *rule,
				  u8 n_rules, u8 id)
{
	u8 i;

	for (i = 0; i < n_rules; i++)
		if (rule[i]->id == id)
			break;

	return i;
}

static size_t ieee80211_scs_sta_head(unsigned int n_rules)
{
	struct ieee80211_scs_sta *scs;

	return ALIGN(struct_size(scs, rule, n_rules),
		     __alignof__(struct cfg80211_scs_desc));
}

/*
 * Size for every rule that can end up in the set, so that nothing can fail
 * once the request is applied.
 */
static size_t ieee80211_scs_sta_size(const struct ieee80211_scs_sta *old,
				     struct cfg80211_scs_desc * const *desc,
				     u8 n_desc, unsigned int n_alloc)
{
	size_t size = ieee80211_scs_sta_head(n_alloc);
	unsigned int i;

	for (i = 0; old && i < old->n_rules; i++)
		size += ieee80211_scs_rule_size(old->rule[i]);

	for (i = 0; i < n_desc; i++)
		size += ieee80211_scs_rule_size(desc[i]);

	return size;
}

/*
 * @rule points into the old set and into the request, so copy each rule.
 * The block was sized for @n_alloc rules.
 */
static void ieee80211_scs_sta_fill(struct ieee80211_scs_sta *scs,
				   struct cfg80211_scs_desc * const *rule,
				   u8 n_rules, unsigned int n_alloc)
{
	void *pos = (void *)scs + ieee80211_scs_sta_head(n_alloc);
	u8 i;

	/* Set before the array is filled, for __counted_by() */
	scs->n_rules = n_rules;

	for (i = 0; i < n_rules; i++) {
		scs->rule[i] = pos;
		pos = ieee80211_scs_rule_copy(rule[i], pos);
	}
}

static bool ieee80211_mscs_lookup(struct sta_info *sta,
				  struct ieee80211_mscs_sta *mscs,
				  const struct cfg80211_flow_info *info,
				  struct cfg80211_scs_verdict *verdict)
{
	struct ieee80211_flow_entry *entry;
	struct ieee80211_flow_hkey hkey;

	if (!(info->present & BIT(CFG80211_FLOW_F_ETH_DA))) {
		verdict->undecided = true;

		return false;
	}

	if (!ether_addr_equal(info->key.da, mscs->client))
		return false;

	hkey.mscs = mscs;
	if (!cfg80211_flow_key_build(info, mscs->layout, CFG80211_FLOW_AS_IS,
				     &hkey.key)) {
		verdict->undecided = true;

		return false;
	}

	entry = rhashtable_lookup(&sta->sdata->bss->flow_tbl, &hkey,
				  flow_rht_params);
	if (!entry)
		return false;

	verdict->up = min_t(u8, READ_ONCE(entry->up), mscs->up_limit);
	verdict->match = true;

	return true;
}

static bool ieee80211_flow_lookup(struct sta_info *sta,
				  const struct cfg80211_flow_info *info,
				  struct cfg80211_scs_verdict *verdict)
{
	struct ieee80211_mscs_sta *mscs;
	struct ieee80211_scs_sta *scs;

	memset(verdict, 0, sizeof(*verdict));

	scs = rcu_dereference(sta->scs);
	if (scs) {
		cfg80211_scs_evaluate(scs->rule, scs->n_rules, info, verdict);
		if (verdict->match)
			return true;
	}

	/* An SCS match takes precedence over the MSCS */
	list_for_each_entry_rcu(mscs, &sta->mscs, list)
		if (ieee80211_mscs_lookup(sta, mscs, info, verdict))
			return true;

	return false;
}

/**
 * ieee80211_flow_classify - give an MSDU the user priority of its stream
 *
 * @sta: the receiver
 * @skb: the MSDU, in IEEE 802.3 format
 *
 * Return: %true when it set skb->priority, %false to leave the frame to the
 *	QoS map.
 */
bool ieee80211_flow_classify(struct sta_info *sta, struct sk_buff *skb)
{
	struct cfg80211_scs_verdict verdict;
	struct cfg80211_flow_info info;

	if (!rcu_access_pointer(sta->scs) && list_empty(&sta->mscs))
		return false;

	if (!cfg80211_flow_parse(skb, &info))
		return false;

	if (!ieee80211_flow_lookup(sta, &info, &verdict))
		return false;

	skb->priority = verdict.up;

	return true;
}

int ieee80211_sta_flow_prio(struct ieee80211_sta *pubsta,
			    const struct cfg80211_flow_info *info, int dscp,
			    u8 *prio)
{
	struct sta_info *sta = container_of(pubsta, struct sta_info, sta);
	struct cfg80211_scs_verdict verdict;
	struct mac80211_qos_map *qos_map;
	bool match;

	/* Like ieee80211_select_queue(), which sends these as best effort */
	if (!pubsta->wme) {
		*prio = 0;

		return 0;
	}

	match = ieee80211_flow_lookup(sta, info, &verdict);
	if (verdict.undecided)
		return -EOPNOTSUPP;

	if (match) {
		*prio = verdict.up;

		return 0;
	}

	if (dscp < 0)
		return 0;

	qos_map = rcu_dereference(sta->sdata->qos_map);
	*prio = cfg80211_dscp_to_up(dscp, qos_map ? &qos_map->qos_map : NULL);

	return 0;
}
EXPORT_SYMBOL(ieee80211_sta_flow_prio);

static void ieee80211_flow_entry_free(struct ieee80211_if_ap *ap,
				      struct ieee80211_flow_entry *entry)
{
	rhashtable_remove_fast(&ap->flow_tbl, &entry->node, flow_rht_params);
	list_del(&entry->list);
	kfree_rcu(entry, rcu_head);
}

/* The caller holds @mscs->lock unless nothing else can reach the list */
static void ieee80211_flow_purge(struct ieee80211_if_ap *ap,
				 struct ieee80211_mscs_sta *mscs)
{
	struct ieee80211_flow_entry *entry, *tmp;

	list_for_each_entry_safe(entry, tmp, &mscs->entries, list)
		ieee80211_flow_entry_free(ap, entry);

	mscs->n_entries = 0;
}

static struct ieee80211_flow_entry *
ieee80211_flow_expired_find(struct ieee80211_mscs_sta *mscs)
{
	struct ieee80211_flow_entry *entry;

	lockdep_assert_held(&mscs->lock);

	list_for_each_entry(entry, &mscs->entries, list)
		if (time_after_eq(jiffies, READ_ONCE(entry->last_update) +
					   mscs->timeout))
			return entry;

	return NULL;
}

/*
 * An expired entry survives while the hardware still forwards its flow. The
 * offloaded uplink frames do not reach the learn path, so the flow is dropped
 * from the hardware, and a changed priority is learned from its next frames.
 * An entry that does expire is dropped as well, since it carries the learned
 * priority.
 */
static bool ieee80211_flow_entry_refresh(struct ieee80211_sub_if_data *sdata,
					 struct sta_info *sta,
					 struct ieee80211_mscs_sta *mscs,
					 struct ieee80211_flow_entry *entry)
{
	struct ieee80211_flow_match match = {
		.key = &entry->hkey.key,
		.fields = mscs->layout,
	};
	struct ieee80211_flow_stats stats = {};
	int err;

	err = drv_flow_offload_stats(sdata->local, sta->sdata, sta, &match,
				     &stats);
	if (err != -ENOENT)
		drv_flow_offload_flush(sdata->local, sta->sdata, sta, &match);

	if (err || time_after_eq(jiffies, stats.lastused + mscs->timeout))
		return false;

	WRITE_ONCE(entry->last_update, stats.lastused);

	return true;
}

/* Return the time until the next entry expires, zero when none is left */
static unsigned long ieee80211_flow_gc_mscs(struct ieee80211_sub_if_data *sdata,
					    struct sta_info *sta,
					    struct ieee80211_mscs_sta *mscs)
{
	struct ieee80211_flow_entry *entry;
	unsigned long delay = 0;
	unsigned long now;

	/*
	 * Entries are freed only by this work and by an MSCS change, both under
	 * the wiphy lock, so @entry stays valid outside the spinlock.
	 */
	while (true) {
		spin_lock_bh(&mscs->lock);
		entry = ieee80211_flow_expired_find(mscs);
		spin_unlock_bh(&mscs->lock);
		if (!entry)
			break;

		if (ieee80211_flow_entry_refresh(sdata, sta, mscs, entry))
			continue;

		spin_lock_bh(&mscs->lock);
		ieee80211_flow_entry_free(&sdata->u.ap, entry);
		mscs->n_entries--;
		spin_unlock_bh(&mscs->lock);
	}

	spin_lock_bh(&mscs->lock);

	now = jiffies;
	list_for_each_entry(entry, &mscs->entries, list) {
		unsigned long dead = READ_ONCE(entry->last_update) +
				     mscs->timeout;
		unsigned long left = time_after(dead, now) ? dead - now : 1;

		if (!delay || left < delay)
			delay = left;
	}

	spin_unlock_bh(&mscs->lock);

	return delay;
}

static unsigned long ieee80211_flow_gc_sta(struct ieee80211_sub_if_data *sdata,
					   struct sta_info *sta)
{
	struct ieee80211_mscs_sta *mscs;
	unsigned long delay = 0;

	lockdep_assert_wiphy(sdata->local->hw.wiphy);

	list_for_each_entry(mscs, &sta->mscs, list) {
		unsigned long mscs_delay = ieee80211_flow_gc_mscs(sdata, sta,
								  mscs);

		if (mscs_delay && (!delay || mscs_delay < delay))
			delay = mscs_delay;
	}

	return delay;
}

static void ieee80211_flow_gc_work(struct wiphy *wiphy, struct wiphy_work *work)
{
	struct ieee80211_sub_if_data *sdata;
	struct ieee80211_if_ap *ap;
	unsigned long delay = 0;
	struct sta_info *sta;
	int kick;

	ap = container_of(work, struct ieee80211_if_ap, flow_gc_work.work);
	sdata = container_of(ap, struct ieee80211_sub_if_data, u.ap);
	kick = atomic_read(&ap->flow_gc_kick);

	list_for_each_entry(sta, &sdata->local->sta_list, list) {
		unsigned long sta_delay;

		if (sta->sdata->bss != ap)
			continue;

		sta_delay = ieee80211_flow_gc_sta(sdata, sta);
		if (sta_delay && (!delay || sta_delay < delay))
			delay = sta_delay;
	}

	if (delay)
		wiphy_delayed_work_queue(wiphy, &ap->flow_gc_work, delay);

	/* The requeue can replace the kick of an insert during the walk */
	smp_mb();
	if (atomic_read(&ap->flow_gc_kick) != kick)
		wiphy_delayed_work_queue(wiphy, &ap->flow_gc_work, 1);
}

static void ieee80211_flow_flush_mscs(struct ieee80211_sub_if_data *sdata,
				      struct sta_info *sta,
				      struct ieee80211_mscs_sta *mscs)
{
	while (true) {
		struct ieee80211_flow_match match = {
			.fields = mscs->layout,
		};
		struct ieee80211_flow_entry *entry;
		struct cfg80211_flow_key key;
		bool found = false;

		spin_lock_bh(&mscs->lock);
		list_for_each_entry(entry, &mscs->entries, list) {
			if (!READ_ONCE(entry->flush))
				continue;

			WRITE_ONCE(entry->flush, false);
			key = entry->hkey.key;
			found = true;
			break;
		}
		spin_unlock_bh(&mscs->lock);

		if (!found)
			return;

		match.key = &key;
		drv_flow_offload_flush(sdata->local, sta->sdata, sta, &match);
	}
}

static void ieee80211_flow_flush_sta(struct ieee80211_sub_if_data *sdata,
				     struct sta_info *sta)
{
	struct ieee80211_mscs_sta *mscs;

	lockdep_assert_wiphy(sdata->local->hw.wiphy);

	list_for_each_entry(mscs, &sta->mscs, list)
		ieee80211_flow_flush_mscs(sdata, sta, mscs);
}

static void ieee80211_flow_flush_work(struct wiphy *wiphy,
				      struct wiphy_work *work)
{
	struct ieee80211_sub_if_data *sdata;
	struct ieee80211_if_ap *ap;
	struct sta_info *sta;

	ap = container_of(work, struct ieee80211_if_ap, flow_flush_work);
	sdata = container_of(ap, struct ieee80211_sub_if_data, u.ap);

	list_for_each_entry(sta, &sdata->local->sta_list, list) {
		if (sta->sdata->bss != ap)
			continue;

		ieee80211_flow_flush_sta(sdata, sta);
	}
}

int ieee80211_flow_tbl_init(struct ieee80211_sub_if_data *sdata)
{
	wiphy_delayed_work_init(&sdata->u.ap.flow_gc_work,
				ieee80211_flow_gc_work);
	wiphy_work_init(&sdata->u.ap.flow_flush_work,
			ieee80211_flow_flush_work);

	return rhashtable_init(&sdata->u.ap.flow_tbl, &flow_rht_params);
}

static void ieee80211_flow_tbl_free(void *ptr, void *arg)
{
	struct ieee80211_flow_entry *entry = ptr;

	kfree(entry);
}

void ieee80211_flow_tbl_destroy(struct ieee80211_sub_if_data *sdata)
{
	wiphy_delayed_work_cancel(sdata->local->hw.wiphy,
				  &sdata->u.ap.flow_gc_work);
	wiphy_work_cancel(sdata->local->hw.wiphy, &sdata->u.ap.flow_flush_work);
	rhashtable_free_and_destroy(&sdata->u.ap.flow_tbl,
				    ieee80211_flow_tbl_free, NULL);
}

static void ieee80211_flow_insert(struct ieee80211_sub_if_data *sdata,
				  struct ieee80211_mscs_sta *mscs,
				  const struct ieee80211_flow_hkey *hkey, u8 up)
{
	struct ieee80211_flow_entry *entry, *other;
	bool flush = false;
	bool first;

	entry = kzalloc_obj(*entry, GFP_ATOMIC);
	if (!entry)
		return;

	entry->hkey.mscs = hkey->mscs;
	entry->hkey.key = hkey->key;
	entry->up = up;
	entry->last_update = jiffies;
	/* The hardware entries of this flow were bound without this priority */
	entry->flush = true;

	spin_lock_bh(&mscs->lock);

	/* The MSCS may have been changed or removed, which emptied this list */
	if (mscs->removed)
		goto drop;

	if (mscs->n_entries >= IEEE80211_MSCS_ENTRIES_MAX)
		goto drop;

	other = rhashtable_lookup_get_insert_fast(&sdata->bss->flow_tbl,
						  &entry->node,
						  flow_rht_params);
	if (other) {
		/* Concurrent insert of the same key, the last writer wins */
		if (!IS_ERR(other)) {
			flush = READ_ONCE(other->up) != up;
			WRITE_ONCE(other->up, up);
			WRITE_ONCE(other->last_update, jiffies);
			if (flush)
				WRITE_ONCE(other->flush, true);
		}

		goto drop;
	}

	list_add_tail(&entry->list, &mscs->entries);
	first = mscs->n_entries++ == 0;
	spin_unlock_bh(&mscs->lock);

	/* The work requeues itself while entries remain */
	if (first) {
		atomic_inc(&sdata->bss->flow_gc_kick);
		/* Pairs with the smp_mb() at the end of the collection */
		smp_mb__after_atomic();
		wiphy_delayed_work_queue(sdata->local->hw.wiphy,
					 &sdata->bss->flow_gc_work, 1);
	}

	wiphy_work_queue(sdata->local->hw.wiphy, &sdata->bss->flow_flush_work);

	return;

drop:
	spin_unlock_bh(&mscs->lock);
	kfree(entry);

	if (flush)
		wiphy_work_queue(sdata->local->hw.wiphy,
				 &sdata->bss->flow_flush_work);
}

static void ieee80211_flow_learn_mscs(struct ieee80211_sub_if_data *sdata,
				      struct ieee80211_mscs_sta *mscs,
				      const struct cfg80211_flow_info *info,
				      u8 up)
{
	struct ieee80211_flow_entry *entry;
	struct ieee80211_flow_hkey hkey;

	hkey.mscs = mscs;
	if (!cfg80211_flow_key_build(info, mscs->layout,
				     CFG80211_FLOW_MIRRORED, &hkey.key))
		return;

	entry = rhashtable_lookup(&sdata->bss->flow_tbl, &hkey,
				  flow_rht_params);
	if (!entry) {
		ieee80211_flow_insert(sdata, mscs, &hkey, up);
		return;
	}

	WRITE_ONCE(entry->last_update, jiffies);
	if (READ_ONCE(entry->up) == up)
		return;

	WRITE_ONCE(entry->up, up);
	WRITE_ONCE(entry->flush, true);
	wiphy_work_queue(sdata->local->hw.wiphy, &sdata->bss->flow_flush_work);
}

/**
 * ieee80211_flow_learn - record the user priority of an uplink flow
 *
 * @rx: the received frame, in IEEE 802.3 format
 *
 * Every MSCS of the source address learns the frame. The key is built for
 * the downlink direction, so that the transmit path can look it up as is.
 */
void ieee80211_flow_learn(struct ieee80211_rx_data *rx)
{
	struct ieee80211_sub_if_data *sdata = rx->sdata;
	const struct ethhdr *eth = (void *)rx->skb->data;
	struct ieee80211_mscs_sta *mscs;
	struct cfg80211_flow_info info;
	/* The TID from ieee80211_parse_qos(), or from a decap offload driver */
	u32 up = rx->skb->priority;
	bool parsed = false;

	if (sdata->vif.type != NL80211_IFTYPE_AP &&
	    sdata->vif.type != NL80211_IFTYPE_AP_VLAN)
		return;

	if (up > 7 || is_multicast_ether_addr(eth->h_dest))
		return;

	list_for_each_entry_rcu(mscs, &rx->sta->mscs, list) {
		if (!(mscs->up_bitmap & BIT(up)) ||
		    !ether_addr_equal(eth->h_source, mscs->client))
			continue;

		if (!parsed && !cfg80211_flow_parse(rx->skb, &info))
			return;

		parsed = true;
		ieee80211_flow_learn_mscs(sdata, mscs, &info, up);
	}
}

int ieee80211_set_scs(struct wiphy *wiphy, struct net_device *dev,
		      const u8 *peer, struct cfg80211_scs_desc * const *desc,
		      u16 *status, u8 n_desc)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_DEV_TO_SUB_IF(dev);
	struct ieee80211_scs_sta *scs, *old;
	struct cfg80211_scs_desc **rule;
	struct sta_info *sta;
	unsigned int n_alloc;
	u8 i, n_rules = 0;
	int ret;

	lockdep_assert_wiphy(wiphy);

	/* Only an AP classifies the downlink */
	if (!sdata->bss)
		return -EOPNOTSUPP;

	sta = sta_info_get_bss(sdata, peer);
	if (!sta)
		return -ENOENT;

	old = wiphy_dereference(wiphy, sta->scs);

	/* One rule per SCSID bounds the size of the new set */
	n_alloc = (old ? old->n_rules : 0) + n_desc;

	rule = kcalloc(n_alloc, sizeof(*rule), GFP_KERNEL);
	if (!rule)
		return -ENOMEM;

	/* 255 rules with 255 classifiers each exceed what kmalloc hands out */
	scs = kvzalloc(ieee80211_scs_sta_size(old, desc, n_desc, n_alloc),
		       GFP_KERNEL);
	if (!scs) {
		ret = -ENOMEM;
		goto free;
	}

	if (sdata->local->ops->sta_set_scs && sta->uploaded) {
		ret = drv_sta_set_scs(sdata->local, sdata, sta, desc, status,
				      n_desc);
		if (ret)
			goto free;
	} else {
		/* Without a driver, no traffic description can be served */
		for (i = 0; i < n_desc; i++)
			if (desc[i]->qos_char)
				status[i] = WLAN_STATUS_REQUEST_DECLINED;
	}

	if (old) {
		n_rules = old->n_rules;
		memcpy(rule, old->rule, n_rules * sizeof(*rule));
	}

	for (i = 0; i < n_desc; i++) {
		u8 at = ieee80211_scs_rule_find(rule, n_rules, desc[i]->id);

		if (desc[i]->req_type == NL80211_SCS_REQ_REMOVE) {
			if (at < n_rules) {
				n_rules--;
				memmove(&rule[at], &rule[at + 1],
					(n_rules - at) * sizeof(*rule));
			}

			continue;
		}

		if (status[i] != WLAN_STATUS_SUCCESS)
			continue;

		if (at < n_rules)
			rule[at] = desc[i];
		else
			rule[n_rules++] = desc[i];
	}

	if (n_rules) {
		ieee80211_scs_sta_fill(scs, rule, n_rules, n_alloc);
	} else {
		kvfree(scs);
		scs = NULL;
	}

	kfree(rule);

	rcu_assign_pointer(sta->scs, scs);
	if (old)
		kvfree_rcu(old, rcu_head);

	drv_flow_offload_flush(sdata->local, sdata, sta, NULL);

	return 0;

free:
	kvfree(scs);
	kfree(rule);

	return ret;
}

static struct ieee80211_mscs_sta *
ieee80211_mscs_find(struct sta_info *sta, const u8 *client, bool configured)
{
	struct ieee80211_mscs_sta *mscs;

	lockdep_assert_wiphy(sta->local->hw.wiphy);

	list_for_each_entry(mscs, &sta->mscs, list)
		if (mscs->configured == configured &&
		    ether_addr_equal(mscs->client, client))
			return mscs;

	return NULL;
}

/* The caller took @mscs off the list of the station */
static void ieee80211_mscs_free(struct ieee80211_if_ap *ap,
				struct ieee80211_mscs_sta *mscs)
{
	spin_lock_bh(&mscs->lock);
	mscs->removed = true;
	ieee80211_flow_purge(ap, mscs);
	spin_unlock_bh(&mscs->lock);

	kfree_rcu(mscs, rcu_head);
}

int ieee80211_set_mscs(struct wiphy *wiphy, struct net_device *dev,
		       const u8 *peer, struct cfg80211_mscs_desc *desc)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_DEV_TO_SUB_IF(dev);
	struct ieee80211_mscs_sta *mscs, *old;
	struct sta_info *sta;
	const u8 *client;
	u32 tu;

	lockdep_assert_wiphy(wiphy);

	/* Only an AP provides MSCS */
	if (!sdata->bss)
		return -EOPNOTSUPP;

	sta = sta_info_get_bss(sdata, peer);
	if (!sta)
		return -ENOENT;

	client = is_zero_ether_addr(desc->client) ? sta->sta.addr : desc->client;
	old = ieee80211_mscs_find(sta, client, desc->configured);

	if (desc->req_type == NL80211_SCS_REQ_REMOVE) {
		if (!old)
			return 0;

		list_del_rcu(&old->list);
		sta->n_mscs--;
		ieee80211_mscs_free(sta->sdata->bss, old);
		goto flush;
	}

	if (!old && sta->n_mscs >= IEEE80211_MSCS_MAX)
		return -ENOSPC;

	mscs = kzalloc_obj(*mscs);
	if (!mscs)
		return -ENOMEM;

	ether_addr_copy(mscs->client, client);
	mscs->configured = desc->configured;
	mscs->layout = desc->fields;
	mscs->up_bitmap = desc->up_bitmap;
	mscs->up_limit = desc->up_limit;

	/*
	 * Cap at an hour to keep tu * 1024 within the unsigned int that
	 * usecs_to_jiffies() takes. A timeout of zero jiffies would expire an
	 * entry at the next collection.
	 */
	tu = min(desc->stream_timeout, IEEE80211_MSCS_TIMEOUT_MAX_TU);
	mscs->timeout = max(1UL, usecs_to_jiffies(tu * 1024));

	spin_lock_init(&mscs->lock);
	INIT_LIST_HEAD(&mscs->entries);

	if (old) {
		list_replace_rcu(&old->list, &mscs->list);
		ieee80211_mscs_free(sta->sdata->bss, old);
	} else {
		/* The station's own requests take precedence (EasyMesh 20.2.5) */
		if (mscs->configured)
			list_add_tail_rcu(&mscs->list, &sta->mscs);
		else
			list_add_rcu(&mscs->list, &sta->mscs);

		sta->n_mscs++;
	}

flush:
	drv_flow_offload_flush(sdata->local, sdata, sta, NULL);

	return 0;
}

/*
 * A restarted device lost every stream, so program them again. A refusal
 * changes nothing here: the rule stays and mac80211 keeps classifying for it.
 */
void ieee80211_sta_scs_reconfig(struct sta_info *sta)
{
	struct ieee80211_local *local = sta->local;
	struct ieee80211_scs_sta *scs;
	u8 i;

	lockdep_assert_wiphy(local->hw.wiphy);

	scs = wiphy_dereference(local->hw.wiphy, sta->scs);
	if (!scs)
		return;

	/* One rule per call, so no status array has to be allocated */
	for (i = 0; i < scs->n_rules; i++) {
		u16 status = 0;

		drv_sta_set_scs(local, sta->sdata, sta, &scs->rule[i], &status,
				1);
	}
}

void ieee80211_sta_scs_free(struct sta_info *sta)
{
	struct ieee80211_mscs_sta *mscs, *tmp;
	struct ieee80211_scs_sta *scs;

	/* Nothing can reach the station any more, so no lock is needed */
	scs = rcu_dereference_raw(sta->scs);
	RCU_INIT_POINTER(sta->scs, NULL);
	kvfree(scs);

	list_for_each_entry_safe(mscs, tmp, &sta->mscs, list) {
		list_del(&mscs->list);
		ieee80211_flow_purge(sta->sdata->bss, mscs);
		kfree(mscs);
	}
}
