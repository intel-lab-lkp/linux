// SPDX-License-Identifier: GPL-2.0
#include <linux/init.h>
#include <linux/static_call.h>
#include <linux/bug.h>
#include <linux/smp.h>
#include <linux/sort.h>
#include <linux/slab.h>
#include <linux/module.h>
#include <linux/cpu.h>
#include <linux/processor.h>
#include <linux/sched.h>
#include <linux/memory.h>
#include <asm/sections.h>

extern struct static_call_site __start_static_call_sites[],
			       __stop_static_call_sites[];
extern struct static_call_tramp_key __start_static_call_tramp_key[],
				    __stop_static_call_tramp_key[];

int static_call_initialized;

/*
 * Must be called before early_initcall() to be effective.
 */
void static_call_force_reinit(void)
{
	if (WARN_ON_ONCE(!static_call_initialized))
		return;

	static_call_initialized++;
}

/* mutex to protect key modules/sites */
static DEFINE_MUTEX(static_call_mutex);

static void static_call_lock(void)
{
	mutex_lock(&static_call_mutex);
}

static void static_call_unlock(void)
{
	mutex_unlock(&static_call_mutex);
}

#ifndef HAVE_STATIC_CALL_BATCH
static void __static_call_finish(void) { }
static void static_call_flush_key(struct static_call_key *key) { }
static void static_call_queue_key(struct static_call_key *key) { }

static void static_call_text_lock(void) { }
static void static_call_text_unlock(void) { }
static void static_call_text_assert_held(void) { }

static void static_call_transform_queue(void *site, void *tramp, void *func, bool tail)
{
	arch_static_call_transform(site, tramp, func, tail);
}
#else

static void static_call_text_lock(void)
{
	mutex_lock(&text_mutex);
}

static void static_call_text_unlock(void)
{
	mutex_unlock(&text_mutex);
}

static void static_call_text_assert_held(void)
{
	lockdep_assert_held(&text_mutex);
}

#ifndef STATIC_CALL_BATCH_SIZE
#define STATIC_CALL_BATCH_SIZE 256
#endif

static struct static_call_key *static_call_queue[STATIC_CALL_BATCH_SIZE];
static unsigned int static_call_nr_queued;
static bool static_call_pokes_queued;

static void __static_call_finish(void)
{
	if (static_call_pokes_queued) {
		arch_static_call_transform_apply();
		static_call_pokes_queued = false;
	}
	static_call_nr_queued = 0;
}

static void static_call_flush_key(struct static_call_key *key)
{
	for (unsigned int i = 0; i < static_call_nr_queued; i++) {
		if (static_call_queue[i] == key) {
			__static_call_finish();
			return;
		}
	}
}

static void static_call_queue_key(struct static_call_key *key)
{
	if (!static_call_pokes_queued)
		return;
	static_call_queue[static_call_nr_queued++] = key;
	if (static_call_nr_queued >= STATIC_CALL_BATCH_SIZE)
		__static_call_finish();
}

static void static_call_transform_queue(void *site, void *tramp, void *func, bool tail)
{
	if (!arch_static_call_transform_queue(site, tramp, func, tail)) {
		/*
		 * Queue is full: Apply the current queue and try again.
		 */
		static_call_pokes_queued = true;
		__static_call_finish();
		WARN_ON_ONCE(!arch_static_call_transform_queue(site, tramp, func, tail));
	}
	static_call_pokes_queued = true;
}
#endif

static struct task_struct *batch_owner;

/**
 * static_call_batch_begin() - begin a static_call text-patching batch
 *
 * Acquires cpus_read_lock(), static_call_mutex, and text_mutex (when
 * HAVE_STATIC_CALL_BATCH is enabled) so subsequent static_call_update()
 * calls update key->func immediately while deferring callsite text-patching
 * until static_call_batch_end() or a queue flush. Must be called from
 * sleepable context without already holding cpus_read_lock(). Batches do
 * not nest.
 */
void static_call_batch_begin(void)
{
	cpus_read_lock();
	static_call_lock();
	static_call_text_lock();
	WRITE_ONCE(batch_owner, current);
}

/**
 * static_call_batch_end() - flush queued static_call patches and end batch
 *
 * Flushes all deferred callsite patches via __static_call_finish() and
 * releases text_mutex, static_call_mutex, and cpus_read_unlock().
 */
void static_call_batch_end(void)
{
	lockdep_assert_cpus_held();
	lockdep_assert_held(&static_call_mutex);
	static_call_text_assert_held();
	if (WARN_ON_ONCE(READ_ONCE(batch_owner) != current))
		return;

	__static_call_finish();
	WRITE_ONCE(batch_owner, NULL);
	static_call_text_unlock();
	static_call_unlock();
	cpus_read_unlock();
}

static void static_call_batch_lock(void)
{
	if (READ_ONCE(batch_owner) == current) {
		lockdep_assert_cpus_held();
		lockdep_assert_held(&static_call_mutex);
		static_call_text_assert_held();
		return;
	}

	cpus_read_lock();
	static_call_lock();
	static_call_text_lock();
}

static void static_call_batch_unlock(void)
{
	if (READ_ONCE(batch_owner) == current) {
		lockdep_assert_cpus_held();
		lockdep_assert_held(&static_call_mutex);
		static_call_text_assert_held();
		return;
	}

	__static_call_finish();
	static_call_text_unlock();
	static_call_unlock();
	cpus_read_unlock();
}

DEFINE_LOCK_GUARD_0(static_call_batch_lock,
		    static_call_batch_lock(),
		    static_call_batch_unlock())

static inline void *static_call_addr(struct static_call_site *site)
{
	return (void *)((long)site->addr + (long)&site->addr);
}

static inline unsigned long __static_call_key(const struct static_call_site *site)
{
	return (long)site->key + (long)&site->key;
}

static inline struct static_call_key *static_call_key(const struct static_call_site *site)
{
	return (void *)(__static_call_key(site) & ~STATIC_CALL_SITE_FLAGS);
}

/* These assume the key is word-aligned. */
static inline bool static_call_is_init(struct static_call_site *site)
{
	return __static_call_key(site) & STATIC_CALL_SITE_INIT;
}

static inline bool static_call_is_tail(struct static_call_site *site)
{
	return __static_call_key(site) & STATIC_CALL_SITE_TAIL;
}

static inline void static_call_set_init(struct static_call_site *site)
{
	site->key = (__static_call_key(site) | STATIC_CALL_SITE_INIT) -
		    (long)&site->key;
}

static int static_call_site_cmp(const void *_a, const void *_b)
{
	const struct static_call_site *a = _a;
	const struct static_call_site *b = _b;
	const struct static_call_key *key_a = static_call_key(a);
	const struct static_call_key *key_b = static_call_key(b);

	if (key_a < key_b)
		return -1;

	if (key_a > key_b)
		return 1;

	return 0;
}

static void static_call_site_swap(void *_a, void *_b, int size)
{
	long delta = (unsigned long)_a - (unsigned long)_b;
	struct static_call_site *a = _a;
	struct static_call_site *b = _b;
	struct static_call_site tmp = *a;

	a->addr = b->addr  - delta;
	a->key  = b->key   - delta;

	b->addr = tmp.addr + delta;
	b->key  = tmp.key  + delta;
}

static inline void static_call_sort_entries(struct static_call_site *start,
					    struct static_call_site *stop)
{
	sort(start, stop - start, sizeof(struct static_call_site),
	     static_call_site_cmp, static_call_site_swap);
}

static inline bool static_call_key_has_mods(struct static_call_key *key)
{
	return !(key->type & 1);
}

static inline struct static_call_mod *static_call_key_next(struct static_call_key *key)
{
	if (!static_call_key_has_mods(key))
		return NULL;

	return key->mods;
}

static inline struct static_call_site *static_call_key_sites(struct static_call_key *key)
{
	if (static_call_key_has_mods(key))
		return NULL;

	return (struct static_call_site *)(key->type & ~1);
}

void __static_call_update(struct static_call_key *key, void *tramp, void *func)
{
	struct static_call_site *site, *stop;
	struct static_call_mod *site_mod, first;

	guard(static_call_batch_lock)();

	if (key->func == func)
		return;

	static_call_flush_key(key);

	key->func = func;

	static_call_transform_queue(NULL, tramp, func, false);

	/*
	 * If uninitialized, we'll not update the callsites, but they still
	 * point to the trampoline and we just patched that.
	 */
	if (WARN_ON_ONCE(!static_call_initialized))
		goto queue_key;

	first = (struct static_call_mod){
		.next = static_call_key_next(key),
		.mod = NULL,
		.sites = static_call_key_sites(key),
	};

	for (site_mod = &first; site_mod; site_mod = site_mod->next) {
		bool init = system_state < SYSTEM_RUNNING;
		struct module *mod = site_mod->mod;

		if (!site_mod->sites) {
			/*
			 * This can happen if the static call key is defined in
			 * a module which doesn't use it.
			 *
			 * It also happens in the has_mods case, where the
			 * 'first' entry has no sites associated with it.
			 */
			continue;
		}

		stop = __stop_static_call_sites;

		if (mod) {
#ifdef CONFIG_MODULES
			stop = mod->static_call_sites +
			       mod->num_static_call_sites;
			init = mod->state == MODULE_STATE_COMING;
#endif
		}

		for (site = site_mod->sites;
		     site < stop && static_call_key(site) == key; site++) {
			void *site_addr = static_call_addr(site);

			if (!init && static_call_is_init(site))
				continue;

			if (!kernel_text_address((unsigned long)site_addr)) {
				/*
				 * This skips patching built-in __exit, which
				 * is part of init_section_contains() but is
				 * not part of kernel_text_address().
				 *
				 * Skipping built-in __exit is fine since it
				 * will never be executed.
				 */
				WARN_ONCE(!static_call_is_init(site),
					  "can't patch static call site at %pS",
					  site_addr);
				continue;
			}

			static_call_transform_queue(site_addr, tramp, func,
						    static_call_is_tail(site));
		}
	}

queue_key:
	static_call_queue_key(key);
}
EXPORT_SYMBOL_GPL(__static_call_update);

static int __static_call_init(struct module *mod,
			      struct static_call_site *start,
			      struct static_call_site *stop)
{
	struct static_call_site *site;
	struct static_call_key *key, *prev_key = NULL;
	struct static_call_mod *site_mod;

	if (start == stop)
		return 0;

	static_call_sort_entries(start, stop);

	for (site = start; site < stop; site++) {
		void *site_addr = static_call_addr(site);

		if ((mod && within_module_init((unsigned long)site_addr, mod)) ||
		    (!mod && init_section_contains(site_addr, 1)))
			static_call_set_init(site);

		key = static_call_key(site);
		if (key != prev_key) {
			prev_key = key;

			/*
			 * For vmlinux (!mod) avoid the allocation by storing
			 * the sites pointer in the key itself. Also see
			 * __static_call_update()'s @first.
			 *
			 * This allows architectures (eg. x86) to call
			 * static_call_init() before memory allocation works.
			 */
			if (!mod) {
				key->sites = site;
				key->type |= 1;
				goto do_transform;
			}

			site_mod = kzalloc_obj(*site_mod);
			if (!site_mod)
				return -ENOMEM;

			/*
			 * When the key has a direct sites pointer, extract
			 * that into an explicit struct static_call_mod, so we
			 * can have a list of modules.
			 */
			if (static_call_key_sites(key)) {
				site_mod->mod = NULL;
				site_mod->next = NULL;
				site_mod->sites = static_call_key_sites(key);

				key->mods = site_mod;

				site_mod = kzalloc_obj(*site_mod);
				if (!site_mod)
					return -ENOMEM;
			}

			site_mod->mod = mod;
			site_mod->sites = site;
			site_mod->next = static_call_key_next(key);
			key->mods = site_mod;
		}

do_transform:
		if (!mod && system_state > SYSTEM_BOOTING &&
		    !kernel_text_address((unsigned long)site_addr)) {
			/*
			 * static_call_force_reinit() re-runs this after
			 * SYSTEM_BOOTING. Skip built-in __exit sites (not
			 * kernel_text_address(), never executed); see
			 * __static_call_update().
			 */
			WARN_ONCE(!static_call_is_init(site),
				  "can't patch static call site at %pS",
				  site_addr);
			continue;
		}

		static_call_transform_queue(site_addr, NULL, key->func,
					    static_call_is_tail(site));
	}

	return 0;
}

static int addr_conflict(struct static_call_site *site, void *start, void *end)
{
	unsigned long addr = (unsigned long)static_call_addr(site);

	if (addr <= (unsigned long)end &&
	    addr + CALL_INSN_SIZE > (unsigned long)start)
		return 1;

	return 0;
}

static int __static_call_text_reserved(struct static_call_site *iter_start,
				       struct static_call_site *iter_stop,
				       void *start, void *end, bool init)
{
	struct static_call_site *iter = iter_start;

	while (iter < iter_stop) {
		if (init || !static_call_is_init(iter)) {
			if (addr_conflict(iter, start, end))
				return 1;
		}
		iter++;
	}

	return 0;
}

#ifdef CONFIG_MODULES

static int __static_call_mod_text_reserved(void *start, void *end)
{
	struct module *mod;
	int ret;

	scoped_guard(rcu) {
		mod = __module_text_address((unsigned long)start);
		WARN_ON_ONCE(__module_text_address((unsigned long)end) != mod);
		if (!try_module_get(mod))
			mod = NULL;
	}
	if (!mod)
		return 0;

	ret = __static_call_text_reserved(mod->static_call_sites,
			mod->static_call_sites + mod->num_static_call_sites,
			start, end, mod->state == MODULE_STATE_COMING);

	module_put(mod);

	return ret;
}

static unsigned long tramp_key_lookup(unsigned long addr)
{
	struct static_call_tramp_key *start = __start_static_call_tramp_key;
	struct static_call_tramp_key *stop = __stop_static_call_tramp_key;
	struct static_call_tramp_key *tramp_key;

	for (tramp_key = start; tramp_key != stop; tramp_key++) {
		unsigned long tramp;

		tramp = (long)tramp_key->tramp + (long)&tramp_key->tramp;
		if (tramp == addr)
			return (long)tramp_key->key + (long)&tramp_key->key;
	}

	return 0;
}

static int static_call_add_module(struct module *mod)
{
	struct static_call_site *start = mod->static_call_sites;
	struct static_call_site *stop = start + mod->num_static_call_sites;
	struct static_call_site *site;

	for (site = start; site != stop; site++) {
		unsigned long s_key = __static_call_key(site);
		unsigned long addr = s_key & ~STATIC_CALL_SITE_FLAGS;
		unsigned long key;

		/*
		 * Is the key is exported, 'addr' points to the key, which
		 * means modules are allowed to call static_call_update() on
		 * it.
		 *
		 * Otherwise, the key isn't exported, and 'addr' points to the
		 * trampoline so we need to lookup the key.
		 *
		 * We go through this dance to prevent crazy modules from
		 * abusing sensitive static calls.
		 */
		if (!kernel_text_address(addr))
			continue;

		key = tramp_key_lookup(addr);
		if (!key) {
			pr_warn("Failed to fixup __raw_static_call() usage at: %ps\n",
				static_call_addr(site));
			return -EINVAL;
		}

		key |= s_key & STATIC_CALL_SITE_FLAGS;
		site->key = key - (long)&site->key;
	}

	return __static_call_init(mod, start, stop);
}

static void static_call_del_module(struct module *mod)
{
	struct static_call_site *start = mod->static_call_sites;
	struct static_call_site *stop = mod->static_call_sites +
					mod->num_static_call_sites;
	struct static_call_key *key, *prev_key = NULL;
	struct static_call_mod *site_mod, **prev;
	struct static_call_site *site;

	for (site = start; site < stop; site++) {
		key = static_call_key(site);

		/*
		 * If the key was not updated due to a memory allocation
		 * failure in __static_call_init() then treating key::sites
		 * as key::mods in the code below would cause random memory
		 * access and #GP. In that case all subsequent sites have
		 * not been touched either, so stop iterating.
		 */
		if (!static_call_key_has_mods(key))
			break;

		if (key == prev_key)
			continue;

		prev_key = key;

		for (prev = &key->mods, site_mod = key->mods;
		     site_mod && site_mod->mod != mod;
		     prev = &site_mod->next, site_mod = site_mod->next)
			;

		if (!site_mod)
			continue;

		*prev = site_mod->next;
		kfree(site_mod);
	}
}

static int static_call_module_notify(struct notifier_block *nb,
				     unsigned long val, void *data)
{
	struct module *mod = data;
	int ret = 0;

	guard(static_call_batch)();

	switch (val) {
	case MODULE_STATE_COMING:
		ret = static_call_add_module(mod);
		if (ret) {
			pr_warn("Failed to allocate memory for static calls\n");
			static_call_del_module(mod);
		}
		break;
	case MODULE_STATE_GOING:
		static_call_del_module(mod);
		break;
	}

	return notifier_from_errno(ret);
}

static struct notifier_block static_call_module_nb = {
	.notifier_call = static_call_module_notify,
};

#else

static inline int __static_call_mod_text_reserved(void *start, void *end)
{
	return 0;
}

#endif /* CONFIG_MODULES */

int static_call_text_reserved(void *start, void *end)
{
	bool init = system_state < SYSTEM_RUNNING;
	int ret = __static_call_text_reserved(__start_static_call_sites,
			__stop_static_call_sites, start, end, init);

	if (ret)
		return ret;

	return __static_call_mod_text_reserved(start, end);
}

int __init static_call_init(void)
{
	int ret;

	/* See static_call_force_reinit(). */
	if (static_call_initialized == 1)
		return 0;

	scoped_guard(static_call_batch) {
		ret = __static_call_init(NULL, __start_static_call_sites,
					 __stop_static_call_sites);
	}

	if (ret) {
		pr_err("Failed to allocate memory for static_call!\n");
		BUG();
	}

#ifdef CONFIG_MODULES
	if (!static_call_initialized)
		register_module_notifier(&static_call_module_nb);
#endif

	static_call_initialized = 1;
	return 0;
}
early_initcall(static_call_init);

#ifdef CONFIG_STATIC_CALL_SELFTEST

static int func_a(int x)
{
	return x+1;
}

static int func_b(int x)
{
	return x+2;
}

DEFINE_STATIC_CALL(sc_selftest, func_a);

static struct static_call_data {
      int (*func)(int);
      int val;
      int expect;
} static_call_data [] __initdata = {
      { NULL,   2, 3 },
      { func_b, 2, 4 },
      { func_a, 2, 3 }
};

static int __init test_static_call_init(void)
{
      int i;

      for (i = 0; i < ARRAY_SIZE(static_call_data); i++ ) {
	      struct static_call_data *scd = &static_call_data[i];

              if (scd->func)
                      static_call_update(sc_selftest, scd->func);

              WARN_ON(static_call(sc_selftest)(scd->val) != scd->expect);
      }

	scoped_guard(static_call_batch) {
		static_call_update(sc_selftest, func_b);
		static_call_update(sc_selftest, func_a);
		WARN_ON(static_call_query(sc_selftest) != func_a);
	}
	WARN_ON(static_call(sc_selftest)(2) != 3);

	scoped_guard(static_call_batch)
		static_call_update(sc_selftest, func_b);
	WARN_ON(static_call(sc_selftest)(2) != 4);

	scoped_guard(static_call_batch)
		static_call_update(sc_selftest, func_a);
	WARN_ON(static_call(sc_selftest)(2) != 3);

	return 0;
}
early_initcall(test_static_call_init);

DEFINE_STATIC_CALL(sc_selftest_fill, func_a);
DEFINE_STATIC_CALL(sc_selftest_overflow, func_a);

#define SC_CALL_1(key, sum)	((sum) += static_call(key)(2))
#define SC_CALL_4(key, sum)	\
	do { SC_CALL_1(key, sum); SC_CALL_1(key, sum); \
	     SC_CALL_1(key, sum); SC_CALL_1(key, sum); } while (0)
#define SC_CALL_16(key, sum)	\
	do { SC_CALL_4(key, sum); SC_CALL_4(key, sum); \
	     SC_CALL_4(key, sum); SC_CALL_4(key, sum); } while (0)
#define SC_CALL_64(key, sum)	\
	do { SC_CALL_16(key, sum); SC_CALL_16(key, sum); \
	     SC_CALL_16(key, sum); SC_CALL_16(key, sum); } while (0)

static noinline int test_sc_fill_sum(void)
{
	int sum = 0;

	/* 232 sites to pre-fill text_poke_array near TEXT_POKE_ARRAY_MAX (256) */
	SC_CALL_64(sc_selftest_fill, sum);
	SC_CALL_64(sc_selftest_fill, sum);
	SC_CALL_64(sc_selftest_fill, sum);
	SC_CALL_16(sc_selftest_fill, sum);
	SC_CALL_16(sc_selftest_fill, sum);
	SC_CALL_4(sc_selftest_fill, sum);
	SC_CALL_4(sc_selftest_fill, sum);
	return sum;
}

static noinline int test_sc_overflow_sum(void)
{
	int sum = 0;

	/*
	 * 40 sites straddling the TEXT_POKE_ARRAY_MAX (256) flush boundary
	 * without re-overflowing on revert.
	 */
	SC_CALL_16(sc_selftest_overflow, sum);
	SC_CALL_16(sc_selftest_overflow, sum);
	SC_CALL_4(sc_selftest_overflow, sum);
	SC_CALL_4(sc_selftest_overflow, sum);
	return sum;
}

static int __init test_static_call_batch_late(void)
{
	/*
	 * Run at late_initcall when secondary CPUs are online so batching
	 * exercises live smp_text_poke_batch_try_add() rather than
	 * text_poke_early().
	 */
	scoped_guard(static_call_batch) {
		static_call_update(sc_selftest, func_b);
		static_call_update(sc_selftest, func_a);
		WARN_ON(static_call_query(sc_selftest) != func_a);
	}
	WARN_ON(static_call(sc_selftest)(2) != 3);

	/*
	 * Pre-fill text_poke_array with 232 sites, then overflow mid-key on a
	 * 40-site key and revert it in the same batch to catch key eviction.
	 */
	WARN_ON(test_sc_fill_sum() != 232 * 3);
	WARN_ON(test_sc_overflow_sum() != 40 * 3);
	scoped_guard(static_call_batch) {
		static_call_update(sc_selftest_fill, func_b);
		static_call_update(sc_selftest_overflow, func_b);
		static_call_update(sc_selftest_overflow, func_a);
	}
	WARN_ON(test_sc_fill_sum() != 232 * 4);
	WARN_ON(test_sc_overflow_sum() != 40 * 3);

	return 0;
}
late_initcall(test_static_call_batch_late);

#endif /* CONFIG_STATIC_CALL_SELFTEST */
