// SPDX-License-Identifier: GPL-2.0
/*
 * Journal credit declaration, see the comment above struct ext4_tcred.
 *
 * The caller declares the changes that a handle will make, and the
 * credits of blocks that several changes modify are counted once.
 */

#include <linux/slab.h>
#include <linux/quotaops.h>

#include "ext4.h"
#include "ext4_jbd2.h"
#include "ext4_extents.h"
#include "xattr.h"

/**
 * ext4_tcred_init() - start declaring the changes of a new handle
 * @tc: declaration context, normally in the caller's transaction
 *	structure
 * @sb: filesystem the handle will be started on
 *
 * The superblock is counted here, once for the whole handle.
 */
void ext4_tcred_init(struct ext4_tcred *tc, struct super_block *sb)
{
	memset(tc, 0, offsetof(struct ext4_tcred, etc_iobjs));
	tc->etc_sb = sb;
	tc->etc_credits = 1;
	tc->etc_objs = tc->etc_iobjs;
	tc->etc_maxobjs = EXT4_TCRED_OBJS;
}

/**
 * ext4_tcred_fini() - release the object table of a context
 * @tc: declaration context
 *
 * To be called when nothing more will be declared, if the context may
 * have tracked more than EXT4_TCRED_OBJS objects.  The total and the
 * counters stay valid.
 */
void ext4_tcred_fini(struct ext4_tcred *tc)
{
	if (tc->etc_objs != tc->etc_iobjs)
		kfree(tc->etc_objs);
	tc->etc_objs = tc->etc_iobjs;
	tc->etc_maxobjs = 0;
	tc->etc_nobjs = 0;
}

/* double the object table; on failure the new object is not tracked */
static bool ext4_tcred_grow(struct ext4_tcred *tc)
{
	unsigned int max = tc->etc_maxobjs * 2;
	struct ext4_tcred_obj *objs;

	if (!max || max > EXT4_TCRED_OBJS_MAX)
		return false;
	objs = kmalloc_array(max, sizeof(*objs), GFP_NOFS | __GFP_NOWARN);
	if (!objs)
		return false;
	memcpy(objs, tc->etc_objs, tc->etc_nobjs * sizeof(*objs));
	if (tc->etc_objs != tc->etc_iobjs)
		kfree(tc->etc_objs);
	tc->etc_objs = objs;
	tc->etc_maxobjs = max;

	return true;
}

/**
 * ext4_tcred_blocks() - declare blocks that only this operation changes
 * @tc: declaration context
 * @blocks: number of blocks
 *
 * Return: credits added, always @blocks
 */
unsigned int ext4_tcred_blocks(struct ext4_tcred *tc, unsigned int blocks)
{
	tc->etc_credits += blocks;
	return blocks;
}

static unsigned int ext4_tcred_groups_sum(struct ext4_tcred *tc)
{
	unsigned int ngroups = ext4_get_groups_count(tc->etc_sb);
	unsigned int gdb = EXT4_SB(tc->etc_sb)->s_gdb_count;

	return min(tc->etc_bbitmaps, ngroups) + min(tc->etc_ibitmaps, ngroups) +
	       min(tc->etc_gdescs, gdb);
}

/**
 * ext4_tcred_groups() - declare bitmap and group descriptor changes
 * @tc: declaration context
 * @bbitmaps: block allocations or frees, each maybe in another group
 * @ibitmaps: inode allocations or frees, each maybe in another group
 * @gdescs: group descriptor changes
 *
 * Every change may be in a different group, but a handle can never
 * change more bitmaps than there are groups, nor more descriptor
 * blocks than the filesystem has, whatever the number of operations.
 *
 * Return: credits added
 */
unsigned int ext4_tcred_groups(struct ext4_tcred *tc, unsigned int bbitmaps,
			       unsigned int ibitmaps, unsigned int gdescs)
{
	unsigned int old = ext4_tcred_groups_sum(tc);

	tc->etc_bbitmaps += bbitmaps;
	tc->etc_ibitmaps += ibitmaps;
	tc->etc_gdescs += gdescs;

	return ext4_tcred_blocks(tc, ext4_tcred_groups_sum(tc) - old);
}

/*
 * Find or add the object @key (@inode if @key is NULL).  Returns NULL
 * when it cannot be tracked, and the caller must then count everything.
 */
static struct ext4_tcred_obj *ext4_tcred_obj(struct ext4_tcred *tc,
					     const void *key,
					     struct inode *inode)
{
	unsigned long ipb = EXT4_SB(tc->etc_sb)->s_inodes_per_block;
	struct ext4_tcred_obj *to;
	u32 itb = 0;
	int i;

	if (!key)
		key = inode;
	if (!key)
		return NULL;
	/*
	 * An inode that is being allocated has no table block yet.  The
	 * inode number names the table block only if every group holds
	 * whole table blocks.
	 */
	if (inode && inode->i_ino && ipb &&
	    EXT4_INODES_PER_GROUP(tc->etc_sb) % ipb == 0)
		itb = (inode->i_ino - 1) / ipb + 1;

	for (i = 0; i < tc->etc_nobjs; i++) {
		to = &tc->etc_objs[i];
		if (to->eto_key == key) {
			if (!to->eto_itb)
				to->eto_itb = itb;
			return to;
		}
	}
	if (tc->etc_nobjs >= tc->etc_maxobjs && !ext4_tcred_grow(tc))
		return NULL;

	to = &tc->etc_objs[tc->etc_nobjs++];
	to->eto_key = key;
	to->eto_itb = itb;
	to->eto_flags = 0;

	return to;
}

/**
 * ext4_tcred_inode() - declare a change of an inode
 * @tc: declaration context
 * @key: object identity, or NULL to use @inode
 * @inode: the inode, or NULL if it is allocated in this handle
 *
 * The inode table block is counted once per object, and once for all
 * objects whose inodes share a table block.
 *
 * Return: credits added
 */
unsigned int ext4_tcred_inode(struct ext4_tcred *tc, const void *key,
			      struct inode *inode)
{
	struct ext4_tcred_obj *to = ext4_tcred_obj(tc, key, inode);
	int i;

	if (!to)
		return ext4_tcred_blocks(tc, 1);
	if (to->eto_flags & EXT4_TCO_INODE)
		return 0;
	to->eto_flags |= EXT4_TCO_INODE;

	for (i = 0; to->eto_itb && i < tc->etc_nobjs; i++) {
		struct ext4_tcred_obj *o = &tc->etc_objs[i];

		if (o != to && o->eto_itb == to->eto_itb &&
		    (o->eto_flags & EXT4_TCO_INODE))
			return 0;
	}

	return ext4_tcred_blocks(tc, 1);
}

/**
 * ext4_tcred_once() - check for a repeated declaration on an object
 * @tc: declaration context
 * @key: object identity, or NULL to use @inode
 * @inode: the inode, or NULL if it is allocated in this handle
 * @flag: caller's flag for the change, EXT4_TCO_USER or above
 *
 * For a change that modifies the same blocks however often it is made
 * to an object in one handle, so that the caller declares it only the
 * first time.
 *
 * Return: true the first time @flag is seen for the object, and always
 * if the object cannot be tracked
 */
bool ext4_tcred_once(struct ext4_tcred *tc, const void *key,
		     struct inode *inode, unsigned int flag)
{
	struct ext4_tcred_obj *to = ext4_tcred_obj(tc, key, inode);

	if (!to)
		return true;
	if (to->eto_flags & flag)
		return false;
	to->eto_flags |= flag;

	return true;
}

/**
 * ext4_tcred_inode_alloc() - declare the allocation of a new inode
 * @tc: declaration context
 * @key: identity of the new object, used by later declarations on it
 *
 * Counts the inode table block, the inode bitmap, the block bitmap
 * (initialized if the group is BLOCK_UNINIT) and the group descriptor.
 *
 * Return: credits added
 */
unsigned int ext4_tcred_inode_alloc(struct ext4_tcred *tc, const void *key)
{
	return ext4_tcred_inode(tc, key, NULL) +
	       ext4_tcred_groups(tc, 1, 1, 1);
}

/**
 * ext4_tcred_orphan() - declare adding an inode to the orphan list
 * @tc: declaration context
 * @key: object identity, or NULL to use @inode
 * @inode: the inode
 *
 * Counts the inode and the orphan file block, or the previous inode on
 * the orphan list when it is removed again, once per object.
 *
 * Return: credits added
 */
unsigned int ext4_tcred_orphan(struct ext4_tcred *tc, const void *key,
			       struct inode *inode)
{
	struct ext4_tcred_obj *to = ext4_tcred_obj(tc, key, inode);
	unsigned int credits = ext4_tcred_inode(tc, key, inode);

	if (to && (to->eto_flags & EXT4_TCO_ORPHAN))
		return credits;
	if (to)
		to->eto_flags |= EXT4_TCO_ORPHAN;

	return credits + ext4_tcred_blocks(tc, 1);
}

#ifdef CONFIG_QUOTA
/*
 * Blocks changed for one quota entry, beyond the quota inode and groups.
 *
 * An entry whose usage drops to zero is not deleted in this handle:
 * since v6.6 (commit dabc8b207566 "quota: fix dqput() to follow the
 * guarantees dquot_srcu should provide") dqput() leaves the release to
 * quota_release_workfn(), and ext4_release_dquot() starts its own handle
 * there.  So EXT4_TCRED_QUOTA_DEL only rewrites the entry, which exists
 * as long as the quota file agrees with the usage of the inodes.
 */
static unsigned int ext4_tcred_qop_blocks(struct super_block *sb,
					  enum ext4_tcred_qop op)
{
	switch (op) {
	case EXT4_TCRED_QUOTA_INIT:
		return DQUOT_INIT_ALLOC *
		       (EXT4_SINGLEDATA_TRANS_BLOCKS(sb) - 3) +
		       DQUOT_INIT_REWRITE;
	case EXT4_TCRED_QUOTA_DEL:
	case EXT4_TCRED_QUOTA_UPDATE:
		return 1;
	}
	return 0;
}

/**
 * ext4_tcred_quota() - declare a change of a quota entry
 * @tc: declaration context
 * @type: quota type (USRQUOTA, GRPQUOTA, PRJQUOTA)
 * @id: quota id
 * @op: how much the entry may change
 *
 * Each (@type, @id) is counted once, for the largest @op declared.  An
 * entry that may be allocated also changes the quota file inode and a
 * block bitmap and group descriptor, counted once per type as
 * EXT4_QUOTA_INIT_BLOCKS() assumes.
 *
 * Return: credits added
 */
unsigned int ext4_tcred_quota(struct ext4_tcred *tc, int type, u32 id,
			      enum ext4_tcred_qop op)
{
	struct super_block *sb = tc->etc_sb;
	struct ext4_tcred_qid *tq = NULL;
	unsigned int credits;
	int i;

	if (!ext4_quota_capable(sb))
		return 0;

	for (i = 0; i < tc->etc_nqids; i++) {
		if (tc->etc_qids[i].etq_type == type &&
		    tc->etc_qids[i].etq_id == id) {
			tq = &tc->etc_qids[i];
			break;
		}
	}

	if (tq) {
		if (tq->etq_op >= op)
			return 0;
		credits = ext4_tcred_qop_blocks(sb, op) -
			  ext4_tcred_qop_blocks(sb, tq->etq_op);
		tq->etq_op = op;
	} else {
		credits = ext4_tcred_qop_blocks(sb, op);
		if (tc->etc_nqids < EXT4_TCRED_QIDS) {
			tq = &tc->etc_qids[tc->etc_nqids++];
			tq->etq_type = type;
			tq->etq_id = id;
			tq->etq_op = op;
		}
	}
	credits = ext4_tcred_blocks(tc, credits);

	if (op == EXT4_TCRED_QUOTA_INIT &&
	    (!tq || !(tc->etc_qfiles & BIT(type)))) {
		tc->etc_qfiles |= BIT(type);
		credits += ext4_tcred_blocks(tc, 1) +
			   ext4_tcred_groups(tc, 1, 0, 1);
	}

	return credits;
}

/**
 * ext4_tcred_quota_held() - check if an inode holds a quota entry
 * @inode: the inode
 * @type: quota type (USRQUOTA, GRPQUOTA, PRJQUOTA)
 * @id: quota id
 *
 * An inode with initialized dquots holds a reference on the entry of
 * each of its ids, which keeps the entry allocated in the quota file.
 * A change of the inode's usage then only rewrites the entry, and the
 * caller can declare EXT4_TCRED_QUOTA_UPDATE for it.  If another thread
 * changes the inode's id before the handle runs, that thread allocates
 * the entry of the new id in its own handle and the inode holds it the
 * same way, so the handle still rewrites one entry of this @type for
 * this inode.  That is why ext4_tcred_quota_obj() counts such an entry
 * for each inode, even if several inodes of the handle have the same id.
 *
 * Return: true if @id is the inode's id of @type and its entry is held
 */
bool ext4_tcred_quota_held(struct inode *inode, int type, u32 id)
{
	u32 cur;

	switch (type) {
	case USRQUOTA:
		cur = i_uid_read(inode);
		break;
	case GRPQUOTA:
		cur = i_gid_read(inode);
		break;
	case PRJQUOTA:
		cur = from_kprojid(&init_user_ns, EXT4_I(inode)->i_projid);
		break;
	default:
		return false;
	}

	return cur == id && rcu_access_pointer(EXT4_I(inode)->i_dquot[type]);
}

/**
 * ext4_tcred_quota_obj() - declare a rewrite of a quota entry an inode holds
 * @tc: declaration context
 * @key: object identity, or NULL to use @inode
 * @inode: the inode, for which ext4_tcred_quota_held() is true
 * @type: quota type (USRQUOTA, GRPQUOTA, PRJQUOTA)
 *
 * The entry is counted once per object and @type, see
 * ext4_tcred_quota_held().
 *
 * Return: credits added
 */
unsigned int ext4_tcred_quota_obj(struct ext4_tcred *tc, const void *key,
				  struct inode *inode, int type)
{
	struct ext4_tcred_obj *to = ext4_tcred_obj(tc, key, inode);

	if (to && (to->eto_flags & EXT4_TCO_QUOTA(type)))
		return 0;
	if (to)
		to->eto_flags |= EXT4_TCO_QUOTA(type);

	return ext4_tcred_blocks(tc, 1);
}

static unsigned int ext4_tcred_quota_ids(struct ext4_tcred *tc,
					 const void *key, struct inode *inode,
					 enum ext4_tcred_qop op)
{
	u32 ids[] = {
		[USRQUOTA] = i_uid_read(inode),
		[GRPQUOTA] = i_gid_read(inode),
		[PRJQUOTA] = from_kprojid(&init_user_ns,
					  EXT4_I(inode)->i_projid),
	};
	unsigned int credits = 0;
	int type;

	if (!ext4_quota_capable(tc->etc_sb))
		return 0;

	for (type = 0; type < ARRAY_SIZE(ids); type++) {
		if (ext4_tcred_quota_held(inode, type, ids[type]))
			credits += ext4_tcred_quota_obj(tc, key, inode, type);
		else
			credits += ext4_tcred_quota(tc, type, ids[type], op);
	}

	return credits;
}

/**
 * ext4_tcred_quota_inode() - declare a change of an inode's quota usage
 * @tc: declaration context
 * @inode: the inode, whose user, group and project ids are charged
 * @op: how much the entries may change
 *
 * An entry that the inode holds is only rewritten, whatever the @op,
 * see ext4_tcred_quota_obj().
 *
 * Return: credits added
 */
unsigned int ext4_tcred_quota_inode(struct ext4_tcred *tc,
				    struct inode *inode,
				    enum ext4_tcred_qop op)
{
	return ext4_tcred_quota_ids(tc, NULL, inode, op);
}
#else
bool ext4_tcred_quota_held(struct inode *inode, int type, u32 id)
{
	return false;
}

unsigned int ext4_tcred_quota_obj(struct ext4_tcred *tc, const void *key,
				  struct inode *inode, int type)
{
	return 0;
}

static unsigned int ext4_tcred_quota_ids(struct ext4_tcred *tc,
					 const void *key, struct inode *inode,
					 enum ext4_tcred_qop op)
{
	return 0;
}

unsigned int ext4_tcred_quota(struct ext4_tcred *tc, int type, u32 id,
			      enum ext4_tcred_qop op)
{
	return 0;
}

unsigned int ext4_tcred_quota_inode(struct ext4_tcred *tc,
				    struct inode *inode,
				    enum ext4_tcred_qop op)
{
	return 0;
}
#endif

/**
 * ext4_tcred_map() - declare a block mapping change of an inode
 * @tc: declaration context
 * @key: object identity, or NULL to use @inode
 * @inode: the inode, or NULL if it is allocated in this handle
 * @nblocks: blocks that may be allocated, 0 if all are mapped already
 * @nextents: number of discontiguous extents of the @nblocks
 * @jblocks: data blocks written through the journal
 *
 * Counts the inode, the journaled data blocks, the extent tree (or
 * indirect) blocks that may be changed or allocated, and the bitmaps
 * and descriptors of the allocated blocks.  The extent tree is taken
 * to be at most one level deeper than it is now when the handle starts
 * (ext4_ext_index_trans_blocks() assumes the full depth), so the caller
 * must keep it from growing further.  The caller also declares the
 * owner's quota for the allocated blocks.
 *
 * Return: credits added
 */
unsigned int ext4_tcred_map(struct ext4_tcred *tc, const void *key,
			    struct inode *inode, unsigned int nblocks,
			    unsigned int nextents, unsigned int jblocks)
{
	struct super_block *sb = tc->etc_sb;
	unsigned int credits, idx, newblocks;

	credits = ext4_tcred_inode(tc, key, inode);
	credits += ext4_tcred_blocks(tc, jblocks);
	if (!nblocks)
		return credits;
	if (!nextents)
		nextents = 1;

	if (inode ? ext4_test_inode_flag(inode, EXT4_INODE_EXTENTS) :
		    ext4_has_feature_extents(sb)) {
		int depth = inode ? ext_depth(inode) : 0;

		depth = min(max(depth, 1) + 1, EXT4_MAX_EXTENT_DEPTH);
		if (nextents == 1) {
			idx = depth * 2;
			newblocks = depth;
		} else {
			idx = depth * 3 * nextents;
			newblocks = depth * 2 * nextents;
		}
	} else {
		/*
		 * N / addr_per_block + 1 indirect, 2 dindirect, 1 tindirect,
		 * for each extent as they may be far apart
		 */
		newblocks = DIV_ROUND_UP(nblocks, EXT4_ADDR_PER_BLOCK(sb)) + 4;
		newblocks *= nextents;
		idx = newblocks;
	}
	credits += ext4_tcred_blocks(tc, idx);
	credits += ext4_tcred_groups(tc, nextents + newblocks, 0,
				     nextents + newblocks);

	return credits;
}

/**
 * ext4_tcred_xattr_set() - declare setting or removing an xattr
 * @tc: declaration context
 * @key: object identity, or NULL to use @inode
 * @inode: the inode, or NULL if it is allocated in this handle
 * @value_len: length of the new value
 * @is_create: no old value is replaced
 *
 * As __ext4_xattr_set_credits(), an xattr change may clone the shared
 * external xattr block: the old block changes its reference count or
 * is freed, and a new block is allocated, each with its bitmap and
 * group descriptor.  The old block of an inode is counted once per
 * handle: after the first change the inode's block is either unchanged
 * or one already in this handle.  The quota of a new block is charged
 * to the inode's owner; for a new inode the caller declares it.  With
 * the ea_inode feature, the value may be stored in a new EA inode, and
 * unless @is_create the old value may be in an EA inode that is freed,
 * as __ext4_xattr_set_credits() assumes.  The references taken on the
 * EA inodes of a shared xattr block when it is cloned are not counted.
 *
 * Return: credits added
 */
unsigned int ext4_tcred_xattr_set(struct ext4_tcred *tc, const void *key,
				  struct inode *inode, size_t value_len,
				  bool is_create)
{
	struct super_block *sb = tc->etc_sb;
	struct ext4_tcred_obj *to = ext4_tcred_obj(tc, key, inode);
	unsigned int credits = ext4_tcred_inode(tc, key, inode);

	if (!to || !(to->eto_flags & EXT4_TCO_XATTR_OLD)) {
		if (to)
			to->eto_flags |= EXT4_TCO_XATTR_OLD;
		credits += ext4_tcred_blocks(tc, 1) +
			   ext4_tcred_groups(tc, 1, 0, 1);
	}
	credits += ext4_tcred_blocks(tc, 1) + ext4_tcred_groups(tc, 1, 0, 1);

	if (inode)
		credits += ext4_tcred_quota_ids(tc, key, inode,
						EXT4_TCRED_QUOTA_UPDATE);
	if (inode && ext4_has_inline_data(inode))
		credits += ext4_tcred_blocks(tc,
				ext4_chunk_trans_extent(inode, 1) + 1);
	if (ext4_has_feature_ea_inode(sb)) {
		/* value blocks and one extent tree block */
		unsigned int blocks = DIV_ROUND_UP(value_len,
						   sb->s_blocksize) + 1;
		struct inode *root = d_inode(sb->s_root);

		/*
		 * Until its quota is moved to @inode, the new EA inode is
		 * charged to the caller's ids and to the project that it
		 * inherits from the root directory.
		 */
		credits += ext4_tcred_quota(tc, USRQUOTA,
				from_kuid(&init_user_ns, current_fsuid()),
				EXT4_TCRED_QUOTA_UPDATE) +
			   ext4_tcred_quota(tc, GRPQUOTA,
				from_kgid(&init_user_ns, current_fsgid()),
				EXT4_TCRED_QUOTA_UPDATE) +
			   ext4_tcred_quota(tc, PRJQUOTA,
				from_kprojid(&init_user_ns,
					     EXT4_I(root)->i_projid),
				EXT4_TCRED_QUOTA_UPDATE);
		credits += ext4_tcred_inode_alloc(tc, NULL) +
			   ext4_tcred_blocks(tc, blocks) +
			   ext4_tcred_groups(tc, blocks, 0, blocks);
		if (!is_create) {
			/* old EA inode and its blocks are freed */
			blocks = (XATTR_SIZE_MAX >> sb->s_blocksize_bits) + 1;
			credits += ext4_tcred_blocks(tc, 1) +
				   ext4_tcred_groups(tc, blocks + 1, 1,
						     blocks + 1);
		}
	}

	return credits;
}

/**
 * ext4_tcred_dir_add() - declare adding a directory entry
 * @tc: declaration context
 * @key: object identity, or NULL to use @dir
 * @dir: the directory, or NULL if it is created in this handle
 *
 * Counts a new directory block with its mapping and, for an htree
 * directory, the split of every index level (old and new index block,
 * bitmap and descriptor, as EXT4_INDEX_EXTRA_TRANS_BLOCKS).
 *
 * Return: credits added
 */
unsigned int ext4_tcred_dir_add(struct ext4_tcred *tc, const void *key,
				struct inode *dir)
{
	unsigned int levels = ext4_dir_htree_level(tc->etc_sb);

	return ext4_tcred_map(tc, key, dir, 1, 1, 1) +
	       ext4_tcred_blocks(tc, 2 * levels) +
	       ext4_tcred_groups(tc, levels, 0, levels);
}

/**
 * ext4_tcred_dir_del() - declare removing a directory entry
 * @tc: declaration context
 * @key: object identity, or NULL to use @dir
 * @dir: the directory
 *
 * Counts the directory inode and the block holding the entry.
 *
 * Return: credits added
 */
unsigned int ext4_tcred_dir_del(struct ext4_tcred *tc, const void *key,
				struct inode *dir)
{
	return ext4_tcred_inode(tc, key, dir) + ext4_tcred_blocks(tc, 1);
}
