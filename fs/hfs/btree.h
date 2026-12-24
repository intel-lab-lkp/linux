/* SPDX-License-Identifier: GPL-2.0 */
/*
 *  linux/fs/hfs/btree.h
 *
 * Copyright (C) 2001
 * Brad Boyer (flar@allandria.com)
 * (C) 2003 Ardis Technologies <roman@ardistech.com>
 */

#include "hfs_fs.h"

typedef int (*btree_keycmp)(const btree_key *, const btree_key *);

#define NODE_HASH_SIZE  256

/* B-tree mutex nested subclasses */
enum hfs_btree_mutex_classes {
	CATALOG_BTREE_MUTEX,
	EXTENTS_BTREE_MUTEX,
	ATTR_BTREE_MUTEX,
};

/* A HFS BTree held in memory */
struct hfs_btree {
	struct super_block *sb;
	struct inode *inode;
	btree_keycmp keycmp;

	u32 cnid;
	u32 root;
	u32 leaf_count;
	u32 leaf_head;
	u32 leaf_tail;
	u32 node_count;
	u32 free_nodes;
	u32 attributes;

	unsigned int node_size;
	unsigned int node_size_shift;
	unsigned int max_key_len;
	unsigned int depth;

	//unsigned int map1_size, map_size;
	struct mutex tree_lock;

	unsigned int pages_per_bnode;
	spinlock_t hash_lock;
	struct hfs_bnode *node_hash[NODE_HASH_SIZE];
	int node_hash_cnt;
};

/*
 * A HFS BTree node in memory
 *
 * @max_cnid: catalog tree: largest CNID in the records in and below the node,
 *	HFS_INVALID_CNID if it has not been computed yet
 */
struct hfs_bnode {
	struct hfs_btree *tree;

	u32 prev;
	u32 this;
	u32 next;
	u32 parent;

	u16 num_recs;
	u8 type;
	u8 height;
	u32 max_cnid;

	struct hfs_bnode *next_hash;
	unsigned long flags;
	wait_queue_head_t lock_wq;
	atomic_t refcnt;
	unsigned int page_offset;
	struct page *page[];
};

#define HFS_BNODE_ERROR		0
#define HFS_BNODE_NEW		1
#define HFS_BNODE_DELETED	2

/* The largest depth of a b-tree that the levels of hfs_find_data can hold */
#define HFS_BTREE_MAX_DEPTH	16

/*
 * One level of a walk through a b-tree
 *
 * @node_id: node of this level
 * @max_cnid: largest max_cnid found in the child nodes of the node so far
 * @height: height of the node (1 for a leaf node)
 * @rec: next record of the node to look at
 */
struct hfs_btree_level {
	u32 node_id;
	u32 max_cnid;
	u16 height;
	u16 rec;
};

/*
 * @levels: nodes of the path from the root node to @bnode, set up by
 *	hfs_brec_find(). The level of a node is levels[height - 1].
 *	hfs_btree_max_cnid() keeps the state of its walk here instead.
 */
struct hfs_find_data {
	btree_key *key;
	btree_key *search_key;
	struct hfs_btree *tree;
	struct hfs_bnode *bnode;
	u32 key_capacity;
	int record;
	int keyoffset, keylength;
	int entryoffset, entrylength;
	struct hfs_btree_level levels[HFS_BTREE_MAX_DEPTH];
};

static inline bool is_hfs_btree_depth_valid(struct hfs_btree *tree)
{
	if (!tree)
		return false;

	return tree->depth > 0 && tree->depth <= HFS_BTREE_MAX_DEPTH;
}

static inline void hfs_btree_level_init(struct hfs_btree_level *level,
					u32 node_id, u16 height)
{
	level->node_id = node_id;
	level->max_cnid = HFS_FIRSTUSER_CNID - 1;
	level->height = height;
	level->rec = 0;
}

static inline bool is_hfs_bnode_range_valid(struct hfs_find_data *fd,
					    size_t expected_len)
{
	struct hfs_bnode *node;

	if (!fd)
		return false;

	node = fd->bnode;
	if (!node || !node->tree)
		return false;

	if (fd->entryoffset < 0 || fd->entrylength != expected_len)
		return false;

	return (u64)fd->entryoffset + fd->entrylength <=
	       node->tree->node_size;
}


/* btree.c */
extern struct hfs_btree *hfs_btree_open(struct super_block *sb, u32 id,
					btree_keycmp keycmp);
extern void hfs_btree_close(struct hfs_btree *tree);
extern void hfs_btree_write(struct hfs_btree *tree);
extern int hfs_bmap_reserve(struct hfs_btree *tree, u32 rsvd_nodes);
extern struct hfs_bnode *hfs_bmap_alloc(struct hfs_btree *tree);
extern void hfs_bmap_free(struct hfs_bnode *node);

/* bnode.c */
extern void hfs_bnode_read(struct hfs_bnode *node, void *buf, u32 off, u32 len);
extern u16 hfs_bnode_read_u16(struct hfs_bnode *node, u32 off);
extern u8 hfs_bnode_read_u8(struct hfs_bnode *node, u32 off);
extern int hfs_bnode_read_key(struct hfs_bnode *node, void *key, u32 off,
			      u32 key_capacity);
extern void hfs_bnode_write(struct hfs_bnode *node, void *buf, u32 off, u32 len);
extern void hfs_bnode_write_u16(struct hfs_bnode *node, u32 off, u16 data);
extern void hfs_bnode_write_u8(struct hfs_bnode *node, u32 off, u8 data);
extern void hfs_bnode_clear(struct hfs_bnode *node, u32 off, u32 len);
extern void hfs_bnode_copy(struct hfs_bnode *dst_node, u32 dst,
			   struct hfs_bnode *src_node, u32 src, u32 len);
extern void hfs_bnode_move(struct hfs_bnode *node, u32 dst, u32 src, u32 len);
extern void hfs_bnode_dump(struct hfs_bnode *node);
extern void hfs_bnode_unlink(struct hfs_bnode *node);
extern struct hfs_bnode *hfs_bnode_findhash(struct hfs_btree *tree, u32 cnid);
extern struct hfs_bnode *hfs_bnode_find(struct hfs_btree *tree, u32 num);
extern void hfs_bnode_unhash(struct hfs_bnode *node);
extern void hfs_bnode_free(struct hfs_bnode *node);
extern struct hfs_bnode *hfs_bnode_create(struct hfs_btree *tree, u32 num);
extern void hfs_bnode_get(struct hfs_bnode *node);
extern void hfs_bnode_put(struct hfs_bnode *node);

/* brec.c */
extern u16 hfs_brec_lenoff(struct hfs_bnode *node, u16 rec, u16 *off);
extern u16 hfs_brec_keylen(struct hfs_bnode *node, u16 rec);
extern int hfs_brec_insert(struct hfs_find_data *fd, void *entry, u32 entry_len);
extern int hfs_brec_remove(struct hfs_find_data *fd);
extern u32 hfs_btree_max_cnid(struct hfs_find_data *fd);

/* bfind.c */
extern int hfs_find_init(struct hfs_btree *tree, struct hfs_find_data *fd);
extern void hfs_find_exit(struct hfs_find_data *fd);
extern int __hfs_brec_find(struct hfs_bnode *bnode, struct hfs_find_data *fd);
extern int hfs_brec_find(struct hfs_find_data *fd);
extern int hfs_brec_read(struct hfs_find_data *fd, void *rec, u32 rec_len);
extern int hfs_brec_goto(struct hfs_find_data *fd, int cnt);

static inline bool is_bnode_offset_valid(struct hfs_bnode *node, u32 off)
{
	bool is_valid;

	if (!node || !node->tree)
		return false;

	is_valid = off < node->tree->node_size;

	if (!is_valid) {
		pr_err("invalid offset: id %u, type %#x, h %u, sz %u, off %u\n",
		       node->this, node->type, node->height,
		       node->tree->node_size, off);
	}

	return is_valid;
}

static inline u32 check_and_correct_requested_length(struct hfs_bnode *node, u32 off, u32 len)
{
	unsigned int node_size;

	if (!is_bnode_offset_valid(node, off))
		return 0;

	node_size = node->tree->node_size;

	if ((u64)off + len > node_size) {
		u32 new_len = node_size - off;

		pr_err("corrected len: id %u, type %#x, h %u, sz %u, off %u, len %u->%u\n",
		       node->this, node->type, node->height,
		       node_size, off, len, new_len);

		return new_len;
	}

	return len;
}
