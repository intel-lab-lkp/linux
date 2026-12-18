/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _FS_PIPE_H
#define _FS_PIPE_H

#include <linux/pipe_fs_i.h>

void pipe_double_lock(struct pipe_inode_info *, struct pipe_inode_info *);
void pipe_double_unlock(struct pipe_inode_info *, struct pipe_inode_info *);

#endif /* _FS_PIPE_H */
