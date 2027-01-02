// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * On-disk state store for SMB3 persistent handles on Continuously Available
 * (CA) shares.
 *
 * Author: Yunseong Kim <yunseong.kim@linux.dev>
 *
 * MS-SMB2 requires that a persistent handle survives the loss of the server,
 * not merely the loss of the connection: after the server comes back the
 * client reconnects the handle with a DURABLE_HANDLE_RECONNECT_V2 create
 * context and expects its open to resume.  ksmbd's durable handle state is
 * memory-only, so this file keeps a per-share journal of every persistent
 * open.
 *
 * Layout.  Each CA share gets a <share>/.ksmbd-ca directory containing two
 * journal slots, handles.0 and handles.1.  Exactly one slot is active; the
 * other is the compaction target.  A slot is a 64-byte header followed by
 * variable-length records, appended in order, each covering one persistent
 * open.  The last record for a persistent id wins, and a record carrying
 * KSMBD_CA_F_CLOSED retires that id.
 *
 * Crash safety.  Every record carries a CRC over its own body, and the CRC is
 * seeded with the slot generation.  A torn append therefore fails its CRC and
 * terminates replay at that point, and a leftover record from an earlier
 * generation (in the tail of a reused slot) fails its CRC too, so no stale
 * open can be resurrected.  Records are fsynced before the operation that
 * produced them is reported to the client.  Compaction writes the records into
 * the inactive slot first and stamps its header with generation + 1 only after
 * those records are on stable storage, so a crash mid-compaction simply leaves
 * the old slot as the newest valid one.
 *
 * Recovery.  The first tree connect of a CA share after a server start
 * replays the journal and rebuilds every live open in the detached state a
 * disconnect leaves behind, so that a DH2C reconnect resumes it.
 *
 * Identity.  The state directory and the journal slots are created and opened
 * with the kernel's own credentials, not those of whichever client happened to
 * connect to the share first, and must be owned by root with no group or other
 * access.  Recovery looks files up with the same credentials, and opens them
 * with the identity of the original opener (see ca_open_cred()).
 */

#include <linux/cred.h>
#include <linux/crc32.h>
#include <linux/fs.h>
#include <linux/hash.h>
#include <linux/kref.h>
#include <linux/list.h>
#include <linux/namei.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "glob.h"
#include "ca_store.h"
#include "oplock.h"
#include "vfs.h"
#include "vfs_cache.h"
#include "mgmt/share_config.h"
#include "mgmt/tree_connect.h"
#include "mgmt/user_config.h"
#include "smb_common.h"
#include "smb2pdu.h"

/* Replay keeps live records in a hash keyed by persistent id. */
#define KSMBD_CA_REPLAY_HASH_BITS	10
/* Compact once this many records have piled up since the last compaction. */
#define KSMBD_CA_COMPACT_MIN		64

static LIST_HEAD(ca_store_list);
static DEFINE_MUTEX(ca_store_list_lock);
static atomic_t ca_store_nr = ATOMIC_INIT(0);
static bool ca_store_stopped;

/* One live record during replay; @rec points into the slot image. */
struct ca_live_rec {
	struct list_head	list;
	struct hlist_node	hnode;
	struct ksmbd_ca_rec	*rec;
};

static u32 ca_rec_crc(const struct ksmbd_ca_rec *rec, u32 len, u64 generation)
{
	/*
	 * Seed with the slot generation so a record left over from a previous
	 * generation in the tail of a compacted slot cannot validate.
	 */
	return crc32_le((u32)generation ^ (u32)(generation >> 32),
			&rec->len, len - offsetof(struct ksmbd_ca_rec, len));
}

static u32 ca_hdr_crc(const struct ksmbd_ca_hdr *hdr)
{
	return crc32_le(~0U, &hdr->version,
			sizeof(*hdr) - offsetof(struct ksmbd_ca_hdr, version));
}

static int ca_pwrite(struct file *filp, loff_t pos, const void *buf, size_t len)
{
	ssize_t n;

	n = kernel_write(filp, buf, len, &pos);
	if (n < 0)
		return n;
	if ((size_t)n != len)
		return -EIO;
	return 0;
}

static int ca_pread(struct file *filp, loff_t pos, void *buf, size_t len)
{
	ssize_t n;

	n = kernel_read(filp, buf, len, &pos);
	if (n < 0)
		return n;
	if ((size_t)n != len)
		return -EIO;
	return 0;
}

/*
 * The state directory and the slots must belong to the server.  Anything
 * else means a local user replaced them, and could then feed recovery a
 * forged journal.
 */
static int ca_check_owner(const struct path *path)
{
	struct inode *inode = d_inode(path->dentry);
	vfsuid_t vfsuid = i_uid_into_vfsuid(mnt_idmap(path->mnt), inode);

	if (!vfsuid_eq_kuid(vfsuid, GLOBAL_ROOT_UID) ||
	    (inode->i_mode & 077))
		return -EPERM;
	return 0;
}

/*
 * Create the state directory relative to the share root.  This mirrors
 * ksmbd_vfs_kern_path_create() but takes the share directly, because the
 * store is set up from TREE_CONNECT where work->tcon is not yet published.
 */
static int ca_mkdir(struct ksmbd_share_config *share)
{
	struct path path;
	struct dentry *dent;
	struct qstr last;
	int err;

	CLASS(filename_kernel, filename)(KSMBD_CA_DIR);

	err = vfs_path_parent_lookup(filename, LOOKUP_NO_SYMLINKS |
				     LOOKUP_DIRECTORY | LOOKUP_BENEATH,
				     &path, &last, &share->vfs_path);
	if (err)
		return err;

	err = mnt_want_write(path.mnt);
	if (err) {
		path_put(&path);
		return err;
	}

	dent = start_creating_noperm(path.dentry, &last);
	if (IS_ERR(dent)) {
		err = PTR_ERR(dent);
		mnt_drop_write(path.mnt);
		path_put(&path);
		return err == -EEXIST ? 0 : err;
	}

	dent = vfs_mkdir(mnt_idmap(path.mnt), d_inode(path.dentry), dent,
			 S_IFDIR | 0700, NULL);
	if (IS_ERR(dent))
		err = PTR_ERR(dent);
	else if (d_is_negative(dent))
		err = -ENOENT;

	end_creating_path(&path, dent);
	if (err == -EEXIST)
		err = 0;
	return err;
}

/* Look up the state directory without following any symlink. */
static int ca_dir_lookup(struct ksmbd_share_config *share, struct path *dir)
{
	int err;

	err = vfs_path_lookup(share->vfs_path.dentry, share->vfs_path.mnt,
			      KSMBD_CA_DIR, LOOKUP_NO_SYMLINKS |
			      LOOKUP_DIRECTORY | LOOKUP_BENEATH, dir);
	if (err)
		return err;

	err = ca_check_owner(dir);
	if (err)
		path_put(dir);
	return err;
}

static struct file *ca_slot_open(const struct path *dir, unsigned int idx)
{
	struct file *filp;
	char name[16];
	int err;

	scnprintf(name, sizeof(name), "handles.%u", idx);
	filp = file_open_root(dir, name,
			      O_RDWR | O_CREAT | O_LARGEFILE | O_NOFOLLOW,
			      0600);
	if (IS_ERR(filp))
		return filp;

	err = ca_check_owner(&filp->f_path);
	if (!err && !S_ISREG(file_inode(filp)->i_mode))
		err = -EINVAL;
	if (err) {
		fput(filp);
		return ERR_PTR(err);
	}
	return filp;
}

/* Read a slot header; returns true and fills @hdr when it is valid. */
static bool ca_hdr_load(struct file *filp, struct ksmbd_ca_hdr *hdr)
{
	if (ca_pread(filp, 0, hdr, sizeof(*hdr)))
		return false;
	if (le32_to_cpu(hdr->magic) != KSMBD_CA_HDR_MAGIC)
		return false;
	if (le32_to_cpu(hdr->crc) != ca_hdr_crc(hdr))
		return false;
	if (le16_to_cpu(hdr->version) != KSMBD_CA_VERSION)
		return false;
	if (le16_to_cpu(hdr->hdr_size) != KSMBD_CA_HDR_SIZE)
		return false;
	return true;
}

static int ca_hdr_store(struct file *filp, u64 generation, u64 nr_records)
{
	struct ksmbd_ca_hdr hdr = {};
	int ret;

	BUILD_BUG_ON(sizeof(hdr) != KSMBD_CA_HDR_SIZE);

	hdr.magic = cpu_to_le32(KSMBD_CA_HDR_MAGIC);
	hdr.version = cpu_to_le16(KSMBD_CA_VERSION);
	hdr.hdr_size = cpu_to_le16(KSMBD_CA_HDR_SIZE);
	hdr.generation = cpu_to_le64(generation);
	hdr.nr_records = cpu_to_le64(nr_records);
	hdr.crc = cpu_to_le32(ca_hdr_crc(&hdr));

	ret = ca_pwrite(filp, 0, &hdr, sizeof(hdr));
	if (ret)
		return ret;
	return vfs_fsync(filp, 0);
}

/*
 * Zero the record header at @pos.  A zeroed magic stops replay, which makes
 * the end of the journal explicit instead of relying on a stale tail from an
 * earlier generation failing its CRC.
 */
static int ca_terminate(struct file *filp, loff_t pos)
{
	static const u8 zero[KSMBD_CA_TERM_SIZE];

	return ca_pwrite(filp, pos, zero, sizeof(zero));
}

static void ca_store_free(struct ksmbd_ca_store *cas)
{
	unsigned int i;

	for (i = 0; i < KSMBD_CA_NR_SLOTS; i++)
		if (cas->slot[i])
			fput(cas->slot[i]);
	if (cas->root.dentry)
		path_put(&cas->root);
	kfree(cas->share_name);
	mutex_destroy(&cas->lock);
	kfree(cas);
}

/*
 * Called by kref_put_mutex() with ca_store_list_lock held, and must release it.
 * Unlinking here, under the same lock the lookup below takes, is what makes
 * ca_store_tryget() safe: a lookup either observes a live store, or observes
 * one whose count has already reached zero and rejects it.
 */
static void ca_store_release(struct kref *kref)
{
	struct ksmbd_ca_store *cas =
		container_of(kref, struct ksmbd_ca_store, kref);

	if (!list_empty(&cas->list)) {
		list_del_init(&cas->list);
		atomic_dec(&ca_store_nr);
	}
	mutex_unlock(&ca_store_list_lock);
	ca_store_free(cas);
}

/* Take another reference on a store the caller already holds one on. */
struct ksmbd_ca_store *ksmbd_ca_store_get(struct ksmbd_ca_store *cas)
{
	if (cas)
		kref_get(&cas->kref);
	return cas;
}

static struct ksmbd_ca_store *ca_store_tryget(struct ksmbd_ca_store *cas)
{
	if (cas && kref_get_unless_zero(&cas->kref))
		return cas;
	return NULL;
}

void ksmbd_ca_store_put(struct ksmbd_ca_store *cas)
{
	if (cas)
		kref_put_mutex(&cas->kref, ca_store_release,
			       &ca_store_list_lock);
}

/*
 * Replay the active slot into a list of live records, newest wins.  @image
 * holds the slot contents and outlives the returned list.  On success *@end is
 * the offset just past the last valid record, which is where the next append
 * goes, and *@nr_live the number of entries on @live.
 */
static int ca_replay(struct ksmbd_ca_store *cas, void *image, size_t len,
		     struct list_head *live, unsigned int *nr_live,
		     unsigned int *nr_stale, loff_t *end)
{
	struct hlist_head *hash;
	size_t off = KSMBD_CA_HDR_SIZE;
	int ret = 0;

	*nr_live = 0;
	*nr_stale = 0;

	hash = kvcalloc(1U << KSMBD_CA_REPLAY_HASH_BITS, sizeof(*hash),
			KSMBD_DEFAULT_GFP);
	if (!hash)
		return -ENOMEM;

	while (off + sizeof(struct ksmbd_ca_rec) <= len) {
		struct ksmbd_ca_rec *rec = image + off;
		struct ca_live_rec *cur, *found = NULL;
		u64 id = le64_to_cpu(rec->persistent_id);
		u32 bucket = hash_64(id, KSMBD_CA_REPLAY_HASH_BITS);
		u32 reclen;

		if (le32_to_cpu(rec->magic) != KSMBD_CA_REC_MAGIC)
			break;

		reclen = le32_to_cpu(rec->len);
		if (reclen < sizeof(*rec) || reclen > KSMBD_CA_REC_MAX ||
		    (reclen & 7) || off + reclen > len)
			break;

		if (le32_to_cpu(rec->crc) !=
		    ca_rec_crc(rec, reclen, cas->generation))
			break;

		if ((size_t)le16_to_cpu(rec->name_len) +
		    le16_to_cpu(rec->owner_len) > reclen - sizeof(*rec))
			break;

		off += reclen;

		hlist_for_each_entry(cur, &hash[bucket], hnode) {
			if (le64_to_cpu(cur->rec->persistent_id) == id) {
				found = cur;
				break;
			}
		}

		if (le32_to_cpu(rec->flags) & KSMBD_CA_F_CLOSED) {
			if (found) {
				hlist_del(&found->hnode);
				list_del(&found->list);
				kfree(found);
				(*nr_live)--;
			}
			(*nr_stale)++;
			continue;
		}

		if (found) {
			/* Superseded by this newer record. */
			found->rec = rec;
			(*nr_stale)++;
			continue;
		}

		/*
		 * The server never records more than KSMBD_CA_MAX_LIVE handles,
		 * so a journal with more is not one it wrote.
		 */
		if (*nr_live >= KSMBD_CA_MAX_LIVE) {
			pr_err("CA journal for '%s' has more than %u live records\n",
			       cas->share_name, KSMBD_CA_MAX_LIVE);
			ret = -EFBIG;
			break;
		}

		cur = kzalloc_obj(struct ca_live_rec, KSMBD_DEFAULT_GFP);
		if (!cur) {
			ret = -ENOMEM;
			break;
		}
		cur->rec = rec;
		hlist_add_head(&cur->hnode, &hash[bucket]);
		list_add_tail(&cur->list, live);
		(*nr_live)++;
	}

	kvfree(hash);
	*end = off;
	return ret;
}

static void ca_live_free(struct list_head *live)
{
	struct ca_live_rec *cur, *tmp;

	list_for_each_entry_safe(cur, tmp, live, list) {
		list_del(&cur->list);
		kfree(cur);
	}
}

/*
 * Read the active slot up to @limit and hand back the set of live records,
 * newest wins.  @image must be kvfree()d once the returned list is no longer
 * used, since the records point into it.  Called with cas->lock held.
 */
static int ca_load_live_locked(struct ksmbd_ca_store *cas, loff_t limit,
			       void **image, struct list_head *live,
			       unsigned int *nr_live, unsigned int *nr_stale,
			       loff_t *end)
{
	struct file *filp = cas->slot[cas->active];
	loff_t size;
	void *buf;
	int ret;

	*image = NULL;
	*nr_live = 0;
	*nr_stale = 0;
	*end = KSMBD_CA_HDR_SIZE;

	/*
	 * A failed append can leave bytes past cas->tail until the next
	 * compaction truncates the slot.  Past @limit there is either nothing
	 * the server accepted under this generation, or a record whose append
	 * failed and must not come back.
	 */
	size = min(i_size_read(file_inode(filp)), limit);
	if (size > KSMBD_CA_JNL_MAX) {
		pr_err("CA journal for '%s' is %lld bytes, refusing\n",
		       cas->share_name, size);
		return -EFBIG;
	}
	if (size <= KSMBD_CA_HDR_SIZE)
		return 0;

	buf = kvzalloc(size, KSMBD_DEFAULT_GFP);
	if (!buf)
		return -ENOMEM;

	ret = ca_pread(filp, 0, buf, size);
	if (!ret)
		ret = ca_replay(cas, buf, size, live, nr_live, nr_stale, end);
	if (ret) {
		ca_live_free(live);
		kvfree(buf);
		return ret;
	}

	*image = buf;
	return 0;
}

/*
 * Cut the slot after the terminator at @len.  A slot is reused across
 * generations, and records an earlier generation, or an earlier failed
 * attempt at this one, left further on would otherwise still be in it: with
 * the same generation they pass the CRC check, and only the terminator stands
 * between them and replay.  The slots belong to root, so this runs with the
 * kernel's credentials whoever's request triggered the compaction.
 */
static int ca_truncate(struct file *filp, loff_t len)
{
	const struct cred *saved;
	struct cred *cred;
	int ret;

	if (i_size_read(file_inode(filp)) <= len)
		return 0;

	cred = prepare_kernel_cred(&init_task);
	if (!cred)
		return -ENOMEM;
	saved = override_creds(cred);
	ret = vfs_truncate(&filp->f_path, len);
	revert_creds(saved);
	put_cred(cred);
	return ret;
}

/*
 * Write @live into the inactive slot under a new generation and switch over.
 * Called with cas->lock held.
 */
static int ca_compact_locked(struct ksmbd_ca_store *cas, struct list_head *live)
{
	unsigned int target = cas->active ^ 1;
	struct file *filp = cas->slot[target];
	u64 generation = cas->generation + 1;
	struct ca_live_rec *cur;
	loff_t pos = KSMBD_CA_HDR_SIZE;
	u64 nr = 0;
	int ret;

	list_for_each_entry(cur, live, list) {
		struct ksmbd_ca_rec *rec = cur->rec;
		u32 reclen = le32_to_cpu(rec->len);

		rec->crc = cpu_to_le32(ca_rec_crc(rec, reclen, generation));
		ret = ca_pwrite(filp, pos, rec, reclen);
		if (ret)
			return ret;
		pos += reclen;
		nr++;
	}

	ret = ca_terminate(filp, pos);
	if (!ret)
		ret = ca_truncate(filp, pos + KSMBD_CA_TERM_SIZE);
	if (!ret)
		ret = vfs_fsync(filp, 0);
	if (ret)
		return ret;

	/*
	 * Only now is the new slot complete on stable storage; stamping the
	 * header publishes it.  A crash before this point leaves the old slot
	 * as the newest valid generation.
	 */
	ret = ca_hdr_store(filp, generation, nr);
	if (ret) {
		/*
		 * The header may have been written even though the fsync
		 * failed.  Writeback could still make it the newest valid
		 * slot, and every record appended to the old slot from now on
		 * would be lost after a crash.  Unpublish it.
		 */
		static const struct ksmbd_ca_hdr zero_hdr;

		if (ca_pwrite(filp, 0, &zero_hdr, sizeof(zero_hdr)) ||
		    vfs_fsync(filp, 0)) {
			/*
			 * Which slot a restart picks is now unknown, so
			 * nothing appended from here on can be promised to
			 * survive one.
			 */
			pr_err("CA journal for '%s' is in an unknown state, persistent handles disabled\n",
			       cas->share_name);
			cas->broken = true;
		}
		return ret;
	}

	cas->active = target;
	cas->generation = generation;
	cas->tail = pos;
	cas->live = nr;
	cas->appended = 0;
	cas->compact_retry = 0;
	return 0;
}

/* Fold the journal down to its live records.  Called with cas->lock held. */
static int ca_compact_journal_locked(struct ksmbd_ca_store *cas)
{
	LIST_HEAD(live);
	unsigned int nr_live, stale;
	void *image;
	loff_t end;
	int ret;

	ret = ca_load_live_locked(cas, cas->tail + KSMBD_CA_TERM_SIZE, &image,
				  &live, &nr_live, &stale, &end);
	if (ret)
		return ret;

	/*
	 * Every record up to cas->tail was already fsynced in this generation.
	 * A short replay means on-disk corruption before the tail; compacting
	 * it would silently drop live handles and stamp the partial set as the
	 * new generation.
	 */
	if (end != cas->tail) {
		pr_err("CA journal for '%s' truncated at %lld (expected %lld), refusing compaction\n",
		       cas->share_name, end, cas->tail);
		ret = -EIO;
	} else {
		ret = ca_compact_locked(cas, &live);
	}
	ca_live_free(&live);
	kvfree(image);
	return ret;
}

static int ca_append_locked(struct ksmbd_ca_store *cas,
			    struct ksmbd_ca_rec *rec)
{
	u32 reclen = le32_to_cpu(rec->len);
	struct file *filp;
	int ret;

	if (cas->broken)
		return -EIO;

	BUILD_BUG_ON(KSMBD_CA_MAX_LIVE * KSMBD_CA_REC_MAX >=
		     KSMBD_CA_JNL_MAX / 2);

	/*
	 * Updates and tombstones pile up.  Fold the journal down once they
	 * dominate the live set, or once the slot is half full, which keeps
	 * the cost amortised while bounding both the slot size and the work
	 * replay has to do.  A compacted slot is always under half of
	 * KSMBD_CA_JNL_MAX, so the check below only fails if compaction did.
	 */
	/*
	 * The retry gate counts attempts, not successful appends: once the
	 * slot is full, appends fail and would never open it again.
	 */
	cas->attempts++;
	if (cas->attempts >= cas->compact_retry &&
	    (cas->tail + reclen + KSMBD_CA_TERM_SIZE > KSMBD_CA_JNL_MAX / 2 ||
	     (cas->appended > KSMBD_CA_COMPACT_MIN &&
	      cas->appended > 2 * cas->live))) {
		ret = ca_compact_journal_locked(cas);
		if (ret) {
			pr_warn_ratelimited("CA journal compaction failed for '%s': %d\n",
					    cas->share_name, ret);
			if (cas->broken)
				return -EIO;
			/* Do not reread the whole slot on every append. */
			cas->compact_retry = cas->attempts + KSMBD_CA_COMPACT_MIN;
		}
	}
	if (cas->tail + reclen + KSMBD_CA_TERM_SIZE > KSMBD_CA_JNL_MAX)
		return -ENOSPC;

	filp = cas->slot[cas->active];
	rec->magic = cpu_to_le32(KSMBD_CA_REC_MAGIC);
	rec->crc = cpu_to_le32(ca_rec_crc(rec, reclen, cas->generation));

	/*
	 * ca_rec_build() overallocates by KSMBD_CA_TERM_SIZE zeroed bytes so
	 * the record and the terminator that follows it go out as one write.
	 * A torn write then either leaves a record that fails its CRC, or a
	 * complete record that is already terminated; it can never leave a
	 * valid record whose end is ambiguous.
	 */
	ret = ca_pwrite(filp, cas->tail, rec, reclen + KSMBD_CA_TERM_SIZE);
	if (!ret)
		ret = vfs_fsync(filp, 0);
	if (ret) {
		/*
		 * Part or all of the record may reach the disk anyway, for
		 * example when only the terminator was cut short.  The caller
		 * treats the operation as not journalled, so overwrite the
		 * record header: a later replay must stop here, not believe it.
		 */
		if (!ca_terminate(filp, cas->tail))
			vfs_fsync(filp, 0);
		return ret;
	}

	cas->tail += reclen;
	cas->appended++;
	return 0;
}

/*
 * Build a record for @fp.  Returns a kvmalloc'd record the caller frees.
 * @name is the share-relative path of the open.
 */
static struct ksmbd_ca_rec *ca_rec_build(struct ksmbd_file *fp,
					 const struct ksmbd_user *user,
					 const char *name, u32 flags)
{
	struct ksmbd_ca_rec *rec;
	struct oplock_info *opinfo;
	struct inode *inode;
	size_t name_len, owner_len, reclen;
	char owner[KSMBD_REQ_MAX_ACCOUNT_NAME_SZ] = "";
	unsigned int uid = 0, gid = 0;
	u8 *p;

	name_len = strlen(name);
	if (name_len > PATH_MAX)
		return ERR_PTR(-ENAMETOOLONG);

	/*
	 * An alternate data stream has no path of its own to recover from, so
	 * persistent handles are not granted on streams (see smb2_open()); this
	 * only guards against that changing.
	 */
	if (WARN_ON_ONCE(ksmbd_stream_fd(fp)))
		return ERR_PTR(-EOPNOTSUPP);

	/*
	 * A tombstone only needs the persistent id.  Otherwise the record has
	 * to say who may reconnect the handle next, including after a crash
	 * that happens while it is connected: a connected handle has no stored
	 * owner (ksmbd_reopen_durable_fd() clears it), so the caller passes the
	 * session user.  The name is copied into a fixed buffer rather than
	 * duplicated, because fp->f_lock is a spinlock.
	 */
	if (flags & KSMBD_CA_F_CLOSED) {
		/* nothing */
	} else if (user) {
		strscpy(owner, user->name, sizeof(owner));
		uid = user->uid;
		gid = user->gid;
		flags |= KSMBD_CA_F_OWNER;
	} else {
		spin_lock(&fp->f_lock);
		if (fp->owner.name) {
			strscpy(owner, fp->owner.name, sizeof(owner));
			flags |= KSMBD_CA_F_OWNER;
		}
		uid = fp->owner.uid;
		gid = fp->owner.gid;
		spin_unlock(&fp->f_lock);
	}
	owner_len = strlen(owner);

	reclen = ALIGN(sizeof(*rec) + name_len + owner_len, 8);
	if (reclen > KSMBD_CA_REC_MAX)
		return ERR_PTR(-ENAMETOOLONG);

	/* Trailing zeroes double as the journal terminator; see ca_append_locked(). */
	rec = kvzalloc(reclen + KSMBD_CA_TERM_SIZE, KSMBD_DEFAULT_GFP);
	if (!rec)
		return ERR_PTR(-ENOMEM);

	rec->len = cpu_to_le32(reclen);
	/*
	 * Not fp->persistent_id: the scavenger and the delete-on-close path
	 * clear that before the handle is closed, and the tombstone still has
	 * to name the id it retires.
	 */
	rec->persistent_id = cpu_to_le64(fp->ca_persistent_id);
	if (flags & KSMBD_CA_F_CLOSED) {
		rec->flags = cpu_to_le32(flags);
		return rec;
	}

	/*
	 * A connected handle records its live volatile id; once disconnected
	 * the id has moved to durable_volatile_id, which is what DH2C and
	 * DHnC validate against.
	 */
	rec->volatile_id = cpu_to_le64(has_file_id(fp->volatile_id) ?
				       fp->volatile_id : fp->durable_volatile_id);

	memcpy(rec->create_guid, fp->create_guid, sizeof(rec->create_guid));
	memcpy(rec->client_guid, fp->client_guid, sizeof(rec->client_guid));
	memcpy(rec->app_instance_id, fp->app_instance_id,
	       sizeof(rec->app_instance_id));
	if (fp->app_instance_version_valid) {
		flags |= KSMBD_CA_F_APP_VERSION;
		rec->app_version_high = cpu_to_le64(fp->app_instance_version_high);
		rec->app_version_low = cpu_to_le64(fp->app_instance_version_low);
	}

	rec->daccess = fp->daccess;
	rec->saccess = fp->saccess;
	rec->coption = fp->coption;
	rec->cdoption = fp->cdoption;
	rec->file_attributes = fp->create_file_attributes;
	rec->create_action = fp->create_action;

	rec->create_time = cpu_to_le64(fp->create_time);
	rec->change_time = cpu_to_le64(fp->change_time);
	rec->itime = cpu_to_le64(fp->itime);
	rec->allocation_size = cpu_to_le64(fp->allocation_size);

	inode = file_inode(fp->filp);
	rec->open_flags = cpu_to_le32(fp->filp->f_flags & (O_ACCMODE | O_PATH));
	rec->ino = cpu_to_le64(inode->i_ino);
	rec->i_generation = cpu_to_le32(inode->i_generation);

	rec->durable_timeout = cpu_to_le32(fp->durable_timeout);
	rec->uid = cpu_to_le32(uid);
	rec->gid = cpu_to_le32(gid);

	if (fp->durable_replay_consumed)
		flags |= KSMBD_CA_F_REPLAY_CONSUMED;
	if (S_ISDIR(inode->i_mode))
		flags |= KSMBD_CA_F_DIR;
	if (fp->attrib_only)
		flags |= KSMBD_CA_F_ATTRIB_ONLY;
	if (fp->implied_write)
		flags |= KSMBD_CA_F_IMPLIED_WRITE;
	if (fp->implied_delete)
		flags |= KSMBD_CA_F_IMPLIED_DELETE;
	if (fp->is_posix_ctxt)
		flags |= KSMBD_CA_F_POSIX;
	if (fp->posix_append)
		flags |= KSMBD_CA_F_POSIX_APPEND;
	if (ksmbd_fp_has_locks(fp))
		flags |= KSMBD_CA_F_LOCKED;
	if (fp->coption & FILE_DELETE_ON_CLOSE_LE)
		flags |= KSMBD_CA_F_DELETE_ON_CLOSE;
	/*
	 * Not ksmbd_inode_pending_delete(): it takes ci->m_lock, which
	 * ksmbd_ca_record_inode() already holds, and an rwsem must not be
	 * taken for read twice.
	 */
	if (ksmbd_inode_pending_delete_snapshot(fp))
		flags |= KSMBD_CA_F_DELETE_PENDING;

	/* The oplock or lease the handle holds. */
	opinfo = opinfo_get(fp);
	if (opinfo) {
		flags |= KSMBD_CA_F_OPLOCK;
		rec->oplock_level = cpu_to_le32(opinfo->level);
		if (opinfo->is_lease && opinfo->o_lease) {
			struct lease *lease = opinfo->o_lease;

			flags |= KSMBD_CA_F_LEASE;
			rec->lease_state = lease->state;
			rec->lease_flags = lease->flags;
			rec->lease_duration = lease->duration;
			rec->lease_epoch = cpu_to_le16(lease->epoch);
			rec->lease_version = cpu_to_le16(lease->version);
			memcpy(rec->lease_key, lease->lease_key,
			       sizeof(rec->lease_key));
			memcpy(rec->parent_lease_key, lease->parent_lease_key,
			       sizeof(rec->parent_lease_key));
		}
		opinfo_put(opinfo);
	}

	/*
	 * The deadline is the one the scavenger enforces, so that rewriting
	 * the record of a disconnected handle does not extend it.
	 */
	if (flags & KSMBD_CA_F_DISCONNECTED && fp->durable_timeout) {
		u64 now = get_jiffies_64();
		unsigned int left = 0;

		if (time_after64(fp->durable_scavenger_timeout, now))
			left = jiffies64_to_msecs(fp->durable_scavenger_timeout -
						  now);
		rec->expires_at = cpu_to_le64(ktime_get_real_seconds() +
					      DIV_ROUND_UP(left, MSEC_PER_SEC));
	}

	rec->flags = cpu_to_le32(flags);
	rec->name_len = cpu_to_le16(name_len);
	rec->owner_len = cpu_to_le16(owner_len);

	p = rec->payload;
	memcpy(p, name, name_len);
	p += name_len;
	if (owner_len)
		memcpy(p, owner, owner_len);

	return rec;
}

/*
 * Share-relative path of @fp's open, as stored in the journal and as used to
 * re-open the file during recovery.  The share root itself is "".  Derived
 * from the dentry, relative to the store's root dentry rather than to a path
 * string, so that it is the same through every mount of the directory that
 * shares this store.  It is current as long as every rename of the file is
 * followed by ksmbd_ca_record_inode().
 */
static char *ca_fp_name(struct ksmbd_ca_store *cas, struct ksmbd_file *fp)
{
	struct dentry *dentry, *root = cas->root.dentry;
	char *buf, *abs, *rabs, *name;
	size_t len, root_len;

	if (!fp->filp)
		return ERR_PTR(-EBADF);
	dentry = fp->filp->f_path.dentry;

	/* There is nothing to recover for an unlinked file. */
	if (d_unlinked(dentry))
		return ERR_PTR(-ENOENT);
	if (dentry->d_sb != root->d_sb || !is_subdir(dentry, root))
		return ERR_PTR(-EXDEV);
	if (dentry == root)
		return kstrdup("", KSMBD_DEFAULT_GFP) ?: ERR_PTR(-ENOMEM);

	buf = kmalloc(2 * PATH_MAX, KSMBD_DEFAULT_GFP);
	if (!buf)
		return ERR_PTR(-ENOMEM);

	abs = dentry_path_raw(dentry, buf, PATH_MAX);
	rabs = dentry_path_raw(root, buf + PATH_MAX, PATH_MAX);
	if (IS_ERR(abs) || IS_ERR(rabs)) {
		kfree(buf);
		return ERR_PTR(-ENAMETOOLONG);
	}

	/*
	 * Both paths are from the filesystem root.  A rename between the two
	 * calls can make them disagree; the caller then records nothing.
	 */
	len = strlen(abs);
	root_len = strlen(rabs);
	if (root_len == 1)
		root_len = 0;		/* the root is the filesystem root */
	if (len > root_len + 1 && !strncmp(abs, rabs, root_len) &&
	    abs[root_len] == '/')
		name = kstrdup(abs + root_len + 1, KSMBD_DEFAULT_GFP) ?:
		       ERR_PTR(-ENOMEM);
	else
		name = ERR_PTR(-EXDEV);
	kfree(buf);
	return name;
}

/*
 * Note that a record for @fp is on disk.  Called with cas->lock held, after a
 * successful append.  ca_recorded tells ksmbd_ca_record_inode() that the open
 * record is on disk; ca_locked is what the journal says about byte-range
 * locks; ca_persisted_seq is the highest sample sequence that reached disk.
 */
static void ca_appended(struct ksmbd_file *fp, const struct ksmbd_ca_rec *rec,
			unsigned int seq)
{
	WRITE_ONCE(fp->ca_recorded, true);
	WRITE_ONCE(fp->ca_locked,
		   !!(le32_to_cpu(rec->flags) & KSMBD_CA_F_LOCKED));
	if ((int)(seq - fp->ca_persisted_seq) > 0)
		fp->ca_persisted_seq = seq;
}

/*
 * Journal the current state of @fp.  With @locks_only, only if whether it
 * holds byte-range locks differs from what the journal says: the comparison
 * is made under cas->lock, so it cannot race with another record of @fp that
 * is still being written.
 */
static int __ca_record(struct ksmbd_ca_store *cas, struct ksmbd_file *fp,
		       const struct ksmbd_user *user, u32 flags,
		       bool locks_only)
{
	struct ksmbd_ca_rec *rec;
	unsigned int seq = 0;
	char *name = NULL;
	int ret;

	if (ca_store_stopped)
		return 0;

	/*
	 * Sample the handle and append under one lock, and drop a record that
	 * a racing reconnect or disconnect has already made stale.  The last
	 * record for an id is the one recovery believes, so a disconnect
	 * record must not land after the reconnect that superseded it, nor a
	 * connected one after the disconnect.
	 */
	mutex_lock(&cas->lock);
	if (!(flags & KSMBD_CA_F_CLOSED) &&
	    !(flags & KSMBD_CA_F_DISCONNECTED) != !!READ_ONCE(fp->conn)) {
		ret = 0;
		goto out;
	}

	if (locks_only && ksmbd_fp_has_locks(fp) == fp->ca_locked) {
		ret = 0;
		goto out;
	}

	if (!(flags & KSMBD_CA_F_CLOSED)) {
		/*
		 * The state is sampled from here on; see
		 * ksmbd_ca_record_inode() for what ca_seq orders.
		 */
		seq = atomic_inc_return(&fp->ca_seq);
		name = ca_fp_name(cas, fp);
		if (IS_ERR(name)) {
			ret = PTR_ERR(name);
			goto out;
		}
	}

	rec = ca_rec_build(fp, user, name ? name : "", flags);
	kfree(name);
	if (IS_ERR(rec)) {
		ret = PTR_ERR(rec);
		goto out;
	}

	ret = ca_append_locked(cas, rec);
	if (!ret && !(flags & KSMBD_CA_F_CLOSED))
		ca_appended(fp, rec, seq);
	kvfree(rec);
out:
	/*
	 * Retire the open in the same critical section as its tombstone, so
	 * that ksmbd_ca_record_inode() cannot append a live record after it.
	 */
	if (flags & KSMBD_CA_F_CLOSED)
		WRITE_ONCE(fp->ca_store, NULL);
	mutex_unlock(&cas->lock);
	return ret;
}

static int ca_record(struct ksmbd_ca_store *cas, struct ksmbd_file *fp,
		     const struct ksmbd_user *user, u32 flags)
{
	return __ca_record(cas, fp, user, flags, false);
}

/**
 * ksmbd_ca_record_open() - journal a newly granted persistent handle
 * @cas:	journal of the share the handle is opened on
 * @fp:		the open
 * @user:	session user, who may reconnect the handle
 *
 * On success @fp holds a reference to @cas until ksmbd_ca_record_close().
 * Fails with -ENOSPC when the share already has KSMBD_CA_MAX_LIVE persistent
 * handles; the caller then grants a non-persistent handle instead.
 */
int ksmbd_ca_record_open(struct ksmbd_ca_store *cas, struct ksmbd_file *fp,
			 const struct ksmbd_user *user)
{
	int ret;

	if (!cas)
		return -EINVAL;

	mutex_lock(&cas->lock);
	if (cas->nr_live >= KSMBD_CA_MAX_LIVE) {
		mutex_unlock(&cas->lock);
		return -ENOSPC;
	}
	cas->nr_live++;
	mutex_unlock(&cas->lock);

	/*
	 * Publish the store before the record is written.  A rename through
	 * another open builds a record for this one from now on, but appends
	 * it only once this open's own record is on disk (fp->ca_recorded),
	 * so a failed open record leaves nothing behind.
	 */
	fp->ca_persistent_id = fp->persistent_id;
	WRITE_ONCE(fp->ca_store, ksmbd_ca_store_get(cas));

	ret = ca_record(cas, fp, user, 0);
	if (ret) {
		mutex_lock(&cas->lock);
		cas->nr_live--;
		fp->ca_persistent_id = 0;
		WRITE_ONCE(fp->ca_store, NULL);
		mutex_unlock(&cas->lock);
		ksmbd_ca_store_put(cas);
	}
	return ret;
}

/**
 * ksmbd_ca_record_update() - rewrite the record of a connected handle
 * @fp:		the open
 * @user:	session user, who may reconnect the handle
 *
 * Used after a reconnect, where the handle is live again and its volatile id
 * changed.  A reconnected record has no deadline: if the server dies now, the
 * client gets the full durable timeout to come back, not the remainder of the
 * old one.
 */
int ksmbd_ca_record_update(struct ksmbd_file *fp,
			   const struct ksmbd_user *user)
{
	if (!fp->ca_store)
		return 0;
	return ca_record(fp->ca_store, fp, user, 0);
}

/**
 * ksmbd_ca_record_locks() - journal whether a connected handle holds locks
 * @fp:		the open
 * @user:	session user, who may reconnect the handle
 *
 * Writes a record only if the handle's byte-range lock state differs from
 * the journalled one.
 */
int ksmbd_ca_record_locks(struct ksmbd_file *fp,
			  const struct ksmbd_user *user)
{
	if (!fp->ca_store)
		return 0;
	return __ca_record(fp->ca_store, fp, user, 0, true);
}

/* A record built for an open other than the caller's, waiting to be appended. */
struct ca_pending_rec {
	struct list_head	list;
	struct ksmbd_ca_store	*cas;
	struct ksmbd_file	*fp;	/* compared, not dereferenced, until checked */
	struct ksmbd_ca_rec	*rec;
	unsigned int		seq;	/* fp->ca_seq when the record was built */
};

/**
 * ksmbd_ca_record_inode() - rewrite the records of every persistent open of
 *	a file whose path or delete-pending state changed
 * @fp:		the open the change was made through
 * @user:	session user of @fp
 *
 * Recovery reopens a handle by its journalled path, and restores the
 * file's delete-pending state from it, so every persistent open of the inode
 * needs a new record, not only the one the change was made through.  A
 * rename of an ancestor directory is not tracked; recovery then finds
 * nothing, or another inode, under the old path and drops the handle.
 *
 * The records of the other opens are built under ci->m_lock, which keeps
 * those opens alive, and appended after it is dropped: recovery takes
 * ci->m_lock under cas->lock, so the reverse order is not allowed.  A
 * record is only appended if, under cas->lock, its open is still live (a
 * close clears fp->ca_store in the same critical section as its tombstone),
 * still has the same CreateGuid, has the connection state the record was built
 * for, has its open record on disk (fp->ca_recorded), and no later sample has
 * already reached disk (fp->ca_persisted_seq < pr->seq).  ca_seq is raised
 * before a record's state is sampled, so a persisted record with a later
 * sample saw this change too, while a failed sample leaves ca_persisted_seq
 * unchanged and does not suppress this record.  An open whose open record is
 * not on disk yet is skipped: that record is either sampled after the change,
 * or failed and is rolled back.
 */
void ksmbd_ca_record_inode(struct ksmbd_file *fp,
			   const struct ksmbd_user *user)
{
	struct ksmbd_inode *ci = fp->f_ci;
	struct ca_pending_rec *pr, *tmp;
	struct ksmbd_file *op;
	LIST_HEAD(pending);
	int ret;

	if (ca_store_stopped || !atomic_read(&ca_store_nr))
		return;

	if (READ_ONCE(fp->ca_store)) {
		ret = ca_record(fp->ca_store, fp, user, 0);
		if (ret)
			pr_warn_ratelimited("CA journal update failed for persistent id %llu: %d\n",
					    fp->ca_persistent_id, ret);
	}

	down_read(&ci->m_lock);
	list_for_each_entry(op, &ci->m_fp_list, node) {
		struct ksmbd_ca_store *cas;
		unsigned int seq;
		bool connected;
		char *name;

		/*
		 * An open that is still FP_NEW, a CREATE or a reconnect in
		 * progress, may already have its record on disk; it needs the
		 * new path too.
		 */
		if (op == fp || op->f_state == FP_CLOSED ||
		    !READ_ONCE(op->ca_store))
			continue;

		/*
		 * A close of op clears op->ca_store and then puts its
		 * reference, without ci->m_lock, so the store can be released
		 * at any time.  Its release runs under ca_store_list_lock, and
		 * the pointer is cleared before the put: under that lock, a
		 * non-NULL pointer names a store that is not freed yet.
		 */
		mutex_lock(&ca_store_list_lock);
		cas = ca_store_tryget(READ_ONCE(op->ca_store));
		mutex_unlock(&ca_store_list_lock);
		if (!cas)
			continue;

		/* Before the state is sampled; see the comment above. */
		seq = atomic_inc_return(&op->ca_seq);
		name = ca_fp_name(cas, op);
		if (IS_ERR(name)) {
			ksmbd_ca_store_put(cas);
			continue;
		}
		pr = kzalloc_obj(struct ca_pending_rec, KSMBD_DEFAULT_GFP);
		if (!pr) {
			kfree(name);
			ksmbd_ca_store_put(cas);
			continue;
		}
		/* op->tcon is cleared with op->conn, under ci->m_lock. */
		connected = !!READ_ONCE(op->conn);
		pr->rec = ca_rec_build(op, connected ? op->tcon->user : NULL,
				       name, connected ? 0 :
				       KSMBD_CA_F_DISCONNECTED);
		kfree(name);
		if (IS_ERR(pr->rec)) {
			kfree(pr);
			ksmbd_ca_store_put(cas);
			continue;
		}
		pr->cas = cas;
		pr->fp = op;
		pr->seq = seq;
		list_add_tail(&pr->list, &pending);
	}
	up_read(&ci->m_lock);

	list_for_each_entry_safe(pr, tmp, &pending, list) {
		bool disconnected = le32_to_cpu(pr->rec->flags) &
				    KSMBD_CA_F_DISCONNECTED;

		/*
		 * Once ksmbd_ca_open_live() has found the open, it cannot be
		 * freed while cas->lock is held: its close journals a
		 * tombstone under that lock first.  So its connection state
		 * and ca_seq can be checked, as ca_record() does.
		 */
		mutex_lock(&pr->cas->lock);
		if (ksmbd_ca_open_live(pr->cas, pr->fp,
				       le64_to_cpu(pr->rec->persistent_id)) &&
		    !memcmp(pr->fp->create_guid, pr->rec->create_guid,
			    sizeof(pr->fp->create_guid)) &&
		    disconnected == !READ_ONCE(pr->fp->conn) &&
		    READ_ONCE(pr->fp->ca_recorded) &&
		    (int)(pr->seq - pr->fp->ca_persisted_seq) > 0) {
			u32 rflags = le32_to_cpu(pr->rec->flags);

			/*
			 * A LOCK that finds the lock state equal to the
			 * journal's writes nothing and samples nothing, so
			 * ca_seq does not cover it: the state can have changed
			 * and changed back since the record was built.  Take
			 * it again here, under the lock that LOCK compares
			 * under.
			 */
			if (ksmbd_fp_has_locks(pr->fp))
				rflags |= KSMBD_CA_F_LOCKED;
			else
				rflags &= ~KSMBD_CA_F_LOCKED;
			pr->rec->flags = cpu_to_le32(rflags);

			ret = ca_append_locked(pr->cas, pr->rec);
			if (!ret)
				ca_appended(pr->fp, pr->rec, pr->seq);
			else
				pr_warn_ratelimited("CA journal update failed for persistent id %llu: %d\n",
						    le64_to_cpu(pr->rec->persistent_id),
						    ret);
		}
		mutex_unlock(&pr->cas->lock);
		list_del(&pr->list);
		ksmbd_ca_store_put(pr->cas);
		kvfree(pr->rec);
		kfree(pr);
	}
}

int ksmbd_ca_record_disconnect(struct ksmbd_file *fp)
{
	if (!fp->ca_store)
		return 0;
	return ca_record(fp->ca_store, fp, NULL, KSMBD_CA_F_DISCONNECTED);
}

void ksmbd_ca_record_close(struct ksmbd_file *fp)
{
	struct ksmbd_ca_store *cas = fp->ca_store;
	bool retired = true;
	int ret;

	if (!cas)
		return;

	/*
	 * Module teardown closes every handle in the global table.  Those
	 * opens are exactly the ones a persistent handle is supposed to
	 * survive, so do not tombstone them.
	 */
	if (!ca_store_stopped) {
		ret = ca_record(cas, fp, NULL, KSMBD_CA_F_CLOSED);
		if (ret) {
			pr_warn("CA journal tombstone failed for '%s': %d\n",
				cas->share_name, ret);
			/*
			 * The record stays live on disk, so it keeps its place
			 * in the KSMBD_CA_MAX_LIVE budget: the journal must
			 * never hold more live records than replay accepts.
			 */
			retired = false;
		}
	}

	mutex_lock(&cas->lock);
	if (retired)
		cas->nr_live--;
	WRITE_ONCE(fp->ca_store, NULL);
	mutex_unlock(&cas->lock);

	ksmbd_ca_store_put(cas);
}

/* Per-recovery-pass cache of ksmbd.mountd user lookups, keyed by owner name. */
struct ca_owner_cache {
	struct list_head	list;
	char			*name;
	struct ksmbd_user	*user;
};

static struct ksmbd_user *ca_owner_lookup(struct list_head *owners,
					  const char *owner)
{
	struct ca_owner_cache *ent;
	char *copy;

	list_for_each_entry(ent, owners, list) {
		if (!strcmp(ent->name, owner))
			return ent->user;
	}

	ent = kmalloc_obj(struct ca_owner_cache, KSMBD_DEFAULT_GFP);
	copy = kstrdup(owner, KSMBD_DEFAULT_GFP);
	if (!ent || !copy) {
		kfree(copy);
		kfree(ent);
		return ERR_PTR(-ENOMEM);
	}
	ent->name = copy;
	ent->user = ksmbd_login_user(owner);
	list_add(&ent->list, owners);
	return ent->user;
}

static void ca_owner_cache_free(struct list_head *owners)
{
	struct ca_owner_cache *ent, *tmp;

	list_for_each_entry_safe(ent, tmp, owners, list) {
		list_del(&ent->list);
		if (ent->user)
			ksmbd_free_user(ent->user);
		kfree(ent->name);
		kfree(ent);
	}
}

/*
 * Credentials for a recovered file.  The file's f_cred is what later
 * operations on the handle (SET_INFO, xattrs, fallocate) are checked with,
 * so it has to be the opener's identity, as ksmbd_override_fsids() builds it
 * for a CREATE, not the kernel's.  Supplementary groups are not journalled:
 * look each distinct owner up once per recovery pass through ksmbd.mountd,
 * as a session setup does, and use its current groups if it still has the
 * journalled uid.  Otherwise the file is opened with no supplementary groups.
 */
static struct cred *ca_open_cred(struct ksmbd_share_config *share,
				 const struct ksmbd_ca_rec *rec,
				 const char *owner, struct list_head *owners)
{
	unsigned int uid = le32_to_cpu(rec->uid), gid = le32_to_cpu(rec->gid);
	struct ksmbd_user *user = NULL;
	struct cred *cred;

	if (owner && owner[0]) {
		user = ca_owner_lookup(owners, owner);
		if (IS_ERR(user))
			return NULL;
	}
	if (user && user->uid != uid) {
		ksmbd_debug(SMB, "CA recovery: '%s' now has uid %u, not %u\n",
			    owner, user->uid, uid);
		user = NULL;
	}

	if (share->force_uid != KSMBD_SHARE_INVALID_UID)
		uid = share->force_uid;
	if (share->force_gid != KSMBD_SHARE_INVALID_GID)
		gid = share->force_gid;

	cred = prepare_kernel_cred(&init_task);
	if (!cred)
		return NULL;
	cred->fsuid = make_kuid(&init_user_ns, uid);
	cred->fsgid = make_kgid(&init_user_ns, gid);

	if (user && user->ngroups) {
		struct group_info *gi = groups_alloc(user->ngroups);
		int i;

		if (!gi) {
			abort_creds(cred);
			return NULL;
		}
		for (i = 0; i < user->ngroups; i++)
			gi->gid[i] = make_kgid(&init_user_ns, user->sgid[i]);
		groups_sort(gi);
		set_groups(cred, gi);
		put_group_info(gi);
	}

	if (!uid_eq(cred->fsuid, GLOBAL_ROOT_UID))
		cred->cap_effective = cap_drop_fs_set(cred->cap_effective);
	return cred;
}

/*
 * Reopen the file a record names.  The lookup is confined to the share
 * root and refuses every symlink, so a journal cannot name a path outside
 * the share, and the inode has to be the one that was journalled, so a file
 * that was replaced while the server was down is not reattached.
 */
static struct file *ca_reopen(struct ksmbd_ca_store *cas,
			      struct ksmbd_share_config *share,
			      const struct ksmbd_ca_rec *rec, const char *name,
			      const char *owner, bool is_dir,
			      struct list_head *owners)
{
	struct path path;
	struct inode *inode;
	struct file *filp;
	struct cred *cred;
	int open_flags, err;

	if (!name[0]) {
		path = cas->root;
		path_get(&path);
	} else {
		err = vfs_path_lookup(cas->root.dentry, cas->root.mnt, name,
				      LOOKUP_NO_SYMLINKS | LOOKUP_BENEATH,
				      &path);
		if (err)
			return ERR_PTR(err);
	}

	inode = d_inode(path.dentry);
	if (inode->i_ino != le64_to_cpu(rec->ino) ||
	    inode->i_generation != le32_to_cpu(rec->i_generation) ||
	    !!S_ISDIR(inode->i_mode) != is_dir) {
		path_put(&path);
		return ERR_PTR(-ESTALE);
	}

	/*
	 * Reopen with the access mode the original CREATE had, and
	 * O_NONBLOCK as smb2_create_open_flags() always sets it: a FIFO or a
	 * local lease must not make recovery wait, with cas->lock held.
	 */
	open_flags = le32_to_cpu(rec->open_flags) & (O_ACCMODE | O_PATH);
	open_flags |= O_NONBLOCK;
	if (!(open_flags & O_PATH)) {
		open_flags |= O_LARGEFILE;
		if (is_dir)
			open_flags |= O_DIRECTORY;
		/* Only a CA share has persistent handles; it writes through. */
		if (!is_dir)
			open_flags |= O_SYNC;
		/*
		 * A POSIX append open appends whatever offset a WRITE names,
		 * because smb2_open() opened it with O_APPEND.
		 */
		if (le32_to_cpu(rec->flags) & KSMBD_CA_F_POSIX_APPEND)
			open_flags |= O_APPEND;
	}

	cred = ca_open_cred(share, rec, owner, owners);
	if (!cred) {
		path_put(&path);
		return ERR_PTR(-ENOMEM);
	}
	/* dentry_open() does no permission check; the original CREATE did. */
	filp = dentry_open(&path, open_flags, cred);
	put_cred(cred);
	path_put(&path);
	return filp;
}

/* Rebuild one detached persistent open from @rec. */
static int ca_recover_one(struct ksmbd_ca_store *cas,
			  struct ksmbd_share_config *share,
			  struct ksmbd_ca_rec *rec, struct list_head *owners)
{
	struct ksmbd_durable_recovery r = {};
	struct lease_ctx_info lctx = {};
	struct ksmbd_file *fp;
	struct file *filp;
	char *name, *owner = NULL;
	u32 flags = le32_to_cpu(rec->flags);
	u16 name_len = le16_to_cpu(rec->name_len);
	u16 owner_len = le16_to_cpu(rec->owner_len);
	u64 expires_at = le64_to_cpu(rec->expires_at);
	u64 now = ktime_get_real_seconds();
	int ret;

	/* The durable timeout ran out while the server was down. */
	if (expires_at && expires_at <= now)
		return -ETIMEDOUT;

	/*
	 * Byte-range locks are not journalled.  A handle that held some is
	 * not brought back without them: the client finds the reconnect
	 * refused, instead of a handle that silently lost its locks.
	 */
	if (flags & KSMBD_CA_F_LOCKED)
		return -ENOLCK;

	name = kmemdup_nul(rec->payload, name_len, KSMBD_DEFAULT_GFP);
	if (!name)
		return -ENOMEM;
	/*
	 * Restore the identity whenever the record says it has one, even if the
	 * name is empty: ksmbd_vfs_compare_durable_owner() treats a NULL name
	 * as "unknown owner" and refuses the reconnect outright.
	 */
	if (flags & KSMBD_CA_F_OWNER) {
		owner = kmemdup_nul(rec->payload + name_len, owner_len,
				    KSMBD_DEFAULT_GFP);
		if (!owner) {
			kfree(name);
			return -ENOMEM;
		}
	}

	filp = ca_reopen(cas, share, rec, name, owner,
			 !!(flags & KSMBD_CA_F_DIR), owners);
	if (IS_ERR(filp)) {
		ret = PTR_ERR(filp);
		ksmbd_debug(SMB, "CA recovery: cannot open '%s': %d\n",
			    name, ret);
		goto out;
	}

	/*
	 * The open writes through already (O_SYNC above); passing
	 * FILE_WRITE_THROUGH on would make ksmbd_vfs_set_fadvise() skip the
	 * access pattern hints.
	 */
	if (!(filp->f_mode & FMODE_PATH))
		ksmbd_vfs_set_fadvise(filp, rec->coption & ~FILE_WRITE_THROUGH_LE);

	r.persistent_id = le64_to_cpu(rec->persistent_id);
	r.volatile_id = le64_to_cpu(rec->volatile_id);
	r.daccess = rec->daccess;
	r.saccess = rec->saccess;
	r.coption = rec->coption;
	r.cdoption = rec->cdoption;
	r.create_file_attributes = rec->file_attributes;
	r.create_action = rec->create_action;
	r.create_time = le64_to_cpu(rec->create_time);
	r.change_time = le64_to_cpu(rec->change_time);
	r.itime = le64_to_cpu(rec->itime);
	r.allocation_size = le64_to_cpu(rec->allocation_size);
	r.durable_timeout = le32_to_cpu(rec->durable_timeout);
	/*
	 * A record written while the handle was connected has no deadline, so
	 * the client gets the full durable timeout from now.  Otherwise rearm
	 * the scavenger from the wall-clock deadline that was journalled.
	 */
	/*
	 * Never more than the durable timeout, even if the clock went back
	 * while the server was down.
	 */
	r.remaining_ms = r.durable_timeout;
	if (expires_at && expires_at - now <
	    DIV_ROUND_UP(r.durable_timeout, MSEC_PER_SEC))
		r.remaining_ms = (expires_at - now) * MSEC_PER_SEC;
	memcpy(r.create_guid, rec->create_guid, sizeof(r.create_guid));
	memcpy(r.client_guid, rec->client_guid, sizeof(r.client_guid));
	memcpy(r.app_instance_id, rec->app_instance_id,
	       sizeof(r.app_instance_id));
	r.uid = le32_to_cpu(rec->uid);
	r.gid = le32_to_cpu(rec->gid);
	r.owner_name = owner;
	r.replay_consumed = !!(flags & KSMBD_CA_F_REPLAY_CONSUMED);
	r.attrib_only = !!(flags & KSMBD_CA_F_ATTRIB_ONLY);
	r.implied_write = !!(flags & KSMBD_CA_F_IMPLIED_WRITE);
	r.implied_delete = !!(flags & KSMBD_CA_F_IMPLIED_DELETE);
	r.posix = !!(flags & KSMBD_CA_F_POSIX);
	r.posix_append = !!(flags & KSMBD_CA_F_POSIX_APPEND);
	r.app_version_valid = !!(flags & KSMBD_CA_F_APP_VERSION);
	r.app_version_high = le64_to_cpu(rec->app_version_high);
	r.app_version_low = le64_to_cpu(rec->app_version_low);
	r.delete_on_close = !!(flags & KSMBD_CA_F_DELETE_ON_CLOSE);
	r.delete_pending = !!(flags & KSMBD_CA_F_DELETE_PENDING);
	/*
	 * Oplock and lease breaks are not journalled, so the recorded caching
	 * state can be older than what the client last held, and another
	 * recovered open of the file may hold a conflicting one.  Bring a
	 * handle back with at most read caching, which no other open's state
	 * conflicts with; the reconnect response tells the client what it has.
	 */
	r.has_oplock = !!(flags & KSMBD_CA_F_OPLOCK);
	r.oplock_level = min_t(int, le32_to_cpu(rec->oplock_level),
			       SMB2_OPLOCK_LEVEL_II);
	r.is_lease = !!(flags & KSMBD_CA_F_LEASE);

	if (r.is_lease) {
		memcpy(lctx.lease_key, rec->lease_key, sizeof(lctx.lease_key));
		memcpy(lctx.parent_lease_key, rec->parent_lease_key,
		       sizeof(lctx.parent_lease_key));
		lctx.req_state = rec->lease_state & SMB2_LEASE_READ_CACHING_LE;
		lctx.flags = rec->lease_flags;
		lctx.duration = rec->lease_duration;
		lctx.version = le16_to_cpu(rec->lease_version);
		lctx.epoch = rec->lease_epoch;
		/*
		 * Advance a v2 lease's epoch when recovery reduces its caching
		 * state so the client accepts the downgrade on reconnect.
		 */
		if (lctx.version == 2 && lctx.req_state != rec->lease_state)
			lctx.epoch =
				cpu_to_le16(le16_to_cpu(rec->lease_epoch) + 1);
		lctx.is_dir = !!(flags & KSMBD_CA_F_DIR);
		r.lctx = &lctx;
	}

	fp = ksmbd_recover_durable_fd(filp, cas, share, &r);
	if (IS_ERR(fp)) {
		ret = PTR_ERR(fp);
		fput(filp);
		goto out;
	}
	smb2_load_fattr(share, fp);

	ret = 0;
out:
	kfree(owner);
	kfree(name);
	return ret;
}

/*
 * Errors that mean the record can never be recovered.  Anything else (no
 * memory, the open file limit, an I/O error) may go away, so the record is
 * kept for the next recovery rather than silently losing the client's handle.
 */
static bool ca_recover_error_is_final(int err)
{
	switch (err) {
	case -ETIMEDOUT:	/* the durable timeout ran out */
	case -ENOLCK:		/* it held byte-range locks */
	case -ENOENT:		/* the file is gone */
	case -ENOTDIR:
	case -ESTALE:		/* the path names another file now */
	case -ELOOP:		/* a component was replaced by a symlink */
	case -EXDEV:		/* the path escapes the share */
	case -EINVAL:		/* id outside the CA range */
	case -EEXIST:		/* id already taken */
		return true;
	}
	return false;
}

/*
 * Replay the active slot, then rebuild every live open it describes, then
 * compact so the journal only lists what came back or may still come back.
 *
 * Failures are deliberately asymmetric.  A replay failure means the journal
 * cannot be understood, and is reported so the share refuses to claim CA.
 * Once opens have been rebuilt, however, they hold references to this store,
 * so nothing after that point may tear it down.  A failed compaction only
 * leaves a longer journal behind: appends continue after the last record that
 * replay accepted.
 *
 * Called with cas->lock held.
 */
static int ca_recover_locked(struct ksmbd_ca_store *cas,
			     struct ksmbd_share_config *share)
{
	struct ca_live_rec *cur, *tmp;
	LIST_HEAD(owners);
	LIST_HEAD(live);
	unsigned int nr_live, stale, recovered = 0, kept = 0, dropped = 0;
	void *image;
	loff_t end;
	int ret;

	ret = ca_load_live_locked(cas, KSMBD_CA_JNL_MAX + 1, &image, &live,
				  &nr_live, &stale, &end);
	if (ret)
		return ret;

	cas->tail = end;
	cas->live = nr_live;
	cas->appended = nr_live + stale;

	list_for_each_entry_safe(cur, tmp, &live, list) {
		struct ksmbd_ca_rec *rec = cur->rec;
		u64 id = le64_to_cpu(rec->persistent_id);

		ret = ca_recover_one(cas, share, rec, &owners);
		if (ret && ca_recover_error_is_final(ret)) {
			/* An earlier recovery may have reserved its id. */
			ksmbd_release_ca_persistent_id(id);
			list_del(&cur->list);
			kfree(cur);
			dropped++;
			continue;
		}

		/*
		 * The handle is disconnected now, recovered or not.  If the
		 * record was written while it was connected, give it the
		 * deadline the scavenger was just armed with, so that another
		 * restart does not restart its timeout, and a record that is
		 * never recovered still expires.
		 */
		if (!rec->expires_at && rec->durable_timeout) {
			rec->expires_at = cpu_to_le64(ktime_get_real_seconds() +
				DIV_ROUND_UP(le32_to_cpu(rec->durable_timeout),
					     MSEC_PER_SEC));
			rec->flags |= cpu_to_le32(KSMBD_CA_F_DISCONNECTED);
		}

		if (!ret) {
			recovered++;
			continue;
		}

		/*
		 * Keep the id from being handed to a new open, whose records
		 * would supersede this one.
		 */
		if (ksmbd_reserve_ca_persistent_id(id))
			pr_warn("CA share '%s': cannot reserve persistent id %llu\n",
				cas->share_name, id);
		pr_warn("CA share '%s': keeping persistent id %llu for a later recovery: %d\n",
			cas->share_name, id, ret);
		kept++;
	}

	/*
	 * A kept record has no open to retire it, but still takes up a slot
	 * in the journal; count it so the KSMBD_CA_MAX_LIVE bound holds.
	 */
	cas->nr_live += recovered + kept;

	/*
	 * If the compaction fails, the dropped records stay live in the slot
	 * with no open to retire them.  Count them too, so that the journal
	 * never holds more live records than replay accepts.
	 */
	if (ca_compact_locked(cas, &live)) {
		pr_warn("CA journal compaction failed for '%s'\n",
			cas->share_name);
		cas->nr_live += dropped;
	}

	if (recovered || dropped || kept || stale)
		pr_info("CA share '%s': recovered %u persistent handle(s), kept %u, dropped %u, reclaimed %u stale record(s)\n",
			cas->share_name, recovered, kept, dropped, stale);

	ca_owner_cache_free(&owners);
	ca_live_free(&live);
	kvfree(image);
	cas->ready = true;

	/* Expire the recovered handles that are never reconnected. */
	if (recovered)
		ksmbd_launch_ksmbd_durable_scavenger();
	return 0;
}

/*
 * Open (or create) the journal slots and pick the newest valid one.  Recovery
 * is deliberately *not* done here: it runs later, under cas->lock, once this
 * store is known to be the one published for the share.
 */
static struct ksmbd_ca_store *ca_store_create(struct ksmbd_share_config *share)
{
	struct ksmbd_ca_store *cas;
	struct ksmbd_ca_hdr hdr;
	struct path dir;
	u64 best = 0;
	unsigned int i;
	int ret;

	ret = ca_mkdir(share);
	if (ret) {
		pr_err_ratelimited("cannot create %s in share '%s': %d\n",
				   KSMBD_CA_DIR, share->name, ret);
		return ERR_PTR(ret);
	}

	ret = ca_dir_lookup(share, &dir);
	if (ret) {
		pr_err_ratelimited("%s in share '%s' is not a root-owned private directory: %d\n",
				   KSMBD_CA_DIR, share->name, ret);
		return ERR_PTR(ret);
	}

	cas = kzalloc_obj(struct ksmbd_ca_store, KSMBD_DEFAULT_GFP);
	if (!cas) {
		path_put(&dir);
		return ERR_PTR(-ENOMEM);
	}

	kref_init(&cas->kref);
	INIT_LIST_HEAD(&cas->list);
	mutex_init(&cas->lock);
	cas->tail = KSMBD_CA_HDR_SIZE;
	cas->share_name = kstrdup(share->name, KSMBD_DEFAULT_GFP);
	if (!cas->share_name) {
		ret = -ENOMEM;
		goto err;
	}
	cas->root = share->vfs_path;
	path_get(&cas->root);

	for (i = 0; i < KSMBD_CA_NR_SLOTS; i++) {
		struct file *filp = ca_slot_open(&dir, i);

		if (IS_ERR(filp)) {
			ret = PTR_ERR(filp);
			pr_err_ratelimited("cannot open CA journal slot %u of share '%s': %d\n",
					   i, share->name, ret);
			goto err;
		}
		cas->slot[i] = filp;
	}
	path_put(&dir);

	/* The newest valid header wins; an invalid slot is simply not chosen. */
	for (i = 0; i < KSMBD_CA_NR_SLOTS; i++) {
		if (!ca_hdr_load(cas->slot[i], &hdr))
			continue;
		if (le64_to_cpu(hdr.generation) >= best) {
			best = le64_to_cpu(hdr.generation);
			cas->active = i;
			cas->generation = best;
		}
	}

	if (!best) {
		/*
		 * No valid header.  A slot of just a header is a fresh store
		 * whose first header write did not complete: nothing can have
		 * been appended before that header was on disk.  Anything
		 * beyond the header is a journal that cannot be trusted, nor
		 * silently discarded.
		 */
		for (i = 0; i < KSMBD_CA_NR_SLOTS; i++) {
			if (i_size_read(file_inode(cas->slot[i])) >
			    KSMBD_CA_HDR_SIZE) {
				pr_err("CA journal of share '%s' has no valid header; remove %s to start over\n",
				       share->name, KSMBD_CA_DIR);
				ret = -EUCLEAN;
				goto err_slots;
			}
		}
		cas->active = 0;
		cas->generation = 1;
	}

	return cas;
err:
	path_put(&dir);
err_slots:
	ca_store_free(cas);
	return ERR_PTR(ret);
}

/*
 * Bring the store to a usable state.  Serialised on cas->lock, so a second
 * tree connect racing in blocks here until the first has finished recovering.
 */
static int ca_store_prepare(struct ksmbd_ca_store *cas,
			    struct ksmbd_share_config *share)
{
	int ret = 0;

	mutex_lock(&cas->lock);
	if (!cas->ready) {
		if (cas->generation == 1 &&
		    i_size_read(file_inode(cas->slot[cas->active])) <=
		    KSMBD_CA_HDR_SIZE) {
			/*
			 * Fresh store, or one whose first header write did
			 * not complete: just stamp the first generation.
			 */
			ret = ca_hdr_store(cas->slot[cas->active], 1, 0);
			if (!ret)
				cas->ready = true;
		} else {
			ret = ca_recover_locked(cas, share);
		}
	}
	mutex_unlock(&cas->lock);
	return ret;
}

/*
 * A store belongs to the directory its journal lives in, not to a share
 * name or path string: shares that export one directory, under any name or
 * through any mount of it, must share one store, and a share whose path now
 * names another directory must not keep writing into the old journal.  The
 * store holds a reference on the root dentry, so the pointer is stable.
 * Caller must hold ca_store_list_lock.
 */
static struct ksmbd_ca_store *ca_store_lookup(struct ksmbd_share_config *share)
{
	struct ksmbd_ca_store *cas;

	list_for_each_entry(cas, &ca_store_list, list)
		if (cas->root.dentry == share->vfs_path.dentry)
			return cas;
	return NULL;
}

static int __ca_share_enable(struct ksmbd_share_config *share)
{
	struct ksmbd_ca_store *cas = NULL, *found;
	int ret;

	/*
	 * A share config can be torn down and re-instantiated (on reload, or
	 * when its last tree connect goes away) while persistent handles it
	 * created are still disconnected.  Reuse the existing store in that
	 * case so those handles keep the journal they were recorded in.
	 */
	mutex_lock(&ca_store_list_lock);
	if (share->ca_store) {
		mutex_unlock(&ca_store_list_lock);
		return 0;
	}
	found = ca_store_tryget(ca_store_lookup(share));
	mutex_unlock(&ca_store_list_lock);

	if (!found) {
		cas = ca_store_create(share);
		if (IS_ERR(cas))
			return PTR_ERR(cas);

		/*
		 * The list holds no reference.  A store lives as long as a
		 * share config or a persistent handle uses it, and is
		 * unlinked when the last of them puts it, so that a share's
		 * filesystem is not kept busy once nothing needs its journal.
		 * Being on the list while it lives is what keeps a second
		 * store from opening the same journal files behind the back
		 * of the first: each keeps its own generation counter and
		 * append offset.
		 */
		mutex_lock(&ca_store_list_lock);
		found = ca_store_tryget(ca_store_lookup(share));
		if (!found) {
			list_add(&cas->list, &ca_store_list);
			atomic_inc(&ca_store_nr);
			found = cas;
			cas = NULL;
		}
		mutex_unlock(&ca_store_list_lock);

		/* Lost the race; nothing references our store yet. */
		if (cas)
			ca_store_free(cas);
		cas = NULL;
	}

	/*
	 * Recovery must not hold ca_store_list_lock: it publishes opens that
	 * take a reference on the store, and dropping such a reference takes
	 * that same lock.  Serialising on cas->lock is enough: a second tree
	 * connect that found the same store blocks here until recovery is done.
	 */
	ret = ca_store_prepare(found, share);
	if (ret) {
		ksmbd_ca_store_put(found);
		return ret;
	}

	/*
	 * Two tree connects can get this far concurrently; only one may publish
	 * the store on the share, or the loser's reference would be leaked.
	 */
	mutex_lock(&ca_store_list_lock);
	if (share->ca_store) {
		cas = found;
		found = NULL;
	} else {
		WRITE_ONCE(share->ca_store, found);
	}
	mutex_unlock(&ca_store_list_lock);

	if (cas)
		ksmbd_ca_store_put(cas);
	return 0;
}

/**
 * ksmbd_ca_share_enable() - open the CA journal of a share and recover it
 * @share:	share being tree connected
 *
 * Return: 0 when the share is not a CA share or its journal is ready,
 * otherwise an error, and the share then works as an ordinary one.
 */
int ksmbd_ca_share_enable(struct ksmbd_share_config *share)
{
	const struct cred *saved;
	struct cred *cred;
	int ret;

	if (!test_share_config_flag(share,
				    KSMBD_SHARE_FLAG_CONTINUOUS_AVAILABILITY))
		return 0;
	if (test_share_config_flag(share, KSMBD_SHARE_FLAG_PIPE) ||
	    !share->path || !share->real_path)
		return -EINVAL;
	/*
	 * Refuse CA on a casefolded share root as defense in depth so the
	 * journal never lives in a directory where the VFS resolves Unicode
	 * aliases of .ksmbd-ca.  The flag can only change on an empty
	 * directory, so checking it here is enough.
	 */
	if (IS_CASEFOLDED(d_inode(share->vfs_path.dentry)))
		return -EOPNOTSUPP;
	if (ca_store_stopped)
		return -ESHUTDOWN;
	if (READ_ONCE(share->ca_store))
		return 0;
	ret = READ_ONCE(share->ca_err);
	if (ret)
		return ret;

	/*
	 * Run as the server, not as the user whose tree connect happens to
	 * come first; see the comment at the top of this file.
	 */
	cred = prepare_kernel_cred(&init_task);
	if (!cred)
		return -ENOMEM;
	saved = override_creds(cred);
	ret = __ca_share_enable(share);
	revert_creds(saved);
	put_cred(cred);
	/*
	 * Do not retry a non-transient failure (such as a corrupt journal or
	 * read-only share) in full on every subsequent TREE_CONNECT.
	 */
	if (ret && ret != -ENOMEM && ret != -EMFILE && ret != -ENFILE &&
	    ret != -EAGAIN && ret != -EIO && ret != -ENOSPC &&
	    ret != -EDQUOT && ret != -EINTR && ret != -ERESTARTSYS &&
	    ret != -ESHUTDOWN)
		WRITE_ONCE(share->ca_err, ret);
	return ret;
}

void ksmbd_ca_share_release(struct ksmbd_share_config *share)
{
	struct ksmbd_ca_store *cas = share->ca_store;

	if (!cas)
		return;
	WRITE_ONCE(share->ca_store, NULL);
	ksmbd_ca_store_put(cas);
}

bool ksmbd_ca_share_ready(struct ksmbd_share_config *share)
{
	return share && READ_ONCE(share->ca_store);
}

/**
 * ksmbd_ca_name_vetoed() - does a client path name the CA state directory
 * @name:	share-relative path, '/' separated
 * @len:	length of @name, which need not be NUL-terminated
 *
 * Any component equal to KSMBD_CA_DIR, ignoring case, matches.  The case has
 * to be ignored because a caseless lookup resolves ".KSMBD-CA" to the real
 * directory.  The lookup only matches names of the same length, so
 * comparing bytes case-insensitively covers it.
 */
bool ksmbd_ca_name_vetoed(const char *name, size_t len)
{
	const size_t dir_len = sizeof(KSMBD_CA_DIR) - 1;
	const char *end = name + len, *p = name;

	while (p < end && *p) {
		const char *c;

		while (p < end && *p == '/')
			p++;
		c = p;
		while (p < end && *p && *p != '/')
			p++;
		if ((size_t)(p - c) == dir_len &&
		    !strncasecmp(c, KSMBD_CA_DIR, dir_len))
			return true;
	}
	return false;
}

/**
 * ksmbd_ca_dentry_vetoed() - does a resolved dentry name or lie under the CA
 *	state directory
 * @dentry:	resolved dentry to check
 * @root:	root dentry of the share
 *
 * On a casefolded directory the VFS lookup resolves a Unicode casefold alias
 * such as "." U+212A "smbd-ca" (11 UTF-8 bytes) to the .ksmbd-ca inode, and on
 * a cold dcache lookup keeps the client's 11-byte spelling in d_name.  Walking
 * the resolved dentry up to @root and comparing with d_same_name() catches both
 * cached and cold aliases.  Filesystems without DCACHE_OP_COMPARE cannot form
 * non-ASCII aliases and return early without taking any dentry locks.
 */
bool ksmbd_ca_dentry_vetoed(struct dentry *dentry, struct dentry *root)
{
	static const struct qstr ca_dir = QSTR_INIT(KSMBD_CA_DIR,
						    sizeof(KSMBD_CA_DIR) - 1);
	struct dentry *d;
	bool vetoed = false;

	if (likely(!(dentry->d_flags & DCACHE_OP_COMPARE) &&
		   !(root->d_flags & DCACHE_OP_COMPARE)))
		return false;

	d = dget(dentry);
	while (d && d != root) {
		struct dentry *parent;

		spin_lock(&d->d_lock);
		vetoed = ksmbd_ca_name_vetoed(d->d_name.name, d->d_name.len) ||
			 ((d->d_parent->d_flags & DCACHE_OP_COMPARE) &&
			  d_same_name(d, d->d_parent, &ca_dir));
		spin_unlock(&d->d_lock);
		if (vetoed)
			break;

		parent = dget_parent(d);
		if (parent == d) {
			dput(parent);
			break;
		}
		dput(d);
		d = parent;
	}
	dput(d);
	return vetoed;
}

void ksmbd_ca_store_shutdown(void)
{
	/*
	 * Stop journalling before the global file table is torn down: the
	 * handles closed there are the ones that must survive a restart.
	 * The stores themselves go away with the last of those handles.
	 */
	WRITE_ONCE(ca_store_stopped, true);
}
