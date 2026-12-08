// SPDX-License-Identifier: GPL-2.0
/*
 * Object cgroup ownership maps (see include/linux/objcg_map.h).
 */
#include <linux/bitmap.h>
#include <linux/gfp.h>
#include <linux/memcontrol.h>
#include <linux/mmdebug.h>
#include <linux/objcg_map.h>
#include <linux/rcupdate.h>
#include <linux/slab.h>

/* Bitmap chain node (low tag bits 00). */
struct objcg_map_node {
	struct obj_cgroup *objcg;
	void __rcu *next;	/* Next bitmap node, inline default, or NULL */
	struct rcu_head rcu;
	unsigned long bitmap[];
};

/* Flat pointer array node (low tag bits 10, head only). */
struct objcg_map_array {
	void *next;		/* Tail: NULL or inline default node (immutable) */
	unsigned int nr_used;
	struct rcu_head rcu;
	struct obj_cgroup *slots[];
};

static inline bool __objcg_map_node_is_array(const void *node)
{
	return (unsigned long)node & __OBJCG_MAP_ARRAY;
}

static inline struct objcg_map_array *__objcg_map_node_as_array(void *node)
{
	return (struct objcg_map_array *)((unsigned long)node & ~__OBJCG_MAP_ARRAY);
}

static inline void *__objcg_map_node_mk_array(struct objcg_map_array *arr)
{
	return (void *)((unsigned long)arr | __OBJCG_MAP_ARRAY);
}

/* Check the modified word first, scanning the full bitmap only when it hits 0. */
static inline bool objcg_map_node_is_empty(const struct objcg_map_node *node,
					   unsigned int hint_bit,
					   unsigned int nbits)
{
	if (node->bitmap[BIT_WORD(hint_bit)])
		return false;
	if (nbits <= BITS_PER_LONG)
		return true;
	return bitmap_empty(node->bitmap, nbits);
}

static inline unsigned int objcg_map_array_threshold(unsigned int nbits)
{
	return max(8U, nbits / 32);
}

static void objcg_map_node_free(struct objcg_map_node *node)
{
	obj_cgroup_put(node->objcg);
	kfree_rcu(node, rcu);
}

/* Detach @node without clearing @node->next so lockless readers can finish. */
static void objcg_map_node_remove(struct objcg_map *map,
				  struct objcg_map_node *prev,
				  struct objcg_map_node *node, void *next)
{
	if (prev)
		rcu_assign_pointer(prev->next, next);
	else
		rcu_assign_pointer(map->head, next);
	objcg_map_node_free(node);
}

/* May run during unlocked exclusive teardown (e.g. container free). */
static void objcg_map_chain_free(void *head)
{
	void *cur = head;

	while (cur && !__objcg_map_node_is_default(cur)) {
		struct objcg_map_node *node = cur;

		cur = rcu_dereference_raw(node->next);
		objcg_map_node_free(node);
	}
	if (__objcg_map_node_is_default(cur))
		obj_cgroup_put(__objcg_map_node_as_default(cur));
}

static struct objcg_map_array *objcg_map_to_array(struct objcg_map *map,
						  unsigned int nbits, gfp_t gfp)
{
	struct objcg_map_array *arr;
	void *old_head, *cur;

	gfp = GFP_NOWAIT | __GFP_NORETRY | __GFP_NOMEMALLOC | (gfp & __GFP_ACCOUNT);
	arr = kzalloc(struct_size(arr, slots, nbits), gfp);
	if (!arr)
		return NULL;

	old_head = rcu_dereference_all(map->head);
	cur = old_head;
	while (cur && !__objcg_map_node_is_default(cur)) {
		struct objcg_map_node *node = cur;
		unsigned int weight = 0;
		unsigned long b;

		for_each_set_bit(b, node->bitmap, nbits) {
			VM_WARN_ON_ONCE(arr->slots[b]);
			arr->slots[b] = node->objcg;
			weight++;
		}
		VM_WARN_ON_ONCE(!weight);
		if (weight) {
			obj_cgroup_get_many(node->objcg, weight);
			arr->nr_used += weight;
		}
		cur = rcu_dereference_all(node->next);
	}

	if (__objcg_map_node_is_default(cur))
		obj_cgroup_get(__objcg_map_node_as_default(cur));
	arr->next = cur;

	rcu_assign_pointer(map->head, __objcg_map_node_mk_array(arr));
	objcg_map_chain_free(old_head);
	return arr;
}

void objcg_map_set_default(struct objcg_map *map, struct obj_cgroup *objcg)
{
	VM_WARN_ON_ONCE(!objcg_map_empty(map) || !objcg ||
			((unsigned long)objcg & __OBJCG_MAP_TAG_MASK));
	obj_cgroup_get(objcg);
	rcu_assign_pointer(map->head, __objcg_map_node_mk_default(objcg));
}

/* Verify range is empty on set, or uniformly owned on clear. */
static inline void objcg_map_debug_check_range(void *head, unsigned int start,
					       unsigned int nr,
					       bool allow_owner)
{
	unsigned int i, end = start + nr;
	void *cur = head;
	bool seen = false;

	if (!IS_ENABLED(CONFIG_DEBUG_VM))
		return;

	if (__objcg_map_node_is_array(cur)) {
		struct objcg_map_array *arr = __objcg_map_node_as_array(cur);
		struct obj_cgroup *first = allow_owner ? arr->slots[start] : NULL;

		for (i = start; i < end; i++)
			VM_WARN_ON_ONCE(arr->slots[i] != first);
		return;
	}

	while (cur && !__objcg_map_node_is_default(cur)) {
		struct objcg_map_node *node = cur;

		if (find_next_bit(node->bitmap, end, start) < end) {
			VM_WARN_ON_ONCE(!allow_owner || seen ||
					find_next_zero_bit(node->bitmap, end, start) < end);
			seen = true;
		}
		cur = rcu_dereference_all(node->next);
	}
}

static int objcg_map_prepend_node(struct objcg_map *map, unsigned int start,
				  unsigned int nr, struct obj_cgroup *objcg,
				  unsigned int nbits, gfp_t gfp)
{
	struct objcg_map_node *node;

	node = kzalloc(struct_size(node, bitmap, BITS_TO_LONGS(nbits)), gfp);
	if (!node)
		return -ENOMEM;

	/* Publish with range set so lockless readers never miss it. */
	obj_cgroup_get(objcg);
	node->objcg = objcg;
	bitmap_set(node->bitmap, start, nr);
	RCU_INIT_POINTER(node->next, rcu_access_pointer(map->head));
	rcu_assign_pointer(map->head, node);
	return 0;
}

static int objcg_map_set_array(struct objcg_map_array *arr,
			       unsigned int start, unsigned int nr,
			       struct obj_cgroup *objcg)
{
	unsigned int i;

	if (arr->next == __objcg_map_node_mk_default(objcg))
		return 0;

	obj_cgroup_get_many(objcg, nr);
	for (i = start; i < start + nr; i++)
		WRITE_ONCE(arr->slots[i], objcg);
	arr->nr_used += nr;
	return 0;
}

int __objcg_map_set(struct objcg_map *map, unsigned int start,
		    unsigned int nr, struct obj_cgroup *objcg,
		    unsigned int nbits, gfp_t gfp)
{
	void *cur = rcu_dereference_all(map->head);
	unsigned int nr_nodes = 0;

	VM_WARN_ON_ONCE(!nr || start >= nbits || nr > nbits - start || !objcg);
	objcg_map_debug_check_range(cur, start, nr, false);

	if (__objcg_map_node_is_array(cur))
		return objcg_map_set_array(__objcg_map_node_as_array(cur), start, nr, objcg);

	while (cur && !__objcg_map_node_is_default(cur)) {
		struct objcg_map_node *node = cur;

		if (node->objcg == objcg) {
			bitmap_set(node->bitmap, start, nr);
			return 0;
		}
		nr_nodes++;
		cur = rcu_dereference_all(node->next);
	}

	if (cur == __objcg_map_node_mk_default(objcg))
		return 0;

	if (nr_nodes >= objcg_map_array_threshold(nbits)) {
		struct objcg_map_array *arr = objcg_map_to_array(map, nbits, gfp);

		if (arr)
			return objcg_map_set_array(arr, start, nr, objcg);
	}

	return objcg_map_prepend_node(map, start, nr, objcg, nbits, gfp);
}

static struct obj_cgroup *objcg_map_clear_array(struct objcg_map *map,
						struct objcg_map_array *arr,
						unsigned int start,
						unsigned int nr)
{
	struct obj_cgroup *objcg = arr->slots[start];
	unsigned int i;

	if (!objcg)
		return NULL;

	for (i = start; i < start + nr; i++)
		WRITE_ONCE(arr->slots[i], NULL);
	obj_cgroup_put_many(objcg, nr);
	VM_WARN_ON_ONCE(arr->nr_used < nr);
	arr->nr_used -= nr;
	if (!arr->nr_used) {
		rcu_assign_pointer(map->head, arr->next);
		kfree_rcu(arr, rcu);
	}
	return objcg;
}

struct obj_cgroup *__objcg_map_clear(struct objcg_map *map, unsigned int start,
				     unsigned int nr, unsigned int nbits)
{
	void *cur = rcu_dereference_all(map->head);
	struct objcg_map_node *prev = NULL;

	VM_WARN_ON_ONCE(!nr || start >= nbits || nr > nbits - start);
	objcg_map_debug_check_range(cur, start, nr, true);

	if (__objcg_map_node_is_array(cur))
		return objcg_map_clear_array(map, __objcg_map_node_as_array(cur), start, nr);

	while (cur && !__objcg_map_node_is_default(cur)) {
		struct objcg_map_node *node = cur;
		void *next = rcu_dereference_all(node->next);

		if (test_bit(start, node->bitmap)) {
			struct obj_cgroup *objcg = node->objcg;

			bitmap_clear(node->bitmap, start, nr);
			if (unlikely(objcg_map_node_is_empty(node, start, nbits)))
				objcg_map_node_remove(map, prev, node, next);
			return objcg;
		}
		prev = node;
		cur = next;
	}

	return NULL;
}

void __objcg_map_destroy(struct objcg_map *map, unsigned int nbits)
{
	/* Exclusive teardown needs no lock or RCU read lock. */
	void *head = rcu_dereference_raw(map->head);

	RCU_INIT_POINTER(map->head, NULL);

	if (__objcg_map_node_is_array(head)) {
		struct objcg_map_array *arr = __objcg_map_node_as_array(head);
		struct obj_cgroup *batch = NULL;
		unsigned int i, nr = 0, used = 0;

		for (i = 0; i < nbits; i++) {
			struct obj_cgroup *objcg = arr->slots[i];

			if (objcg)
				used++;
			if (objcg == batch) {
				nr++;
				continue;
			}
			if (batch)
				obj_cgroup_put_many(batch, nr);
			batch = objcg;
			nr = 1;
		}
		if (batch)
			obj_cgroup_put_many(batch, nr);
		VM_WARN_ON_ONCE(used != arr->nr_used);
		obj_cgroup_put(__objcg_map_node_as_default(arr->next));
		kfree_rcu(arr, rcu);
		return;
	}

	objcg_map_chain_free(head);
}

/* Caller already ensured @head is non-NULL and not an inline default node. */
struct obj_cgroup *__objcg_map_get(void *head, unsigned int bit)
{
	void *cur = head;

	VM_WARN_ON_ONCE(!cur || __objcg_map_node_is_default(cur));

	if (__objcg_map_node_is_array(cur)) {
		struct objcg_map_array *arr = __objcg_map_node_as_array(cur);

		return READ_ONCE(arr->slots[bit]) ?: __objcg_map_node_as_default(arr->next);
	}

	do {
		struct objcg_map_node *node = cur;

		if (test_bit(bit, node->bitmap))
			return node->objcg;
		cur = rcu_dereference_all(node->next);
		if (__objcg_map_node_is_default(cur))
			return __objcg_map_node_as_default(cur);
	} while (cur);

	return NULL;
}
