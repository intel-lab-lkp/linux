// SPDX-License-Identifier: GPL-2.0
#include <linux/sizes.h>
#include <linux/fs.h>
#include "btrfs-tests.h"
#include "../ctree.h"
#include "../fs.h"
#include "../disk-io.h"
#include "../transaction.h"
#include "../accessors.h"
#include "../extent_io.h"
#include "../space-info.h"
#include "../volumes.h"

/*
 * Repro for g1_freed_devextent_before_commit. The real
 * btrfs_remove_dev_extents() deletes the device extent item from the dev tree
 * of the running transaction and at once adds its length to
 * fs_info->free_chunk_space (volumes.c:3556-3559). Chunk allocation searches
 * the commit root of the dev tree (find_free_dev_extent(), volumes.c:1872,
 * path->search_commit_root), which still holds the extent until the commit.
 * btrfs_can_overcommit() grants metadata reservations against free_chunk_space.
 * The test builds a dev root with one device extent, a commit root that is a
 * copy of it, runs the real removal, and asserts the intended invariant: the
 * bytes counted as unallocated are allocatable (not covered by a device extent
 * in the commit root).
 */
int btrfs_test_freed_devextent(u32 sectorsize, u32 nodesize)
{
	struct btrfs_fs_info *fs_info;
	struct btrfs_root *root = NULL;
	struct btrfs_device *dev;
	struct btrfs_chunk_map *map = NULL;
	struct btrfs_space_info *meta = NULL, *data = NULL;
	struct super_block *sb = NULL;
	struct btrfs_transaction transaction;
	struct btrfs_trans_handle trans;
	struct btrfs_path *path = NULL;
	struct btrfs_key key;
	struct btrfs_dev_extent *de;
	struct extent_buffer *commit;
	const u64 phys = SZ_1M, len = SZ_1G;
	u64 granted = SZ_256M, i, allocatable = 0;
	int ret = 0;

	test_msg("running freed device extent vs commit root tests");

	fs_info = btrfs_alloc_dummy_fs_info(nodesize, sectorsize);
	if (!fs_info) {
		test_std_err(TEST_ALLOC_FS_INFO);
		return -ENOMEM;
	}
	root = btrfs_alloc_dummy_root(fs_info);
	if (IS_ERR(root)) {
		test_std_err(TEST_ALLOC_ROOT);
		ret = PTR_ERR(root);
		root = NULL;
		goto out;
	}
	root->root_key.objectid = BTRFS_DEV_TREE_OBJECTID;
	root->root_key.type = BTRFS_ROOT_ITEM_KEY;
	root->root_key.offset = 0;
	fs_info->dev_root = root;
	root->node = alloc_test_extent_buffer(fs_info, nodesize);
	commit = alloc_test_extent_buffer(fs_info, 2 * nodesize);
	if (IS_ERR(root->node) || IS_ERR(commit)) {
		test_std_err(TEST_ALLOC_EXTENT_BUFFER);
		ret = -ENOMEM;
		goto out;
	}
	btrfs_set_header_level(root->node, 0);
	btrfs_set_header_nritems(root->node, 0);

	mutex_init(&fs_info->fs_devices->device_list_mutex);
	spin_lock_init(&fs_info->fs_devices->per_profile_lock);
	for (i = 0; i < BTRFS_NR_RAID_TYPES; i++)
		fs_info->fs_devices->per_profile_avail[i] = U64_MAX;
	fs_info->fs_devices->total_rw_bytes = 100ULL * SZ_1G;

	dev = btrfs_alloc_dummy_device(fs_info);
	if (IS_ERR(dev)) {
		ret = PTR_ERR(dev);
		goto out;
	}
	dev->devid = 1;
	dev->fs_info = fs_info;
	dev->bytes_used = len;
	INIT_LIST_HEAD(&dev->post_commit_list);

	path = btrfs_alloc_path();
	sb = kzalloc_obj(*sb);
	meta = kzalloc_obj(*meta);
	data = kzalloc_obj(*data);
	if (!path || !sb || !meta || !data) {
		ret = -ENOMEM;
		goto out;
	}
	fs_info->sb = sb;
	spin_lock_init(&meta->lock);
	INIT_LIST_HEAD(&meta->tickets);
	INIT_LIST_HEAD(&meta->priority_tickets);
	meta->fs_info = fs_info;
	meta->flags = BTRFS_BLOCK_GROUP_METADATA;
	spin_lock_init(&data->lock);
	INIT_LIST_HEAD(&data->tickets);
	INIT_LIST_HEAD(&data->priority_tickets);
	data->fs_info = fs_info;
	data->flags = BTRFS_BLOCK_GROUP_DATA;
	data->chunk_size = SZ_1G;
	list_add(&data->list, &fs_info->space_info);
	list_add(&meta->list, &fs_info->space_info);
	/* The one metadata chunk is full; no unallocated space at all. */
	meta->total_bytes = SZ_256M;
	meta->bytes_used = SZ_256M;
	atomic64_set(&fs_info->free_chunk_space, 0);

	btrfs_init_dummy_transaction(&transaction, fs_info);
	INIT_LIST_HEAD(&transaction.dev_update_list);
	btrfs_init_dummy_trans(&trans, fs_info);
	trans.transaction = &transaction;

	/* The device extent exists in the committed dev tree. */
	key.objectid = dev->devid;
	key.type = BTRFS_DEV_EXTENT_KEY;
	key.offset = phys;
	ret = btrfs_insert_empty_item(&trans, root, path, &key, sizeof(*de));
	if (ret) {
		test_err("setup: insert dev extent failed: %d", ret);
		goto out;
	}
	de = btrfs_item_ptr(path->nodes[0], path->slots[0], struct btrfs_dev_extent);
	btrfs_set_dev_extent_length(path->nodes[0], de, len);
	btrfs_release_path(path);
	copy_extent_buffer_full(commit, root->node);
	root->commit_root = commit;

	map = btrfs_alloc_chunk_map(1, GFP_KERNEL);
	if (!map) {
		test_std_err(TEST_ALLOC_CHUNK_MAP);
		ret = -ENOMEM;
		goto out;
	}
	map->num_stripes = 1;
	map->stripes[0].dev = dev;
	map->stripes[0].physical = phys;

	/* Real code under test: free the chunk's device extents. */
	ret = btrfs_remove_dev_extents(&trans, map);
	if (ret) {
		test_err("btrfs_remove_dev_extents failed: %d", ret);
		goto out;
	}

	/* Is the freed range still covered by a dev extent in the commit root? */
	path->search_commit_root = true;
	path->skip_locking = true;
	ret = btrfs_search_slot(NULL, root, &key, path, 0, 0);
	if (ret == 0)
		allocatable = 0;
	else
		allocatable = len;
	btrfs_release_path(path);
	ret = 0;

	if (atomic64_read(&fs_info->free_chunk_space) > (s64)allocatable) {
		bool granted_ok = btrfs_can_overcommit(meta, granted, BTRFS_RESERVE_NO_FLUSH);

		test_err("free_chunk_space=%lld counts freed device extent but only %llu bytes are allocatable from the commit root; btrfs_can_overcommit(%llu)=%d",
			 (long long)atomic64_read(&fs_info->free_chunk_space),
			 allocatable, granted, granted_ok);
		ret = -EINVAL;
	}
out:
	if (map)
		btrfs_free_chunk_map(map);
	btrfs_free_path(path);
	if (root && root->commit_root) {
		free_extent_buffer(root->commit_root);
		root->commit_root = NULL;
	}
	kfree(data);
	kfree(meta);
	kfree(sb);
	btrfs_free_dummy_root(root);
	btrfs_free_dummy_fs_info(fs_info);
	return ret;
}
