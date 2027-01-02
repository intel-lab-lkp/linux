/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * On-disk state store for SMB3 persistent handles on Continuously
 * Available (CA) shares.
 *
 * Author: Yunseong Kim <yunseong.kim@linux.dev>
 */

#ifndef __KSMBD_CA_STORE_H__
#define __KSMBD_CA_STORE_H__

#include <linux/kref.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/path.h>
#include <linux/types.h>

struct dentry;
struct file;
struct ksmbd_file;
struct ksmbd_share_config;
struct ksmbd_user;

/*
 * Per-share directory holding the CA state.  It lives inside the share so
 * that the state travels with the exported data.  Clients must not be
 * able to see or open it.
 *
 * Two journal slots are used as a ping-pong pair: compaction rewrites the
 * inactive slot and only then stamps its header with a higher generation, so
 * a crash at any point leaves at least one complete, older-or-equal slot.
 */
#define KSMBD_CA_DIR			".ksmbd-ca"
#define KSMBD_CA_NR_SLOTS		2

#define KSMBD_CA_HDR_MAGIC		0x4143534bU	/* "KSCA" */
#define KSMBD_CA_REC_MAGIC		0x5243534bU	/* "KSCR" */
#define KSMBD_CA_VERSION		1
#define KSMBD_CA_HDR_SIZE		64
/* Bounds a single record, i.e. the longest share-relative name plus owner. */
#define KSMBD_CA_REC_MAX		(PATH_MAX + 512)
/* Zeroed bytes written after the last record so replay knows where to stop. */
#define KSMBD_CA_TERM_SIZE		8
/* Largest journal slot the server writes or replays. */
#define KSMBD_CA_JNL_MAX		(16U << 20)
/*
 * Persistent handles per CA share.  Together with KSMBD_CA_REC_MAX this
 * bounds the size of a compacted slot to well under half of
 * KSMBD_CA_JNL_MAX, so compaction always makes room for further appends.
 */
#define KSMBD_CA_MAX_LIVE		1024

/*
 * Slot header.  @crc covers the header from @version onwards, so a torn
 * header is detected and the slot is ignored.  The header is always written
 * after the records it describes.
 */
struct ksmbd_ca_hdr {
	__le32	magic;
	__le32	crc;
	__le16	version;
	__le16	hdr_size;
	__le64	generation;
	__le64	nr_records;
	__u8	reserved[36];
} __packed;

/* ksmbd_ca_rec.flags */
#define KSMBD_CA_F_CLOSED		0x00000001 /* tombstone */
#define KSMBD_CA_F_DISCONNECTED		0x00000002 /* awaiting reconnect */
#define KSMBD_CA_F_LEASE		0x00000004
#define KSMBD_CA_F_DIR			0x00000008
#define KSMBD_CA_F_REPLAY_CONSUMED	0x00000010
/*
 * The record carries the opener's identity.  Needed as its own flag because a
 * zero-length owner name is a legitimate identity (a mapped guest account can
 * have one) and must not be confused with "no owner recorded", which would make
 * the handle unreconnectable.
 */
#define KSMBD_CA_F_OWNER		0x00000020
/* The record has a valid oplock_level, i.e. the open had an oplock or lease. */
#define KSMBD_CA_F_OPLOCK		0x00000040
/* fp->attrib_only: the open does not conflict with share modes. */
#define KSMBD_CA_F_ATTRIB_ONLY		0x00000080
/* The file is deleted when its last handle closes. */
#define KSMBD_CA_F_DELETE_ON_CLOSE	0x00000100
#define KSMBD_CA_F_DELETE_PENDING	0x00000200
/* The handle held byte-range locks, which are not journalled. */
#define KSMBD_CA_F_LOCKED		0x00000400
/* fp->implied_write, fp->implied_delete */
#define KSMBD_CA_F_IMPLIED_WRITE	0x00000800
#define KSMBD_CA_F_IMPLIED_DELETE	0x00001000
/* The open was made with an SMB2 POSIX create context; with O_APPEND. */
#define KSMBD_CA_F_POSIX		0x00002000
#define KSMBD_CA_F_POSIX_APPEND		0x00004000
/* app_version_high and app_version_low are valid. */
#define KSMBD_CA_F_APP_VERSION		0x00008000

/*
 * One persistent open.  Records are appended, never updated in place; the
 * last record for a given @persistent_id wins, and a record carrying
 * KSMBD_CA_F_CLOSED retires the id.  @crc covers the record from @len
 * onwards, so a torn append is detected during replay and terminates it.
 */
struct ksmbd_ca_rec {
	__le32	magic;
	__le32	crc;
	__le32	len;			/* whole record, 8-byte aligned */
	__le32	flags;

	__le64	persistent_id;
	__le64	volatile_id;		/* last volatile id, for DH2C/DHnC */

	__u8	create_guid[16];
	__u8	client_guid[16];
	__u8	app_instance_id[16];
	__le64	app_version_high;
	__le64	app_version_low;

	__le32	daccess;
	__le32	saccess;
	__le32	coption;
	__le32	cdoption;
	__le32	file_attributes;
	__le32	create_action;

	__le64	create_time;
	__le64	change_time;
	__le64	itime;
	__le64	allocation_size;

	/* Identifies the inode, so recovery never reattaches another file. */
	__le64	ino;
	__le32	i_generation;

	__le32	durable_timeout;	/* milliseconds */
	__le32	oplock_level;
	__le32	open_flags;		/* O_ACCMODE and O_PATH of the open */
	__le64	expires_at;		/* seconds, CLOCK_REALTIME; 0 = never */

	__le32	lease_state;
	__le32	lease_flags;
	__le64	lease_duration;
	__le16	lease_epoch;
	__le16	lease_version;
	__u8	lease_key[16];
	__u8	parent_lease_key[16];

	__le32	uid;			/* opener's security context */
	__le32	gid;

	__le16	name_len;		/* share-relative path, no NUL */
	__le16	owner_len;		/* account name, no NUL */
	__le32	reserved2;
	__u8	payload[];
} __packed;

/*
 * Per-share journal.  Refcounted because a disconnected persistent handle
 * outlives the tree connect, and therefore the share config, that created it.
 */
struct ksmbd_ca_store {
	struct kref		kref;
	struct list_head	list;
	char			*share_name;
	struct path		root;		/* share root, owns a ref */

	/* Serialises all journal I/O, and the recovery pass. */
	struct mutex		lock;
	struct file		*slot[KSMBD_CA_NR_SLOTS];
	unsigned int		active;
	u64			generation;
	loff_t			tail;		/* append offset in active slot */
	unsigned int		live;		/* records as of last compaction */
	unsigned int		appended;	/* records added since then */
	unsigned int		attempts;	/* appends tried, failed ones too */
	unsigned int		compact_retry;	/* no compaction before this */
	unsigned int		nr_live;	/* persistent handles recorded */
	bool			broken;		/* journal state unknown, no appends */
	bool			ready;		/* journal open and replayed */
};

void ksmbd_ca_store_shutdown(void);

int ksmbd_ca_share_enable(struct ksmbd_share_config *share);
void ksmbd_ca_share_release(struct ksmbd_share_config *share);
bool ksmbd_ca_share_ready(struct ksmbd_share_config *share);
bool ksmbd_ca_name_vetoed(const char *name, size_t len);
bool ksmbd_ca_dentry_vetoed(struct dentry *dentry, struct dentry *root);

struct ksmbd_ca_store *ksmbd_ca_store_get(struct ksmbd_ca_store *cas);
void ksmbd_ca_store_put(struct ksmbd_ca_store *cas);

int ksmbd_ca_record_open(struct ksmbd_ca_store *cas, struct ksmbd_file *fp,
			 const struct ksmbd_user *user);
int ksmbd_ca_record_update(struct ksmbd_file *fp,
			   const struct ksmbd_user *user);
int ksmbd_ca_record_locks(struct ksmbd_file *fp,
			  const struct ksmbd_user *user);
void ksmbd_ca_record_inode(struct ksmbd_file *fp,
			   const struct ksmbd_user *user);
int ksmbd_ca_record_disconnect(struct ksmbd_file *fp);
void ksmbd_ca_record_close(struct ksmbd_file *fp);

#endif /* __KSMBD_CA_STORE_H__ */
