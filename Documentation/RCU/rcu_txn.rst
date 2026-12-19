.. SPDX-License-Identifier: GPL-2.0

=====================================
Single-writer RCU pseudo-transactions
=====================================

An RCU pseudo-transaction switches a *set* of RCU-protected pointers from
their old values to their new values.  Concurrent RCU readers see the whole
set switch with a single store.  Before that store, every pointer of the
set reads old.  After it, every pointer reads new.  Consider a reader that
follows several of these pointers, each load depending on the previous one.
It sees old values, then new ones, and never an old value after a new one.

This holds only for loads that the reader orders.  A dependency between the
loads orders them, as above.  So does an ``smp_rmb()`` between them, or
``rcu_txn_dereference_acquire()`` for the first one.  A reader that loads two
of these pointers independently may still see a new value, then an old one.
See "Ordering" in ``include/linux/rcu_txn.h``.

The implementation is in ``include/linux/rcu_txn.h`` and ``lib/rcu_txn.c``.
Code that uses it selects ``CONFIG_RCU_TXN``.

When to use it
==============

``rcu_assign_pointer()`` publishes one pointer atomically.  An update that
re-points several pointers one at a time exposes its intermediate states.  A
reader that loads two of them may get the new value of one, then the old
value of the other.  Moving an object between two hash buckets is such an
update.  So is every insertion into or removal from a doubly-linked list.

A pseudo-transaction switches all the pointers of an update with one store.
A reader that orders its loads never gets a new value followed by an old
one.  It can still get an old value followed by a new one, when the commit
falls between its two loads.  So the order in which it reads matters.

Take an entry that moves between two hash buckets.  An add takes a node that
no reader can reach, so the move goes through a copy.  One transaction
deletes the node from the old bucket and adds the copy to the new one.  A
reader searches the old bucket first, then the new one, with an
``smp_rmb()`` between the two searches.  If the entry moves once during the
search, the reader finds it, and may find it twice.  Now let the entry move
to the new bucket before the first search, and back to the old one before
the second.  The reader then misses it.  A reader that searches the new
bucket first can miss the entry even when it moves once.

A pseudo-transaction does not replace the update-side lock.  The caller
excludes the writers of each pointer.  The transaction neither detects nor
resolves conflicts between writers.  This is why it is "pseudo": there is no
read set and no abort, and readers get no snapshot.

A pseudo-transaction is not free, above all on the update side.  A transaction
costs an allocation, which can fail, and a free deferred by a grace period.
``rcu_assign_pointer()`` needs neither.  A small transaction can use a
descriptor of a per-CPU pool instead, and allocate nothing.  It then runs with
preemption disabled.  When the pool runs out, it spins with interrupts
disabled: see `Local transactions`_ below.  The reader tests the low
bits of every pointer it loads, which is nearly free.  It pays more only when
it meets a commit in progress on that pointer: see `Readers`_ below.

How it works
============

The pointers that a transaction switches are called *slots*.  They are the
*edges* of the data structure that the update re-points.  The writer builds a
*record* per slot, which holds the slot's old and new targets.  The records of
a transaction are one allocation, the *descriptor*.  The commit has three
steps:

1. *Install.*  Store into each slot a tagged pointer to its record.  This
   tagged pointer is called a *proxy*.  A reader that finds one resolves it to
   the slot's old target.

2. *Commit.*  Store 1 to the *selector*, a word that all the proxies of the
   transaction share.  This store is called the *flip*.  Every proxy of the
   transaction then resolves to its new target.  The flip gives the guarantee
   stated at the top of this page.

3. *Settle.*  Store its new target into each slot.

The descriptor is freed after a grace period.  The overview at the top of
``include/linux/rcu_txn.h`` describes these steps and their memory ordering.

Tags
====

The embedder chooses the tag that marks a proxy in its slots.  It is typically
bit 0, or a reserved value of a type code that its pointers already carry.
The tag must be nonzero and within ``RCU_TXN_TAG_MASK``.  These are the low
bits that the alignment of a record leaves clear.  No value that the embedder
stores in a slot may carry all of the tag's bits.  Otherwise a reader takes
that value for a proxy.

Readers
=======

A reader loads a slot with ``rcu_txn_dereference()`` instead of
``rcu_dereference()``::

	rcu_read_lock();
	child = rcu_txn_dereference(node->left, FOO_TAG);
	if (child)
		do_something_with(child);
	rcu_read_unlock();

``rcu_txn_dereference()`` is ``rcu_dereference()`` followed by
``rcu_txn_resolve()``.  A reader that already has the loaded value, for
instance because it tests other bits of it, calls ``rcu_txn_resolve()``
itself, with the slot it loaded the value from.

When the value is a proxy, ``rcu_txn_resolve()`` resolves it within a *resolve
section*.  The section disables interrupts, loads the slot again and resolves
what the slot holds then.  "Readers and reclaim" in
``include/linux/rcu_txn.h`` describes these sections, and how they protect a
descriptor.

A reader follows two rules:

- It loads a slot and uses the target within one RCU read-side critical
  section.  The embedder frees its nodes after a grace period.
- It resolves a slot only where RCU watches the CPU.  So it does not resolve
  from the idle loop, or from a CPU that RCU sees as offline.  Any context is
  allowed, NMI included.

Writers
=======

The writer declares a handle on its stack, records the edges of the update and
commits them::

	struct rcu_txn txn;
	struct foo *child;
	int err;

	rcu_txn_init(&txn, GFP_KERNEL);
	rcu_txn_reserve(&txn, 2);

	spin_lock(&foo_lock);
	child = rcu_dereference_protected(a->left, lockdep_is_held(&foo_lock));
	rcu_txn_record(&txn, rcu_txn_slot(&a->left), child, NULL, FOO_TAG);
	rcu_txn_record(&txn, rcu_txn_slot(&b->right), NULL, child, FOO_TAG);
	err = rcu_txn_commit(&txn);
	spin_unlock(&foo_lock);

Here ``child`` moves from ``a->left`` to an empty ``b->right``.  Both slots
switch with one store.

Slots are ``__rcu`` pointers.  ``rcu_txn_slot()`` converts the address of a
slot of any type to the ``void __rcu **`` that the engine takes.  It lets
sparse check the ``__rcu`` annotation.

A handle ends in ``rcu_txn_commit()`` or in ``rcu_txn_cancel()``.  Either
consumes it, and it must be initialized again before it is reused.

Allocation
----------

A transaction allocates a descriptor, with the ``gfp_t`` given to
``rcu_txn_init()``.  ``rcu_txn_reserve()`` allocates it for a given number of
records.  Without a reserve, the first ``rcu_txn_record()`` allocates it, even
for a single record.  A later ``rcu_txn_record()`` may grow it.

An update that re-points a single slot is better done without a transaction,
with ``rcu_assign_pointer()``.  A transaction of one record commits with that
same store, and installs no proxy.  But it still allocates a descriptor, which
can fail, and frees it after a grace period.  The plain store is safe.  The
writers of the slot are excluded, and every transaction settles its slots
before its commit returns.  So the slot holds no proxy.

A failed allocation is sticky.  Later records do nothing.
``rcu_txn_commit()`` then publishes nothing and returns ``-ENOMEM``.  A writer
may therefore ignore the return values of ``rcu_txn_reserve()`` and
``rcu_txn_record()``.  It checks only the return value of
``rcu_txn_commit()``, as in the example above.

A writer that records under a spinlock can reserve a true upper bound of
its records before it takes the lock, as above.  A record beyond the
reserve would allocate under the lock.  The writer can also initialize the
handle with a non-sleeping ``gfp_t``.  Under a raw spinlock, the allocator
cannot be called at all.  On ``PREEMPT_RT``, this also holds under a bit
spinlock.  So code that records under a raw spinlock, or under a bit
spinlock in code that may run on ``PREEMPT_RT``, has two choices.  It
reserves a true upper bound of its records, or it uses a local transaction
(see `Local transactions`_).  ``rcu_txn_commit()`` and ``rcu_txn_cancel()``
allocate nothing and do not sleep.  They may be called under such a lock.
They may not be called from NMI, because they may call ``kfree_rcu()``.

Local transactions
------------------

Some transactions must not fail for want of memory, such as a removal on a
teardown path.  If such a transaction has at most ``RCU_TXN_LOCAL_CAP``
records, initialize it with ``rcu_txn_init_local()`` instead of
``rcu_txn_init()``.  Its descriptor comes from a pool of the current CPU, so
the transaction allocates nothing.  Used within the limits below,
``rcu_txn_record()`` cannot fail and ``rcu_txn_commit()`` returns 0.

A local transaction has these limits:

- Preemption stays disabled from ``rcu_txn_init_local()`` until the commit or
  the cancel.  The writer must not sleep in between.
- A CPU's task, softirq and hardirq contexts may each hold one local handle at
  a time.  ``CONFIG_DEBUG_RCU_TXN`` warns about a second one.
- It cannot be used from NMI.
- ``rcu_txn_init_local()`` may spin with interrupts disabled, when it steals:
  see below.

Three things are bugs: a record beyond ``RCU_TXN_LOCAL_CAP``, a call from
NMI, and a CPU whose open local handles hold its whole pool.  The last one
happens only when the one-handle-per-context rule is broken: three handles
hold at most three descriptors, and a steal finds the rest.  Each bug warns.
``rcu_txn_commit()`` then publishes nothing and returns ``-ENOMEM``.

The pool of a CPU is fixed at 64 descriptors and never allocates.  A
descriptor whose commit installed proxies goes back to the pool after a
grace period.  When the pool has no free descriptor,
``rcu_txn_init_local()`` *steals*.  It spins, with interrupts disabled,
until the resolve sections in flight on every CPU are over.  Then it takes
back the descriptors that still wait for their grace period.  A writer that
commits in a loop steals once per 64 commits that install proxies.  A commit
of one record, or a cancel, gives its descriptor back at once.  Repeated
bursts of up to half a pool, 32 commits, do not steal if a grace period
separates them.  The comment "Local transactions" in ``lib/rcu_txn.c``
describes the pool, and explains these rates.

Writing a slot twice
--------------------

``rcu_txn_record()`` requires the records of a transaction to target distinct
slots.  A writer may need to write the same slot twice in one transaction.  It
reads the slot with ``rcu_txn_load()``, which returns the transaction's
pending value for it.  It records with ``rcu_txn_record_chain()``, which
updates the record that the slot already has::

	old = rcu_txn_load(&txn, slot, FOO_TAG);
	rcu_txn_record_chain(&txn, slot, old, new, FOO_TAG);

This is what allows several operations on one data structure to be composed in
one transaction.  The lookup among the transaction's records is a linear scan.
``rcu_txn_declare_disjoint()`` turns it off for a transaction whose slots are
known to be distinct.

Data structures
===============

Two data structures are built on the engine.  Each provides two kinds of
operations:

- ``_prepare`` operations record into a transaction that the caller owns, and
  compose with other edits.
- ``_rcu`` operations make one edit and publish it at once.  The caller gives
  them no transaction.

Readers walk the structures with ``_rcu`` iterators.  A writer that excludes
the other writers may use the same iterators outside of an RCU read-side
critical section.  It then passes them a lockdep condition for that
exclusion, such as ``lockdep_is_held()`` of its lock.  This works as with
``list_for_each_entry_rcu()``.

An ``_rcu`` operation does not see the records of an open transaction.  So
a writer does not call one on a list or a bucket while a transaction holds
records there.  The commit of that transaction would overwrite the change
of the ``_rcu`` operation.

``include/linux/rcu_txn_hlist.h``
	A list with a single-pointer head, like ``hlist``.  Its ``_prepare``
	operations compose.  Several nodes can be added to or removed from one
	or several lists atomically.  An ``_rcu`` operation re-points a
	single slot.  So it needs no transaction and allocates nothing.
	Its proxy tag is bit 0.  A bucket that keeps a bit lock in bit 0,
	as ``hlist_bl`` does, needs a variant that tags another bit.

	A node that is in no list is *unhashed*: its ``pprev`` is NULL.  A
	removed node is unhashed from the commit on.
	``rcu_txn_hlist_unhashed()`` reports this.  These are caller bugs:
	a delete or a replace of an unhashed node, and an add next to one.
	Each is reported through ``CHECK_DATA_CORRUPTION()`` and skipped.
	An add also takes an unhashed node.  Only the ``_prepare`` forms
	check this, and only with ``CONFIG_DEBUG_RCU_TXN``.

	An add takes a node that no reader can reach.  To move an entry to
	another bucket, delete its node and add the node of a copy, in one
	transaction.

``include/linux/rcu_txn_list.h``
	A circular doubly-linked list.  Its forward and backward chains
	switch together, so readers can walk it in both directions.  An
	insertion or a removal switches a forward and a backward edge.  A
	reader that loads both links of one node loads the first one
	with ``rcu_txn_list_next_acquire_rcu()`` or
	``rcu_txn_list_prev_acquire_rcu()``.

	A move switches six edges, including the moved node's own two.  A
	reader standing on a moved node goes with it, and may skip or
	revisit other nodes.  Moves during a walk can also keep it from
	ending, and the walk then holds back grace periods.  A walk can
	instead see each other node exactly once.  For this, delete the
	node, wait for a grace period, then add it back.  The walk then
	sees the moved node at most once.  "Moving a node" in
	``include/linux/rcu_txn_list.h`` describes both ways.

	A removal marks the node it removes as *unlinked*, in the same
	commit.  ``rcu_txn_list_unlinked()`` reports this.  A node that
	``rcu_txn_list_node_init()`` initialized is unlinked too.  A delete,
	a replace or a move of an unlinked node is a caller bug.  So is an
	add or a move next to an unlinked node.  Such an operation is
	reported through ``CHECK_DATA_CORRUPTION()`` and skipped.

	An add takes a node that no reader can reach.  A caller may keep the
	node in a second index, such as a hash table.  It then removes the
	node from both in one transaction, and inserts it into both in one
	transaction.

	An ``_rcu`` operation runs in a local transaction.  It allocates
	nothing and returns nothing.  It must not be called from NMI.  Only a
	bug of the caller leaves it without a descriptor.  It then reports
	through ``CHECK_DATA_CORRUPTION()`` and leaves the list unchanged.

Samples
=======

``samples/rcu_txn/`` holds a cache.  A hash table of ``rcu_txn_hlist``
buckets finds its entries by key.  An ``rcu_txn_list`` keeps the same
entries, newest first.  Lookups run under RCU alone, and mark the entries
they find.  Before an eviction, the marked entries at the tail get a second
chance: they move to the front.

``rcu_txn_cache_mutex`` excludes its writers with a single mutex.  Each
change is one transaction over both structures.

``rcu_txn_cache_node_lock`` gives every node a spinlock instead.  A writer
finds the nodes of its operation under RCU, locks them in address order, and
checks that they did not change.  Deletions and updates of entries that are
not neighbours then run in parallel.  Insertions still meet at the head of
the list.  Each transaction is small enough to be a local one, so it cannot
fail.

The comment at the top of each file describes the sample.

``CONFIG_SAMPLE_RCU_TXN`` builds both.

Debugging
=========

``CONFIG_DEBUG_RCU_TXN`` enables the costly checks.  The cheap ones, on the
state of a handle, run in every build (see the end of this section).  Each
costly check warns when its condition fails:

- The tags are valid.
- No slot is recorded twice.
- The single-writer contract holds.  The task and the context level that
  initialized a handle drive it to the end.  The levels are task, softirq,
  hardirq and NMI.  A slot that a transaction records holds no proxy of
  another writer.  A slot that it installs to or settles was not changed
  by another writer since its record or its install.
  This last check is best effort.  It loads the slot, then stores to it.  It
  does not see a store of another writer between the two.

Misuse of a handle, such as recording into one that was already committed,
warns in every build.

Testing
=======

``CONFIG_RCU_TXN_KUNIT_TEST`` builds the KUnit suite ``rcu_txn``.  Its cases
cover:

- the engine and its debug checks;
- both data structures, and one writer against concurrent readers of a list;
- a commit under a raw spinlock and under a bit spinlock;
- resolve sections, with readers in NMI;
- local transactions and their pool, with steals on several CPUs and commits
  from hardirq.

A case is skipped when the kernel configuration does not allow it:

- the cases of the debug checks need ``CONFIG_DEBUG_RCU_TXN``;
- the cases of caller bugs reported through ``CHECK_DATA_CORRUPTION()``
  need ``CONFIG_BUG_ON_DATA_CORRUPTION`` off;
- the commit under a raw and a bit spinlock needs
  ``CONFIG_PROVE_RAW_LOCK_NESTING`` and ``CONFIG_DEBUG_ATOMIC_SLEEP``;
- several cases of resolve sections and of local transactions need two CPUs
  online;
- the readers in NMI need an x86 local APIC;
- ``rcu_txn_test_local_nest`` does not run on ``PREEMPT_RT``.  It holds a
  local handle in a softirq hrtimer, and such a timer runs in a thread
  there.

Run it with::

	./tools/testing/kunit/kunit.py run --arch=x86_64 \
		--qemu_args="-smp 4" \
		--kconfig_add CONFIG_RCU_TXN_KUNIT_TEST=y \
		--kconfig_add CONFIG_DEBUG_KERNEL=y \
		--kconfig_add CONFIG_DEBUG_RCU_TXN=y \
		--kconfig_add CONFIG_PROVE_LOCKING=y \
		--kconfig_add CONFIG_PROVE_RAW_LOCK_NESTING=y \
		--kconfig_add CONFIG_DEBUG_ATOMIC_SLEEP=y \
		'rcu_txn*'

The litmus tests ``Documentation/litmus-tests/rcu/RCU-txn+*.litmus`` check
memory ordering with the Linux kernel memory model.  They cover a commit,
resolve sections, the reuse of a descriptor and ``rcu_txn_list``.
``Documentation/litmus-tests/README`` describes them and their
error-injection variants.  herd7 takes several minutes on some of them,
longer than the default timeout of one minute.
Install herd7 as ``tools/memory-model/README`` says, then run::

	cd tools/memory-model
	scripts/checktheselitmus.sh --timeout 1h -- \
		../../Documentation/litmus-tests/rcu/RCU-txn+*.litmus

API
===

.. kernel-doc:: include/linux/rcu_txn.h

.. kernel-doc:: lib/rcu_txn.c
   :identifiers: rcu_txn_init_local

.. kernel-doc:: include/linux/rcu_txn_hlist.h

.. kernel-doc:: include/linux/rcu_txn_list.h
