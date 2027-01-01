/*
 * Copyright 2006, Red Hat, Inc., Dave Jones
 * Released under the General Public License (GPL).
 *
 * This file contains the linked list validation and error reporting for
 * LIST_HARDENED and DEBUG_LIST.
 */

#include <linux/export.h>
#include <linux/list.h>
#include <linux/bug.h>
#include <linux/kernel.h>
#include <linux/rculist.h>
#include <linux/rculist_nulls.h>

/*
 * Check that the data structures for the list manipulations are reasonably
 * valid. Failures here indicate memory corruption (and possibly an exploit
 * attempt).
 */

__list_valid_slowpath
bool __list_add_valid_or_report(struct list_head *new, struct list_head *prev,
				struct list_head *next)
{
	if (CHECK_DATA_CORRUPTION(prev == NULL, NULL,
			"list_add corruption. prev is NULL.\n") ||
	    CHECK_DATA_CORRUPTION(next == NULL, NULL,
			"list_add corruption. next is NULL.\n") ||
	    CHECK_DATA_CORRUPTION(next->prev != prev, next,
			"list_add corruption. next->prev should be prev (%px), but was %px. (next=%px).\n",
			prev, next->prev, next) ||
	    CHECK_DATA_CORRUPTION(prev->next != next, prev,
			"list_add corruption. prev->next should be next (%px), but was %px. (prev=%px).\n",
			next, prev->next, prev) ||
	    CHECK_DATA_CORRUPTION(new == prev || new == next, NULL,
			"list_add double add: new=%px, prev=%px, next=%px.\n",
			new, prev, next))
		return false;

	return true;
}
EXPORT_SYMBOL(__list_add_valid_or_report);

__list_valid_slowpath
bool __list_del_entry_valid_or_report(struct list_head *entry)
{
	struct list_head *prev, *next;

	prev = entry->prev;
	next = entry->next;

	if (CHECK_DATA_CORRUPTION(next == NULL, NULL,
			"list_del corruption, %px->next is NULL\n", entry) ||
	    CHECK_DATA_CORRUPTION(prev == NULL, NULL,
			"list_del corruption, %px->prev is NULL\n", entry) ||
	    CHECK_DATA_CORRUPTION(next == LIST_POISON1, next,
			"list_del corruption, %px->next is LIST_POISON1 (%px)\n",
			entry, LIST_POISON1) ||
	    CHECK_DATA_CORRUPTION(prev == LIST_POISON2, prev,
			"list_del corruption, %px->prev is LIST_POISON2 (%px)\n",
			entry, LIST_POISON2) ||
	    CHECK_DATA_CORRUPTION(prev->next != entry, prev,
			"list_del corruption. prev->next should be %px, but was %px. (prev=%px)\n",
			entry, prev->next, prev) ||
	    CHECK_DATA_CORRUPTION(next->prev != entry, next,
			"list_del corruption. next->prev should be %px, but was %px. (next=%px)\n",
			entry, next->prev, next))
		return false;

	return true;
}
EXPORT_SYMBOL(__list_del_entry_valid_or_report);

__list_valid_slowpath
bool __hlist_add_valid_or_report(struct hlist_node *new,
				 struct hlist_node **pprev,
				 struct hlist_node *next)
{
	if (CHECK_DATA_CORRUPTION(pprev == NULL, NULL,
			"hlist_add corruption. pprev is NULL.\n") ||
	    CHECK_DATA_CORRUPTION(pprev == LIST_POISON2, NULL,
			"hlist_add corruption. pprev is LIST_POISON2 (%px). (next=%px).\n",
			LIST_POISON2, next) ||
	    CHECK_DATA_CORRUPTION(*pprev != next, pprev,
			"hlist_add corruption. *pprev should be next (%px), but was %px. (pprev=%px).\n",
			next, *pprev, pprev) ||
	    CHECK_DATA_CORRUPTION(next && next->pprev != pprev, next,
			"hlist_add corruption. next->pprev should be pprev (%px), but was %px. (next=%px).\n",
			pprev, next->pprev, next) ||
	    CHECK_DATA_CORRUPTION(new == next || pprev == &new->next, NULL,
			"hlist_add double add: new=%px, pprev=%px, next=%px.\n",
			new, pprev, next))
		return false;

	return true;
}
EXPORT_SYMBOL(__hlist_add_valid_or_report);

__list_valid_slowpath
bool __hlist_del_valid_or_report(struct hlist_node *node)
{
	struct hlist_node *next = node->next;
	struct hlist_node **pprev = node->pprev;

	/* See hlist_add_fake(). */
	if (pprev == &node->next && !next)
		return true;

	if (CHECK_DATA_CORRUPTION(pprev == NULL, NULL,
			"hlist_del corruption, %px->pprev is NULL\n", node) ||
	    CHECK_DATA_CORRUPTION(next == LIST_POISON1, next,
			"hlist_del corruption, %px->next is LIST_POISON1 (%px)\n",
			node, LIST_POISON1) ||
	    CHECK_DATA_CORRUPTION(pprev == LIST_POISON2, pprev,
			"hlist_del corruption, %px->pprev is LIST_POISON2 (%px)\n",
			node, LIST_POISON2) ||
	    CHECK_DATA_CORRUPTION(*pprev != node, pprev,
			"hlist_del corruption. *pprev should be %px, but was %px. (pprev=%px)\n",
			node, *pprev, pprev) ||
	    CHECK_DATA_CORRUPTION(next && next->pprev != &node->next, next,
			"hlist_del corruption. next->pprev should be %px, but was %px. (next=%px)\n",
			&node->next, next->pprev, next))
		return false;

	return true;
}
EXPORT_SYMBOL(__hlist_del_valid_or_report);

__list_valid_slowpath
bool __hlist_nulls_add_valid_or_report(struct hlist_nulls_node *new,
				       struct hlist_nulls_node **pprev,
				       struct hlist_nulls_node *next)
{
	if (CHECK_DATA_CORRUPTION(pprev == NULL, NULL,
			"hlist_nulls_add corruption. pprev is NULL.\n") ||
	    CHECK_DATA_CORRUPTION(pprev == LIST_POISON2, NULL,
			"hlist_nulls_add corruption. pprev is LIST_POISON2 (%px). (next=%px).\n",
			LIST_POISON2, next) ||
	    CHECK_DATA_CORRUPTION(*pprev != next, pprev,
			"hlist_nulls_add corruption. *pprev should be next (%px), but was %px. (pprev=%px).\n",
			next, *pprev, pprev) ||
	    CHECK_DATA_CORRUPTION(!is_a_nulls(next) && next->pprev != pprev, next,
			"hlist_nulls_add corruption. next->pprev should be pprev (%px), but was %px. (next=%px).\n",
			pprev, next->pprev, next) ||
	    CHECK_DATA_CORRUPTION(new == next || pprev == &new->next, NULL,
			"hlist_nulls_add double add: new=%px, pprev=%px, next=%px.\n",
			new, pprev, next))
		return false;

	return true;
}
EXPORT_SYMBOL(__hlist_nulls_add_valid_or_report);

__list_valid_slowpath
bool __hlist_nulls_del_valid_or_report(struct hlist_nulls_node *node)
{
	struct hlist_nulls_node *next = node->next;
	struct hlist_nulls_node **pprev = node->pprev;

	/* See hlist_nulls_add_fake(). */
	if (pprev == &node->next && is_a_nulls(next))
		return true;

	if (CHECK_DATA_CORRUPTION(pprev == NULL, NULL,
			"hlist_nulls_del corruption, %px->pprev is NULL\n", node) ||
	    CHECK_DATA_CORRUPTION(next == LIST_POISON1, next,
			"hlist_nulls_del corruption, %px->next is LIST_POISON1 (%px)\n",
			node, LIST_POISON1) ||
	    CHECK_DATA_CORRUPTION(pprev == LIST_POISON2, pprev,
			"hlist_nulls_del corruption, %px->pprev is LIST_POISON2 (%px)\n",
			node, LIST_POISON2) ||
	    CHECK_DATA_CORRUPTION(*pprev != node, pprev,
			"hlist_nulls_del corruption. *pprev should be %px, but was %px. (pprev=%px)\n",
			node, *pprev, pprev) ||
	    CHECK_DATA_CORRUPTION(!is_a_nulls(next) && next->pprev != &node->next, next,
			"hlist_nulls_del corruption. next->pprev should be %px, but was %px. (next=%px)\n",
			&node->next, next->pprev, next))
		return false;

	return true;
}
EXPORT_SYMBOL(__hlist_nulls_del_valid_or_report);
