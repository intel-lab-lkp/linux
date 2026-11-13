/* SPDX-License-Identifier: (LGPL-2.1 OR BSD-2-Clause) */

/*
 * Generic non-thread safe hash map implementation.
 *
 * Copyright (c) 2019 Facebook
 */
#ifndef __PERF_UTIL_HASHMAP_H
#define __PERF_UTIL_HASHMAP_H

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <limits.h>
#include <linux/compiler.h>

/**
 * hash_bits() - Shuffle hash value and return requested number of upper bits.
 * @h: Raw hash value.
 * @bits: Number of bits to return (0 returns 0).
 *
 * Return: Multiplicative hash truncated to @bits bits.
 */
static inline size_t hash_bits(size_t h, int bits)
{
	/* shuffle bits and return requested number of upper bits */
	if (bits == 0)
		return 0;

#if (__SIZEOF_SIZE_T__ == __SIZEOF_LONG_LONG__)
	/* LP64 case */
	return (h * 11400714819323198485llu) >> (__SIZEOF_LONG_LONG__ * 8 - bits);
#elif (__SIZEOF_SIZE_T__ <= __SIZEOF_LONG__)
	return (h * 2654435769lu) >> (__SIZEOF_LONG__ * 8 - bits);
#else
#	error "Unsupported size_t size"
#endif
}

/**
 * str_hash() - Generic C-string hashing function.
 * @s: NUL-terminated string to hash.
 *
 * Return: Unshuffled hash value suitable for hash_bits().
 */
static inline size_t str_hash(const char *s)
{
	size_t h = 0;

	while (*s) {
		h = h * 31 + *s;
		s++;
	}
	return h;
}

/**
 * typedef hashmap_hash_fn - Hash callback computing a key's hash value.
 * @key: Key value cast to long.
 * @ctx: Optional user context pointer passed at hashmap initialization.
 *
 * Return: Hash value for @key (shuffled internally via hash_bits()).
 */
typedef size_t (*hashmap_hash_fn)(long key, void *ctx);

/**
 * typedef hashmap_equal_fn - Equality callback comparing two keys.
 * @key1: First key value cast to long.
 * @key2: Second key value cast to long.
 * @ctx: Optional user context pointer passed at hashmap initialization.
 *
 * Return: true if @key1 and @key2 are equal, false otherwise.
 */
typedef bool (*hashmap_equal_fn)(long key1, long key2, void *ctx);

/*
 * Typed hashmap interface:
 *
 * Hashmaps are declared with DECLARE_HASHMAP(name, key_type, value_type),
 * where key_type and value_type may be any integer, enum, bool, or pointer
 * type with sizeof <= sizeof(long):
 * - DECLARE_HASHMAP() defines 'struct <name>' along with '<name>__new()' and
 *   '<name>__free()' allocation helpers;
 * - phantom pointer members (__key, __value) in a union with the backing
 *   struct __hashmap encode the declared key and value types at zero
 *   runtime space cost and without altering struct size or alignment;
 * - hashmap__* macros type-check keys, values, output pointers, and iteration
 *   cursor variables against the declared types at compile time;
 * - output parameters (value_ptr, old_key, old_value) are marshaled through
 *   long temporaries and assigned via the declared types so sub-long types
 *   (e.g. bool, int, pid_t) are safe from buffer overflows, endianness bugs,
 *   and strict-aliasing violations.
 */
struct hashmap_entry {
	union {
		long key;
		const void *pkey;
	};
	union {
		long value;
		void *pvalue;
	};
	struct hashmap_entry *next;
};

struct __hashmap {
	hashmap_hash_fn hash_fn;
	hashmap_equal_fn equal_fn;
	void *ctx;

	struct hashmap_entry **buckets;
	size_t cap;
	size_t cap_bits;
	size_t sz;
};

/* Legacy untyped hashmap, kept while migrating callers to DECLARE_HASHMAP. */
struct hashmap {
	union {
		struct __hashmap map;
		struct {
			hashmap_hash_fn hash_fn;
			hashmap_equal_fn equal_fn;
			void *ctx;

			struct hashmap_entry **buckets;
			size_t cap;
			size_t cap_bits;
			size_t sz;
		};
		long *__key;
		long *__value;
		char __untyped;
	};
};

void __hashmap__init(struct __hashmap *map, hashmap_hash_fn hash_fn,
		     hashmap_equal_fn equal_fn, void *ctx);
struct __hashmap *__hashmap__new(hashmap_hash_fn hash_fn,
				 hashmap_equal_fn equal_fn,
				 void *ctx);
void __hashmap__clear(struct __hashmap *map);
void __hashmap__free(struct __hashmap *map);

size_t __hashmap__size(const struct __hashmap *map);
size_t __hashmap__capacity(const struct __hashmap *map);

static inline struct hashmap *hashmap__new(hashmap_hash_fn hash_fn,
					   hashmap_equal_fn equal_fn,
					   void *ctx)
{
	struct hashmap *map = malloc(sizeof(*map));

	if (!map) {
		errno = ENOMEM;
		return NULL;
	}
	__hashmap__init(&map->map, hash_fn, equal_fn, ctx);
	return map;
}

/**
 * enum hashmap_insert_strategy - Strategy for hashmap__insert().
 * @HASHMAP_ADD: Only add key/value if key doesn't exist yet; returns -EEXIST
 *               and optionally fills old_key/old_value if already present.
 * @HASHMAP_SET: Add key/value pair if key doesn't exist yet; otherwise update
 *               key/value and optionally return previous key/value.
 * @HASHMAP_UPDATE: Update key/value if key already exists; otherwise do
 *                  nothing and return -ENOENT.
 * @HASHMAP_APPEND: Always add key/value pair, even if key already exists.
 *                  Turns the hashmap into a multimap allowing multiple values
 *                  associated with the same key. Read via
 *                  hashmap__for_each_key(); hashmap__find() returns the most
 *                  recently inserted entry for the key.
 */
enum hashmap_insert_strategy {
	HASHMAP_ADD,
	HASHMAP_SET,
	HASHMAP_UPDATE,
	HASHMAP_APPEND,
};

int __hashmap__insert(struct __hashmap *map, long key, long value,
		      enum hashmap_insert_strategy strategy,
		      void *old_key, void *old_value);
bool __hashmap__delete(struct __hashmap *map, long key,
		       void *old_key, void *old_value);
bool __hashmap__find(const struct __hashmap *map, long key, void *value);

/*
 * Single-loop iterators used by hashmap__for_each* so 'break' exits the entire
 * iteration and element deletion during iteration is safe.
 */
struct __hashmap_iter {
	const struct __hashmap *map;
	size_t bkt;
	struct hashmap_entry *cur;
	struct hashmap_entry *next;
};

static inline struct __hashmap_iter
__hashmap_iter__init(const struct __hashmap *map)
{
	return (struct __hashmap_iter){
		.map = map,
		.bkt = 0,
		.cur = NULL,
		.next = (map && map->buckets && map->cap > 0) ? map->buckets[0] : NULL,
	};
}

static inline struct hashmap_entry *
__hashmap_iter__advance(struct __hashmap_iter *it)
{
	if (!it->map || !it->map->buckets)
		return NULL;

	while (!it->next) {
		it->bkt++;
		if (it->bkt >= it->map->cap) {
			it->cur = NULL;
			return NULL;
		}
		it->next = it->map->buckets[it->bkt];
	}
	it->cur = it->next;
	it->next = it->cur->next;
	return it->cur;
}

struct __hashmap_key_iter {
	const struct __hashmap *map;
	long key;
	struct hashmap_entry *cur;
	struct hashmap_entry *next;
};

static inline struct __hashmap_key_iter
__hashmap_key_iter__init(const struct __hashmap *map, long key)
{
	struct hashmap_entry *first = NULL;

	if (map && map->buckets) {
		size_t h = hash_bits(map->hash_fn(key, map->ctx), map->cap_bits);

		first = map->buckets[h];
	}
	return (struct __hashmap_key_iter){
		.map = map,
		.key = key,
		.cur = NULL,
		.next = first,
	};
}

static inline struct hashmap_entry *
__hashmap_key_iter__advance(struct __hashmap_key_iter *it)
{
	while (it->next) {
		struct hashmap_entry *entry = it->next;

		it->next = entry->next;
		if (it->map->equal_fn(entry->key, it->key, it->map->ctx)) {
			it->cur = entry;
			return entry;
		}
	}
	it->cur = NULL;
	return NULL;
}

/**
 * DECLARE_HASHMAP() - Declare a type-safe hashmap struct and alloc helpers.
 * @name: Struct tag to define (creates 'struct @name', '@name__new()', and
 *        '@name__free()').
 * @key_type: Type of keys stored in the map (sizeof(@key_type) <= sizeof(long)).
 * @value_type: Type of values stored in the map
 *              (sizeof(@value_type) <= sizeof(long)).
 *
 * '@name__new(hash_fn, equal_fn, ctx)' allocates and initializes a new
 * 'struct @name *', returning NULL with errno = ENOMEM on allocation failure.
 * '@name__free(hmap)' clears all bucket storage and frees @hmap (NULL-safe;
 * does not free caller-owned pointees referenced by keys or values).
 */
#define DECLARE_HASHMAP(name, key_type, value_type)				\
struct name {									\
	union {									\
		struct __hashmap map;					\
		key_type *__key;						\
		value_type *__value;						\
		int __untyped;							\
	};									\
	_Static_assert(sizeof(key_type) <= sizeof(long),			\
		       #name " key_type exceeds sizeof(long)");			\
	_Static_assert(sizeof(value_type) <= sizeof(long),			\
		       #name " value_type exceeds sizeof(long)");		\
};										\
static inline __maybe_unused struct name *					\
name##__new(hashmap_hash_fn hash_fn, hashmap_equal_fn equal_fn, void *ctx)	\
{										\
	struct name *hmap = malloc(sizeof(*hmap));				\
										\
	if (!hmap) {								\
		errno = ENOMEM;							\
		return NULL;							\
	}									\
	__hashmap__init(&hmap->map, hash_fn, equal_fn, ctx);			\
	return hmap;								\
}										\
static inline __maybe_unused void name##__free(struct name *hmap)		\
{										\
	if (!hmap)								\
		return;								\
	__hashmap__clear(&hmap->map);					\
	free(hmap);								\
}

/*
 * For pointer key types (T *), allow const-qualified lookup keys (const T *);
 * for non-pointer key types, preserve the exact declared key_type.
 */
#define ___hashmap__lookup_key_type(hm)						\
	typeof(__builtin_choose_expr(						\
		__builtin_classify_type(*(hm)->__key) == 5,			\
		(const typeof(*__builtin_choose_expr(				\
			__builtin_classify_type(*(hm)->__key) == 5,		\
			*(hm)->__key, (char *)NULL)) *)NULL,			\
		*(hm)->__key))

#define ___hashmap__choose(hm, untyped_expr, typed_expr)				\
	__builtin_choose_expr(sizeof((hm)->__untyped) == 1,			\
			      (untyped_expr), (typed_expr))

#define ___hashmap__in_val(hm, expr) \
	___hashmap__choose(hm, (long)(expr), (expr))

#define ___hashmap__check_untyped_ptr(hm, ptr)					\
	_Static_assert(sizeof((hm)->__untyped) != 1 ||				\
		       (__builtin_constant_p((ptr)) ? (ptr) == NULL : 0) ||	\
		       sizeof(*(ptr)) == sizeof(long),				\
		       #ptr " pointee should be a long-sized integer or a pointer")

/**
 * hashmap__init() - Initialize an embedded/stack-allocated typed hashmap.
 * @hmap: Pointer to a hashmap struct declared with DECLARE_HASHMAP().
 * @hash_fn: Hash callback function.
 * @equal_fn: Key equality callback function.
 * @ctx: Optional user context pointer passed to @hash_fn and @equal_fn.
 */
#define hashmap__init(hmap, hash_fn, equal_fn, ctx) \
	__hashmap__init(&(hmap)->map, (hash_fn), (equal_fn), (ctx))

/**
 * hashmap__clear() - Remove all entries from a typed hashmap and free buckets.
 * @hmap: Pointer to a typed hashmap.
 *
 * Does not free @hmap itself or caller-owned memory referenced by keys/values.
 */
#define hashmap__clear(hmap) \
	__hashmap__clear(&(hmap)->map)

#define ___hashmap__free(hmap, hm)						\
do {										\
	typeof(hmap) hm = (hmap);						\
	if (hm) {								\
		__hashmap__clear(&(hm)->map);				\
		free(hm);							\
	}									\
} while (0)

/**
 * hashmap__free() - Clear and free a heap-allocated typed hashmap.
 * @hmap: Pointer to a typed hashmap allocated with <name>__new() (NULL-safe).
 *
 * Does not free caller-owned memory referenced by keys or values.
 */
#define hashmap__free(hmap) \
	___hashmap__free(hmap, __PASTE(__hm_, __COUNTER__))

/**
 * hashmap__size() - Return the number of entries currently in a hashmap.
 * @hmap: Pointer to a typed hashmap (may be const).
 *
 * Return: Number of stored key/value entries.
 */
#define hashmap__size(hmap) \
	__hashmap__size(&(hmap)->map)

/**
 * hashmap__capacity() - Return the bucket count of a hashmap.
 * @hmap: Pointer to a typed hashmap (may be const).
 *
 * Return: Number of allocated hash buckets.
 */
#define hashmap__capacity(hmap) \
	__hashmap__capacity(&(hmap)->map)

#define ___hashmap__insert(hmap, key, value, strategy, old_key, old_value,	\
			   hm, k, v, okp, ovp, raw_ok, raw_ov, ok, ov, err)	\
({										\
	typeof(hmap) hm = (hmap);						\
	typeof(*(hm)->__key) k = ___hashmap__in_val(hm, key);			\
	typeof(*(hm)->__value) v = ___hashmap__in_val(hm, value);			\
	long ok = 0, ov = 0;							\
	typeof((hm)->__key) okp =						\
		___hashmap__choose(hm, (long *)NULL, (old_key));			\
	typeof((hm)->__value) ovp =						\
		___hashmap__choose(hm, (long *)NULL, (old_value));		\
	void *raw_ok = ___hashmap__choose(hm, (void *)(old_key),			\
					(void *)(okp ? &ok : NULL));		\
	void *raw_ov = ___hashmap__choose(hm, (void *)(old_value),		\
					(void *)(ovp ? &ov : NULL));		\
	int err;								\
	___hashmap__check_untyped_ptr(hm, old_key);				\
	___hashmap__check_untyped_ptr(hm, old_value);				\
	err = __hashmap__insert(&(hm)->map, (long)k, (long)v, (strategy),	\
				raw_ok, raw_ov);			\
	if (okp)								\
		*okp = (typeof(*(hm)->__key))ok;				\
	if (ovp)								\
		*ovp = (typeof(*(hm)->__value))ov;				\
	err;									\
})

#define _hashmap__insert(hmap, key, value, strategy, old_key, old_value, u)	\
	___hashmap__insert(hmap, key, value, strategy, old_key, old_value,	\
			   __PASTE(__hm_, u), __PASTE(__k_, u), __PASTE(__v_, u),	\
			   __PASTE(__okp_, u), __PASTE(__ovp_, u),	\
			   __PASTE(__rok_, u), __PASTE(__rov_, u),	\
			   __PASTE(__ok_, u), __PASTE(__ov_, u), __PASTE(__err_, u))

/**
 * hashmap__insert() - Insert a key/value entry using the specified strategy.
 * @hmap: Pointer to a typed hashmap.
 * @key: Key to insert (must be compatible with declared key_type).
 * @value: Value to insert (must be compatible with declared value_type).
 * @strategy: Insertion strategy (enum hashmap_insert_strategy).
 * @old_key: Optional pointer to key_type receiving previous key on match (or
 *           zeroed if no existing entry matched); may be NULL.
 * @old_value: Optional pointer to value_type receiving previous value on match
 *             (or zeroed if no existing entry matched); may be NULL.
 *
 * If a given key/value pair replaced or matched an existing entry, both old
 * key and old value are returned through @old_key and @old_value so calling
 * code can perform proper memory management.
 *
 * Return: 0 on success, -EEXIST if @strategy is HASHMAP_ADD and @key exists,
 * -ENOENT if @strategy is HASHMAP_UPDATE and @key is absent, or -ENOMEM on
 * allocation failure.
 */
#define hashmap__insert(hmap, key, value, strategy, old_key, old_value) \
	_hashmap__insert(hmap, key, value, strategy, old_key, old_value, __COUNTER__)

/**
 * hashmap__add() - Add a new key/value entry only if the key does not exist.
 * @hmap: Pointer to a typed hashmap.
 * @key: Key to insert.
 * @value: Value to insert.
 *
 * Return: 0 on success, -EEXIST if @key already exists, or -ENOMEM.
 */
#define hashmap__add(hmap, key, value) \
	hashmap__insert(hmap, key, value, HASHMAP_ADD, NULL, NULL)

/**
 * hashmap__set() - Add a key/value entry or replace an existing one.
 * @hmap: Pointer to a typed hashmap.
 * @key: Key to insert or replace.
 * @value: Value to insert or replace.
 * @old_key: Optional pointer to key_type receiving replaced key (or zeroed if
 *           newly inserted); may be NULL.
 * @old_value: Optional pointer to value_type receiving replaced value (or
 *             zeroed if newly inserted); may be NULL.
 *
 * Return: 0 on success, or -ENOMEM on allocation failure.
 */
#define hashmap__set(hmap, key, value, old_key, old_value) \
	hashmap__insert(hmap, key, value, HASHMAP_SET, old_key, old_value)

/**
 * hashmap__update() - Update value for an existing key only.
 * @hmap: Pointer to a typed hashmap.
 * @key: Key to look up and replace.
 * @value: New value to store.
 * @old_key: Optional pointer to key_type receiving replaced key; may be NULL.
 * @old_value: Optional pointer to value_type receiving replaced value; may be
 *             NULL.
 *
 * Return: 0 on success, or -ENOENT if @key does not exist.
 */
#define hashmap__update(hmap, key, value, old_key, old_value) \
	hashmap__insert(hmap, key, value, HASHMAP_UPDATE, old_key, old_value)

/**
 * hashmap__append() - Unconditionally append a key/value pair (multimap).
 * @hmap: Pointer to a typed hashmap.
 * @key: Key to append.
 * @value: Value to append.
 *
 * Return: 0 on success, or -ENOMEM on allocation failure.
 */
#define hashmap__append(hmap, key, value) \
	hashmap__insert(hmap, key, value, HASHMAP_APPEND, NULL, NULL)

#define ___hashmap__find(hmap, key, value_ptr, hm, k, vp, raw_vp, v, found)	\
({										\
	typeof(hmap) hm = (hmap);						\
	___hashmap__lookup_key_type(hm) k = ___hashmap__in_val(hm, key);		\
	long v = 0;								\
	typeof((hm)->__value) vp =						\
		___hashmap__choose(hm, (long *)NULL, (value_ptr));		\
	void *raw_vp = ___hashmap__choose(hm, (void *)(value_ptr),		\
					(void *)(vp ? &v : NULL));		\
	bool found;								\
	___hashmap__check_untyped_ptr(hm, value_ptr);				\
	found = __hashmap__find(&(hm)->map, (long)k, raw_vp);			\
	if (found && vp)							\
		*vp = (typeof(*(hm)->__value))v;				\
	found;									\
})

#define _hashmap__find(hmap, key, value_ptr, u)					\
	___hashmap__find(hmap, key, value_ptr,					\
			 __PASTE(__hm_, u), __PASTE(__k_, u), __PASTE(__vp_, u),	\
			 __PASTE(__rvp_, u), __PASTE(__v_, u), __PASTE(__found_, u))

/**
 * hashmap__find() - Look up a key in a typed hashmap.
 * @hmap: Pointer to a typed hashmap (may be const).
 * @key: Key to search for (const-qualified pointer keys are accepted).
 * @value_ptr: Optional pointer to value_type receiving the found value; may be
 *             NULL to test membership only. Left unmodified if not found.
 *
 * Return: true if @key was found, false otherwise.
 */
#define hashmap__find(hmap, key, value_ptr) \
	_hashmap__find(hmap, key, value_ptr, __COUNTER__)

#define ___hashmap__delete(hmap, key, old_key, old_value,				\
			   hm, k, okp, ovp, raw_ok, raw_ov, ok, ov, rem)	\
({										\
	typeof(hmap) hm = (hmap);						\
	___hashmap__lookup_key_type(hm) k = ___hashmap__in_val(hm, key);		\
	long ok = 0, ov = 0;							\
	typeof((hm)->__key) okp =						\
		___hashmap__choose(hm, (long *)NULL, (old_key));			\
	typeof((hm)->__value) ovp =						\
		___hashmap__choose(hm, (long *)NULL, (old_value));		\
	void *raw_ok = ___hashmap__choose(hm, (void *)(old_key),			\
					(void *)(okp ? &ok : NULL));		\
	void *raw_ov = ___hashmap__choose(hm, (void *)(old_value),		\
					(void *)(ovp ? &ov : NULL));		\
	bool rem;								\
	___hashmap__check_untyped_ptr(hm, old_key);				\
	___hashmap__check_untyped_ptr(hm, old_value);				\
	rem = __hashmap__delete(&(hm)->map, (long)k, raw_ok, raw_ov);		\
	if (okp)								\
		*okp = (typeof(*(hm)->__key))ok;				\
	if (ovp)								\
		*ovp = (typeof(*(hm)->__value))ov;				\
	rem;									\
})

#define _hashmap__delete(hmap, key, old_key, old_value, u)			\
	___hashmap__delete(hmap, key, old_key, old_value,				\
			   __PASTE(__hm_, u), __PASTE(__k_, u),		\
			   __PASTE(__okp_, u), __PASTE(__ovp_, u),	\
			   __PASTE(__rok_, u), __PASTE(__rov_, u),	\
			   __PASTE(__ok_, u), __PASTE(__ov_, u), __PASTE(__rem_, u))

/**
 * hashmap__delete() - Remove an entry matching @key from a typed hashmap.
 * @hmap: Pointer to a typed hashmap.
 * @key: Key to delete (const-qualified pointer keys are accepted).
 * @old_key: Optional pointer to key_type receiving removed key (or zeroed if
 *           not found); may be NULL.
 * @old_value: Optional pointer to value_type receiving removed value (or
 *             zeroed if not found); may be NULL.
 *
 * Return: true if an entry was removed, false if @key was not found.
 */
#define hashmap__delete(hmap, key, old_key, old_value) \
	_hashmap__delete(hmap, key, old_key, old_value, __COUNTER__)

#define ___hashmap__for_each(hmap, key_var, val_var, it, hm)			\
	for (struct __hashmap_iter it = ({					\
		typeof(hmap) hm = (hmap);					\
		__hashmap_iter__init(hm ? &(hm)->map : NULL);		\
	     });								\
	     __hashmap_iter__advance(&it) && ({				\
		_Static_assert(sizeof(key_var) >= sizeof(*(hmap)->__key),	\
			       "key_var narrower than key_type");		\
		_Static_assert(sizeof(val_var) >= sizeof(*(hmap)->__value),	\
			       "val_var narrower than value_type");		\
		(key_var) = (typeof(*(hmap)->__key))it.cur->key;		\
		(val_var) = (typeof(*(hmap)->__value))it.cur->value;		\
		true;								\
	     });)

#define _hashmap__for_each(hmap, key_var, val_var, u)				\
	___hashmap__for_each(hmap, key_var, val_var,				\
			     __PASTE(__it_, u), __PASTE(__hm_, u))

/**
 * hashmap__for_each() - Iterate over all entries in a typed hashmap.
 * @hmap: Pointer to a typed hashmap (may be const or NULL).
 * @key_var: Loop cursor variable assigned each entry's key.
 * @val_var: Loop cursor variable assigned each entry's value.
 *
 * Safe against deleting the current entry during iteration, and 'break' exits
 * the entire loop across all buckets.
 */
#define hashmap__for_each(hmap, key_var, val_var) \
	_hashmap__for_each(hmap, key_var, val_var, __COUNTER__)

/**
 * hashmap__for_each_safe() - Iterate over all entries in a typed hashmap, safe
 * against removals.
 * @hmap: Pointer to a typed hashmap (may be const or NULL).
 * @key_var: Loop cursor variable assigned each entry's key.
 * @val_var: Loop cursor variable assigned each entry's value.
 */
#define hashmap__for_each_safe(hmap, key_var, val_var) \
	hashmap__for_each(hmap, key_var, val_var)

#define ___hashmap__for_each_key(hmap, key, val_var, kit, hm, k)			\
	for (struct __hashmap_key_iter kit = ({				\
		typeof(hmap) hm = (hmap);					\
		___hashmap__lookup_key_type(hm) k = (key);			\
		__hashmap_key_iter__init(hm ? &(hm)->map : NULL, (long)k);	\
	     });								\
	     __hashmap_key_iter__advance(&kit) && ({				\
		_Static_assert(sizeof(val_var) >= sizeof(*(hmap)->__value),	\
			       "val_var narrower than value_type");		\
		(val_var) = (typeof(*(hmap)->__value))kit.cur->value;		\
		true;								\
	     });)

#define _hashmap__for_each_key(hmap, key, val_var, u)				\
	___hashmap__for_each_key(hmap, key, val_var, __PASTE(__kit_, u),		\
				 __PASTE(__hm_, u), __PASTE(__k_, u))

/**
 * hashmap__for_each_key() - Iterate over all values associated with @key.
 * @hmap: Pointer to a typed hashmap (may be const or NULL).
 * @key: Key to iterate entries for (const-qualified pointer keys accepted).
 * @val_var: Loop cursor variable assigned each matching entry's value.
 */
#define hashmap__for_each_key(hmap, key, val_var) \
	_hashmap__for_each_key(hmap, key, val_var, __COUNTER__)

/**
 * hashmap__for_each_key_safe() - Iterate over all values associated with @key,
 * safe against removals.
 * @hmap: Pointer to a typed hashmap (may be const or NULL).
 * @key: Key to iterate entries for (const-qualified pointer keys accepted).
 * @val_var: Loop cursor variable assigned each matching entry's value.
 */
#define hashmap__for_each_key_safe(hmap, key, val_var) \
	hashmap__for_each_key(hmap, key, val_var)

/*
 * Legacy entry iterators for unconverted struct hashmap callers.
 */
#define hashmap__for_each_entry(map, cur, bkt)				    \
	for (bkt = 0; bkt < (map)->cap; bkt++)				    \
		for (cur = (map)->buckets[bkt]; cur; cur = cur->next)

#define hashmap__for_each_entry_safe(map, cur, tmp, bkt)		    \
	for (bkt = 0; bkt < (map)->cap; bkt++)				    \
		for (cur = (map)->buckets[bkt];				    \
		     cur && ({tmp = cur->next; true; });		    \
		     cur = tmp)

#define hashmap__for_each_key_entry(map, cur, _key)			    \
	for (cur = (map)->buckets					    \
		     ? (map)->buckets[hash_bits((map)->hash_fn((_key), (map)->ctx), (map)->cap_bits)] \
		     : NULL;						    \
	     cur;							    \
	     cur = cur->next)						    \
		if ((map)->equal_fn(cur->key, (_key), (map)->ctx))

#define hashmap__for_each_key_entry_safe(map, cur, tmp, _key)		    \
	for (cur = (map)->buckets					    \
		     ? (map)->buckets[hash_bits((map)->hash_fn((_key), (map)->ctx), (map)->cap_bits)] \
		     : NULL;						    \
	     cur && ({ tmp = cur->next; true; });			    \
	     cur = tmp)							    \
		if ((map)->equal_fn(cur->key, (_key), (map)->ctx))

#endif /* __PERF_UTIL_HASHMAP_H */
