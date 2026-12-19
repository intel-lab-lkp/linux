/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * RCU doubly-linked list whose two directions stay coherent
 *
 * Copyright (C) 2026 Mathieu Desnoyers <mathieu.desnoyers@efficios.com>
 */
#ifndef _LINUX_RCU_TXN_LIST_H
#define _LINUX_RCU_TXN_LIST_H

/*
 * rcu_txn_list: a circular doubly-linked list whose forward and backward
 * chains stay coherent under concurrent RCU readers.  A reader may iterate
 * in either direction.  It may also turn around in the middle of a walk.
 * Along its walk, it never sees the new value of one edge and then the old
 * value of the other.
 *
 * Why this is not just <linux/rculist.h>
 * --------------------------------------
 * In the classic RCU list, the forward and the backward edge of an update are
 * two stores.  Between them, a reader sees one direction changed and not the
 * other.  rcu_txn_list commits the edges of an operation as one RCU
 * pseudo-transaction (see <linux/rcu_txn.h>).  So the forward and backward
 * chains switch together.
 *
 * The classic RCU list publishes the forward chain.  list_del_rcu() poisons
 * the prev of the removed entry.  list_bidir_del_rcu() keeps it, so that a
 * reader can walk backward with list_bidir_prev_rcu().  But between the two
 * stores, a reader can step forward onto a new node, then onto the next one.
 * A step backward from there can skip the new node.
 *
 * An insertion or a deletion in a doubly-linked list re-points exactly two
 * edges that readers see, one forward and one backward:
 *
 *   insert E between P and N:   P->next: N -> E   and   N->prev: P -> E
 *   delete E between P and N:   P->next: E -> N   and   N->prev: E -> P
 *
 * A move of E from between P and N to between Q and R re-points six edges.
 * These are the two of the delete, the two of the insert, and the next and
 * prev of E itself.  A reader standing on E follows the last two.
 *
 * Coherence guarantee
 * -------------------
 * There are two levels of coherence:
 *
 *   - Per-node coherence: the two directions agree.  Each commit takes the
 *     list from one state to the next.  In each state, for each node a in
 *     the list, a->next == b implies b->prev == a.  A removed node still
 *     points at its former neighbours, which no longer point back.  A
 *     reader's two loads may fall on either side of a commit.  It then
 *     finds the old value of the first edge and the new value of the
 *     second, never new then old.  Every operation gives this, to a reader
 *     whose second load is ordered after its first.
 *   - Per-walk coherence: a walk in one direction ends at its own head.  It
 *     visits exactly once each node that stays in the list and does not
 *     move.  An add, a delete or a replace keeps it.  A move does not: see
 *     "Moving a node" below.
 *
 * "Ordering" in <linux/rcu_txn.h> says what orders the second load after
 * the first.  For this list:
 *
 *   - A reader that steps from the node its previous load returned needs
 *     nothing more.  This is next then next, or a prev step from that node.
 *   - A reader that loads both next and prev of one node, or two slots it
 *     reached independently, loads the first one with
 *     rcu_txn_list_next_acquire_rcu() or _prev_acquire_rcu().  Or it puts
 *     smp_rmb() between the two loads.
 *
 * As with any RCU structure, the list does not freeze for a long walk.  The
 * reader may see an operation that commits during its walk.
 *
 * A removed node keeps its own next/prev pointing at its former neighbours.
 * So a reader standing on it can still reach the live list in either
 * direction.  The live list no longer points back at it.  The caller frees
 * the node after a grace period, as with list_del_rcu().
 *
 * A delete or a replace marks the node it removes as unlinked, in the same
 * commit.  The mark is bit 1 of the node's next: see RCU_TXN_LIST_DEAD.
 * rcu_txn_list_unlinked() tests it.  A move does not set it.  An add clears
 * it.  A NULL next also means unlinked.  So a zeroed node is unlinked.
 *
 * Moving a node
 * -------------
 * A move switches its six edges in one commit, so it keeps per-node
 * coherence.  An RCU list cannot give that: a delete then an add are two
 * updates that readers observe separately.  The move does not wait for a
 * grace period.  But a reader standing on the moved node follows its new
 * links.  It may then skip or revisit nodes that did not move (see the
 * iterators).  The move suits these users:
 *
 *   - readers that take the first or last entry, or that reach a node
 *     through another index, then read its neighbours;
 *   - walkers that tolerate a skipped or repeated node, like an LRU scan,
 *     when the node moves within its own list;
 *   - writers that cannot sleep;
 *   - moves composed with other edits in one commit.
 *
 * Only the move forms can move a node.  The add forms build the links of
 * their node with plain stores, for a node that no reader can reach yet.
 *
 * The node must stay in its list.  A reader standing on it follows its new
 * next.  In another list, that reader would never reach its own head.  So a
 * writer cannot move nodes to a private list, such as a dispose list on its
 * stack, and there is no splice.
 *
 * A move can make a walk longer.  A node that moves from behind the reader to
 * ahead of it is met twice.  A reader standing on a moved node walks the nodes
 * between its new place and its old one a second time.  So moves during a
 * walk can keep it from ending, and the walk then holds back grace periods.
 * Inserts into an RCU list can also make a walk longer, but each one needs a
 * new node.  A move needs none, and two nodes are enough.  Take H -> A -> B,
 * with a forward walk on B.  The writer moves a node after each step of the
 * reader:
 *
 *   reader           writer
 *   on B
 *                    moves B to the front: H -> B -> A
 *   steps to A
 *                    moves A to the front: H -> A -> B
 *   steps to B
 *                    moves B to the front: H -> B -> A
 *   ...
 *
 * The walk never reaches H.  A walker that must end in bounded time caps its
 * steps.  Or its writers keep per-walk coherence, and move a node in three
 * steps:
 *
 *   1. rcu_txn_list_del_rcu()
 *   2. synchronize_rcu()
 *   3. rcu_txn_list_add_rcu(), or another add form
 *
 * A walk then sees every other node exactly once, and the moved node at most
 * once.  A reader standing on the deleted node leaves in the old order.
 * After step 2, no reader can reach the node, as step 3 requires.  So the add
 * comes after every reader that saw the node at its old place.  The cost: the
 * writer sleeps for a grace period, and walkers do not find the node
 * meanwhile.  This sequence can also move a node to another list.  A reader
 * standing on the node finishes its own list.
 *
 * With a second index, such as a hash table, the caller removes the node from
 * both in one transaction.  It also inserts the node into both in one
 * transaction.  Readers can reach the node through that index, and an add
 * form needs a node that no reader can reach.  A reader that finds the node
 * through the index then also finds it in the list, if it orders its loads:
 * see "Ordering" in <linux/rcu_txn.h>.
 *
 * With a second index, step 1 of the move above removes the node from the
 * list and from the index.  Step 3 inserts it into both.  Each of these two
 * steps is one transaction, built with the _prepare forms.  A reader that
 * already holds the node can test rcu_txn_list_unlinked().
 *
 * A transaction must not add a node that one of its earlier edits removed or
 * moved.  The new node of a replace follows the same rule.  Readers can
 * still reach such a node.  The record of the earlier edit would also
 * overwrite the next that the add stores.  After a delete, the node would
 * end in the list with the unlinked mark.  Only CONFIG_DEBUG_RCU_TXN warns
 * about it.
 *
 * Read side
 * ---------
 * Iterate within an RCU read-side critical section.  During a commit, a slot
 * may hold a tagged proxy.  So read next and prev only through
 * rcu_txn_list_next_rcu(), rcu_txn_list_prev_rcu() or the iterators below.
 * For the same reason, the node type is not struct list_head: the
 * list_*_rcu() accessors do not resolve proxies.  The next of a removed node
 * also carries the unlinked mark.  The forward accessors clear it.
 *
 * Write side
 * ----------
 * Writers must be mutually excluded, as with list_add_rcu().  A lock for the
 * list does it.  Finer locks do too, if a writer holds the lock of every node
 * whose next or prev its operation reads or writes.  These nodes are:
 *
 *   - the node that it adds, removes or moves;
 *   - the node that it is anchored on;
 *   - the neighbours of both.
 *
 * samples/rcu_txn/rcu_txn_cache_node_lock.c locks this way.
 *
 * Each operation has two forms.  An _rcu form runs in a local transaction:
 * see rcu_txn_init_local().  It allocates nothing, so it cannot fail for want
 * of memory, even on a teardown path.  A _prepare form records into a
 * transaction that the caller owns.  Such a transaction may compose several
 * operations.  The caller allocates its descriptor, or takes one from the
 * pool.
 *
 * The transaction of an operation holds these records:
 *
 *   - an add: one forward and one backward edge;
 *   - a delete or a replace: these two, and the next of the node it removes;
 *   - a move: six.
 *
 * The transaction installs proxies, so it needs a descriptor.  An _rcu form
 * takes its descriptor from its CPU's pool, with preemption disabled.  The
 * rules of a local transaction apply to its caller.  It runs in any context
 * but NMI.  Its caller holds no other local handle in the same context.
 *
 * These are caller bugs:
 *
 *   - a delete, a replace or a move of an unlinked node;
 *   - an add or a move anchored on an unlinked node.
 *
 * Each one is reported through CHECK_DATA_CORRUPTION() and skipped.  This
 * also holds when an earlier edit of the same transaction removed the node.
 * CONFIG_DEBUG_RCU_TXN also warns when the neighbours of a node to delete,
 * replace or move do not point back to it.
 *
 * A writer that excludes the others can walk the list with the same
 * iterators, outside of an RCU read-side critical section.  It passes them
 * a lockdep condition for that exclusion, such as lockdep_is_held() of its
 * lock, as with list_for_each_entry_rcu().  rcu_txn_list_next_check(),
 * _prev_check(), rcu_txn_list_empty() and rcu_txn_list_unlinked() take one
 * too.
 */

#include <linux/bug.h>
#include <linux/build_bug.h>
#include <linux/container_of.h>
#include <linux/rcu_txn.h>
#include <linux/rcupdate.h>

/*
 * The list node, embedded in the user's structure.  next and prev hold the
 * address of a node, or a tagged proxy during a commit.  The next of a removed
 * node also carries the unlinked mark: see RCU_TXN_LIST_DEAD.  Always read
 * both through the accessors.
 *
 * The alignment keeps bit 1 of the address of a node clear, for that mark.
 * Some architectures align a pointer on 2 bytes only.
 */
struct rcu_txn_list_node {
	struct rcu_txn_list_node __rcu *next, *prev;
} __aligned(4);

/* The list head embeds the circular sentinel node. */
struct rcu_txn_list_head {
	struct rcu_txn_list_node node;
};

#define RCU_TXN_LIST_HEAD_INIT(name)					\
	{ .node = { .next = RCU_INITIALIZER(&(name).node),		\
		    .prev = RCU_INITIALIZER(&(name).node) } }

#define RCU_TXN_LIST_HEAD(name)						\
	struct rcu_txn_list_head name = RCU_TXN_LIST_HEAD_INIT(name)

static inline void rcu_txn_list_init(struct rcu_txn_list_head *head)
{
	RCU_INIT_POINTER(head->node.next, &head->node);
	RCU_INIT_POINTER(head->node.prev, &head->node);
}

/*
 * Bit 1 of a node's next marks the node as unlinked.  A delete or a replace
 * sets it, in the commit that removes the node.  The other bits still hold
 * the address of the next node.  prev never carries the mark.
 */
#define RCU_TXN_LIST_DEAD	2UL

/* The mark needs bit 1 of the address of a node to be clear. */
static_assert(__alignof__(struct rcu_txn_list_node) >= 4);

/*
 * Initialize a node in no list.  It is unlinked until it is added.  A zeroed
 * node is unlinked too: see __rcu_txn_list_is_unlinked().
 */
#define RCU_TXN_LIST_NODE_INIT						\
	{ .next = RCU_INITIALIZER((struct rcu_txn_list_node *)RCU_TXN_LIST_DEAD) }

static inline void rcu_txn_list_node_init(struct rcu_txn_list_node *node)
{
	RCU_INIT_POINTER(node->next,
			 (struct rcu_txn_list_node *)RCU_TXN_LIST_DEAD);
	RCU_INIT_POINTER(node->prev, NULL);
}

/*
 * A slot value with bit 0 set is a tagged struct rcu_txn_record * rather than
 * a node pointer.  Nodes and records are at least pointer-aligned, so bit 0 is
 * free.
 */
#define RCU_TXN_LIST_TAG	1UL

/*
 * Under a zero tag every plain value would pass for a proxy.  A tag beyond
 * RCU_TXN_TAG_MASK would overlap the address of a record.
 */
static_assert(RCU_TXN_LIST_TAG != 0 &&
	      (RCU_TXN_LIST_TAG & ~RCU_TXN_TAG_MASK) == 0);

/*
 * The unlinked mark and the proxy tag are distinct bits.  A proxy is the
 * address of a record plus the tag.  Records are aligned on
 * RCU_TXN_RECORD_ALIGN bytes.  So a slot value has bit 1 set only if it
 * carries the mark.
 */
static_assert(!(RCU_TXN_LIST_DEAD & RCU_TXN_LIST_TAG) &&
	      (RCU_TXN_LIST_DEAD & ~RCU_TXN_TAG_MASK) == 0);

/* Return @v, the value of a next slot, without the unlinked mark. */
static inline struct rcu_txn_list_node *__rcu_txn_list_unmark(void *v)
{
	return (void *)((unsigned long)v & ~RCU_TXN_LIST_DEAD);
}

/*
 * Return true if @v, the resolved value of a node's next, is that of an
 * unlinked node.  It carries the unlinked mark, or it is NULL.  The next of a
 * linked node is never NULL.  So a zeroed node, which carries no mark, is
 * unlinked as well.
 */
static inline bool __rcu_txn_list_is_unlinked(const void *v)
{
	return !v || ((unsigned long)v & RCU_TXN_LIST_DEAD);
}

/*
 * Read a link slot on the write side, as the transaction will leave it.
 * Every _prepare below reads its neighbour links through this function, not
 * through ->next / ->prev.  This lets edits compose on one list (see
 * rcu_txn_list_add_after_prepare()).  Readers use rcu_txn_list_next_rcu() /
 * _prev_rcu() instead.
 *
 * Return the pending write of @txn to @slot if it recorded one, else the
 * committed value of the slot.  Return it without the unlinked mark: see
 * rcu_txn_list_pending_unlinked() for the mark.  This is a typed wrapper over
 * rcu_txn_load().
 */
static inline struct rcu_txn_list_node *
rcu_txn_list_pending(struct rcu_txn *txn, struct rcu_txn_list_node __rcu **slot)
{
	return __rcu_txn_list_unmark(rcu_txn_load(txn, rcu_txn_slot(slot),
						  RCU_TXN_LIST_TAG));
}

/*
 * Finish a forward step.  @v is the value loaded from @slot, the next of a
 * node.  The usual value is a plain node pointer: one test finds it.
 * Otherwise resolve @v if it is a proxy, then clear the unlinked mark.  The
 * target of a proxy can carry the mark too.
 */
static inline struct rcu_txn_list_node *
__rcu_txn_list_next_resolve(struct rcu_txn_list_node __rcu **slot, void *v)
{
	if (likely(!((unsigned long)v &
		     (RCU_TXN_LIST_TAG | RCU_TXN_LIST_DEAD))))
		return v;
	/* Rare: a proxy, or the next of a removed node. */
	v = rcu_txn_resolve(rcu_txn_slot(slot), v, RCU_TXN_LIST_TAG);
	return __rcu_txn_list_unmark(v);
}

/*
 * Step forward or backward.  Call within an RCU read-side critical section,
 * or where the lockdep condition @c holds.
 */
#define rcu_txn_list_next_check(node, c)				\
({									\
	struct rcu_txn_list_node __rcu **__rcu_txn_n = &(node)->next;	\
									\
	__rcu_txn_list_next_resolve(__rcu_txn_n,			\
			rcu_dereference_check(*__rcu_txn_n, c));	\
})

#define rcu_txn_list_prev_check(node, c)				\
	rcu_txn_dereference_check((node)->prev, RCU_TXN_LIST_TAG, c)

/* Step forward or backward, within an RCU read-side critical section. */
static inline struct rcu_txn_list_node *
rcu_txn_list_next_rcu(struct rcu_txn_list_node *node)
{
	return rcu_txn_list_next_check(node, 0);
}

static inline struct rcu_txn_list_node *
rcu_txn_list_prev_rcu(struct rcu_txn_list_node *node)
{
	return rcu_txn_dereference(node->prev, RCU_TXN_LIST_TAG);
}

/*
 * Step forward or backward with a load-acquire, within an RCU read-side
 * critical section.  A reader that loads both links of one node uses one of
 * these for its first load.  See rcu_txn_dereference_acquire().
 */
static inline struct rcu_txn_list_node *
rcu_txn_list_next_acquire_rcu(struct rcu_txn_list_node *node)
{
	void *v;

	RCU_LOCKDEP_WARN(!rcu_read_lock_held(),
			 "suspicious load-acquire of an rcu_txn_list next");
	/* Order the reader's later loads after this one. */
	v = unrcu_pointer(smp_load_acquire(&node->next));
	return __rcu_txn_list_next_resolve(&node->next, v);
}

static inline struct rcu_txn_list_node *
rcu_txn_list_prev_acquire_rcu(struct rcu_txn_list_node *node)
{
	return rcu_txn_dereference_acquire(node->prev, RCU_TXN_LIST_TAG);
}

/*
 * Return true if the list is empty.  Call within an RCU read-side critical
 * section, or where @cond holds.  @cond is an optional lockdep condition.
 *
 * Unlike list_empty(), this may have to resolve a proxy.  That reads the
 * descriptor of a commit in flight: see "Readers and reclaim" in
 * <linux/rcu_txn.h>.  A writer that excludes the others finds no proxy.  It
 * passes a lockdep condition for that exclusion as @cond.
 */
#define rcu_txn_list_empty(head, cond...)				\
	(&(head)->node ==						\
	 rcu_txn_list_next_check(&(head)->node, __rcu_txn_cond(cond)))

/**
 * rcu_txn_list_unlinked() - test whether a node is unlinked
 * @node: the node
 * @cond: optional lockdep condition
 *
 * A node is unlinked after rcu_txn_list_node_init().  So is a zeroed node,
 * whose next is NULL.  A node is unlinked again from the commit of the delete
 * or of the replace that removes it.  An add links it.  A move keeps it
 * linked.
 *
 * A reader that finds a node linked may follow the links of the node, within
 * the same RCU read-side critical section.  Each node it reaches was in the
 * list at some time during that section.  The reader does not have to order
 * its loads for this.
 *
 * This test has no load-acquire form.  Take a reader that tests a node, then
 * loads a slot of another node, such as a bucket of a second index.  The
 * second load is not ordered after the test.  A reader that relies on this
 * order puts smp_rmb() between the two: see "Ordering" in
 * <linux/rcu_txn.h>.
 *
 * Context: RCU read-side critical section, or a writer that excludes the
 * others and passes a lockdep condition for that exclusion as @cond.
 * Return: true if @node is unlinked.
 */
#define rcu_txn_list_unlinked(node, cond...)				\
	__rcu_txn_list_is_unlinked(rcu_txn_dereference_check((node)->next, \
			RCU_TXN_LIST_TAG, __rcu_txn_cond(cond)))

/**
 * rcu_txn_list_pending_unlinked() - test whether a transaction leaves a node
 *                                   unlinked
 * @txn: the transaction
 * @node: the node
 *
 * This is rcu_txn_list_unlinked() for the write side.  It sees a delete or a
 * replace that @txn has recorded and not yet committed.
 *
 * Context: The caller excludes other writers of the list.
 * Return: true if @node is unlinked, or if @txn removes it.
 */
static inline bool rcu_txn_list_pending_unlinked(struct rcu_txn *txn,
						 struct rcu_txn_list_node *node)
{
	return __rcu_txn_list_is_unlinked(rcu_txn_load(txn,
						       rcu_txn_slot(&node->next),
						       RCU_TXN_LIST_TAG));
}

/*
 * Return true if @txn leaves @node linked.  @what names the operation that
 * needs it.
 *
 * An unlinked @node is a caller bug.  Report it through
 * CHECK_DATA_CORRUPTION(), in every build.  That is a BUG with
 * CONFIG_BUG_ON_DATA_CORRUPTION, else a warning.  Return false then: the
 * caller must skip its edit.
 *
 * Once a record of @txn has failed, return false without a report, for any
 * @node.  The later records of @txn are dropped anyway: see __rcu_txn_oom().
 * And a node whose add was dropped still reads as unlinked.  A report would
 * blame the caller for the OOM.
 */
static inline bool __rcu_txn_list_pending_linked(struct rcu_txn *txn,
						 struct rcu_txn_list_node *node,
						 const char *what)
{
	if (unlikely(__rcu_txn_oom(txn)))
		return false;
	if (CHECK_DATA_CORRUPTION(rcu_txn_list_pending_unlinked(txn, node),
				  NULL,
				  "rcu_txn_list: %s: node %p is not in a list\n",
				  what, node))
		return false;
	return true;
}

/*
 * Record the unlinked mark in the next of @elem, which @txn removes.  @next
 * is the pending next of @elem.  A reader standing on @elem still steps to
 * @next.
 */
static inline void __rcu_txn_list_record_dead(struct rcu_txn *txn,
					      struct rcu_txn_list_node *elem,
					      struct rcu_txn_list_node *next)
{
	void *dead = (void *)((unsigned long)next | RCU_TXN_LIST_DEAD);

	rcu_txn_record_chain(txn, rcu_txn_slot(&elem->next), next, dead,
			     RCU_TXN_LIST_TAG);
}

/*
 * CONFIG_DEBUG_RCU_TXN: warn if @elem is not linked between @prev and @next.
 * The check reads the pending links, with rcu_txn_list_pending().  It finds a
 * node that is not in the list and carries no unlinked mark.  The warning
 * does not stop the operation.
 */
static inline void
__rcu_txn_list_check_linked(struct rcu_txn *txn, struct rcu_txn_list_node *elem,
			    struct rcu_txn_list_node *prev,
			    struct rcu_txn_list_node *next)
{
	if (!IS_ENABLED(CONFIG_DEBUG_RCU_TXN))
		return;
	RCU_TXN_WARN_ON(rcu_txn_list_pending(txn, &prev->next) != elem ||
			rcu_txn_list_pending(txn, &next->prev) != elem);
}

/*
 * CONFIG_DEBUG_RCU_TXN: warn if @txn already holds a record on the next of
 * @new, a node that an add or a replace inserts.  An earlier edit of @txn
 * then removed or moved @new: see "Moving a node" at the top of this file.
 * The warning does not stop the operation.
 */
static inline void __rcu_txn_list_check_new(struct rcu_txn *txn,
					    struct rcu_txn_list_node *new)
{
	if (!IS_ENABLED(CONFIG_DEBUG_RCU_TXN))
		return;
	RCU_TXN_WARN_ON(__rcu_txn_scan(txn, rcu_txn_slot(&new->next)));
}

/*
 * Build the links of @new, which @txn inserts between @prev and @next.  No
 * reader can reach @new before the commit, so plain stores do.  The install
 * store-release of the commit orders them.
 *
 * Build them only once the records of the insertion are made.  A record
 * fails once the transaction is in the OOM state: see "Allocation" in
 * <linux/rcu_txn.h>.  @new then keeps the links it had, and still reads as
 * unlinked.  A later delete of it is reported and skipped.  With built
 * links, that delete would re-point the neighbours they name.
 */
static inline void __rcu_txn_list_build_new(struct rcu_txn *txn,
					    struct rcu_txn_list_node *new,
					    struct rcu_txn_list_node *prev,
					    struct rcu_txn_list_node *next)
{
	if (unlikely(__rcu_txn_oom(txn)))
		return;
	RCU_INIT_POINTER(new->prev, prev);
	RCU_INIT_POINTER(new->next, next);
}

/**
 * rcu_txn_list_add_after_prepare() - record the insertion of a node after
 *                                    another
 * @txn: the transaction
 * @new: the node to insert
 * @pos: the node to insert it after
 *
 * Record the two edges of the insertion into the transaction of the caller.
 * This does not commit.  The caller owns the transaction, from init to
 * commit.  It may add other records to it, also for other structures.  For
 * instance, it can publish a node into a tree and add it to this list in one
 * commit.
 *
 * Several _prepare calls may share a transaction, even when they edit
 * neighbouring nodes.  Each reads its neighbour links through
 * rcu_txn_list_pending(), so it sees the pending edits of the transaction.
 * Each records through rcu_txn_record_chain(), so a second write to a slot
 * chains onto the first.
 *
 * Example: delete E1 and E2 from P -> E1 -> E2 -> N in one transaction.  A
 * record is written {slot: old -> new}.
 *
 *   - del(E1) records {P->next: E1 -> E2} and {E2->prev: E1 -> P}.
 *   - del(E2) reads E2->prev.  It gets the pending P, not the committed E1.
 *     It finds P->next already recorded and chains {P->next: E1 -> N}.
 *   - del(E2) also records {N->prev: E2 -> P}.
 *   - Each del also records the unlinked mark in the next of its node.
 *
 * P and N end up linked, and both deleted nodes are unlinked.
 *
 * The caller must follow two rules:
 *
 *   - Look up the nodes before editing.  A walk with the _rcu accessors sees
 *     the committed list, not the pending one.  A caller that walks and edits
 *     in the same transaction may find a node that its own earlier edit has
 *     already unlinked or moved.
 *
 *   - Do not call rcu_txn_declare_disjoint() on a transaction that composes
 *     edits.  It turns off both mechanisms above.  In the example, del(E2)
 *     would read the committed E1.  It would record {E1->next: E2 -> N} and
 *     {N->prev: E2 -> E1}, and the commit would link P and N to deleted
 *     nodes.  Only CONFIG_DEBUG_RCU_TXN reports it, first at the load of
 *     E2->prev.  The _rcu forms below declare disjoint because each carries
 *     a single operation.
 */
static inline void rcu_txn_list_add_after_prepare(struct rcu_txn *txn,
						  struct rcu_txn_list_node *new,
						  struct rcu_txn_list_node *pos)
{
	struct rcu_txn_list_node *next;

	if (!__rcu_txn_list_pending_linked(txn, pos, "add_after"))
		return;
	next = rcu_txn_list_pending(txn, &pos->next);

	__rcu_txn_list_check_new(txn, new);

	/* pos->next: next -> new ; next->prev: pos -> new */
	rcu_txn_record_chain(txn, rcu_txn_slot(&pos->next), next, new,
			     RCU_TXN_LIST_TAG);
	rcu_txn_record_chain(txn, rcu_txn_slot(&next->prev), pos, new,
			     RCU_TXN_LIST_TAG);
	__rcu_txn_list_build_new(txn, new, pos, next);
}

/**
 * rcu_txn_list_add_before_prepare() - record the insertion of a node before
 *                                     another
 * @txn: the transaction
 * @new: the node to insert
 * @pos: the node to insert it before
 *
 * See rcu_txn_list_add_after_prepare().
 */
static inline void
rcu_txn_list_add_before_prepare(struct rcu_txn *txn,
				struct rcu_txn_list_node *new,
				struct rcu_txn_list_node *pos)
{
	struct rcu_txn_list_node *prev;

	if (!__rcu_txn_list_pending_linked(txn, pos, "add_before"))
		return;
	prev = rcu_txn_list_pending(txn, &pos->prev);

	__rcu_txn_list_check_new(txn, new);

	/* prev->next: pos -> new ; pos->prev: prev -> new */
	rcu_txn_record_chain(txn, rcu_txn_slot(&prev->next), pos, new,
			     RCU_TXN_LIST_TAG);
	rcu_txn_record_chain(txn, rcu_txn_slot(&pos->prev), prev, new,
			     RCU_TXN_LIST_TAG);
	__rcu_txn_list_build_new(txn, new, prev, pos);
}

/**
 * rcu_txn_list_del_prepare() - record the unlink of a node
 * @txn: the transaction
 * @elem: the node to unlink
 *
 * See rcu_txn_list_add_after_prepare().  The next/prev of @elem keep pointing
 * to its neighbours, so a reader standing on @elem can still leave in either
 * direction.  The next of @elem also takes the unlinked mark: see
 * rcu_txn_list_unlinked().  The caller frees @elem a grace period after the
 * commit.
 */
static inline void rcu_txn_list_del_prepare(struct rcu_txn *txn,
					    struct rcu_txn_list_node *elem)
{
	struct rcu_txn_list_node *prev, *next;

	if (!__rcu_txn_list_pending_linked(txn, elem, "del"))
		return;
	prev = rcu_txn_list_pending(txn, &elem->prev);
	next = rcu_txn_list_pending(txn, &elem->next);

	__rcu_txn_list_check_linked(txn, elem, prev, next);
	/* prev->next: elem -> next ; next->prev: elem -> prev */
	rcu_txn_record_chain(txn, rcu_txn_slot(&prev->next), elem, next,
			     RCU_TXN_LIST_TAG);
	rcu_txn_record_chain(txn, rcu_txn_slot(&next->prev), elem, prev,
			     RCU_TXN_LIST_TAG);
	__rcu_txn_list_record_dead(txn, elem, next);
}

/**
 * rcu_txn_list_replace_prepare() - record the replacement of a node
 * @txn: the transaction
 * @old: the node to replace
 * @new: the node that replaces it
 *
 * See rcu_txn_list_add_after_prepare().  @new takes @old's neighbours, and
 * @old keeps its own next/prev for readers standing on it.  @old takes the
 * unlinked mark, as for rcu_txn_list_del_prepare().
 */
static inline void rcu_txn_list_replace_prepare(struct rcu_txn *txn,
						struct rcu_txn_list_node *old,
						struct rcu_txn_list_node *new)
{
	struct rcu_txn_list_node *prev, *next;

	if (!__rcu_txn_list_pending_linked(txn, old, "replace"))
		return;
	prev = rcu_txn_list_pending(txn, &old->prev);
	next = rcu_txn_list_pending(txn, &old->next);

	__rcu_txn_list_check_linked(txn, old, prev, next);
	__rcu_txn_list_check_new(txn, new);

	/* prev->next: old -> new ; next->prev: old -> new */
	rcu_txn_record_chain(txn, rcu_txn_slot(&prev->next), old, new,
			     RCU_TXN_LIST_TAG);
	rcu_txn_record_chain(txn, rcu_txn_slot(&next->prev), old, new,
			     RCU_TXN_LIST_TAG);
	__rcu_txn_list_record_dead(txn, old, next);
	__rcu_txn_list_build_new(txn, new, prev, next);
}

/**
 * rcu_txn_list_move_after_prepare() - record the move of a node after another
 * @txn: the transaction
 * @elem: the node to move, a node of the list
 * @pos: the node to move it after
 *
 * Record the six edges of the move.  See "Moving a node" at the top of this
 * file for what readers see of a move, and for the other way to move a node.
 * See rcu_txn_list_add_after_prepare() for how _prepare calls compose.
 *
 * If @elem already follows @pos, nothing is recorded.  @pos must not be
 * @elem.  @pos must be in the same list as @elem.
 */
static inline void
rcu_txn_list_move_after_prepare(struct rcu_txn *txn,
				struct rcu_txn_list_node *elem,
				struct rcu_txn_list_node *pos)
{
	struct rcu_txn_list_node *prev, *next, *succ;

	if (!__rcu_txn_list_pending_linked(txn, elem, "move") ||
	    !__rcu_txn_list_pending_linked(txn, pos, "move_after"))
		return;
	prev = rcu_txn_list_pending(txn, &elem->prev);
	next = rcu_txn_list_pending(txn, &elem->next);

	__rcu_txn_list_check_linked(txn, elem, prev, next);
	if (WARN_ON_ONCE(pos == elem) || pos == prev)
		return;
	succ = rcu_txn_list_pending(txn, &pos->next);

	/* prev->next: elem -> next ; next->prev: elem -> prev */
	rcu_txn_record_chain(txn, rcu_txn_slot(&prev->next), elem, next,
			     RCU_TXN_LIST_TAG);
	rcu_txn_record_chain(txn, rcu_txn_slot(&next->prev), elem, prev,
			     RCU_TXN_LIST_TAG);
	/* pos->next: succ -> elem ; succ->prev: pos -> elem */
	rcu_txn_record_chain(txn, rcu_txn_slot(&pos->next), succ, elem,
			     RCU_TXN_LIST_TAG);
	rcu_txn_record_chain(txn, rcu_txn_slot(&succ->prev), pos, elem,
			     RCU_TXN_LIST_TAG);
	/* elem->next: next -> succ ; elem->prev: prev -> pos */
	rcu_txn_record_chain(txn, rcu_txn_slot(&elem->next), next, succ,
			     RCU_TXN_LIST_TAG);
	rcu_txn_record_chain(txn, rcu_txn_slot(&elem->prev), prev, pos,
			     RCU_TXN_LIST_TAG);
}

/**
 * rcu_txn_list_move_before_prepare() - record the move of a node before
 *                                      another
 * @txn: the transaction
 * @elem: the node to move, a node of the list
 * @pos: the node to move it before
 *
 * See rcu_txn_list_move_after_prepare().
 */
static inline void
rcu_txn_list_move_before_prepare(struct rcu_txn *txn,
				 struct rcu_txn_list_node *elem,
				 struct rcu_txn_list_node *pos)
{
	struct rcu_txn_list_node *prev;

	if (!__rcu_txn_list_pending_linked(txn, pos, "move_before"))
		return;
	prev = rcu_txn_list_pending(txn, &pos->prev);

	if (WARN_ON_ONCE(pos == elem) || prev == elem)
		return;
	rcu_txn_list_move_after_prepare(txn, elem, prev);
}

/*
 * The _rcu forms run one operation each, in a local transaction of their own:
 * see "Write side" at the top of this file.  The caller frees a removed or
 * replaced node after a grace period.
 *
 * An _rcu form skips its operation if it finds no descriptor.  Only a bug
 * causes this: a call in NMI, or a CPU whose whole pool of descriptors is
 * held by open local transactions.  rcu_txn_init_local() then warns once.
 * The skip itself is reported through
 * CHECK_DATA_CORRUPTION().  That is a BUG with CONFIG_BUG_ON_DATA_CORRUPTION,
 * else a warning each time.  The list is left unchanged.
 *
 * Do not call an _rcu form on a list while another transaction holds records
 * on that list.  The _rcu form does not see these records, and the commit of
 * that transaction would then overwrite its change.
 */

/* A move, the largest operation, fits a local transaction. */
static_assert(RCU_TXN_LOCAL_CAP >= 6);

/* Start the transaction of a single operation: its slots are distinct. */
static inline void __rcu_txn_list_init_one(struct rcu_txn *txn)
{
	rcu_txn_init_local(txn);
	rcu_txn_declare_disjoint(txn);
}

/*
 * Commit the transaction of a single operation.  The commit fails only if
 * rcu_txn_init_local() found no descriptor: see above.  It then publishes
 * nothing.  Report it through CHECK_DATA_CORRUPTION().
 */
static inline void __rcu_txn_list_commit_one(struct rcu_txn *txn)
{
	int ret = rcu_txn_commit(txn);

	if (CHECK_DATA_CORRUPTION(ret, NULL,
				  "rcu_txn_list: single operation not done (%d)\n",
				  ret))
		return;
}

static inline void rcu_txn_list_add_after_rcu(struct rcu_txn_list_node *new,
					      struct rcu_txn_list_node *pos)
{
	struct rcu_txn txn;

	__rcu_txn_list_init_one(&txn);
	rcu_txn_list_add_after_prepare(&txn, new, pos);
	__rcu_txn_list_commit_one(&txn);
}

static inline void rcu_txn_list_add_before_rcu(struct rcu_txn_list_node *new,
					       struct rcu_txn_list_node *pos)
{
	struct rcu_txn txn;

	__rcu_txn_list_init_one(&txn);
	rcu_txn_list_add_before_prepare(&txn, new, pos);
	__rcu_txn_list_commit_one(&txn);
}

/* Add @new at the head of the list (just after @head). */
static inline void rcu_txn_list_add_rcu(struct rcu_txn_list_node *new,
					struct rcu_txn_list_head *head)
{
	rcu_txn_list_add_after_rcu(new, &head->node);
}

/* Add @new at the tail of the list (just before @head). */
static inline void rcu_txn_list_add_tail_rcu(struct rcu_txn_list_node *new,
					     struct rcu_txn_list_head *head)
{
	rcu_txn_list_add_before_rcu(new, &head->node);
}

static inline void rcu_txn_list_del_rcu(struct rcu_txn_list_node *elem)
{
	struct rcu_txn txn;

	__rcu_txn_list_init_one(&txn);
	rcu_txn_list_del_prepare(&txn, elem);
	__rcu_txn_list_commit_one(&txn);
}

static inline void rcu_txn_list_replace_rcu(struct rcu_txn_list_node *old,
					    struct rcu_txn_list_node *new)
{
	struct rcu_txn txn;

	__rcu_txn_list_init_one(&txn);
	rcu_txn_list_replace_prepare(&txn, old, new);
	__rcu_txn_list_commit_one(&txn);
}

/*
 * Move @elem after or before @pos.  @pos must be in the same list as @elem:
 * see rcu_txn_list_move_after_prepare().
 */
static inline void rcu_txn_list_move_after_rcu(struct rcu_txn_list_node *elem,
					       struct rcu_txn_list_node *pos)
{
	struct rcu_txn txn;

	__rcu_txn_list_init_one(&txn);
	rcu_txn_list_move_after_prepare(&txn, elem, pos);
	__rcu_txn_list_commit_one(&txn);
}

static inline void rcu_txn_list_move_before_rcu(struct rcu_txn_list_node *elem,
						struct rcu_txn_list_node *pos)
{
	struct rcu_txn txn;

	__rcu_txn_list_init_one(&txn);
	rcu_txn_list_move_before_prepare(&txn, elem, pos);
	__rcu_txn_list_commit_one(&txn);
}

/*
 * Move @elem to the head of its list (just after @head), or to its tail (just
 * before @head).  Unlike list_move(), @head must be the list @elem is in: see
 * rcu_txn_list_move_after_prepare().
 */
static inline void rcu_txn_list_move_rcu(struct rcu_txn_list_node *elem,
					 struct rcu_txn_list_head *head)
{
	rcu_txn_list_move_after_rcu(elem, &head->node);
}

static inline void rcu_txn_list_move_tail_rcu(struct rcu_txn_list_node *elem,
					      struct rcu_txn_list_head *head)
{
	rcu_txn_list_move_before_rcu(elem, &head->node);
}

#define rcu_txn_list_entry(ptr, type, member)				\
	container_of(ptr, type, member)

/*
 * Return the first or the last entry, or NULL if the list is empty.  Call
 * within an RCU read-side critical section.  As with list_first_or_null_rcu(),
 * a reader cannot test for an empty list first: the list may change between
 * the test and the load.
 */
#define rcu_txn_list_first_or_null_rcu(head, type, member)		\
	__rcu_txn_list_entry_or_null(head,				\
		rcu_txn_list_next_rcu(&(head)->node), type, member)

#define rcu_txn_list_last_or_null_rcu(head, type, member)		\
	__rcu_txn_list_entry_or_null(head,				\
		rcu_txn_list_prev_rcu(&(head)->node), type, member)

#define __rcu_txn_list_entry_or_null(head, ptr, type, member)		\
({									\
	struct rcu_txn_list_node *__node = (ptr);			\
									\
	__node != &(head)->node ?					\
		rcu_txn_list_entry(__node, type, member) : NULL;	\
})

/*
 * Iterate over the list.  Call within an RCU read-side critical section, or
 * where @cond holds.  @cond is an optional lockdep condition.
 *
 * A reader standing on a node that moves follows its new links.  Take a
 * forward walk of H -> A -> B -> C, where H is the head:
 *
 *   - A reader on A when A moves after C steps to H.  Its walk ends there.
 *     It never sees B or C.
 *   - A reader on C when C moves to the front steps to A.  It walks A and B
 *     again, then ends at H.
 *
 * Repeated moves can keep a walk from ending.  See "Moving a node" at the top
 * of this file for the walks that tolerate moves, and for a way to move a node
 * without this effect.
 */
#define rcu_txn_list_for_each_rcu(pos, head, cond...)			\
	for (pos = rcu_txn_list_next_check(&(head)->node,		\
					   __rcu_txn_cond(cond));	\
	     pos != &(head)->node;					\
	     pos = rcu_txn_list_next_check(pos, __rcu_txn_cond(cond)))

#define rcu_txn_list_for_each_reverse_rcu(pos, head, cond...)		\
	for (pos = rcu_txn_list_prev_check(&(head)->node,		\
					   __rcu_txn_cond(cond));	\
	     pos != &(head)->node;					\
	     pos = rcu_txn_list_prev_check(pos, __rcu_txn_cond(cond)))

#define rcu_txn_list_for_each_entry_rcu(pos, head, member, cond...)	\
	for (pos = rcu_txn_list_entry(					\
			rcu_txn_list_next_check(&(head)->node,		\
						__rcu_txn_cond(cond)),	\
			typeof(*(pos)), member);			\
	     &(pos)->member != &(head)->node;				\
	     pos = rcu_txn_list_entry(					\
			rcu_txn_list_next_check(&(pos)->member,		\
						__rcu_txn_cond(cond)),	\
			typeof(*(pos)), member))

#define rcu_txn_list_for_each_entry_reverse_rcu(pos, head, member, cond...) \
	for (pos = rcu_txn_list_entry(					\
			rcu_txn_list_prev_check(&(head)->node,		\
						__rcu_txn_cond(cond)),	\
			typeof(*(pos)), member);			\
	     &(pos)->member != &(head)->node;				\
	     pos = rcu_txn_list_entry(					\
			rcu_txn_list_prev_check(&(pos)->member,		\
						__rcu_txn_cond(cond)),	\
			typeof(*(pos)), member))

#endif /* _LINUX_RCU_TXN_LIST_H */
