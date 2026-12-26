/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_CLIST_H
#define _LINUX_CLIST_H

/**
 * DOC: Compact lists
 *
 * A compact list (clist) is a circular doubly linked list with a
 * single-pointer list head.
 *
 * Unlike a regular list, the list head is not part of the circle.
 * It points to the first entry, or is NULL if the list is empty.
 *
 * The entries are linked with their struct list_head. They must be added
 * to and removed from a clist with the functions below, which keep the list
 * head up to date, and not with list_add() or list_del(). An entry which
 * has been removed with clist_del() can be added to a regular list.
 *
 * A clist head is the same size as an hlist head. Unlike an hlist, a clist
 * supports traversal in both directions and constant-time insertion at
 * either end, since the first entry links back to the last.
 *
 * Insertion and removal need special handling for the first entry and
 * the empty list. Use a clist where the size of the list head matters.
 */

#include <linux/list.h>

#define CLIST_HEAD_INIT { .first = NULL }

#define CLIST_HEAD(name) \
	struct clist_head name = CLIST_HEAD_INIT

/**
 * INIT_CLIST_HEAD - Initialize a clist_head structure
 * @head: clist_head structure to be initialized.
 */
static inline void INIT_CLIST_HEAD(struct clist_head *head)
{
	head->first = NULL;
}

/**
 * clist_empty - tests whether a clist is empty
 * @head: the list to test.
 *
 * Return: true if the list has no entries.
 */
static inline bool clist_empty(const struct clist_head *head)
{
	return !head->first;
}

/**
 * clist_is_first - tests whether @entry is the first entry in list @head
 * @entry: the entry to test
 * @head: the head of the list
 *
 * Return: true if @entry is the first entry of the list.
 */
static inline bool clist_is_first(const struct list_head *entry,
				  const struct clist_head *head)
{
	return head->first == entry;
}

/**
 * clist_is_singular - tests whether a clist has just one entry
 * @head: the list to test.
 *
 * Return: true if the list has exactly one entry.
 */
static inline bool clist_is_singular(const struct clist_head *head)
{
	return head->first && head->first->next == head->first;
}

/**
 * clist_add_tail - add a new entry at the end of a clist
 * @new: new entry to be added
 * @head: list head to add it to
 *
 * This is useful for implementing queues.
 */
static inline void clist_add_tail(struct list_head *new,
				  struct clist_head *head)
{
	if (head->first) {
		list_add_tail(new, head->first);
	} else {
		INIT_LIST_HEAD(new);
		head->first = new;
	}
}

/**
 * clist_add - add a new entry at the beginning of a clist
 * @new: new entry to be added
 * @head: list head to add it to
 *
 * This is good for implementing stacks.
 */
static inline void clist_add(struct list_head *new, struct clist_head *head)
{
	clist_add_tail(new, head);
	head->first = new;
}

/**
 * clist_add_before - add a new entry before the one specified
 * @new: new entry to be added
 * @pos: entry to add it before, it must be on the list
 * @head: the head of the list
 *
 * @new becomes the first entry of the list if @pos was the first one.
 */
static inline void clist_add_before(struct list_head *new,
				    struct list_head *pos,
				    struct clist_head *head)
{
	list_add_tail(new, pos);
	if (head->first == pos)
		head->first = new;
}

/**
 * clist_del - delete an entry from a clist
 * @entry: the entry to delete, it must be on the list
 * @head: the head of the list
 *
 * As with list_del(), the entry is in an undefined state afterwards.
 */
static inline void clist_del(struct list_head *entry, struct clist_head *head)
{
	if (head->first == entry)
		head->first = list_empty(entry) ? NULL : entry->next;
	list_del(entry);
}

/**
 * clist_last - get the last entry of a clist
 * @head: the head of the list
 *
 * Return: the last entry, or NULL if the list is empty.
 */
static inline struct list_head *clist_last(const struct clist_head *head)
{
	return head->first ? head->first->prev : NULL;
}

/**
 * clist_next - get the entry after @entry in a clist
 * @entry: an entry on the list
 * @head: the head of the list
 *
 * Return: the next entry, or NULL if @entry is the last entry.
 */
static inline struct list_head *
clist_next(const struct list_head *entry, const struct clist_head *head)
{
	return entry->next == head->first ? NULL : entry->next;
}

/**
 * clist_prev - get the entry before @entry in a clist
 * @entry: an entry on the list
 * @head: the head of the list
 *
 * Return: the previous entry, or NULL if @entry is the first entry.
 */
static inline struct list_head *
clist_prev(const struct list_head *entry, const struct clist_head *head)
{
	return entry == head->first ? NULL : entry->prev;
}

/**
 * clist_first_entry - get the first element from a clist
 * @head:	the list head to take the element from.
 * @type:	the type of the struct this is embedded in.
 * @member:	the name of the list_head within the struct.
 *
 * Return: the first element, or NULL if the list is empty.
 */
#define clist_first_entry(head, type, member) \
	list_entry_safe((head)->first, type, member)

/**
 * clist_last_entry - get the last element from a clist
 * @head:	the list head to take the element from.
 * @type:	the type of the struct this is embedded in.
 * @member:	the name of the list_head within the struct.
 *
 * Return: the last element, or NULL if the list is empty.
 */
#define clist_last_entry(head, type, member) \
	list_entry_safe(clist_last(head), type, member)

/**
 * clist_next_entry - get the next element in a clist
 * @pos:	the type * to cursor
 * @head:	the head of the list
 * @member:	the name of the list_head within the struct.
 *
 * Return: the next element, or NULL if @pos is the last element.
 */
#define clist_next_entry(pos, head, member) \
	list_entry_safe(clist_next(&(pos)->member, head), \
			typeof(*(pos)), member)

/**
 * clist_prev_entry - get the prev element in a clist
 * @pos:	the type * to cursor
 * @head:	the head of the list
 * @member:	the name of the list_head within the struct.
 *
 * Return: the previous element, or NULL if @pos is the first element.
 */
#define clist_prev_entry(pos, head, member) \
	list_entry_safe(clist_prev(&(pos)->member, head), \
			typeof(*(pos)), member)

#endif /* _LINUX_CLIST_H */
