// SPDX-License-Identifier: GPL-2.0
/*
 *  linux/fs/hfs/brec.c
 *
 * Copyright (C) 2001
 * Brad Boyer (flar@allandria.com)
 * (C) 2003 Ardis Technologies <roman@ardistech.com>
 *
 * Handle individual btree records
 */

#include "btree.h"

static struct hfs_bnode *hfs_bnode_split(struct hfs_find_data *fd);
static int hfs_brec_update_parent(struct hfs_find_data *fd);
static int hfs_btree_inc_height(struct hfs_btree *tree);

/* Get the length and offset of the given record in the given node */
u16 hfs_brec_lenoff(struct hfs_bnode *node, u16 rec, u16 *off)
{
	__be16 retval[2];
	u16 dataoff;

	dataoff = node->tree->node_size - (rec + 2) * 2;
	hfs_bnode_read(node, retval, dataoff, 4);
	*off = be16_to_cpu(retval[1]);
	return be16_to_cpu(retval[0]) - *off;
}

/* Get the length of the key from a keyed record */
u16 hfs_brec_keylen(struct hfs_bnode *node, u16 rec)
{
	u16 retval, recoff;

	if (node->type != HFS_NODE_INDEX && node->type != HFS_NODE_LEAF)
		return 0;

	if ((node->type == HFS_NODE_INDEX) &&
	   !(node->tree->attributes & HFS_TREE_VARIDXKEYS)) {
		if (node->tree->attributes & HFS_TREE_BIGKEYS)
			retval = node->tree->max_key_len + 2;
		else
			retval = node->tree->max_key_len + 1;
	} else {
		recoff = hfs_bnode_read_u16(node, node->tree->node_size - (rec + 1) * 2);
		if (!recoff)
			return 0;
		if (node->tree->attributes & HFS_TREE_BIGKEYS) {
			retval = hfs_bnode_read_u16(node, recoff) + 2;
			if (retval > node->tree->max_key_len + 2) {
				pr_err("keylen %d too large\n", retval);
				retval = 0;
			}
		} else {
			retval = (hfs_bnode_read_u8(node, recoff) | 1) + 1;
			if (retval > node->tree->max_key_len + 1) {
				pr_err("keylen %d too large\n", retval);
				retval = 0;
			}
		}
	}
	return retval;
}

static inline bool hfs_bnode_is_catalog_leaf(struct hfs_bnode *node)
{
	if (!node || !node->tree)
		return false;

	return node->tree->cnid == HFS_CAT_CNID && node->type == HFS_NODE_LEAF;
}

/*
 * Compute max_cnid of a catalog leaf node: the largest CNID of its file and
 * folder records, starting from HFS_FIRSTUSER_CNID - 1.
 */
static int hfs_brec_leaf_max_cnid(struct hfs_bnode *node)
{
	u32 max_cnid = HFS_FIRSTUSER_CNID - 1;
	hfs_cat_rec rec;
	u16 off, len, keylen;
	int entryoffset;
	int entrylength;
	u32 found_cnid;
	int i;

	for (i = 0; i < node->num_recs; i++) {
		len = hfs_brec_lenoff(node, i, &off);
		keylen = hfs_brec_keylen(node, i);
		if (keylen == 0) {
			pr_err("fail to get the keylen: node_id %u, record index %d\n",
			       node->this, i);
			return -EFSCORRUPTED;
		}

		entryoffset = off + keylen;
		entrylength = len - keylen;

		if (entrylength <= 0 || (size_t)entrylength > sizeof(rec)) {
			pr_err("unexpected record length: entrylength %d\n",
			       entrylength);
			return -EFSCORRUPTED;
		}

		hfs_bnode_read(node, &rec, entryoffset, entrylength);

		switch (rec.type) {
		case HFS_CDR_DIR:
			if ((size_t)entrylength != sizeof(struct hfs_cat_dir))
				return -EFSCORRUPTED;
			found_cnid = be32_to_cpu(rec.dir.DirID);
			break;
		case HFS_CDR_FIL:
			if ((size_t)entrylength != sizeof(struct hfs_cat_file))
				return -EFSCORRUPTED;
			found_cnid = be32_to_cpu(rec.file.FlNum);
			break;
		case HFS_CDR_THD:
		case HFS_CDR_FTH:
			/* a thread record has no CNID of its own */
			continue;
		default:
			return -EFSCORRUPTED;
		}

		max_cnid = max(max_cnid, found_cnid);
	}

	node->max_cnid = max_cnid;
	return 0;
}

/*
 * An index record holds the node number of a child node, not a CNID, so
 * max_cnid of a catalog index node is the largest max_cnid of its child
 * nodes. The level of @node in @fd keeps the next record to look at and the
 * largest max_cnid of the child nodes before it.
 *
 * If a record is left, set up the level below for its child node. The caller
 * computes max_cnid of this child node first. If no record is left, max_cnid
 * of @node is known.
 */
static int hfs_brec_index_max_cnid(struct hfs_find_data *fd,
				   struct hfs_bnode *node)
{
	struct hfs_btree_level *level;
	u16 off, len, keylen;
	__be32 node_id;

	if (node->height < 2)
		return -EFSCORRUPTED;

	level = &fd->levels[node->height - 1];

	if (level->rec >= node->num_recs) {
		node->max_cnid = level->max_cnid;
		return 0;
	}

	len = hfs_brec_lenoff(node, level->rec, &off);
	keylen = hfs_brec_keylen(node, level->rec);
	if (keylen == 0 || keylen + sizeof(node_id) > len)
		return -EFSCORRUPTED;

	hfs_bnode_read(node, &node_id, off + keylen, sizeof(node_id));

	hfs_btree_level_init(&fd->levels[node->height - 2],
			     be32_to_cpu(node_id), node->height - 1);
	return 0;
}

static int hfs_brec_calc_max_cnid(struct hfs_find_data *fd,
				  struct hfs_bnode *node)
{
	switch (node->type) {
	case HFS_NODE_LEAF:
		return hfs_brec_leaf_max_cnid(node);

	case HFS_NODE_INDEX:
		return hfs_brec_index_max_cnid(fd, node);

	default:
		return -EFSCORRUPTED;
	}
}

/*
 * A record has been added to or removed from the node of @fd. If it is a
 * catalog leaf node, compute its max_cnid again and update max_cnid of the
 * nodes above it. hfs_brec_find() has saved these nodes in the levels of @fd.
 */
static int hfs_brec_update_max_cnid(struct hfs_find_data *fd)
{
	struct hfs_btree *tree = fd->tree;
	struct hfs_bnode *node = fd->bnode;
	struct hfs_bnode *parent;
	u32 old_max, new_max;
	unsigned int height;
	bool more;
	int res;

	if (!hfs_bnode_is_catalog_leaf(node))
		return 0;

	old_max = node->max_cnid;

	res = hfs_brec_leaf_max_cnid(node);
	if (res) {
		/* max_cnid of this path is not known anymore */
		node->max_cnid = HFS_INVALID_CNID;
		old_max = HFS_INVALID_CNID;
	}

	new_max = node->max_cnid;
	if (!res && new_max == old_max)
		return 0;

	for (height = node->height + 1; height <= tree->depth; height++) {
		parent = hfs_bnode_find(tree, fd->levels[height - 1].node_id);
		if (IS_ERR(parent)) {
			/*
			 * This node is not in memory, so it has no max_cnid.
			 * The nodes above it still have to be updated.
			 */
			res = PTR_ERR(parent);
			continue;
		}

		more = true;
		if (parent->max_cnid == HFS_INVALID_CNID) {
			/* computed when it is needed */
		} else if (new_max > parent->max_cnid) {
			parent->max_cnid = new_max;
		} else if (old_max == HFS_INVALID_CNID ||
			   (new_max < old_max && parent->max_cnid <= old_max)) {
			/*
			 * The largest CNID of the parent may have been in
			 * the leaf node. The right value is the largest
			 * max_cnid of all child nodes of the parent; it is
			 * computed when it is needed.
			 */
			parent->max_cnid = HFS_INVALID_CNID;
		} else {
			/* the parents do not change */
			more = false;
		}

		hfs_bnode_put(parent);

		if (!more)
			break;
	}

	return res;
}

/*
 * Find the largest CNID of the file and folder records of the catalog tree.
 * It is max_cnid of the root node. max_cnid is not stored on disk, so walk
 * down to the nodes that do not have it and compute it from the bottom up.
 * The levels of @fd keep the state of this walk; the path that
 * hfs_brec_find() has saved there is overwritten.
 *
 * Return HFS_INVALID_CNID if the largest CNID cannot be found.
 */
u32 hfs_btree_max_cnid(struct hfs_find_data *fd)
{
	struct hfs_btree *tree = fd->tree;
	struct hfs_btree_level *level;
	struct hfs_bnode *node;
	u32 max_cnid = HFS_FIRSTUSER_CNID - 1;
	unsigned int height = tree->depth;
	int res;

	if (!tree->root)
		return max_cnid;

	if (!is_hfs_btree_depth_valid(tree))
		return HFS_INVALID_CNID;

	hfs_btree_level_init(&fd->levels[height - 1], tree->root, height);

	while (height <= tree->depth) {
		level = &fd->levels[height - 1];

		node = hfs_bnode_find(tree, level->node_id);
		if (IS_ERR(node))
			return HFS_INVALID_CNID;

		res = 0;
		if (node->height != level->height)
			res = -EFSCORRUPTED;
		else if (node->max_cnid == HFS_INVALID_CNID)
			res = hfs_brec_calc_max_cnid(fd, node);

		max_cnid = node->max_cnid;
		hfs_bnode_put(node);

		if (res)
			return HFS_INVALID_CNID;

		if (max_cnid == HFS_INVALID_CNID) {
			/* a child node has to be computed first */
			height--;
			continue;
		}

		/* this node is done: its parent takes the value */
		height++;
		if (height <= tree->depth) {
			level = &fd->levels[height - 1];
			level->max_cnid = max(level->max_cnid, max_cnid);
			level->rec++;
		}
	}

	return max_cnid;
}

/*
 * hfs_brec_find() has stopped at an index node, because the key is smaller
 * than the first key of the tree. The record goes to the first leaf node:
 * save the path from the root node to this leaf node in the levels of @fd.
 */
static int hfs_brec_first_leaf_path(struct hfs_find_data *fd)
{
	struct hfs_btree *tree = fd->tree;
	struct hfs_bnode *node;
	u32 nidx = tree->root;
	unsigned int height;
	u16 off, len, keylen;
	__be32 node_id;

	if (!is_hfs_btree_depth_valid(tree))
		return -EIO;

	for (height = tree->depth; height > 0; height--) {
		hfs_btree_level_init(&fd->levels[height - 1], nidx, height);
		if (height == 1)
			break;

		node = hfs_bnode_find(tree, nidx);
		if (IS_ERR(node))
			return PTR_ERR(node);

		if (node->type != HFS_NODE_INDEX || node->height != height ||
		    node->num_recs == 0) {
			hfs_bnode_put(node);
			return -EFSCORRUPTED;
		}

		len = hfs_brec_lenoff(node, 0, &off);
		keylen = hfs_brec_keylen(node, 0);
		if (keylen == 0 || keylen + sizeof(node_id) > len) {
			hfs_bnode_put(node);
			return -EFSCORRUPTED;
		}

		hfs_bnode_read(node, &node_id, off + keylen, sizeof(node_id));
		nidx = be32_to_cpu(node_id);
		hfs_bnode_put(node);
	}

	return 0;
}

int hfs_brec_insert(struct hfs_find_data *fd, void *entry, u32 entry_len)
{
	struct hfs_btree *tree;
	struct hfs_bnode *node, *new_node;
	int size, key_len, rec;
	int data_off, end_off;
	int idx_rec_off, data_rec_off, end_rec_off;
	__be32 cnid;
	int res, err = 0;

	tree = fd->tree;
	if (!fd->bnode) {
		if (!tree->root)
			hfs_btree_inc_height(tree);
		node = hfs_bnode_find(tree, tree->leaf_head);
		if (IS_ERR(node))
			return PTR_ERR(node);
		fd->bnode = node;
		fd->record = -1;

		res = hfs_brec_first_leaf_path(fd);
		if (res)
			return res;
	}
	new_node = NULL;
	key_len = (fd->search_key->key_len | 1) + 1;
again:
	/* new record idx and complete record size */
	rec = fd->record + 1;
	size = key_len + entry_len;

	node = fd->bnode;
	hfs_bnode_dump(node);
	/* get last offset */
	end_rec_off = tree->node_size - (node->num_recs + 1) * 2;
	end_off = hfs_bnode_read_u16(node, end_rec_off);
	end_rec_off -= 2;
	hfs_dbg("rec %d, size %d, end_off %d, end_rec_off %d\n",
		rec, size, end_off, end_rec_off);
	if (size > end_rec_off - end_off) {
		if (new_node)
			panic("not enough room!\n");
		new_node = hfs_bnode_split(fd);
		if (IS_ERR(new_node))
			return PTR_ERR(new_node);
		goto again;
	}
	if (node->type == HFS_NODE_LEAF) {
		tree->leaf_count++;
		mark_inode_dirty(tree->inode);
	}
	node->num_recs++;
	/* write new last offset */
	hfs_bnode_write_u16(node, offsetof(struct hfs_bnode_desc, num_recs), node->num_recs);
	hfs_bnode_write_u16(node, end_rec_off, end_off + size);
	data_off = end_off;
	data_rec_off = end_rec_off + 2;
	idx_rec_off = tree->node_size - (rec + 1) * 2;
	if (idx_rec_off == data_rec_off)
		goto skip;
	/* move all following entries */
	do {
		data_off = hfs_bnode_read_u16(node, data_rec_off + 2);
		hfs_bnode_write_u16(node, data_rec_off, data_off + size);
		data_rec_off += 2;
	} while (data_rec_off < idx_rec_off);

	/* move data away */
	hfs_bnode_move(node, data_off + size, data_off,
		       end_off - data_off);

skip:
	hfs_bnode_write(node, fd->search_key, data_off, key_len);
	hfs_bnode_write(node, entry, data_off + key_len, entry_len);

	/* finish the change of the tree before returning this error */
	res = hfs_brec_update_max_cnid(fd);
	if (res)
		err = res;

	hfs_bnode_dump(node);

	/*
	 * update parent key if we inserted a key
	 * at the start of the node and it is not the new node;
	 * a node without a parent has no parent key to update
	 */
	if (!rec && new_node != node && node->parent) {
		res = hfs_bnode_read_key(node, fd->search_key, data_off + size,
					 fd->key_capacity);
		if (res) {
			hfs_bnode_put(new_node);
			return res;
		}
		hfs_brec_update_parent(fd);
	}

	if (new_node) {
		/* get index key */
		res = hfs_bnode_read_key(new_node, fd->search_key,
					 HFS_BNODE_FIRST_REC_OFF,
					 fd->key_capacity);
		if (res) {
			hfs_bnode_put(new_node);
			return res;
		}

		hfs_bnode_put(fd->bnode);
		if (!new_node->parent) {
			hfs_btree_inc_height(tree);
			new_node->parent = tree->root;
		}
		fd->bnode = hfs_bnode_find(tree, new_node->parent);

		/* create index data entry */
		cnid = cpu_to_be32(new_node->this);
		entry = &cnid;
		entry_len = sizeof(cnid);

		__hfs_brec_find(fd->bnode, fd);

		hfs_bnode_put(new_node);
		new_node = NULL;

		if (tree->attributes & HFS_TREE_VARIDXKEYS)
			key_len = fd->search_key->key_len + 1;
		else {
			fd->search_key->key_len = tree->max_key_len;
			key_len = tree->max_key_len + 1;
		}
		goto again;
	}

	return err;
}

int hfs_brec_remove(struct hfs_find_data *fd)
{
	struct hfs_btree *tree;
	struct hfs_bnode *node, *parent;
	int end_off, rec_off, data_off, size;
	int src, dst, len;

	tree = fd->tree;
	node = fd->bnode;
again:
	rec_off = tree->node_size - (fd->record + 2) * 2;
	end_off = tree->node_size - (node->num_recs + 1) * 2;

	if (node->type == HFS_NODE_LEAF) {
		tree->leaf_count--;
		mark_inode_dirty(tree->inode);
	}
	hfs_bnode_dump(node);
	hfs_dbg("rec %d, len %d\n",
		fd->record, fd->keylength + fd->entrylength);
	if (!--node->num_recs) {
		/*
		 * The record is already removed, so an error here must not
		 * make the callers skip the rest of their work. A max_cnid
		 * that cannot be updated is not known anymore; it is
		 * computed again when it is needed.
		 */
		hfs_brec_update_max_cnid(fd);

		hfs_bnode_unlink(node);
		if (!node->parent)
			return 0;
		parent = hfs_bnode_find(tree, node->parent);
		if (IS_ERR(parent))
			return PTR_ERR(parent);
		hfs_bnode_put(node);
		node = fd->bnode = parent;

		__hfs_brec_find(node, fd);
		goto again;
	}
	hfs_bnode_write_u16(node, offsetof(struct hfs_bnode_desc, num_recs), node->num_recs);

	size = fd->keylength + fd->entrylength;

	if (rec_off == end_off) {
		src = fd->keyoffset;
		hfs_bnode_clear(node, src, size);
		goto skip;
	}

	do {
		data_off = hfs_bnode_read_u16(node, rec_off);
		hfs_bnode_write_u16(node, rec_off + 2, data_off - size);
		rec_off -= 2;
	} while (rec_off >= end_off);

	/* fill hole */
	dst = fd->keyoffset;
	src = fd->keyoffset + size;
	len = data_off - src;

	hfs_bnode_move(node, dst, src, len);

	src = dst + len;
	len = data_off - src;

	hfs_bnode_clear(node, src, len);

skip:
	/*
	 * Remove the obsolete offset to free space.
	 */
	hfs_bnode_write_u16(node, end_off, 0);

	/* the record is removed: ignore an error, as above */
	hfs_brec_update_max_cnid(fd);

	hfs_bnode_dump(node);
	if (!fd->record)
		hfs_brec_update_parent(fd);
	return 0;
}

static struct hfs_bnode *hfs_bnode_split(struct hfs_find_data *fd)
{
	struct hfs_btree *tree;
	struct hfs_bnode *node, *new_node, *next_node;
	struct hfs_bnode_desc node_desc;
	int num_recs, new_rec_off, new_off, old_rec_off;
	int data_start, data_end, size;
	size_t rec_off_tbl_size;
	size_t rec_size = sizeof(__be16);

	tree = fd->tree;
	node = fd->bnode;
	new_node = hfs_bmap_alloc(tree);
	if (IS_ERR(new_node))
		return new_node;
	hfs_bnode_get(node);
	hfs_dbg("this %d, new %d, next %d\n",
		node->this, new_node->this, node->next);
	new_node->next = node->next;
	new_node->prev = node->this;
	new_node->parent = node->parent;
	new_node->type = node->type;
	new_node->height = node->height;

	if (node->next)
		next_node = hfs_bnode_find(tree, node->next);
	else
		next_node = NULL;

	if (IS_ERR(next_node)) {
		hfs_bnode_put(node);
		hfs_bnode_put(new_node);
		return next_node;
	}

	rec_off_tbl_size = node->num_recs * rec_size;
	size = tree->node_size / 2;
	size -= HFS_BNODE_DESC_SIZE;
	size -= rec_off_tbl_size;
	old_rec_off = tree->node_size - (2 * rec_size);

	num_recs = 1;
	for (;;) {
		data_start = hfs_bnode_read_u16(node, old_rec_off);
		if (data_start > size)
			break;
		old_rec_off -= rec_size;
		if (++num_recs < node->num_recs)
			continue;
		hfs_bnode_put(node);
		hfs_bnode_unlink(new_node);
		hfs_bnode_put(new_node);
		if (next_node)
			hfs_bnode_put(next_node);
		return ERR_PTR(-ENOSPC);
	}

	if (fd->record + 1 < num_recs) {
		/* new record is in the lower half,
		 * so leave some more space there
		 */
		old_rec_off += rec_size;
		num_recs--;
		data_start = hfs_bnode_read_u16(node, old_rec_off);
	} else {
		hfs_bnode_put(node);
		hfs_bnode_get(new_node);
		fd->bnode = new_node;
		fd->record -= num_recs;
		fd->keyoffset -= data_start - HFS_BNODE_FIRST_REC_OFF;
		fd->entryoffset -= data_start - HFS_BNODE_FIRST_REC_OFF;
	}
	new_node->num_recs = node->num_recs - num_recs;
	node->num_recs = num_recs;
	/* the records that move to the new node may hold the largest CNID */
	node->max_cnid = HFS_INVALID_CNID;

	new_rec_off = tree->node_size - rec_size;
	new_off = HFS_BNODE_FIRST_REC_OFF;
	size = data_start - new_off;
	num_recs = new_node->num_recs;
	data_end = data_start;
	while (num_recs) {
		hfs_bnode_write_u16(new_node, new_rec_off, new_off);
		old_rec_off -= rec_size;
		new_rec_off -= rec_size;
		data_end = hfs_bnode_read_u16(node, old_rec_off);
		new_off = data_end - size;
		num_recs--;
	}
	hfs_bnode_write_u16(new_node, new_rec_off, new_off);
	hfs_bnode_copy(new_node, HFS_BNODE_FIRST_REC_OFF,
		       node, data_start, data_end - data_start);

	/* update new bnode header */
	node_desc.next = cpu_to_be32(new_node->next);
	node_desc.prev = cpu_to_be32(new_node->prev);
	node_desc.type = new_node->type;
	node_desc.height = new_node->height;
	node_desc.num_recs = cpu_to_be16(new_node->num_recs);
	node_desc.reserved = 0;
	hfs_bnode_write(new_node, &node_desc, 0, sizeof(node_desc));

	/* update previous bnode header */
	node->next = new_node->this;
	hfs_bnode_read(node, &node_desc, 0, sizeof(node_desc));
	node_desc.next = cpu_to_be32(node->next);
	node_desc.num_recs = cpu_to_be16(node->num_recs);
	hfs_bnode_write(node, &node_desc, 0, sizeof(node_desc));

	/* update next bnode header */
	if (next_node) {
		next_node->prev = new_node->this;
		hfs_bnode_read(next_node, &node_desc, 0, sizeof(node_desc));
		node_desc.prev = cpu_to_be32(next_node->prev);
		hfs_bnode_write(next_node, &node_desc, 0, sizeof(node_desc));
		hfs_bnode_put(next_node);
	} else if (node->this == tree->leaf_tail) {
		/* if there is no next node, this might be the new tail */
		tree->leaf_tail = new_node->this;
		mark_inode_dirty(tree->inode);
	}

	hfs_bnode_dump(node);
	hfs_bnode_dump(new_node);
	hfs_bnode_put(node);

	return new_node;
}

static int hfs_brec_update_parent(struct hfs_find_data *fd)
{
	struct hfs_btree *tree;
	struct hfs_bnode *node, *new_node, *parent;
	int newkeylen, diff;
	int rec, rec_off, end_rec_off;
	int start_off, end_off;
	int res;

	tree = fd->tree;
	node = fd->bnode;
	new_node = NULL;
	if (!node->parent)
		return 0;

again:
	parent = hfs_bnode_find(tree, node->parent);
	if (IS_ERR(parent))
		return PTR_ERR(parent);
	__hfs_brec_find(parent, fd);
	if (fd->record < 0)
		return -ENOENT;
	hfs_bnode_dump(parent);
	rec = fd->record;

	/* size difference between old and new key */
	if (tree->attributes & HFS_TREE_VARIDXKEYS)
		newkeylen =
			(hfs_bnode_read_u8(node, HFS_BNODE_FIRST_REC_OFF) | 1) + 1;
	else
		fd->keylength = newkeylen = tree->max_key_len + 1;
	hfs_dbg("rec %d, keylength %d, newkeylen %d\n",
		rec, fd->keylength, newkeylen);

	rec_off = tree->node_size - (rec + 2) * 2;
	end_rec_off = tree->node_size - (parent->num_recs + 1) * 2;
	diff = newkeylen - fd->keylength;
	if (!diff)
		goto skip;
	if (diff > 0) {
		end_off = hfs_bnode_read_u16(parent, end_rec_off);
		if (end_rec_off - end_off < diff) {

			printk(KERN_DEBUG "splitting index node...\n");
			fd->bnode = parent;
			new_node = hfs_bnode_split(fd);
			if (IS_ERR(new_node))
				return PTR_ERR(new_node);
			parent = fd->bnode;
			rec = fd->record;
			rec_off = tree->node_size - (rec + 2) * 2;
			end_rec_off = tree->node_size - (parent->num_recs + 1) * 2;
		}
	}

	end_off = start_off = hfs_bnode_read_u16(parent, rec_off);
	hfs_bnode_write_u16(parent, rec_off, start_off + diff);
	start_off -= 4;	/* move previous cnid too */

	while (rec_off > end_rec_off) {
		rec_off -= 2;
		end_off = hfs_bnode_read_u16(parent, rec_off);
		hfs_bnode_write_u16(parent, rec_off, end_off + diff);
	}
	hfs_bnode_move(parent, start_off + diff, start_off,
		       end_off - start_off);
skip:
	hfs_bnode_copy(parent, fd->keyoffset, node, HFS_BNODE_FIRST_REC_OFF,
		       newkeylen);
	if (!(tree->attributes & HFS_TREE_VARIDXKEYS))
		hfs_bnode_write_u8(parent, fd->keyoffset, newkeylen - 1);
	hfs_bnode_dump(parent);

	hfs_bnode_put(node);
	node = parent;

	if (new_node) {
		__be32 cnid;

		/* create index key and entry */
		res = hfs_bnode_read_key(new_node, fd->search_key,
					 HFS_BNODE_FIRST_REC_OFF,
					 fd->key_capacity);
		if (res) {
			hfs_bnode_put(new_node);
			fd->bnode = node;
			return res;
		}
		if (!new_node->parent) {
			hfs_btree_inc_height(tree);
			new_node->parent = tree->root;
		}
		fd->bnode = hfs_bnode_find(tree, new_node->parent);
		cnid = cpu_to_be32(new_node->this);

		__hfs_brec_find(fd->bnode, fd);
		hfs_brec_insert(fd, &cnid, sizeof(cnid));
		hfs_bnode_put(fd->bnode);
		hfs_bnode_put(new_node);

		if (!rec) {
			if (new_node == node)
				goto out;
			/* restore search_key */
			res = hfs_bnode_read_key(node, fd->search_key,
						 HFS_BNODE_FIRST_REC_OFF,
						 fd->key_capacity);
			if (res) {
				fd->bnode = node;
				return res;
			}
		}
		new_node = NULL;
	}

	if (!rec && node->parent)
		goto again;
out:
	fd->bnode = node;
	return 0;
}

static int hfs_btree_inc_height(struct hfs_btree *tree)
{
	struct hfs_bnode *node, *new_node;
	struct hfs_bnode_desc node_desc;
	int key_size, rec;
	u32 cnid_off;
	__be32 cnid;

	node = NULL;
	if (tree->root) {
		node = hfs_bnode_find(tree, tree->root);
		if (IS_ERR(node))
			return PTR_ERR(node);
	}
	new_node = hfs_bmap_alloc(tree);
	if (IS_ERR(new_node)) {
		hfs_bnode_put(node);
		return PTR_ERR(new_node);
	}

	tree->root = new_node->this;
	if (!tree->depth) {
		tree->leaf_head = tree->leaf_tail = new_node->this;
		new_node->type = HFS_NODE_LEAF;
		new_node->num_recs = 0;
	} else {
		new_node->type = HFS_NODE_INDEX;
		new_node->num_recs = 1;
	}
	new_node->parent = 0;
	new_node->next = 0;
	new_node->prev = 0;
	new_node->height = ++tree->depth;

	node_desc.next = cpu_to_be32(new_node->next);
	node_desc.prev = cpu_to_be32(new_node->prev);
	node_desc.type = new_node->type;
	node_desc.height = new_node->height;
	node_desc.num_recs = cpu_to_be16(new_node->num_recs);
	node_desc.reserved = 0;
	hfs_bnode_write(new_node, &node_desc, 0, sizeof(node_desc));

	rec = tree->node_size - 2;
	hfs_bnode_write_u16(new_node, rec, HFS_BNODE_FIRST_REC_OFF);

	if (node) {
		/* insert old root idx into new root */
		node->parent = tree->root;
		if (node->type == HFS_NODE_LEAF ||
		    tree->attributes & HFS_TREE_VARIDXKEYS)
			key_size =
				hfs_bnode_read_u8(node, HFS_BNODE_FIRST_REC_OFF) + 1;
		else
			key_size = tree->max_key_len + 1;
		hfs_bnode_copy(new_node, HFS_BNODE_FIRST_REC_OFF,
			       node, HFS_BNODE_FIRST_REC_OFF, key_size);

		if (!(tree->attributes & HFS_TREE_VARIDXKEYS)) {
			key_size = tree->max_key_len + 1;
			hfs_bnode_write_u8(new_node, HFS_BNODE_FIRST_REC_OFF,
					   tree->max_key_len);
		}
		key_size = (key_size + 1) & -2;
		cnid = cpu_to_be32(node->this);
		cnid_off = HFS_BNODE_FIRST_REC_OFF + key_size;
		hfs_bnode_write(new_node, &cnid, cnid_off, sizeof(cnid));

		rec -= 2;
		hfs_bnode_write_u16(new_node, rec, cnid_off + sizeof(cnid));

		hfs_bnode_put(node);
	}
	hfs_bnode_put(new_node);
	mark_inode_dirty(tree->inode);

	return 0;
}
