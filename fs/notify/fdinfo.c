// SPDX-License-Identifier: GPL-2.0
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/fsnotify_backend.h>
#include <linux/idr.h>
#include <linux/init.h>
#include <linux/inotify.h>
#include <linux/fanotify.h>
#include <linux/kernel.h>
#include <linux/namei.h>
#include <linux/sched.h>
#include <linux/types.h>
#include <linux/seq_file.h>
#include <linux/exportfs.h>

#include "inotify/inotify.h"
#include "fanotify/fanotify.h"
#include "fdinfo.h"
#include "fsnotify.h"
#include "../internal.h"

#if defined(CONFIG_PROC_FS)

#if defined(CONFIG_INOTIFY_USER) || defined(CONFIG_FANOTIFY)

#if defined(CONFIG_EXPORTFS)
static void show_mark_fhandle(struct seq_file *m, struct inode *inode)
{
	DEFINE_FLEX(struct file_handle, f, f_handle, handle_bytes, MAX_HANDLE_SZ);
	int size, ret, i;

	size = f->handle_bytes >> 2;

	if (!super_trylock_shared(inode->i_sb))
		return;

	ret = exportfs_encode_fid(inode, (struct fid *)f->f_handle, &size);
	up_read(&inode->i_sb->s_umount);

	if ((ret == FILEID_INVALID) || (ret < 0))
		return;

	f->handle_type = ret;
	f->handle_bytes = size * sizeof(u32);

	seq_printf(m, "fhandle-bytes:%x fhandle-type:%x f_handle:",
		   f->handle_bytes, f->handle_type);

	for (i = 0; i < f->handle_bytes; i++)
		seq_printf(m, "%02x", (int)f->f_handle[i]);
}
#else
static void show_mark_fhandle(struct seq_file *m, struct inode *inode)
{
}
#endif

/*
 * Drop group->mark_mutex around show_mark_fhandle() and
 * fsnotify_put_inode_ref(): encoding a file handle (e.g. ovl_encode_fh(),
 * ceph_encode_snapfh()) may call dput() on a last unlinked alias, and iput() on
 * an evictable mark's inode may evict the inode; both paths tear down fsnotify
 * marks and take group->mark_mutex.
 *
 * Pin the inode together with fsnotify_sb_watched_objects(sb) via
 * fsnotify_grab_inode_ref() so a concurrent unmount waits in
 * fsnotify_sb_delete() until fsnotify_put_inode_ref() finishes iput().
 */
static void show_fdinfo(struct seq_file *m, struct file *f,
			struct inode *(*show)(struct seq_file *m,
					      struct fsnotify_mark *mark))
{
	struct fsnotify_group *group = f->private_data;
	struct fsnotify_mark cursor = {
		.flags = FSNOTIFY_MARK_FLAG_CURSOR,
	};

	fsnotify_group_lock(group);
	list_add(&cursor.g_list, &group->marks_list);
	while (!list_is_last(&cursor.g_list, &group->marks_list)) {
		struct fsnotify_mark *mark = list_next_entry(&cursor, g_list);
		struct inode *inode;

		list_move(&cursor.g_list, &mark->g_list);
		if (fsnotify_mark_is_cursor(mark))
			continue;

		inode = show(m, mark);
		if (inode) {
			fsnotify_group_unlock(group);
			if (!seq_has_overflowed(m)) {
				show_mark_fhandle(m, inode);
				seq_putc(m, '\n');
			}
			fsnotify_put_inode_ref(inode);
			fsnotify_group_lock(group);
		}
		if (seq_has_overflowed(m))
			break;
	}
	list_del(&cursor.g_list);
	fsnotify_group_unlock(group);
}

#ifdef CONFIG_INOTIFY_USER

static struct inode *inotify_fdinfo(struct seq_file *m,
				    struct fsnotify_mark *mark)
{
	struct inotify_inode_mark *inode_mark;
	struct inode *inode;

	if (mark->connector->type != FSNOTIFY_OBJ_TYPE_INODE)
		return NULL;

	inode_mark = container_of(mark, struct inotify_inode_mark, fsn_mark);
	inode = fsnotify_grab_inode_ref(fsnotify_conn_inode(mark->connector));
	if (inode) {
		seq_printf(m, "inotify wd:%x ino:%llx sdev:%x mask:%x ignored_mask:0 ",
			   inode_mark->wd, inode->i_ino, inode->i_sb->s_dev,
			   inotify_mark_user_mask(mark));
	}
	return inode;
}

void inotify_show_fdinfo(struct seq_file *m, struct file *f)
{
	show_fdinfo(m, f, inotify_fdinfo);
}

#endif /* CONFIG_INOTIFY_USER */

#ifdef CONFIG_FANOTIFY

static struct inode *fanotify_fdinfo(struct seq_file *m,
				     struct fsnotify_mark *mark)
{
	unsigned int mflags = fanotify_mark_user_flags(mark);
	struct inode *inode;

	if (mark->connector->type == FSNOTIFY_OBJ_TYPE_INODE) {
		inode = fsnotify_grab_inode_ref(fsnotify_conn_inode(mark->connector));
		if (!inode)
			return NULL;
		seq_printf(m, "fanotify ino:%llx sdev:%x mflags:%x mask:%x ignored_mask:%x ",
			   inode->i_ino, inode->i_sb->s_dev,
			   mflags, mark->mask, mark->ignore_mask);
		return inode;
	} else if (mark->connector->type == FSNOTIFY_OBJ_TYPE_VFSMOUNT) {
		struct mount *mnt = fsnotify_conn_mount(mark->connector);

		seq_printf(m, "fanotify mnt_id:%x mflags:%x mask:%x ignored_mask:%x\n",
			   mnt->mnt_id, mflags, mark->mask, mark->ignore_mask);
	} else if (mark->connector->type == FSNOTIFY_OBJ_TYPE_SB) {
		struct super_block *sb = fsnotify_conn_sb(mark->connector);

		seq_printf(m, "fanotify sdev:%x mflags:%x mask:%x ignored_mask:%x\n",
			   sb->s_dev, mflags, mark->mask, mark->ignore_mask);
	} else if (mark->connector->type == FSNOTIFY_OBJ_TYPE_MNTNS) {
		struct mnt_namespace *mnt_ns = fsnotify_conn_mntns(mark->connector);

		seq_printf(m, "fanotify mnt_ns:%u mflags:%x mask:%x ignored_mask:%x\n",
			   mnt_ns->ns.inum, mflags, mark->mask, mark->ignore_mask);
	}
	return NULL;
}

void fanotify_show_fdinfo(struct seq_file *m, struct file *f)
{
	struct fsnotify_group *group = f->private_data;

	seq_printf(m, "fanotify flags:%x event-flags:%x\n",
		   group->fanotify_data.flags & FANOTIFY_INIT_FLAGS,
		   group->fanotify_data.f_flags);

	show_fdinfo(m, f, fanotify_fdinfo);
}

#endif /* CONFIG_FANOTIFY */

#endif /* CONFIG_INOTIFY_USER || CONFIG_FANOTIFY */

#endif /* CONFIG_PROC_FS */
