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
 */

#include <linux/cred.h>
#include <linux/crc32.h>
#include <linux/fs.h>
#include <linux/hash.h>
#include <linux/kref.h>
#include <linux/list.h>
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

/* Replay keeps live records in a hash keyed by persistent id. */
#define KSMBD_CA_REPLAY_HASH_BITS	10
/* Compact once this many records have piled up since the last compaction. */
#define KSMBD_CA_COMPACT_MIN		64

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
