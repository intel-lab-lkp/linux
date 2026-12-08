// SPDX-License-Identifier: GPL-2.0
/*
 * Stack trace deduplication for ftrace: each distinct stack is stored once,
 * and the ring buffer records a cookie (map generation << 32 | slot).
 */

#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/jhash.h>
#include <linux/seq_file.h>
#include <linux/vmalloc.h>
#include <linux/atomic.h>
#include <linux/random.h>
#include <linux/rcupdate.h>
#include <linux/refcount.h>

#include "trace.h"
#include "trace_stackmap.h"

#define FTRACE_STACKMAP_BITS		14
#define FTRACE_STACKMAP_MAX_PROBE	64

struct stackmap_elt {
	u32		nr;
	atomic_t	ref_count;
	unsigned long	ips[FTRACE_STACKMAP_MAX_DEPTH];
};

struct stackmap_entry {
	u32			key;
	struct stackmap_elt	*val;
};

struct ftrace_stackmap {
	unsigned int		map_bits;
	unsigned int		map_size;
	unsigned int		max_elts;
	u32			hash_seed;
	atomic_t		next_elt;
	struct stackmap_entry	*entries;
	struct stackmap_elt	*elts;
	atomic_t		resetting;
	u32			generation;
	refcount_t		ref;
	atomic_long_t __percpu	*successes;
	atomic_long_t __percpu	*fallbacks;
};

/* Serializes tracefs readers against reset. */
static DEFINE_MUTEX(stackmap_lock);

static DECLARE_WAIT_QUEUE_HEAD(stackmap_free_wq);

static u32 stackmap_next_gen = 1;

static struct ftrace_stackmap *stackmap_locked(struct trace_array *tr)
{
	return rcu_dereference_protected(tr->stackmap,
					 lockdep_is_held(&trace_types_lock));
}

static struct stackmap_elt *stackmap_load_elt(struct stackmap_entry *entry)
{
	/* Pairs with smp_store_release() in ftrace_stackmap_get_cookie(). */
	return smp_load_acquire(&entry->val);
}

static struct stackmap_elt *stackmap_get_elt(struct ftrace_stackmap *smap)
{
	int idx;

	idx = atomic_fetch_add_unless(&smap->next_elt, 1, smap->max_elts);
	return idx < smap->max_elts ? &smap->elts[idx] : NULL;
}

static void ftrace_stackmap_destroy(struct ftrace_stackmap *smap)
{
	free_percpu(smap->fallbacks);
	free_percpu(smap->successes);
	vfree(smap->elts);
	vfree(smap->entries);
	kfree(smap);
}

static struct ftrace_stackmap *ftrace_stackmap_create(void)
{
	struct ftrace_stackmap *smap;

	smap = kzalloc_obj(*smap, GFP_KERNEL);
	if (!smap)
		return ERR_PTR(-ENOMEM);

	smap->map_bits = FTRACE_STACKMAP_BITS;
	smap->max_elts = 1U << FTRACE_STACKMAP_BITS;
	smap->map_size = 1U << (FTRACE_STACKMAP_BITS + 1);

	smap->entries = __vcalloc(smap->map_size, sizeof(*smap->entries),
				  GFP_KERNEL | __GFP_RETRY_MAYFAIL | __GFP_NOWARN);
	if (!smap->entries)
		goto fail;

	smap->elts = __vcalloc(smap->max_elts, sizeof(*smap->elts),
			       GFP_KERNEL | __GFP_RETRY_MAYFAIL | __GFP_NOWARN);
	if (!smap->elts)
		goto fail;

	smap->successes = alloc_percpu(atomic_long_t);
	if (!smap->successes)
		goto fail;

	smap->fallbacks = alloc_percpu(atomic_long_t);
	if (!smap->fallbacks)
		goto fail;

	smap->hash_seed = get_random_u32();
	smap->generation = stackmap_next_gen;
	refcount_set(&smap->ref, 1);
	return smap;

fail:
	ftrace_stackmap_destroy(smap);
	return ERR_PTR(-ENOMEM);
}

int ftrace_stackmap_alloc(struct trace_array *tr)
{
	struct ftrace_stackmap *smap;

	if (stackmap_locked(tr))
		return 0;

	smap = ftrace_stackmap_create();
	if (IS_ERR(smap))
		return PTR_ERR(smap);

	rcu_assign_pointer(tr->stackmap, smap);
	return 0;
}

static struct ftrace_stackmap *stackmap_get(struct trace_array *tr)
{
	struct ftrace_stackmap *smap;

	guard(mutex)(&trace_types_lock);
	smap = stackmap_locked(tr);
	if (smap)
		refcount_inc(&smap->ref);
	return smap;
}

static void stackmap_put(struct ftrace_stackmap *smap)
{
	if (!smap)
		return;
	if (refcount_dec_and_test(&smap->ref))
		ftrace_stackmap_destroy(smap);
	else
		wake_up(&stackmap_free_wq);
}

static void stackmap_reset(struct trace_array *tr)
{
	struct ftrace_stackmap *smap = stackmap_locked(tr);
	int cpu;

	if (!smap)
		return;

	/* Keep new callers out, then wait for the ones already inside. */
	atomic_set(&smap->resetting, 1);
	synchronize_rcu();

	scoped_guard(mutex, &stackmap_lock) {
		memset(smap->entries, 0, sizeof(*smap->entries) * smap->map_size);
		memset(smap->elts, 0, sizeof(*smap->elts) * smap->max_elts);
		atomic_set(&smap->next_elt, 0);
		for_each_possible_cpu(cpu) {
			atomic_long_set(per_cpu_ptr(smap->successes, cpu), 0);
			atomic_long_set(per_cpu_ptr(smap->fallbacks, cpu), 0);
		}
		smap->generation++;
	}

	/* Pairs with atomic_read_acquire() in ftrace_stackmap_get_cookie(). */
	atomic_set_release(&smap->resetting, 0);
}

/* @self is the map pinned by the writing file, which is not waited for. */
static int stackmap_free(struct trace_array *tr, struct ftrace_stackmap *self)
{
	struct ftrace_stackmap *smap;
	int ret;

	scoped_guard(mutex, &trace_types_lock) {
		if (tr->trace_flags & TRACE_ITER(STACKMAP))
			return -EBUSY;
		smap = stackmap_locked(tr);
		if (!smap)
			return 0;

		RCU_INIT_POINTER(tr->stackmap, NULL);
		synchronize_rcu();
		/* Old cookies must not match the next map. */
		stackmap_next_gen = smap->generation + 1;
	}

	/* Closing a file takes trace_types_lock, so wait without it. */
	ret = wait_event_killable(stackmap_free_wq,
				  refcount_read(&smap->ref) == 1 + (self == smap));
	stackmap_put(smap);
	return ret;
}

static void stackmap_count(atomic_long_t __percpu *counter)
{
	atomic_long_add_unless(this_cpu_ptr(counter), 1, LONG_MAX);
}

bool ftrace_stackmap_get_cookie(struct trace_array *tr,
				unsigned long *ips, unsigned int nr_entries,
				u64 *cookie)
{
	struct ftrace_stackmap *smap = rcu_dereference_sched(tr->stackmap);
	u32 key_hash, idx, test_key, trace_len;
	struct stackmap_entry *entry;
	struct stackmap_elt *val;
	int probes = 0;

	if (!smap)
		return false;

	/* Pairs with atomic_set_release() in stackmap_reset(). */
	if (atomic_read_acquire(&smap->resetting))
		return false;

	trace_len = nr_entries * sizeof(unsigned long);
	key_hash = jhash2((const u32 *)ips, trace_len / sizeof(u32),
			  smap->hash_seed);
	/* Zero marks a free slot. */
	if (key_hash == 0)
		key_hash = 1;

	idx = key_hash >> (32 - (smap->map_bits + 1));

	while (probes < FTRACE_STACKMAP_MAX_PROBE) {
		idx &= smap->map_size - 1;
		entry = &smap->entries[idx];
		test_key = READ_ONCE(entry->key);

		if (test_key == key_hash) {
			val = stackmap_load_elt(entry);
			/* Insert in progress; from NMI it may be the interrupted one. */
			if (!val) {
				/* Or the pool ran out after the slot was claimed. */
				if (atomic_read(&smap->next_elt) >= smap->max_elts)
					stackmap_count(smap->fallbacks);
				return false;
			}
			if (READ_ONCE(val->nr) == nr_entries &&
			    memcmp(val->ips, ips, trace_len) == 0) {
				atomic_add_unless(&val->ref_count, 1, INT_MAX);
				goto found;
			}
		} else if (!test_key) {
			if (atomic_read(&smap->next_elt) >= smap->max_elts)
				break;
			/* Lost the race; the slot may now hold this stack. */
			if (cmpxchg(&entry->key, 0, key_hash) != 0)
				continue;

			val = stackmap_get_elt(smap);
			if (!val)
				break;

			val->nr = nr_entries;
			atomic_set(&val->ref_count, 1);
			memcpy(val->ips, ips, trace_len);
			/* Pairs with stackmap_load_elt(). */
			smp_store_release(&entry->val, val);
			goto found;
		}

		idx++;
		probes++;
	}

	stackmap_count(smap->fallbacks);
	return false;
found:
	stackmap_count(smap->successes);
	*cookie = ((u64)smap->generation << FTRACE_STACKMAP_COOKIE_GEN_SHIFT) | idx;
	return true;
}

struct stackmap_seq_private {
	struct trace_array	*tr;
	struct ftrace_stackmap	*smap;
};

static struct stackmap_entry *stackmap_seq_seek(struct ftrace_stackmap *smap,
						loff_t *pos)
{
	loff_t i;

	for (i = *pos; i < smap->map_size; i++) {
		if (READ_ONCE(smap->entries[i].key) &&
		    stackmap_load_elt(&smap->entries[i])) {
			*pos = i;
			return &smap->entries[i];
		}
	}
	/* Advance past the end or seq_read() repeats the last entry. */
	*pos = smap->map_size;
	return NULL;
}

static void *stackmap_seq_start(struct seq_file *m, loff_t *pos)
{
	struct stackmap_seq_private *priv = m->private;

	mutex_lock(&stackmap_lock);
	if (!priv->smap)
		return NULL;
	return stackmap_seq_seek(priv->smap, pos);
}

static void *stackmap_seq_next(struct seq_file *m, void *v, loff_t *pos)
{
	struct stackmap_seq_private *priv = m->private;

	(*pos)++;
	return stackmap_seq_seek(priv->smap, pos);
}

static void stackmap_seq_stop(struct seq_file *m, void *v)
{
	/* seq_file calls stop() even when start() returned NULL. */
	mutex_unlock(&stackmap_lock);
}

static int stackmap_seq_show(struct seq_file *m, void *v)
{
	struct stackmap_entry *entry = v;
	struct stackmap_seq_private *priv = m->private;
	struct stackmap_elt *elt;
	u32 idx = entry - priv->smap->entries;
	u32 i, nr;

	elt = stackmap_load_elt(entry);
	if (!elt)
		return 0;

	nr = READ_ONCE(elt->nr);
	if (nr > FTRACE_STACKMAP_MAX_DEPTH)
		nr = FTRACE_STACKMAP_MAX_DEPTH;

	seq_printf(m, "stack_id %u gen %u ref %u depth %u\n",
		   idx, priv->smap->generation, atomic_read(&elt->ref_count), nr);
	for (i = 0; i < nr; i++) {
		unsigned long ip = elt->ips[i];

		if (ip == FTRACE_TRAMPOLINE_MARKER)
			seq_puts(m, " => [FTRACE TRAMPOLINE]\n");
		else
			seq_printf(m, " => %pS\n", (void *)ip);
	}
	return 0;
}

static const struct seq_operations stackmap_seq_ops = {
	.start	= stackmap_seq_start,
	.next	= stackmap_seq_next,
	.stop	= stackmap_seq_stop,
	.show	= stackmap_seq_show,
};

static int stackmap_open(struct inode *inode, struct file *file)
{
	struct trace_array *tr = inode->i_private;
	struct stackmap_seq_private *priv;
	struct seq_file *m;
	int ret;

	ret = tracing_check_open_get_tr(tr);
	if (ret)
		return ret;

	ret = seq_open_private(file, &stackmap_seq_ops,
			       sizeof(struct stackmap_seq_private));
	if (ret) {
		trace_array_put(tr);
		return ret;
	}

	m = file->private_data;
	priv = m->private;
	priv->tr = tr;
	if (file->f_mode & FMODE_READ)
		priv->smap = stackmap_get(tr);
	return 0;
}

static int stackmap_release(struct inode *inode, struct file *file)
{
	struct seq_file *m = file->private_data;
	struct stackmap_seq_private *priv = m->private;
	struct ftrace_stackmap *smap = priv->smap;
	struct trace_array *tr = priv->tr;
	int ret;

	ret = seq_release_private(inode, file);
	stackmap_put(smap);
	trace_array_put(tr);
	return ret;
}

static ssize_t stackmap_write(struct file *file, const char __user *ubuf,
			      size_t count, loff_t *ppos)
{
	struct seq_file *m = file->private_data;
	struct stackmap_seq_private *priv = m->private;
	char buf[8];
	int ret;

	if (count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';

	if (sysfs_streq(buf, "0")) {
		guard(mutex)(&trace_types_lock);
		stackmap_reset(priv->tr);
		return count;
	}
	if (sysfs_streq(buf, "free")) {
		ret = stackmap_free(priv->tr, priv->smap);
		return ret ? ret : count;
	}
	return -EINVAL;
}

const struct file_operations ftrace_stackmap_fops = {
	.open		= stackmap_open,
	.read		= seq_read,
	.write		= stackmap_write,
	.llseek		= seq_lseek,
	.release	= stackmap_release,
};

static int stackmap_stat_show(struct seq_file *m, void *v)
{
	struct trace_array *tr = m->private;
	struct ftrace_stackmap *smap;
	u64 successes = 0, fallbacks = 0;
	int cpu;

	/* Reset and free also take trace_types_lock. */
	guard(mutex)(&trace_types_lock);
	smap = stackmap_locked(tr);
	if (!smap)
		return 0;

	for_each_possible_cpu(cpu) {
		successes += atomic_long_read(per_cpu_ptr(smap->successes, cpu));
		fallbacks += atomic_long_read(per_cpu_ptr(smap->fallbacks, cpu));
	}

	seq_printf(m, "generation: %u\n", smap->generation);
	seq_printf(m, "entries: %d\n", atomic_read(&smap->next_elt));
	seq_printf(m, "capacity: %u\n", smap->max_elts);
	seq_printf(m, "successes: %llu\n", successes);
	seq_printf(m, "fallbacks: %llu\n", fallbacks);
	return 0;
}

static int stackmap_stat_open(struct inode *inode, struct file *file)
{
	struct trace_array *tr = inode->i_private;
	int ret;

	ret = tracing_check_open_get_tr(tr);
	if (ret)
		return ret;

	ret = single_open(file, stackmap_stat_show, tr);
	if (ret)
		trace_array_put(tr);
	return ret;
}

static int stackmap_stat_release(struct inode *inode, struct file *file)
{
	trace_array_put(inode->i_private);
	return single_release(inode, file);
}

const struct file_operations ftrace_stackmap_stat_fops = {
	.open		= stackmap_stat_open,
	.read		= seq_read,
	.llseek		= seq_lseek,
	.release	= stackmap_stat_release,
};
