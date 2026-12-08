/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_OBJCG_MAP_H
#define _LINUX_OBJCG_MAP_H

#include <linux/gfp_types.h>
#include <linux/rcupdate.h>
#include <linux/types.h>

struct obj_cgroup;

/*
 * Per-container object cgroup ownership map (struct objcg_map).
 *
 * Maps each slot [0, nbits) of a fixed-size container (64-slot xa_node or
 * 512-slot swap cluster) to a pinned struct obj_cgroup using a single pointer
 * embedded in the container. The low two pointer bits distinguish four states:
 *
 *   1) Empty (map->head == NULL):
 *        map->head = NULL
 *
 *   2) Inline default node (bit 0 set, __OBJCG_MAP_DEFAULT):
 *        map->head = (struct obj_cgroup *) | 1    (stored inline, no alloc)
 *        No wrapper struct is allocated: the struct obj_cgroup pointer itself
 *        is tagged inline inside map->head (or in the tail node->next or
 *        arr->next). Unset slots fall back to this objcg. Prepending an
 *        override chain node moves this tagged pointer into node->next as the
 *        tail of (3), and clearing all overrides collapses the chain back to
 *        (2) automatically.
 *
 *   3) Bitmap chain (low bits 00, struct objcg_map_node):
 *        map->head --> [ node: B | bitmap ]
 *                           | next
 *                           v
 *                      [ node: C | bitmap ] --> NULL or inline default (2)
 *        Each chain node holds one objcg reference and a bitmap of its slots
 *        (fitting in kmalloc-96 for 512-slot swap clusters). An empty chain
 *        node is removed and RCU-freed on clear while leaving node->next
 *        intact for lockless readers.
 *
 *   4) Flat pointer array (bit 1 set, __OBJCG_MAP_ARRAY):
 *        map->head --> [ array | slots[0..nbits-1] ] --> NULL or default (2)
 *        Best-effort O(1) fallback promoted once a chain reaches
 *        max(8, nbits / 32) chain nodes (8 for xa_node, 16 for swap),
 *        allocated opportunistically without tapping memory reserves and
 *        falling back to prepending a chain node on failure. Any default
 *        owner stays tagged inline in arr->next (unset slots fall back to it),
 *        and clearing the last override RCU-frees the array and collapses back
 *        to (2) or NULL automatically.
 *
 * Two usage modes are supported depending on the tail terminator:
 *
 *   - Sparse mode (tail is NULL, no objcg_map_set_default() call): only
 *     explicitly set slots have an owner. Unset slots read back as NULL, and
 *     objcg_map_clear() returns the previous owner once and NULL thereafter.
 *     Used when the caller needs per-slot presence (e.g. swap cluster maps).
 *   - Default-owner mode (tail is (2), seeded via objcg_map_set_default()):
 *     unset slots inherit the default owner with zero allocation, only
 *     differing slots allocate override entries, and objcg_map_clear() returns
 *     NULL for default slots. Used when the caller tracks slot occupancy
 *     externally and calls objcg_map_destroy() once empty (e.g. xa_node).
 *
 * Embedded maps must be zero-initialized before use. Callers must clear any
 * previous owner of a slot before recording a new one. Writers hold the
 * container spinlock, and readers run under the container spinlock or
 * locklessly under rcu_read_lock().
 */
#ifdef CONFIG_MEMCG

/*
 * Tagged node pointers stored in map->head, node->next, and arr->next.
 * Low two bits (free on slab-aligned pointers) encode the node kind:
 *   00 - NULL (empty/tail) or struct objcg_map_node * (bitmap chain node)
 *   01 - inline default node (struct obj_cgroup * | 1, no wrapper struct)
 *   10 - struct objcg_map_array * | 2 (flat pointer array, head only)
 */
#define __OBJCG_MAP_DEFAULT	0x1UL
#define __OBJCG_MAP_ARRAY	0x2UL
#define __OBJCG_MAP_TAG_MASK	(__OBJCG_MAP_DEFAULT | __OBJCG_MAP_ARRAY)

struct objcg_map {
	void __rcu *head;
};

int __objcg_map_set(struct objcg_map *map, unsigned int start,
		    unsigned int nr, struct obj_cgroup *objcg,
		    unsigned int nbits, gfp_t gfp);
struct obj_cgroup *__objcg_map_clear(struct objcg_map *map, unsigned int start,
				     unsigned int nr, unsigned int nbits);
struct obj_cgroup *__objcg_map_get(void *head, unsigned int bit);
void __objcg_map_destroy(struct objcg_map *map, unsigned int nbits);

/**
 * objcg_map_set_default() - Set an inline default owner on an empty map.
 * @map: Empty ownership map (container spinlock held).
 * @objcg: Default object cgroup (non-NULL, a reference is taken).
 *
 * Opts @map into default-owner mode: @objcg is tagged inline inside map->head
 * with no node allocation, unset slots inherit @objcg, and objcg_map_clear()
 * returns NULL for default slots. Callers must track slot occupancy externally
 * and release @objcg via objcg_map_destroy() once no tracked slots remain.
 */
void objcg_map_set_default(struct objcg_map *map, struct obj_cgroup *objcg);

static inline bool __objcg_map_node_is_default(const void *node)
{
	return (unsigned long)node & __OBJCG_MAP_DEFAULT;
}

/* Also accepts NULL, returning NULL. */
static inline struct obj_cgroup *__objcg_map_node_as_default(void *node)
{
	return (struct obj_cgroup *)((unsigned long)node & ~__OBJCG_MAP_DEFAULT);
}

static inline void *__objcg_map_node_mk_default(struct obj_cgroup *objcg)
{
	return (void *)((unsigned long)objcg | __OBJCG_MAP_DEFAULT);
}

static inline bool objcg_map_empty(const struct objcg_map *map)
{
	return !rcu_access_pointer(map->head);
}

/**
 * objcg_map_set() - Record an owner across a contiguous slot range.
 * @map: Ownership map (container spinlock held).
 * @start: First slot index.
 * @nr: Number of contiguous slots.
 * @objcg: Owning object cgroup to record (non-NULL).
 * @nbits: Total slot capacity of the container.
 * @gfp: Allocation flags if a chain node must be allocated.
 *
 * Caller must clear any previous owner of [@start, @start + @nr) first, as
 * objcg_map_set() does not resolve conflicting bits across chain nodes.
 *
 * Return: 0 on success, or -ENOMEM on allocation failure (@map unchanged).
 */
static inline int objcg_map_set(struct objcg_map *map, unsigned int start,
				unsigned int nr, struct obj_cgroup *objcg,
				unsigned int nbits, gfp_t gfp)
{
	void *head = rcu_access_pointer(map->head);

	if (head != __objcg_map_node_mk_default(objcg))
		return __objcg_map_set(map, start, nr, objcg, nbits, gfp);
	return 0;
}

/**
 * objcg_map_clear() - Clear ownership across a contiguous slot range.
 * @map: Ownership map (container spinlock held).
 * @start: First slot index.
 * @nr: Number of contiguous slots.
 * @nbits: Total slot capacity of the container.
 *
 * All slots in [@start, @start + @nr) must share the same recorded owner
 * (or all have no non-default owner recorded).
 *
 * Return: Previous non-default owner, or NULL. The returned pointer is
 * unpinned (the map may have dropped the last reference and queued it for
 * RCU freeing), so callers must only inspect it under RCU and must not
 * take or drop a reference on it.
 */
static inline struct obj_cgroup *objcg_map_clear(struct objcg_map *map,
						 unsigned int start,
						 unsigned int nr,
						 unsigned int nbits)
{
	void *head = rcu_access_pointer(map->head);

	if (head && !__objcg_map_node_is_default(head))
		return __objcg_map_clear(map, start, nr, nbits);
	return NULL;
}

/**
 * objcg_map_destroy() - Tear down a map and release all references.
 * @map: Ownership map (container spinlock held or exclusively owned).
 * @nbits: Total slot capacity of the container.
 */
static inline void objcg_map_destroy(struct objcg_map *map, unsigned int nbits)
{
	if (!objcg_map_empty(map))
		__objcg_map_destroy(map, nbits);
}

/**
 * objcg_map_get() - Look up the object cgroup owning a slot.
 * @map: Ownership map (container spinlock or rcu_read_lock() held).
 * @bit: Slot index.
 *
 * Return: Owning object cgroup, or NULL if unrecorded. Callers must not
 * drop a reference on it, and lockless RCU readers must not take one either
 * as a concurrent clear may already have dropped the last reference.
 */
static inline struct obj_cgroup *objcg_map_get(const struct objcg_map *map, unsigned int bit)
{
	void *head = rcu_dereference_all(map->head);

	if (__objcg_map_node_is_default(head))
		return __objcg_map_node_as_default(head);
	if (head)
		return __objcg_map_get(head, bit);
	return NULL;
}

#else /* !CONFIG_MEMCG */

struct objcg_map {};

static inline void objcg_map_set_default(struct objcg_map *map, struct obj_cgroup *objcg) {}
static inline bool objcg_map_empty(const struct objcg_map *map) { return true; }
static inline void objcg_map_destroy(struct objcg_map *map, unsigned int nbits) {}

static inline int objcg_map_set(struct objcg_map *map, unsigned int start,
				unsigned int nr, struct obj_cgroup *objcg,
				unsigned int nbits, gfp_t gfp)
{
	return 0;
}

static inline struct obj_cgroup *objcg_map_clear(struct objcg_map *map,
						 unsigned int start,
						 unsigned int nr,
						 unsigned int nbits)
{
	return NULL;
}

static inline struct obj_cgroup *objcg_map_get(const struct objcg_map *map, unsigned int bit)
{
	return NULL;
}

#endif /* CONFIG_MEMCG */

#endif /* _LINUX_OBJCG_MAP_H */
