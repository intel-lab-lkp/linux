/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * RCU hlist edited through single-writer RCU pseudo-transactions
 *
 * Copyright (C) 2026 Mathieu Desnoyers <mathieu.desnoyers@efficios.com>
 */
#ifndef _LINUX_RCU_TXN_HLIST_H
#define _LINUX_RCU_TXN_HLIST_H

/*
 * rcu_txn_hlist: an RCU list with a single-pointer head, shaped like hlist.
 * It is the counterpart of <linux/rcu_txn_list.h> for hash buckets.  Its
 * head is one pointer, half the size of a sentinel-node head.
 *
 * Its edits are recorded into a transaction of <linux/rcu_txn.h>.  The commit
 * switches all of them with one store, on one bucket or on many.  The edits
 * also compose with the records of another data structure.  An object that
 * is kept in a bucket and in a second structure enters both, or leaves both,
 * in one commit.
 *
 * A walk that crosses the commit can still see an old edge, then a new one:
 * see "Ordering" in <linux/rcu_txn.h>.  The writers must be mutually
 * excluded, as with hlist_add_head_rcu().
 *
 * Forward-only readers, and pprev
 * -------------------------------
 * A node's backward link points to the slot that points to the node, not to
 * a node.  That slot is &prev->next or &head->first.  So no operation needs a
 * special case for the head.
 *
 *   Node: { struct rcu_txn_hlist_node *next;    (node ptr; reader-visible)
 *           struct rcu_txn_hlist_node **pprev;  (slot ptr; not walked) }
 *
 * Readers walk forward only.  They load pprev only to test
 * rcu_txn_hlist_unhashed().  So each operation has exactly one
 * reader-visible edge: the next slot it re-points.  This is where the hlist
 * differs from <linux/rcu_txn_list.h>, whose prev is reader-visible.
 *
 * A node in no chain has a NULL pprev, as hlist_unhashed() expects.  This
 * holds for a fresh node after rcu_txn_hlist_node_init().  It also holds for
 * a node that a delete or a replace removed, from the commit on.
 * rcu_txn_hlist_unhashed() tests for it, as d_unhashed() does for dcache.
 *
 * A node must be unhashed when it is added.  With CONFIG_DEBUG_RCU_TXN, the
 * _prepare forms warn otherwise.  The _rcu forms do not check it.
 *
 * A removed node keeps its next.  So a reader standing on it still reaches
 * the live chain.
 *
 * Single updates and transactions
 * -------------------------------
 * Each operation has two forms.  An _rcu form makes a single update, outside
 * of any transaction.  It allocates nothing and cannot fail, and it is the
 * cheapest form.  A _prepare form records into a transaction that the caller
 * owns.  That transaction may compose several updates.  It may also fail or
 * be cancelled.
 *
 * Do not call an _rcu form on a bucket while a transaction holds records on
 * that bucket.  The single update does not see these records, and the commit
 * would then overwrite its change.
 *
 * An operation is anchored on the node that gives it its place: @pos of an
 * add, @elem of a delete, @old of a replace.  A single update anchored on an
 * unhashed node is a caller bug.  It is reported through
 * CHECK_DATA_CORRUPTION() and skipped.
 *
 * The _rcu forms publish their one edge with rcu_assign_pointer(), as
 * hlist_add_head_rcu() does.  They build the pprev of a new node before it,
 * and write the other pprev slots after it.  For the writers, a plain store
 * is enough, for two reasons:
 *
 *   - The writers are mutually excluded.  So no other writer reads pprev in
 *     between.
 *
 *   - Every transaction settles its slots before its commit returns.  So the
 *     slots that a single update reads hold no proxy.
 *
 * A reader may load pprev meanwhile, to test rcu_txn_hlist_unhashed().  For
 * it, a delete or a replace stores the NULL pprev of the removed node last,
 * with a store-release.  See rcu_txn_hlist_unhashed() for what a reader can
 * find.
 *
 * The _prepare forms transact pprev too, as a slot of its own.  This has two
 * effects:
 *
 *   - A later _prepare of the same transaction loads the pending value of
 *     its neighbour's pprev: the value the transaction will leave in the
 *     slot.  This makes edits of one bucket compose (see
 *     rcu_txn_hlist_del_prepare()).
 *
 *   - A transaction that fails or is cancelled leaves every pprev as it was.
 *
 * The cost is more records.  An add makes two or three, as it also hashes
 * the new node.  A delete makes two or three, as it unhashes the removed
 * node.  A replace makes three or four, as it does both.  So each of them
 * installs proxies at commit, even alone.
 *
 * Composing edits of one hlist
 * ----------------------------
 * Several _prepare calls may share a transaction, even when they edit
 * neighbouring nodes (see the example at rcu_txn_hlist_del_prepare()).  A
 * second write to a slot chains onto the first.  The caller must still
 * follow two rules:
 *
 *   - Look up the nodes before editing.  Do not traverse the list in the
 *     middle of the transaction.  A walk reads the committed links, not the
 *     pending writes of the transaction.  It can thus return a node that an
 *     earlier edit removed, or miss one that it added.
 *
 *   - Every node an operation is anchored on must be in a chain, and no
 *     earlier edit of the transaction may have removed it.  A removed anchor
 *     has a NULL pending pprev.  An edit anchored on it is a caller bug.
 *     The edit is reported through CHECK_DATA_CORRUPTION() and skipped.  The
 *     rest of the transaction still commits.
 *
 *     Example: 1 -> 2 -> 3, del_prepare(2) then add_behind_prepare(9, 2).
 *     The add is reported and skipped.  The commit leaves 1 -> 3, and 9
 *     unhashed.
 *
 * Proxy tag
 * ---------
 * The slots are head->first, node->next and node->pprev.  They are transacted
 * under RCU_TXN_HLIST_TAG, bit 0.  No live value of a slot has that bit set.
 * A slot holds NULL, the address of a node, or (for pprev) the address of a
 * pointer.  hlist_bl keeps its bucket lock in bit 0 of the head.  So a bucket
 * with a bit lock needs a variant of this hlist that tags another bit.
 *
 * Read side
 * ---------
 * Iterate within an RCU read-side critical section, through
 * rcu_txn_hlist_first_rcu() / _next_rcu() or the macros below.  Do not use
 * rcu_dereference() on node->next directly.  A slot may hold a tagged proxy
 * for a short time.
 *
 * An entry may move to another bucket while a lookup runs: see "Write side".
 * A lookup that must not miss it probes two heads.  It searches the old
 * bucket first, then the new one, with smp_rmb() between the two searches.
 * If the entry moves once during the lookup, the lookup finds it, also on a
 * weakly ordered architecture.  It may find it twice.  If the entry moves
 * back before the second search, the lookup can miss it.  A lookup that
 * searches the new bucket first can miss the entry.  See "Ordering" in
 * <linux/rcu_txn.h>.
 *
 * Write side
 * ----------
 * Writers must be mutually excluded.  A lock per bucket does it, if a writer
 * holds the lock of every bucket that its transaction edits.  Finer locks do
 * too, if a writer holds the locks of every slot that its operation reads or
 * writes.  An operation touches only these slots:
 *
 *   - add_head: head->first, and the pprev of @new and of the first node;
 *   - add_behind: the next and pprev of @pos, and the pprev of @new and of
 *     the node after @pos;
 *   - add_before: the pprev of @pos, the slot that it points to, and the
 *     pprev of @new;
 *   - del: the next and pprev of the node, the slot that its pprev points to,
 *     and the pprev of the next node;
 *   - replace: as del, and the pprev of @new.
 *
 * The caller reclaims a removed node after a grace period, as with
 * hlist_del_rcu().
 *
 * To move an entry to another bucket, delete its node and add the node of a
 * copy, in one transaction.  The add forms cannot move a node: they take a
 * node that no reader can reach, and build its next with a plain store.
 *
 * A writer that excludes the others may walk the chain outside of an RCU
 * read-side critical section.  It uses the same iterators, and passes them a
 * lockdep condition for that exclusion, as with hlist_for_each_entry_rcu().
 * An example is lockdep_is_held() of its lock.  rcu_txn_hlist_first_check(),
 * _next_check(), rcu_txn_hlist_empty() and rcu_txn_hlist_unhashed() take one
 * too.
 */

#include <linux/bug.h>
#include <linux/build_bug.h>
#include <linux/container_of.h>
#include <linux/rcu_txn.h>
#include <linux/rcupdate.h>

/* Proxy tag of the slots, head->first, node->next and node->pprev. */
#define RCU_TXN_HLIST_TAG	1UL

/*
 * Under a zero tag every plain value would pass for a proxy.  A tag beyond
 * RCU_TXN_TAG_MASK would overlap the address of a record.
 */
static_assert(RCU_TXN_HLIST_TAG != 0 &&
	      (RCU_TXN_HLIST_TAG & ~RCU_TXN_TAG_MASK) == 0);

struct rcu_txn_hlist_node {
	struct rcu_txn_hlist_node __rcu *next;		/* reader-visible */
	struct rcu_txn_hlist_node __rcu * __rcu *pprev;	/* not walked */
};

/* A bucket head is one pointer, like struct hlist_head. */
struct rcu_txn_hlist_head {
	struct rcu_txn_hlist_node __rcu *first;
};

#define RCU_TXN_HLIST_HEAD_INIT	{ .first = NULL }

static inline void rcu_txn_hlist_init(struct rcu_txn_hlist_head *head)
{
	RCU_INIT_POINTER(head->first, NULL);
}

/* Initialize a node in no chain.  It is unhashed until it is added. */
static inline void rcu_txn_hlist_node_init(struct rcu_txn_hlist_node *node)
{
	RCU_INIT_POINTER(node->next, NULL);
	RCU_INIT_POINTER(node->pprev, NULL);
}

/*
 * Return the first node, or the next one.  Call these within an RCU
 * read-side critical section, or where the lockdep condition @c holds.
 */
#define rcu_txn_hlist_first_check(head, c)				\
	rcu_txn_dereference_check((head)->first, RCU_TXN_HLIST_TAG, c)

#define rcu_txn_hlist_next_check(node, c)				\
	rcu_txn_dereference_check((node)->next, RCU_TXN_HLIST_TAG, c)

/* Return the first node or the next one, within an RCU read-side section. */
static inline struct rcu_txn_hlist_node *
rcu_txn_hlist_first_rcu(struct rcu_txn_hlist_head *head)
{
	return rcu_txn_dereference(head->first, RCU_TXN_HLIST_TAG);
}

static inline struct rcu_txn_hlist_node *
rcu_txn_hlist_next_rcu(struct rcu_txn_hlist_node *node)
{
	return rcu_txn_dereference(node->next, RCU_TXN_HLIST_TAG);
}

/*
 * Return true iff the chain is empty.  Call it within an RCU read-side
 * critical section, or where @cond holds.  @cond is an optional lockdep
 * condition.
 *
 * Unlike hlist_empty(), this may have to resolve a proxy.  That reads the
 * descriptor of a commit in flight: see "Readers and reclaim" in
 * <linux/rcu_txn.h>.  A writer that excludes the others finds no proxy.  It
 * passes a lockdep condition for that exclusion as @cond.
 */
#define rcu_txn_hlist_empty(head, cond...)				\
	(!rcu_txn_hlist_first_check(head, __rcu_txn_cond(cond)))

/*
 * Return true iff @node is in no chain.  Either it was never added, or a
 * delete or a replace removed it (from the commit on).
 *
 * A reader that finds the node unhashed finds it unlinked too, if it orders
 * its next load as "Ordering" in <linux/rcu_txn.h> says.  A node is unlinked
 * when no slot of the chain points to it any more.  A _prepare form unlinks
 * the node and unhashes it in one commit.  An _rcu form unlinks the node
 * first, then unhashes it with a store-release.  So the reverse does not
 * hold: a reader without the writers' lock can find the node unlinked but
 * not yet unhashed.
 *
 * As for rcu_txn_hlist_empty(), call it within an RCU read-side critical
 * section or where @cond holds.  pprev is transacted, so it holds a proxy
 * while a commit on it is in flight.
 */
#define rcu_txn_hlist_unhashed(node, cond...)				\
	(!rcu_txn_dereference_check((node)->pprev, RCU_TXN_HLIST_TAG,	\
				    __rcu_txn_cond(cond)))

/*
 * Read a head->first or node->next slot on the write side, as the
 * transaction will leave it.  The _prepare forms read every forward link
 * through it, so that edits compose on one bucket (see
 * rcu_txn_hlist_del_prepare()).  Readers use rcu_txn_hlist_first_rcu() /
 * _next_rcu() instead.
 *
 * Return this transaction's pending write to the slot if it recorded one,
 * else the slot's committed value.  This is a typed wrapper over
 * rcu_txn_load().
 */
static inline struct rcu_txn_hlist_node *
rcu_txn_hlist_pending_next(struct rcu_txn *txn,
			   struct rcu_txn_hlist_node __rcu **slot)
{
	return rcu_txn_load(txn, rcu_txn_slot(slot), RCU_TXN_HLIST_TAG);
}

/*
 * Return @node's pending pprev, or NULL if @node is not in a chain.  A
 * _prepare form calls this on the node its operation is anchored on, and
 * skips its edit on NULL.  @what names that operation.  The pprev is read
 * as rcu_txn_hlist_pending_next() reads a next.
 *
 * A NULL pending pprev is a caller bug: @node is unhashed, or an earlier
 * edit of the transaction removed it.  Report it through
 * CHECK_DATA_CORRUPTION(), in every build.  That is a BUG with
 * CONFIG_BUG_ON_DATA_CORRUPTION, else a warning.
 *
 * Once a record of @txn has failed, return NULL without a report.  The later
 * records are dropped (see __rcu_txn_oom()), so a node that @txn added after
 * the failure still reads as unhashed.  A report would blame the caller for
 * the OOM.
 */
static inline struct rcu_txn_hlist_node __rcu **
__rcu_txn_hlist_pending_pprev(struct rcu_txn *txn,
			      struct rcu_txn_hlist_node *node,
			      const char *what)
{
	struct rcu_txn_hlist_node __rcu **slot =
			rcu_txn_load(txn, rcu_txn_slot(&node->pprev),
				     RCU_TXN_HLIST_TAG);

	if (unlikely(!slot && __rcu_txn_oom(txn)))
		return NULL;
	if (CHECK_DATA_CORRUPTION(!slot, NULL,
				  "rcu_txn_hlist: %s: node %p is not in a list\n",
				  what, node))
		return NULL;
	return slot;
}

/*
 * Record that @node's pprev becomes @new.  @old is its pending value so far.
 */
static inline void
__rcu_txn_hlist_record_pprev(struct rcu_txn *txn,
			     struct rcu_txn_hlist_node *node,
			     struct rcu_txn_hlist_node __rcu **old,
			     struct rcu_txn_hlist_node __rcu **new)
{
	rcu_txn_record_chain(txn, rcu_txn_slot(&node->pprev), old, new,
			     RCU_TXN_HLIST_TAG);
}

/*
 * Record that @new's pprev becomes @slot.  @new's pending pprev must be NULL:
 * CONFIG_DEBUG_RCU_TXN warns otherwise.  A cancel, or a commit that fails,
 * leaves @new unhashed.
 */
static inline void
__rcu_txn_hlist_record_hashed(struct rcu_txn *txn,
			      struct rcu_txn_hlist_node *new,
			      struct rcu_txn_hlist_node __rcu **slot)
{
	struct rcu_txn_hlist_node __rcu **was =
			rcu_txn_load(txn, rcu_txn_slot(&new->pprev),
				     RCU_TXN_HLIST_TAG);

	RCU_TXN_WARN_ON(was);
	__rcu_txn_hlist_record_pprev(txn, new, was, slot);
}

/**
 * rcu_txn_hlist_insert_at_slot_prepare() - record an insertion at a slot
 * @txn: the transaction
 * @new: the node to insert
 * @slot: the address of head->first, to insert at the head, or of the next
 *        of a node, to insert behind that node
 * @succ: the pending value of @slot: the node it points to, or NULL
 *
 * Record the edge that makes @slot point to @new, without committing.  @new's
 * pprev becomes @slot.  When @succ is non-NULL, its pprev becomes the address
 * of new->next.
 *
 * Read @succ with rcu_txn_hlist_pending_next(), as the add_head and
 * add_behind forms below do.  @new is built pointing at it.  This form does
 * not check that the node that holds @slot is in a chain.  The caller must
 * make sure of it, as rcu_txn_hlist_add_behind_prepare() does.
 */
static inline void
rcu_txn_hlist_insert_at_slot_prepare(struct rcu_txn *txn,
				     struct rcu_txn_hlist_node *new,
				     struct rcu_txn_hlist_node __rcu **slot,
				     struct rcu_txn_hlist_node *succ)
{
	/* Build the fresh node's next before it becomes reachable. */
	RCU_INIT_POINTER(new->next, succ);

	rcu_txn_record_chain(txn, rcu_txn_slot(slot), succ, new,
			     RCU_TXN_HLIST_TAG);
	__rcu_txn_hlist_record_hashed(txn, new, slot);
	if (succ)
		__rcu_txn_hlist_record_pprev(txn, succ, slot, &new->next);
}

/**
 * rcu_txn_hlist_add_head_prepare() - record an insertion at the head
 * @txn: the transaction
 * @new: the node to insert
 * @head: the list
 *
 * See rcu_txn_hlist_insert_at_slot_prepare().
 */
static inline void
rcu_txn_hlist_add_head_prepare(struct rcu_txn *txn,
			       struct rcu_txn_hlist_node *new,
			       struct rcu_txn_hlist_head *head)
{
	struct rcu_txn_hlist_node *first =
			rcu_txn_hlist_pending_next(txn, &head->first);

	rcu_txn_hlist_insert_at_slot_prepare(txn, new, &head->first, first);
}

/**
 * rcu_txn_hlist_add_behind_prepare() - record an insertion behind a node
 * @txn: the transaction
 * @new: the node to insert
 * @pos: the node to insert it behind
 *
 * See rcu_txn_hlist_insert_at_slot_prepare().
 */
static inline void
rcu_txn_hlist_add_behind_prepare(struct rcu_txn *txn,
				 struct rcu_txn_hlist_node *new,
				 struct rcu_txn_hlist_node *pos)
{
	struct rcu_txn_hlist_node *next =
			rcu_txn_hlist_pending_next(txn, &pos->next);

	/* @pos must be in a chain: its pending pprev tells. */
	if (!__rcu_txn_hlist_pending_pprev(txn, pos, "add_behind"))
		return;
	rcu_txn_hlist_insert_at_slot_prepare(txn, new, &pos->next, next);
}

/**
 * rcu_txn_hlist_add_before_prepare() - record an insertion before a node
 * @txn: the transaction
 * @new: the node to insert
 * @pos: the node to insert it before
 *
 * Record, without committing, the insertion of @new before @pos.  The slot
 * that @pos's pending pprev points to will point to @new.  @new's pprev
 * becomes that slot, and @pos's pprev becomes &new->next.  @pos must be in a
 * chain: see "Composing edits of one hlist" in <linux/rcu_txn_hlist.h>.
 */
static inline void
rcu_txn_hlist_add_before_prepare(struct rcu_txn *txn,
				 struct rcu_txn_hlist_node *new,
				 struct rcu_txn_hlist_node *pos)
{
	struct rcu_txn_hlist_node __rcu **slot =
			__rcu_txn_hlist_pending_pprev(txn, pos, "add_before");

	if (!slot)
		return;
	RCU_INIT_POINTER(new->next, pos);

	rcu_txn_record_chain(txn, rcu_txn_slot(slot), pos, new,
			     RCU_TXN_HLIST_TAG);
	__rcu_txn_hlist_record_hashed(txn, new, slot);
	__rcu_txn_hlist_record_pprev(txn, pos, slot, &new->next);
}

/**
 * rcu_txn_hlist_del_prepare() - record the unlink of a node
 * @txn: the transaction
 * @elem: the node to unlink
 *
 * Record, without committing, the unlink of @elem.  @elem becomes a removed
 * node at the commit: see "Forward-only readers, and pprev" at the top of
 * <linux/rcu_txn_hlist.h>.  The caller frees @elem a grace period after the
 * commit.
 *
 * Edits on one bucket compose because each _prepare form reads the pending
 * links, not the committed ones.  Example: delete the adjacent A and B from
 * head -> A -> B -> C in one transaction.  {slot: old -> new} is a record.
 *
 *   - del(A) records {head->first: A -> B}.  It records that B's pprev now
 *     points to head->first, and that A's is NULL.
 *
 *   - del(B) loads B's pending pprev and finds &head->first.  head->first
 *     already has a record: A -> B.  So del(B) chains onto that record:
 *     {head->first: A -> C}.  It then records that C's pprev points to
 *     head->first, and that B's is NULL.
 *
 * Had del(B) read B->pprev directly, it would have found A->next.  That slot
 * is inside the node that del(A) unlinks.  head->first would then still point
 * to the deleted B.
 */
static inline void rcu_txn_hlist_del_prepare(struct rcu_txn *txn,
					     struct rcu_txn_hlist_node *elem)
{
	struct rcu_txn_hlist_node *next =
			rcu_txn_hlist_pending_next(txn, &elem->next);
	struct rcu_txn_hlist_node __rcu **ppv =
			__rcu_txn_hlist_pending_pprev(txn, elem, "del");

	if (!ppv)
		return;
	rcu_txn_record_chain(txn, rcu_txn_slot(ppv), elem, next,
			     RCU_TXN_HLIST_TAG);
	if (next)
		__rcu_txn_hlist_record_pprev(txn, next, &elem->next, ppv);
	__rcu_txn_hlist_record_pprev(txn, elem, ppv, NULL);	/* unhashed */
}

/**
 * rcu_txn_hlist_replace_prepare() - record the replacement of a node
 * @txn: the transaction
 * @old: the node to replace
 * @new: the node that replaces it
 *
 * @new takes @old's slot and successor.  @old becomes a removed node, as for
 * rcu_txn_hlist_del_prepare().  The caller frees @old a grace period after the
 * commit.  The arguments are (old, new), as for hlist_replace_rcu().
 */
static inline void rcu_txn_hlist_replace_prepare(struct rcu_txn *txn,
						 struct rcu_txn_hlist_node *old,
						 struct rcu_txn_hlist_node *new)
{
	struct rcu_txn_hlist_node *next =
			rcu_txn_hlist_pending_next(txn, &old->next);
	struct rcu_txn_hlist_node __rcu **ppv =
			__rcu_txn_hlist_pending_pprev(txn, old, "replace");

	if (!ppv)
		return;
	RCU_INIT_POINTER(new->next, next);

	rcu_txn_record_chain(txn, rcu_txn_slot(ppv), old, new,
			     RCU_TXN_HLIST_TAG);
	__rcu_txn_hlist_record_hashed(txn, new, ppv);
	if (next)
		__rcu_txn_hlist_record_pprev(txn, next, &old->next,
					     &new->next);
	__rcu_txn_hlist_record_pprev(txn, old, ppv, NULL);	/* unhashed */
}

/*
 * Each _rcu form below makes a single update, outside of any transaction.
 * See "Single updates and transactions" above.
 */

/*
 * Read a head->first or node->next slot outside of any transaction.
 * CONFIG_DEBUG_RCU_TXN warns if it holds a proxy.  Such a proxy would belong
 * to another writer in the middle of its commit.
 */
static inline struct rcu_txn_hlist_node *
__rcu_txn_hlist_load(struct rcu_txn_hlist_node __rcu **slot)
{
	struct rcu_txn_hlist_node *v = rcu_dereference_protected(*slot, 1);

	RCU_TXN_WARN_ON(__rcu_txn_holds_proxy(v, RCU_TXN_HLIST_TAG));
	return v;
}

/*
 * Read a node's pprev outside of any transaction.  Only the writers store to
 * it.  @what names the update that is anchored on @node.
 *
 * A NULL pprev is a caller bug: @node is in no chain.  Report it as
 * __rcu_txn_hlist_pending_pprev() does, in every build.  Return NULL then:
 * the caller must skip its update.
 */
static inline struct rcu_txn_hlist_node __rcu **
__rcu_txn_hlist_pprev(struct rcu_txn_hlist_node *node, const char *what)
{
	struct rcu_txn_hlist_node __rcu **slot =
			rcu_dereference_protected(node->pprev, 1);

	if (CHECK_DATA_CORRUPTION(!slot, NULL,
				  "rcu_txn_hlist: %s: node %p is not in a list\n",
				  what, node))
		return NULL;
	return slot;
}

static inline void
__rcu_txn_hlist_insert_at_slot_rcu(struct rcu_txn_hlist_node *new,
				   struct rcu_txn_hlist_node __rcu **slot)
{
	struct rcu_txn_hlist_node *succ = __rcu_txn_hlist_load(slot);

	RCU_INIT_POINTER(new->next, succ);
	RCU_INIT_POINTER(new->pprev, slot);
	rcu_assign_pointer(*slot, new);
	if (succ)
		RCU_INIT_POINTER(succ->pprev, &new->next);
}

static inline void rcu_txn_hlist_add_head_rcu(struct rcu_txn_hlist_node *new,
					      struct rcu_txn_hlist_head *head)
{
	__rcu_txn_hlist_insert_at_slot_rcu(new, &head->first);
}

static inline void rcu_txn_hlist_add_behind_rcu(struct rcu_txn_hlist_node *new,
						struct rcu_txn_hlist_node *pos)
{
	/* @pos must be in a chain: its pprev tells. */
	if (!__rcu_txn_hlist_pprev(pos, "add_behind"))
		return;
	__rcu_txn_hlist_insert_at_slot_rcu(new, &pos->next);
}

static inline void rcu_txn_hlist_add_before_rcu(struct rcu_txn_hlist_node *new,
						struct rcu_txn_hlist_node *pos)
{
	struct rcu_txn_hlist_node __rcu **slot =
			__rcu_txn_hlist_pprev(pos, "add_before");

	if (!slot)
		return;
	RCU_INIT_POINTER(new->next, pos);
	RCU_INIT_POINTER(new->pprev, slot);
	rcu_assign_pointer(*slot, new);
	RCU_INIT_POINTER(pos->pprev, &new->next);
}

static inline void rcu_txn_hlist_del_rcu(struct rcu_txn_hlist_node *elem)
{
	struct rcu_txn_hlist_node __rcu **ppv =
			__rcu_txn_hlist_pprev(elem, "del");
	struct rcu_txn_hlist_node *next = __rcu_txn_hlist_load(&elem->next);

	if (!ppv)
		return;
	rcu_assign_pointer(*ppv, next);
	if (next)
		RCU_INIT_POINTER(next->pprev, ppv);
	smp_store_release(&elem->pprev, NULL);		/* unhashed, last */
}

static inline void rcu_txn_hlist_replace_rcu(struct rcu_txn_hlist_node *old,
					     struct rcu_txn_hlist_node *new)
{
	struct rcu_txn_hlist_node __rcu **ppv =
			__rcu_txn_hlist_pprev(old, "replace");
	struct rcu_txn_hlist_node *next = __rcu_txn_hlist_load(&old->next);

	if (!ppv)
		return;
	RCU_INIT_POINTER(new->next, next);
	RCU_INIT_POINTER(new->pprev, ppv);
	rcu_assign_pointer(*ppv, new);
	if (next)
		RCU_INIT_POINTER(next->pprev, &new->next);
	smp_store_release(&old->pprev, NULL);		/* unhashed, last */
}

#define rcu_txn_hlist_entry(ptr, type, member)				\
	container_of(ptr, type, member)

#define rcu_txn_hlist_entry_safe(ptr, type, member)			\
({									\
	typeof(ptr) ____ptr = (ptr);					\
									\
	____ptr ? rcu_txn_hlist_entry(____ptr, type, member) : NULL;	\
})

/*
 * Iterate forward over a bucket.  Call it within an RCU read-side critical
 * section, or where @cond holds.  @cond is an optional lockdep condition.
 */
#define rcu_txn_hlist_for_each_rcu(pos, head, cond...)			\
	for (pos = rcu_txn_hlist_first_check(head, __rcu_txn_cond(cond)); \
	     pos;							\
	     pos = rcu_txn_hlist_next_check(pos, __rcu_txn_cond(cond)))

#define rcu_txn_hlist_for_each_entry_rcu(pos, head, member, cond...)	\
	for (pos = rcu_txn_hlist_entry_safe(				\
			rcu_txn_hlist_first_check(head, __rcu_txn_cond(cond)), \
			typeof(*(pos)), member);			\
	     pos;							\
	     pos = rcu_txn_hlist_entry_safe(				\
			rcu_txn_hlist_next_check(&(pos)->member,	\
						 __rcu_txn_cond(cond)),	\
			typeof(*(pos)), member))

#endif /* _LINUX_RCU_TXN_HLIST_H */
