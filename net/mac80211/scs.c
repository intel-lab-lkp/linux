// SPDX-License-Identifier: GPL-2.0-only
/*
 * Stream classification service (SCS) and mirrored SCS (MSCS)
 *
 * Copyright (C) 2026 Felix Fietkau <nbd@nbd.name>
 */
#include <linux/ieee80211.h>
#include <net/cfg80211.h>
#include "ieee80211_i.h"
#include "sta_info.h"

/* An hour, in TUs of 1024 microseconds */
#define IEEE80211_MSCS_TIMEOUT_MAX_TU	3515625

#define IEEE80211_MSCS_MAX		16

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
	struct ieee80211_scs_sta *scs;

	scs = rcu_dereference(sta->scs);
	if (!scs)
		return false;

	if (!cfg80211_flow_parse(skb, &info))
		return false;

	cfg80211_scs_evaluate(scs->rule, scs->n_rules, &info, &verdict);
	if (!verdict.match)
		return false;

	skb->priority = verdict.up;

	return true;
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
		kfree(rule);
		return -ENOMEM;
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

	return 0;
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

int ieee80211_set_mscs(struct wiphy *wiphy, struct net_device *dev,
		       const u8 *peer, struct cfg80211_mscs_desc *desc)
{
	struct ieee80211_sub_if_data *sdata = IEEE80211_DEV_TO_SUB_IF(dev);
	struct ieee80211_mscs_sta *mscs, *old;
	struct sta_info *sta;
	const u8 *client;
	u32 tu;

	lockdep_assert_wiphy(wiphy);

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
		kfree_rcu(old, rcu_head);

		return 0;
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

	if (old) {
		list_replace_rcu(&old->list, &mscs->list);
		kfree_rcu(old, rcu_head);
	} else {
		/* The station's own requests take precedence (EasyMesh 20.2.5) */
		if (mscs->configured)
			list_add_tail_rcu(&mscs->list, &sta->mscs);
		else
			list_add_rcu(&mscs->list, &sta->mscs);

		sta->n_mscs++;
	}

	return 0;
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
		kfree(mscs);
	}
}
