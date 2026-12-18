/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _FS_PIPE_H
#define _FS_PIPE_H

#include <linux/pipe_fs_i.h>
#include <linux/sizes.h>
#include <linux/uaccess.h>
#include <linux/uio.h>

/*
 * The pipe that a task splices through on its own, see splice_private_pipe().
 * No other task sees it. It has no files and no writers and is never locked,
 * claimed or waited on.
 */
static inline bool pipe_is_private(const struct pipe_inode_info *pipe)
{
	return !pipe->files;
}

struct pipe_inode_info *alloc_private_pipe_info(void);
void pipe_double_lock(struct pipe_inode_info *, struct pipe_inode_info *);
void pipe_double_unlock(struct pipe_inode_info *, struct pipe_inode_info *);
unsigned int pipe_fill_slots(const struct pipe_inode_info *pipe);
unsigned int pipe_reserve(struct pipe_inode_info *pipe, unsigned int nr);
void pipe_unreserve(struct pipe_inode_info *pipe, unsigned int nr);
void pipe_end_reserve(struct pipe_inode_info *pipe);
void pipe_set_nospace(struct pipe_inode_info *pipe);
bool __pipe_claimed(struct pipe_inode_info *pipe);

/* Is the tail of @pipe claimed? If so, leave a mark for pipe_unclaim(). */
static inline bool pipe_claimed(struct pipe_inode_info *pipe)
{
	return unlikely(READ_ONCE(pipe->claimed)) && __pipe_claimed(pipe);
}

/*
 * Does @pipe have data that can be taken out? Without the pipe lock that's only
 * a hint.
 */
static inline bool pipe_has_data(struct pipe_inode_info *pipe)
{
	return !pipe_is_empty_lockless(pipe) && !pipe_claimed(pipe);
}

/*
 * A consumer that drops the lock of @pipe only takes what the pipe held when it
 * started to take. It remembers the head at that point as @end and ends there.
 * Head and tail only count up so that is still the same place later. Returns it
 * for @pipe, which is locked, or the tail if another task took what was left
 * while the pipe wasn't locked.
 */
static inline unsigned int pipe_end(const struct pipe_inode_info *pipe,
				    unsigned int end)
{
	/*
	 * READ_ONCE() as a watch queue adds to its pipe without the pipe lock.
	 */
	unsigned int head = READ_ONCE(pipe->head), tail = pipe->tail;

	if (pipe_occupancy(end, tail) > pipe_occupancy(head, tail))
		return tail;
	return end;
}

/*
 * Copy @len bytes of @buf to @to without taking a page fault, for a copy with
 * the pipe locked. Returns how many were copied.
 *
 * copy_page_to_iter_nofault() would check every buffer for hardened usercopy,
 * this never did.
 */
static __always_inline size_t
pipe_buf_copy_nofault(const struct pipe_buffer *buf, size_t len,
		      struct iov_iter *to)
{
	size_t copied;

	pagefault_disable();
	copied = copy_page_to_iter(buf->page, buf->offset, len, to);
	pagefault_enable();
	return copied;
}

/*
 * Copy @len bytes at @from to @to without taking a page fault, for a copy with
 * the pipe locked. Returns how many were copied.
 */
static __always_inline size_t
pipe_copy_to_iter_nofault(const void *from, size_t len, struct iov_iter *to)
{
	size_t copied;

	pagefault_disable();
	copied = copy_to_iter(from, len, to);
	pagefault_enable();
	return copied;
}

void pipe_claim(struct pipe_inode_info *pipe, unsigned int nr);
void pipe_unclaim(struct pipe_inode_info *pipe);
int __must_check pipe_double_wait_unclaimed(struct pipe_inode_info *ipipe,
					    struct pipe_inode_info *opipe);
unsigned int pipe_claim_tail(struct pipe_inode_info *pipe, size_t total,
			     unsigned int head, struct pipe_buffer *bufs);
unsigned int pipe_copy_claimed(struct pipe_inode_info *pipe,
			       struct pipe_buffer *bufs, unsigned int nr,
			       struct iov_iter *to, int *error);
void pipe_wake_writers(struct pipe_inode_info *pipe);

/* The maximum that is copied under one lock hold, on every page size. */
#define PIPE_HOLD_BYTES	SZ_64K
/*
 * The maximum number of buffers that one lock hold walks and that it releases.
 */
#define PIPE_HOLD_BUFS		256
#define PIPE_HOLD_RELEASE	32

#endif /* _FS_PIPE_H */
