// SPDX-License-Identifier: GPL-2.0
#include "util/hashmap.h"
#include "tests.h"
#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

DECLARE_HASHMAP(int_map, long, long);
DECLARE_HASHMAP(bool_map, char *, bool);
DECLARE_HASHMAP(int32_map, int, const char *);

static size_t int_hash(long key, void *ctx __maybe_unused)
{
	return (size_t)key;
}

static bool int_equal(long key1, long key2, void *ctx __maybe_unused)
{
	return key1 == key2;
}

static size_t str_hash_fn(long key, void *ctx __maybe_unused)
{
	return str_hash((const char *)key);
}

static bool str_equal_fn(long key1, long key2, void *ctx __maybe_unused)
{
	return strcmp((const char *)key1, (const char *)key2) == 0;
}

static int test_int_map(void)
{
	struct int_map imap;
	long val = -1, old_k = -1, old_v = -1;
	long k, v, sum = 0;

	hashmap__init(&imap, int_hash, int_equal, NULL);
	TEST_ASSERT_EQUAL("initial size", (int)hashmap__size(&imap), 0);

	TEST_ASSERT_EQUAL("add 1", hashmap__add(&imap, 1L, 10L), 0);
	TEST_ASSERT_EQUAL("add 2", hashmap__add(&imap, 2L, 20L), 0);
	TEST_ASSERT_EQUAL("add dup", hashmap__add(&imap, 1L, 99L), -EEXIST);
	TEST_ASSERT_EQUAL("size after add", (int)hashmap__size(&imap), 2);
	TEST_ASSERT_VAL("capacity > 0", hashmap__capacity(&imap) >= 2);

	TEST_ASSERT_VAL("find 1", hashmap__find(&imap, 1L, &val));
	TEST_ASSERT_EQUAL("find 1 val", (int)val, 10);
	TEST_ASSERT_VAL("find 2 NULL out", hashmap__find(&imap, 2L, NULL));
	TEST_ASSERT_VAL("find 3 missing", !hashmap__find(&imap, 3L, &val));

	/* Update missing vs existing */
	TEST_ASSERT_EQUAL("update missing",
			  hashmap__update(&imap, 3L, 30L, &old_k, &old_v), -ENOENT);
	TEST_ASSERT_EQUAL("update existing",
			  hashmap__update(&imap, 1L, 11L, &old_k, &old_v), 0);
	TEST_ASSERT_EQUAL("update old_k", (int)old_k, 1);
	TEST_ASSERT_EQUAL("update old_v", (int)old_v, 10);

	/* Set new vs existing */
	TEST_ASSERT_EQUAL("set new",
			  hashmap__set(&imap, 3L, 30L, &old_k, &old_v), 0);
	TEST_ASSERT_EQUAL("set new old_k", (int)old_k, 0);
	TEST_ASSERT_EQUAL("set new old_v", (int)old_v, 0);

	/* Multimap append + for_each_key */
	TEST_ASSERT_EQUAL("append 2", hashmap__append(&imap, 2L, 200L), 0);
	sum = 0;
	hashmap__for_each_key(&imap, 2L, v)
		sum += v;
	TEST_ASSERT_EQUAL("for_each_key sum", (int)sum, 220);

	/* Delete one of the key=2 entries; verify missing delete zeroes outputs */
	TEST_ASSERT_VAL("delete 2", hashmap__delete(&imap, 2L, &old_k, &old_v));
	TEST_ASSERT_EQUAL("delete old_k", (int)old_k, 2);
	TEST_ASSERT_VAL("delete missing", !hashmap__delete(&imap, 999L, &old_k, &old_v));
	TEST_ASSERT_EQUAL("delete missing old_k zeroed", (int)old_k, 0);
	TEST_ASSERT_EQUAL("delete missing old_v zeroed", (int)old_v, 0);

	sum = 0;
	hashmap__for_each(&imap, k, v)
		sum += v;
	TEST_ASSERT_EQUAL("for_each sum", (int)sum, 11 + 20 + 30);

	hashmap__clear(&imap);
	TEST_ASSERT_EQUAL("cleared size", (int)hashmap__size(&imap), 0);
	return 0;
}

static int test_bool_and_str_map(void)
{
	struct bool_map *bmap;
	char *k1, *k2, *k2_dup, *old_key = NULL;
	char *iter_key;
	const char *const_lookup = "alpha";
	/* Guard bytes around bool to catch any >1-byte write overflow. */
	struct {
		unsigned char pre[8];
		bool val;
		unsigned char post[8];
	} guard;
	bool old_val = true;

	/* Freeing NULL must be a safe no-op (including under UBSAN). */
	bool_map__free(NULL);

	bmap = bool_map__new(str_hash_fn, str_equal_fn, NULL);
	TEST_ASSERT_VAL("bool_map__new", bmap != NULL);

	k1 = strdup("alpha");
	k2 = strdup("beta");
	k2_dup = strdup("beta");
	TEST_ASSERT_VAL("strdup", k1 && k2 && k2_dup);

	TEST_ASSERT_EQUAL("add alpha", hashmap__add(bmap, k1, true), 0);
	TEST_ASSERT_EQUAL("add beta", hashmap__add(bmap, k2, false), 0);

	memset(&guard, 0x5a, sizeof(guard));
	TEST_ASSERT_VAL("find const key", hashmap__find(bmap, const_lookup, &guard.val));
	TEST_ASSERT_VAL("alpha is true", guard.val == true);
	for (size_t i = 0; i < sizeof(guard.pre); i++) {
		TEST_ASSERT_EQUAL("pre guard intact", guard.pre[i], 0x5a);
		TEST_ASSERT_EQUAL("post guard intact", guard.post[i], 0x5a);
	}

	TEST_ASSERT_VAL("find beta", hashmap__find(bmap, "beta", &guard.val));
	TEST_ASSERT_VAL("beta is false", guard.val == false);

	TEST_ASSERT_EQUAL("set beta",
			  hashmap__set(bmap, k2_dup, true, &old_key, &old_val), 0);
	TEST_ASSERT_VAL("old_key == k2", old_key == k2);
	TEST_ASSERT_VAL("old_val == false", old_val == false);
	free(old_key);

	hashmap__for_each(bmap, iter_key, old_val)
		free(iter_key);
	bool_map__free(bmap);
	return 0;
}

static int test_iter_break_and_safe_delete(void)
{
	struct int32_map map;
	const struct int32_map *cmap = &map;
	int k, count = 0;
	const char *v;

	hashmap__init(&map, int_hash, int_equal, NULL);

	/* Insert enough entries (including negative keys) to span multiple buckets. */
	for (int i = -10; i < 20; i++)
		TEST_ASSERT_EQUAL("add int32", hashmap__add(&map, i, "entry"), 0);

	TEST_ASSERT_VAL("find negative key on const map",
			hashmap__find(cmap, -7, &v) && strcmp(v, "entry") == 0);

	/* Verify 'break' exits the entire hashmap__for_each loop, not just one bucket. */
	hashmap__for_each(cmap, k, v) {
		count++;
		if (count == 3)
			break;
	}
	TEST_ASSERT_EQUAL("break stops outer iteration", count, 3);

	/* Verify safe deletion during iteration. */
	hashmap__for_each_safe(&map, k, v) {
		if (k < 0)
			TEST_ASSERT_VAL("delete negative", hashmap__delete(&map, k, NULL, NULL));
	}
	TEST_ASSERT_EQUAL("remaining non-negative", (int)hashmap__size(&map), 20);

	hashmap__clear(&map);
	return 0;
}

static int test__hashmap(struct test_suite *t __maybe_unused, int subtest __maybe_unused)
{
	int err;

	err = test_int_map();
	if (err)
		return err;

	err = test_bool_and_str_map();
	if (err)
		return err;

	return test_iter_break_and_safe_delete();
}

DEFINE_SUITE("Generic hashmap", hashmap);
