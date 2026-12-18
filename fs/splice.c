// SPDX-License-Identifier: GPL-2.0-only
/*
 * "splice": joining two ropes together by interweaving their strands.
 *
 * This is the "extended pipe" functionality, where a pipe is used as
 * an arbitrary in-memory buffer. Think of a pipe as a small kernel
 * buffer that you can use to transfer data from one end to the other.
 *
 * The traditional unix read/write is extended with a "splice()" operation
 * that transfers data buffers to or from a pipe buffer.
 *
 * Named by Larry McVoy, original implementation from Linus, extended by
 * Jens to support splicing to files, network, direct splicing, etc and
 * fixing lots of bugs.
 *
 * Copyright (C) 2005-2006 Jens Axboe <axboe@kernel.dk>
 * Copyright (C) 2005-2006 Linus Torvalds <torvalds@osdl.org>
 * Copyright (C) 2006 Ingo Molnar <mingo@elte.hu>
 *
 */
#include <linux/bvec.h>
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/pagemap.h>
#include <linux/splice.h>
#include <linux/memcontrol.h>
#include <linux/mm_inline.h>
#include <linux/swap.h>
#include <linux/writeback.h>
#include <linux/export.h>
#include <linux/syscalls.h>
#include <linux/uio.h>
#include <linux/fsnotify.h>
#include <linux/security.h>
#include <linux/gfp.h>
#include <linux/net.h>
#include <linux/socket.h>
#include <linux/sched/signal.h>

#include "internal.h"
#include "pipe.h"

/*
 * Splice doesn't support FMODE_NOWAIT. Since pipes may set this flag to
 * indicate they support non-blocking reads or writes, we must clear it
 * here if set to avoid blocking other users of this pipe if splice is
 * being done on it.
 */
static noinline void pipe_clear_nowait(struct file *file)
{
	fmode_t fmode = READ_ONCE(file->f_mode);

	do {
		if (!(fmode & FMODE_NOWAIT))
			break;
	} while (!try_cmpxchg(&file->f_mode, &fmode, fmode & ~FMODE_NOWAIT));
}

/*
 * Check whether the contents of buf is OK to access. Since the content
 * is a page cache page, IO may be in flight.
 */
static int page_cache_pipe_buf_confirm(struct pipe_inode_info *pipe,
				       struct pipe_buffer *buf, bool nonblock)
{
	struct folio *folio = page_folio(buf->page);
	int err;

	if (!folio_test_uptodate(folio)) {
		if (nonblock)
			return -EAGAIN;
		folio_lock(folio);

		/*
		 * Folio got truncated/unhashed. This will cause a 0-byte
		 * splice, if this is the first page.
		 */
		if (!folio->mapping) {
			err = -ENODATA;
			goto error;
		}

		/*
		 * Uh oh, read-error from disk.
		 */
		if (!folio_test_uptodate(folio)) {
			err = -EIO;
			goto error;
		}

		/* Folio is ok after all, we are done */
		folio_unlock(folio);
	}

	return 0;
error:
	folio_unlock(folio);
	return err;
}

const struct pipe_buf_operations page_cache_pipe_buf_ops = {
	.confirm	= page_cache_pipe_buf_confirm,
	.release	= generic_pipe_buf_release,
	.get		= generic_pipe_buf_get,
};

static const struct pipe_buf_operations user_page_pipe_buf_ops = {
	.release	= generic_pipe_buf_release,
	.get		= generic_pipe_buf_get,
};

static void wakeup_pipe_readers(struct pipe_inode_info *pipe)
{
	if (wq_has_sleeper(&pipe->rd_wait))
		wake_up_interruptible_poll(&pipe->rd_wait,
					   EPOLLIN | EPOLLRDNORM);
	kill_fasync(&pipe->fasync_readers, SIGIO, POLL_IN);
}

/**
 * splice_to_pipe - fill passed data into a pipe
 * @pipe:	pipe to fill
 * @spd:	data to fill
 *
 * Description:
 *    @spd contains a map of pages and len/offset tuples, along with
 *    the struct pipe_buf_operations associated with these pages. This
 *    function will link that data to the pipe.
 *
 */
ssize_t splice_to_pipe(struct pipe_inode_info *pipe,
		       struct splice_pipe_desc *spd)
{
	unsigned int spd_pages = spd->nr_pages;
	unsigned int tail = pipe->tail;
	unsigned int head = pipe->head;
	ssize_t ret = 0;
	int page_nr = 0;

	if (!spd_pages)
		return 0;

	if (unlikely(!pipe->readers)) {
		send_sig(SIGPIPE, current, 0);
		ret = -EPIPE;
		goto out;
	}

	while (!pipe_full(head, tail, pipe->max_usage)) {
		struct pipe_buffer *buf = pipe_buf(pipe, head);

		buf->page = spd->pages[page_nr];
		buf->offset = spd->partial[page_nr].offset;
		buf->len = spd->partial[page_nr].len;
		buf->private = spd->partial[page_nr].private;
		buf->ops = spd->ops;
		buf->flags = 0;

		head++;
		pipe->head = head;
		page_nr++;
		ret += buf->len;

		if (!--spd->nr_pages)
			break;
	}

	if (!ret)
		ret = -EAGAIN;

out:
	while (page_nr < spd_pages)
		spd->spd_release(spd, page_nr++);

	return ret;
}
EXPORT_SYMBOL_GPL(splice_to_pipe);

ssize_t add_to_pipe(struct pipe_inode_info *pipe, struct pipe_buffer *buf)
{
	unsigned int head = pipe->head;
	unsigned int tail = pipe->tail;
	int ret;

	if (unlikely(!pipe->readers)) {
		send_sig(SIGPIPE, current, 0);
		ret = -EPIPE;
	} else if (pipe_full(head, tail, pipe->max_usage)) {
		ret = -EAGAIN;
	} else {
		*pipe_buf(pipe, head) = *buf;
		pipe->head = head + 1;
		return buf->len;
	}
	pipe_buf_release(pipe, buf);
	return ret;
}
EXPORT_SYMBOL(add_to_pipe);

/*
 * Check if we need to grow the arrays holding pages and partial page
 * descriptions.
 */
int splice_grow_spd(const struct pipe_inode_info *pipe, struct splice_pipe_desc *spd)
{
	unsigned int max_usage = READ_ONCE(pipe->max_usage);

	spd->nr_pages_max = max_usage;
	if (max_usage <= PIPE_DEF_BUFFERS)
		return 0;

	spd->pages = kmalloc_objs(struct page *, max_usage);
	spd->partial = kmalloc_objs(struct partial_page, max_usage);

	if (spd->pages && spd->partial)
		return 0;

	kfree(spd->pages);
	kfree(spd->partial);
	return -ENOMEM;
}

void splice_shrink_spd(struct splice_pipe_desc *spd)
{
	if (spd->nr_pages_max <= PIPE_DEF_BUFFERS)
		return;

	kfree(spd->pages);
	kfree(spd->partial);
}

/**
 * copy_splice_read -  Copy data from a file and splice the copy into a pipe
 * @in: The file to read from
 * @ppos: Pointer to the file position to read from
 * @pipe: The pipe to splice into
 * @len: The amount to splice
 * @flags: The SPLICE_F_* flags
 *
 * This function allocates a bunch of pages sufficient to hold the requested
 * amount of data (but limited by the remaining pipe capacity), passes it to
 * the file's ->read_iter() to read into and then splices the used pages into
 * the pipe.
 *
 * Return: On success, the number of bytes read will be returned and *@ppos
 * will be updated if appropriate; 0 will be returned if there is no more data
 * to be read; -EAGAIN will be returned if the pipe had no space, and some
 * other negative error code will be returned on error.  A short read may occur
 * if the pipe has insufficient space, we reach the end of the data or we hit a
 * hole.
 */
ssize_t copy_splice_read(struct file *in, loff_t *ppos,
			 struct pipe_inode_info *pipe,
			 size_t len, unsigned int flags)
{
	struct iov_iter to;
	struct bio_vec *bv;
	struct kiocb kiocb;
	struct page **pages;
	ssize_t ret;
	size_t used, npages, chunk, remain, keep = 0;
	int i;

	/* Work out how much data we can actually add into the pipe */
	used = pipe_buf_usage(pipe);
	npages = max_t(ssize_t, pipe->max_usage - used, 0);
	len = min_t(size_t, len, npages * PAGE_SIZE);
	npages = DIV_ROUND_UP(len, PAGE_SIZE);

	bv = kzalloc(array_size(npages, sizeof(bv[0])) +
		     array_size(npages, sizeof(struct page *)), GFP_KERNEL);
	if (!bv)
		return -ENOMEM;

	pages = (struct page **)(bv + npages);
	npages = alloc_pages_bulk(GFP_USER, npages, pages);
	if (!npages) {
		kfree(bv);
		return -ENOMEM;
	}

	remain = len = min_t(size_t, len, npages * PAGE_SIZE);

	for (i = 0; i < npages; i++) {
		chunk = min_t(size_t, PAGE_SIZE, remain);
		bv[i].bv_page = pages[i];
		bv[i].bv_offset = 0;
		bv[i].bv_len = chunk;
		remain -= chunk;
	}

	/* Do the I/O */
	iov_iter_bvec(&to, ITER_DEST, bv, npages, len);
	init_sync_kiocb(&kiocb, in);
	kiocb.ki_pos = *ppos;
	ret = in->f_op->read_iter(&kiocb, &to);

	if (ret > 0) {
		keep = DIV_ROUND_UP(ret, PAGE_SIZE);
		*ppos = kiocb.ki_pos;
	}

	/*
	 * Callers of ->splice_read() expect -EAGAIN on "can't put anything in
	 * there", rather than -EFAULT.
	 */
	if (ret == -EFAULT)
		ret = -EAGAIN;

	/* Free any pages that didn't get touched at all. */
	if (keep < npages)
		release_pages(pages + keep, npages - keep);

	/* Push the remaining pages into the pipe. */
	remain = ret;
	for (i = 0; i < keep; i++) {
		struct pipe_buffer *buf = pipe_head_buf(pipe);

		chunk = min_t(size_t, remain, PAGE_SIZE);
		*buf = (struct pipe_buffer) {
			.ops	= &default_pipe_buf_ops,
			.page	= bv[i].bv_page,
			.offset	= 0,
			.len	= chunk,
		};
		pipe->head++;
		remain -= chunk;
	}

	kfree(bv);
	return ret;
}
EXPORT_SYMBOL(copy_splice_read);

const struct pipe_buf_operations default_pipe_buf_ops = {
	.release	= generic_pipe_buf_release,
	.get		= generic_pipe_buf_get,
};
EXPORT_SYMBOL(default_pipe_buf_ops);

static void wakeup_pipe_writers(struct pipe_inode_info *pipe)
{
	if (wq_has_sleeper(&pipe->wr_wait))
		wake_up_interruptible_poll(&pipe->wr_wait,
					   EPOLLOUT | EPOLLWRNORM);
	kill_fasync(&pipe->fasync_writers, SIGIO, POLL_OUT);
}

/* Drop the pipe lock during a splice and do the wakeup that is due. */
static inline void splice_unlock(struct pipe_inode_info *pipe,
				 struct splice_desc *sd)
{
	pipe_unlock(pipe);
	if (sd->need_wakeup) {
		wakeup_pipe_writers(pipe);
		sd->need_wakeup = false;
	}
}

/*
 * Confirm the buffer at the tail of @pipe without the pipe lock as that may
 * wait. @pipe is locked when we are called and the buffer is claimed in the
 * meantime.
 */
static noinline int splice_confirm_tail(struct pipe_inode_info *pipe,
					struct splice_desc *sd)
{
	/* We use a copy as the ring may be resized in the meantime. */
	struct pipe_buffer buf = *pipe_buf(pipe, pipe->tail);
	int ret;

	pipe_claim(pipe, 1);
	splice_unlock(pipe, sd);
	ret = pipe_buf_confirm(pipe, &buf);
	pipe_lock(pipe);
	pipe_unclaim(pipe);
	return ret;
}

/*
 * Take @bytes out of the claimed buffers at the tail of @pipe, which is locked.
 * The last one keeps what @bytes doesn't take of it. Releasing a buffer takes
 * longer than looking at one. So we drop the pipe lock after every
 * PIPE_HOLD_RELEASE buffers and tell the writers about the space. The claim
 * keeps the rest in the meantime. Returns whether the writers still have to be
 * told about space that was made since then.
 */
static __always_inline bool
__pipe_consume_claimed(struct pipe_inode_info *pipe, size_t bytes)
{
	unsigned int tail = pipe->tail, released = 0;
	bool made_space = false;

	while (bytes) {
		struct pipe_buffer *buf = pipe_buf(pipe, tail);

		if (bytes < buf->len) {
			buf->offset += bytes;
			buf->len -= bytes;
			break;
		}
		bytes -= buf->len;
		buf->len = 0;
		pipe_buf_release(pipe, buf);
		pipe->tail = ++tail;
		/* The private pipe of a task isn't locked and has no writers. */
		if (pipe_is_private(pipe))
			continue;
		made_space = true;
		if (++released == PIPE_HOLD_RELEASE && bytes) {
			pipe_unlock(pipe);
			wakeup_pipe_writers(pipe);
			pipe_lock(pipe);
			released = 0;
			made_space = false;
		}
	}
	return made_space;
}

/**
 * pipe_claim_bytes - claim the buffers at the tail that hold @len bytes
 * @pipe: the pipe, locked, its tail not claimed
 * @len: how many bytes
 * @bufs: space for as many buffers as @pipe holds
 *
 * For a consumer that takes @len bytes as a whole or not at all, like a
 * splice() into /dev/fuse. Claim the buffers from the tail that hold @len bytes
 * and copy them to @bufs, the last one cut to what @len takes of it. It only
 * takes what @pipe holds now. One lock hold walks up to PIPE_HOLD_BUFS buffers.
 * What was looked at stays claimed while the pipe lock is dropped in between.
 *
 * Return: how many buffers are claimed, or 0 if @pipe holds less than @len
 * bytes. Nothing is claimed in that case. @pipe is locked.
 */
unsigned int pipe_claim_bytes(struct pipe_inode_info *pipe, size_t len,
			      struct pipe_buffer *bufs)
{
	unsigned int end = pipe->head, tail = pipe->tail, n = 0;

	while (len) {
		struct pipe_buffer *buf;

		if (n && !(n % PIPE_HOLD_BUFS)) {
			pipe_claim(pipe, n);
			pipe_unlock(pipe);
			pipe_lock(pipe);
		}
		if (pipe_empty(end, tail + n)) {
			/* What it looked at is claimed once it got that far. */
			if (n >= PIPE_HOLD_BUFS)
				pipe_unclaim(pipe);
			return 0;
		}
		/* This may be a new ring. A resize keeps head and tail. */
		buf = pipe_buf(pipe, tail + n);
		bufs[n] = *buf;
		bufs[n].len = min_t(size_t, buf->len, len);
		len -= bufs[n++].len;
	}
	pipe_claim(pipe, n);
	return n;
}
EXPORT_SYMBOL_GPL(pipe_claim_bytes);

/**
 * pipe_consume_claimed - take what was used of claimed buffers out of a pipe
 * @pipe: the pipe, not locked
 * @bytes: how many bytes of what pipe_claim_bytes() claimed were used
 *
 * Take @bytes out of the claimed buffers at the tail of @pipe and end the
 * claim. The last buffer keeps what wasn't used of it. One lock hold takes up
 * to PIPE_HOLD_RELEASE buffers out and the writers are told about the space
 * every time.
 */
void pipe_consume_claimed(struct pipe_inode_info *pipe, size_t bytes)
{
	bool made_space;

	pipe_lock(pipe);
	made_space = __pipe_consume_claimed(pipe, bytes);
	pipe_unclaim(pipe);
	pipe_unlock(pipe);
	if (made_space)
		wakeup_pipe_writers(pipe);
}
EXPORT_SYMBOL_GPL(pipe_consume_claimed);

/*
 * Returns the end of what one lock hold feeds. That's PIPE_HOLD_RELEASE buffers
 * from @tail, up to where the splice ends. The private pipe of a task isn't
 * locked and is fed in one go.
 */
static inline unsigned int splice_feed_end(const struct pipe_inode_info *pipe,
					   const struct splice_desc *sd,
					   unsigned int tail)
{
	unsigned int nr = pipe_occupancy(sd->end, tail);

	if (!pipe_is_private(pipe))
		nr = min(nr, PIPE_HOLD_RELEASE);
	return tail + nr;
}

/**
 * splice_from_pipe_feed - feed available data from a pipe to a file
 * @pipe:	pipe to splice from
 * @sd:		information to @actor
 * @actor:	handler that splices the data
 *
 * Description:
 *    This function loops over the pipe and calls @actor to do the
 *    actual moving of a single struct pipe_buffer to the desired
 *    destination.  It returns when there's no more buffers left in
 *    the pipe or if the requested number of bytes (@sd->total_len)
 *    have been copied.  It returns a positive number (one) if the
 *    pipe needs to be filled with more data, zero if the required
 *    number of bytes have been copied and -errno on error.
 *
 *    This, together with splice_from_pipe_{begin,end,next}, may be
 *    used to implement the functionality of __splice_from_pipe() when
 *    locking is required around copying the pipe buffers to the
 *    destination.
 */
static int splice_from_pipe_feed(struct pipe_inode_info *pipe, struct splice_desc *sd,
			  splice_actor *actor)
{
	unsigned int tail = pipe->tail;
	unsigned int head = splice_feed_end(pipe, sd, tail);
	int ret;

	while (!pipe_empty(head, tail)) {
		struct pipe_buffer *buf = pipe_buf(pipe, tail);

		sd->len = buf->len;
		if (sd->len > sd->total_len)
			sd->len = sd->total_len;

		if (unlikely(pipe_buf_try_confirm(pipe, buf))) {
			ret = splice_confirm_tail(pipe, sd);
			if (ret) {
				if (ret == -ENODATA)
					ret = 0;
				return ret;
			}
			/* The ring may be a different one now. */
			buf = pipe_buf(pipe, tail);
		}

		ret = actor(pipe, buf, sd);
		if (ret <= 0)
			return ret;

		buf->offset += ret;
		buf->len -= ret;

		sd->num_spliced += ret;
		sd->len -= ret;
		sd->pos += ret;
		sd->total_len -= ret;

		if (!buf->len) {
			pipe_buf_release(pipe, buf);
			tail++;
			pipe->tail = tail;
			if (!pipe_is_private(pipe))
				sd->need_wakeup = true;
		}

		if (!sd->total_len)
			return 0;
	}

	/*
	 * The splice takes more than one lock hold feeds. Let other tasks at
	 * the pipe before splice_from_pipe_next() looks at it again.
	 */
	if (unlikely(!pipe_empty(sd->end, head))) {
		splice_unlock(pipe, sd);
		pipe_lock(pipe);
	}

	return 1;
}

/* We know we have a pipe buffer, but maybe it's empty? */
static inline bool eat_empty_buffer(struct pipe_inode_info *pipe)
{
	unsigned int tail = pipe->tail;
	struct pipe_buffer *buf = pipe_buf(pipe, tail);

	if (unlikely(!buf->len)) {
		pipe_buf_release(pipe, buf);
		pipe->tail = tail+1;
		return true;
	}

	return false;
}

/**
 * splice_from_pipe_next - wait for some data to splice from
 * @pipe:	pipe to splice from
 * @sd:		information about the splice operation
 *
 * Description:
 *    This function will wait for some data and return a positive
 *    value (one) if pipe buffers are available.  It will return zero
 *    or -errno if no more data needs to be spliced.
 */
static int splice_from_pipe_next(struct pipe_inode_info *pipe, struct splice_desc *sd)
{
	/*
	 * Check for signal early to make process killable when there are
	 * always buffers available
	 */
	if (signal_pending(current))
		return -ERESTARTSYS;

repeat:
	while (!pipe_has_data(pipe)) {
		if (pipe_is_empty(pipe) && !pipe->writers)
			return 0;

		if (sd->num_spliced)
			return 0;

		if (sd->flags & SPLICE_F_NONBLOCK)
			return -EAGAIN;

		if (signal_pending(current))
			return -ERESTARTSYS;

		if (sd->need_wakeup) {
			wakeup_pipe_writers(pipe);
			sd->need_wakeup = false;
		}

		pipe_wait_readable(pipe);
	}

	if (eat_empty_buffer(pipe))
		goto repeat;

	/*
	 * A splice only takes what the pipe held when it started to take, like
	 * it would with the pipe locked for all of it. So it ends at that head.
	 */
	if (!sd->num_spliced)
		sd->end = pipe->head;
	else if (pipe_empty(pipe_end(pipe, sd->end), pipe->tail))
		return 0;

	return 1;
}

/**
 * splice_from_pipe_begin - start splicing from pipe
 * @sd:		information about the splice operation
 *
 * Description:
 *    This function should be called before a loop containing
 *    splice_from_pipe_next() and splice_from_pipe_feed() to
 *    initialize the necessary fields of @sd.
 */
static void splice_from_pipe_begin(struct splice_desc *sd)
{
	sd->num_spliced = 0;
	sd->need_wakeup = false;
}

/**
 * splice_from_pipe_end - finish splicing from pipe
 * @pipe:	pipe to splice from
 * @sd:		information about the splice operation
 *
 * Description:
 *    This function will wake up pipe writers if necessary.  It should
 *    be called after a loop containing splice_from_pipe_next() and
 *    splice_from_pipe_feed().
 */
static void splice_from_pipe_end(struct pipe_inode_info *pipe, struct splice_desc *sd)
{
	if (sd->need_wakeup)
		wakeup_pipe_writers(pipe);
}

/**
 * __splice_from_pipe - splice data from a pipe to given actor
 * @pipe:	pipe to splice from
 * @sd:		information to @actor
 * @actor:	handler that splices the data
 *
 * Description:
 *    This function does little more than loop over the pipe and call
 *    @actor to do the actual moving of a single struct pipe_buffer to
 *    the desired destination. See pipe_to_null or pipe_to_sg.
 *
 */
ssize_t __splice_from_pipe(struct pipe_inode_info *pipe, struct splice_desc *sd,
			   splice_actor *actor)
{
	int ret;

	splice_from_pipe_begin(sd);
	do {
		ret = splice_from_pipe_next(pipe, sd);
		if (ret > 0)
			ret = splice_from_pipe_feed(pipe, sd, actor);
	} while (ret > 0);
	splice_from_pipe_end(pipe, sd);

	return sd->num_spliced ? sd->num_spliced : ret;
}
EXPORT_SYMBOL(__splice_from_pipe);

/**
 * splice_from_pipe - splice data from a pipe to a file
 * @pipe:	pipe to splice from
 * @out:	file to splice to
 * @ppos:	position in @out
 * @len:	how many bytes to splice
 * @flags:	splice modifier flags
 * @actor:	handler that splices the data
 *
 * Description:
 *    See __splice_from_pipe. This function locks the pipe inode,
 *    otherwise it's identical to __splice_from_pipe().
 *
 */
ssize_t splice_from_pipe(struct pipe_inode_info *pipe, struct file *out,
			 loff_t *ppos, size_t len, unsigned int flags,
			 splice_actor *actor)
{
	ssize_t ret;
	struct splice_desc sd = {
		.total_len = len,
		.flags = flags,
		.pos = *ppos,
		.u.file = out,
	};

	pipe_lock(pipe);
	ret = __splice_from_pipe(pipe, &sd, actor);
	pipe_unlock(pipe);

	return ret;
}

/* The buffers at the tail of a pipe that a splice writes out in one go. */
struct splice_batch {
	unsigned int nr;		/* segments */
	unsigned int tail;		/* behind the last buffer */
	size_t len;			/* bytes in the segments */
	bool confirm;			/* @first has to be confirmed */
	struct pipe_buffer first;	/* a copy of the first buffer then */
};

/*
 * Note in @bvec what the buffers at the tail of @pipe hold, for a write of up
 * to @sd->total_len bytes that ends at @sd->end. We take up to @max segments
 * and skip zero-length buffers. A buffer that has to wait to be confirmed can
 * only be the first one. @b has a copy of it for splice_batch_unlock() in that
 * case.
 */
static __always_inline void
splice_batch_fill(struct pipe_inode_info *pipe, const struct splice_desc *sd,
		  struct splice_batch *b, struct bio_vec *bvec,
		  unsigned int max)
{
	unsigned int tail = pipe->tail, n;
	size_t left = sd->total_len;

	b->confirm = false;
	for (n = 0; !pipe_empty(sd->end, tail) && left && n < max; tail++) {
		struct pipe_buffer *buf = pipe_buf(pipe, tail);
		size_t this_len = buf->len;

		/* zero-length bvecs are not supported, skip them */
		if (!this_len)
			continue;
		this_len = min(this_len, left);

		/*
		 * A buffer that has to wait to be confirmed can only be the
		 * first one.
		 */
		if (unlikely(pipe_buf_try_confirm(pipe, buf))) {
			if (n)
				break;
			b->first = *buf;
			b->confirm = true;
		}

		bvec_set_page(&bvec[n], buf->page, this_len, buf->offset);
		left -= this_len;
		n++;
	}
	b->nr = n;
	b->tail = tail;
	b->len = sd->total_len - left;
}

/*
 * Claim the buffers of @b and drop the pipe lock for the write. We do the
 * wakeup that is due for the splice. A first buffer that has to wait to be
 * confirmed is confirmed here. Returns 0 if the batch can be written.
 */
static __always_inline int
splice_batch_unlock(struct pipe_inode_info *pipe, struct splice_desc *sd,
		    struct splice_batch *b)
{
	pipe_claim(pipe, b->tail - pipe->tail);
	splice_unlock(pipe, sd);
	return b->confirm ? pipe_buf_confirm(pipe, &b->first) : 0;
}

/**
 * iter_file_splice_write - splice data from a pipe to a file
 * @pipe:	pipe info
 * @out:	file to write to
 * @ppos:	position in @out
 * @len:	number of bytes to splice
 * @flags:	splice modifier flags
 *
 * Description:
 *    Will either move or copy pages (determined by @flags options) from
 *    the given pipe inode to the given file.
 *    This one is ->write_iter-based.
 *
 */
ssize_t
iter_file_splice_write(struct pipe_inode_info *pipe, struct file *out,
			  loff_t *ppos, size_t len, unsigned int flags)
{
	struct splice_desc sd = {
		.total_len = len,
		.flags = flags,
		.pos = *ppos,
		.u.file = out,
	};
	/* For a pipe of the usual size. The loop below fills it in. */
	struct bio_vec stack[PIPE_DEF_BUFFERS] __uninitialized;
	struct bio_vec *array = stack;
	/* If the pipe grows in the meantime it takes more than one write. */
	unsigned int nbufs = READ_ONCE(pipe->ring_size);
	ssize_t ret;

	if (!out->f_op->write_iter)
		return -EINVAL;

	if (nbufs > ARRAY_SIZE(stack)) {
		/* Only what one lock hold walks. */
		nbufs = min(nbufs, PIPE_HOLD_BUFS);
		array = kmalloc_objs(struct bio_vec, nbufs);
		if (unlikely(!array))
			return -ENOMEM;
	} else {
		nbufs = ARRAY_SIZE(stack);
	}

	pipe_lock(pipe);

	splice_from_pipe_begin(&sd);
	while (sd.total_len) {
		struct splice_batch b __uninitialized;
		struct kiocb kiocb;
		struct iov_iter from;

		ret = splice_from_pipe_next(pipe, &sd);
		if (ret <= 0)
			break;

		/* build the vector */
		splice_batch_fill(pipe, &sd, &b, array, nbufs);
		iov_iter_bvec(&from, ITER_SOURCE, array, b.nr, b.len);
		init_sync_kiocb(&kiocb, out);
		kiocb.ki_pos = sd.pos;

		/*
		 * The write can take a long time so don't keep the pipe locked
		 * for it.
		 */
		ret = splice_batch_unlock(pipe, &sd, &b);
		if (likely(!ret))
			ret = out->f_op->write_iter(&kiocb, &from);
		else if (ret == -ENODATA)
			ret = 0;
		pipe_lock(pipe);

		sd.pos = kiocb.ki_pos;
		if (ret <= 0) {
			pipe_unclaim(pipe);
			break;
		}
		if (unlikely(ret > b.len)) {
			WARN_ONCE(1,
				  "Splice Exceeded! ret=%zd tot=%zu left=%zu\n",
				  ret, sd.total_len, sd.total_len - b.len);
			ret = b.len;
		}

		sd.num_spliced += ret;
		sd.total_len -= ret;
		*ppos = sd.pos;

		/* Take out what was written. A short write leaves the rest. */
		if (__pipe_consume_claimed(pipe, ret))
			sd.need_wakeup = true;
		pipe_unclaim(pipe);
	}
	splice_from_pipe_end(pipe, &sd);

	pipe_unlock(pipe);
	if (array != stack)
		kfree(array);

	if (sd.num_spliced)
		ret = sd.num_spliced;

	return ret;
}

EXPORT_SYMBOL(iter_file_splice_write);

#ifdef CONFIG_NET
/**
 * splice_to_socket - splice data from a pipe to a socket
 * @pipe:	pipe to splice from
 * @out:	socket to write to
 * @ppos:	position in @out
 * @len:	number of bytes to splice
 * @flags:	splice modifier flags
 *
 * Description:
 *    Will send @len bytes from the pipe to a network socket. No data copying
 *    is involved.
 *
 */
ssize_t splice_to_socket(struct pipe_inode_info *pipe, struct file *out,
			 loff_t *ppos, size_t len, unsigned int flags)
{
	struct splice_desc sd = {
		.total_len = len,
		.flags = flags,
	};
	struct socket *sock = sock_from_file(out);
	struct bio_vec bvec[16];
	struct msghdr msg = {};
	ssize_t ret = 0;

	pipe_lock(pipe);

	splice_from_pipe_begin(&sd);
	while (sd.total_len) {
		struct splice_batch b __uninitialized;

		ret = splice_from_pipe_next(pipe, &sd);
		if (ret <= 0)
			break;

		splice_batch_fill(pipe, &sd, &b, bvec, ARRAY_SIZE(bvec));

		msg.msg_flags = MSG_SPLICE_PAGES;
		if (flags & SPLICE_F_MORE)
			msg.msg_flags |= MSG_MORE;
		if (b.len < sd.total_len && pipe_occupancy(sd.end, b.tail) > 0)
			msg.msg_flags |= MSG_MORE;
		if (out->f_flags & O_NONBLOCK)
			msg.msg_flags |= MSG_DONTWAIT;

		iov_iter_bvec(&msg.msg_iter, ITER_SOURCE, bvec, b.nr, b.len);

		/*
		 * The socket can take a long time so don't keep the pipe locked
		 * for it.
		 */
		ret = splice_batch_unlock(pipe, &sd, &b);
		if (likely(!ret))
			ret = sock_sendmsg(sock, &msg);
		else if (ret == -ENODATA)
			ret = 0;
		pipe_lock(pipe);

		if (ret <= 0) {
			pipe_unclaim(pipe);
			break;
		}

		sd.num_spliced += ret;
		sd.total_len -= ret;

		/* Take out what was sent. A short send leaves the rest. */
		if (__pipe_consume_claimed(pipe, ret))
			sd.need_wakeup = true;
		pipe_unclaim(pipe);
	}

	splice_unlock(pipe, &sd);
	return sd.num_spliced ?: ret;
}
#endif

static int warn_unsupported(struct file *file, const char *op)
{
	pr_debug_ratelimited(
		"splice %s not supported for file %pD4 (pid: %d comm: %.20s)\n",
		op, file, current->pid, current->comm);
	return -EINVAL;
}

/*
 * Attempt to initiate a splice from pipe to file.
 */
static ssize_t do_splice_from(struct pipe_inode_info *pipe, struct file *out,
			      loff_t *ppos, size_t len, unsigned int flags)
{
	if (unlikely(!out->f_op->splice_write))
		return warn_unsupported(out, "write");
	return out->f_op->splice_write(pipe, out, ppos, len, flags);
}

/*
 * Indicate to the caller that there was a premature EOF when reading from the
 * source and the caller didn't indicate they would be sending more data after
 * this.
 */
static void do_splice_eof(struct splice_desc *sd)
{
	if (sd->splice_eof)
		sd->splice_eof(sd);
}

/*
 * Callers already called rw_verify_area() on the entire range.
 * No need to call it for sub ranges.
 */
static ssize_t do_splice_read(struct file *in, loff_t *ppos,
			      struct pipe_inode_info *pipe, size_t len,
			      unsigned int flags)
{
	unsigned int p_space;

	if (unlikely(!(in->f_mode & FMODE_READ)))
		return -EBADF;
	if (!len)
		return 0;

	/* Don't try to read more the pipe has space for. */
	p_space = pipe->max_usage - pipe_buf_usage(pipe);
	len = min_t(size_t, len, p_space << PAGE_SHIFT);

	if (unlikely(len > MAX_RW_COUNT))
		len = MAX_RW_COUNT;

	if (unlikely(!in->f_op->splice_read))
		return warn_unsupported(in, "read");
	/*
	 * O_DIRECT and DAX don't deal with the pagecache, so we allocate a
	 * buffer, copy into it and splice that into the pipe.
	 */
	if ((in->f_flags & O_DIRECT) || IS_DAX(in->f_mapping->host))
		return copy_splice_read(in, ppos, pipe, len, flags);
	return in->f_op->splice_read(in, ppos, pipe, len, flags);
}

/**
 * vfs_splice_read - Read data from a file and splice it into a pipe
 * @in:		File to splice from
 * @ppos:	Input file offset
 * @pipe:	Pipe to splice to
 * @len:	Number of bytes to splice
 * @flags:	Splice modifier flags (SPLICE_F_*)
 *
 * Splice the requested amount of data from the input file to the pipe.  This
 * is synchronous.  If other tasks can see @pipe the caller must hold the pipe
 * lock.
 *
 * If successful, it returns the amount of data spliced, 0 if it hit the EOF or
 * a hole and a negative error code otherwise.
 */
ssize_t vfs_splice_read(struct file *in, loff_t *ppos,
			struct pipe_inode_info *pipe, size_t len,
			unsigned int flags)
{
	ssize_t ret;

	ret = rw_verify_area(READ, in, ppos, len);
	if (unlikely(ret < 0))
		return ret;

	return do_splice_read(in, ppos, pipe, len, flags);
}
EXPORT_SYMBOL_GPL(vfs_splice_read);

/*
 * The pipe that is cached in the process for splicing without an explicit
 * pipe. It is allocated on first use and lives as long as the process.
 */
static struct pipe_inode_info *splice_private_pipe(void)
{
	struct pipe_inode_info *pipe = current->splice_pipe;

	if (likely(pipe))
		return pipe;

	pipe = alloc_private_pipe_info();
	if (!pipe)
		return NULL;

	/*
	 * We don't have an immediate reader, but we'll read the stuff
	 * out of the pipe right after the splice_to_pipe(). So set
	 * PIPE_READERS appropriately.
	 */
	pipe->readers = 1;

	current->splice_pipe = pipe;
	return pipe;
}

/* Release whatever an incomplete transfer left in the private pipe. */
static void splice_private_pipe_reset(struct pipe_inode_info *pipe)
{
	unsigned int i;

	for (i = 0; i < pipe->ring_size; i++) {
		struct pipe_buffer *buf = &pipe->bufs[i];

		if (buf->ops)
			pipe_buf_release(pipe, buf);
	}
}

/*
 * This is a special case helper to splice directly between two
 * points, without requiring an explicit pipe. Internally an allocated
 * pipe is cached in the process, and reused during the lifetime of
 * that process.
 */
static ssize_t splice_direct_to_actor(struct file *in, struct splice_desc *sd,
				      splice_direct_actor *actor)
{
	struct pipe_inode_info *pipe;
	ssize_t ret, bytes;
	size_t len;
	int flags, more;

	/*
	 * We require the input to be seekable, as we don't want to randomly
	 * drop data for eg socket -> socket splicing. Use the piped splicing
	 * for that!
	 */
	if (unlikely(!(in->f_mode & FMODE_LSEEK)))
		return -EINVAL;

	/*
	 * neither in nor out is a pipe, setup an internal pipe attached to
	 * 'out' and transfer the wanted data from 'in' to 'out' through that
	 */
	pipe = splice_private_pipe();
	if (unlikely(!pipe))
		return -ENOMEM;

	/*
	 * Do the splice.
	 */
	bytes = 0;
	len = sd->total_len;

	/* Don't block on output, we have to drain the direct pipe. */
	flags = sd->flags;
	sd->flags &= ~SPLICE_F_NONBLOCK;

	/*
	 * We signal MORE until we've read sufficient data to fulfill the
	 * request and we keep signalling it if the caller set it.
	 */
	more = sd->flags & SPLICE_F_MORE;
	sd->flags |= SPLICE_F_MORE;

	WARN_ON_ONCE(!pipe_is_empty(pipe));

	while (len) {
		size_t read_len;
		loff_t pos = sd->pos, prev_pos = pos;

		/* Neither the read nor the actor has to schedule. */
		cond_resched();
		ret = do_splice_read(in, &pos, pipe, len, flags);
		if (unlikely(ret <= 0))
			goto read_failure;

		read_len = ret;
		sd->total_len = read_len;

		/*
		 * If we now have sufficient data to fulfill the request then
		 * we clear SPLICE_F_MORE if it was not set initially.
		 */
		if (read_len >= len && !more)
			sd->flags &= ~SPLICE_F_MORE;

		/*
		 * NOTE: nonblocking mode only applies to the input. We
		 * must not do the output in nonblocking mode as then we
		 * could get stuck data in the internal pipe:
		 */
		ret = actor(pipe, sd);
		if (unlikely(ret <= 0)) {
			sd->pos = prev_pos;
			goto out_release;
		}

		bytes += ret;
		len -= ret;
		sd->pos = pos;

		if (ret < read_len) {
			sd->pos = prev_pos + ret;
			goto out_release;
		}
	}

done:
	pipe->tail = pipe->head = 0;
	file_accessed(in);
	return bytes;

read_failure:
	/*
	 * If the user did *not* set SPLICE_F_MORE *and* we didn't hit that
	 * "use all of len" case that cleared SPLICE_F_MORE, *and* we did a
	 * "->splice_in()" that returned EOF (ie zero) *and* we have sent at
	 * least 1 byte *then* we will also do the ->splice_eof() call.
	 */
	if (ret == 0 && !more && len > 0 && bytes)
		do_splice_eof(sd);
out_release:
	/*
	 * If we did an incomplete transfer we must release
	 * the pipe buffers in question:
	 */
	splice_private_pipe_reset(pipe);

	if (!bytes)
		bytes = ret;

	goto done;
}

/**
 * vfs_splice_to_actor - call an actor on data read from a file
 * @in:		file to read from
 * @pos:	file offset
 * @count:	maximum number of bytes to read
 * @actor:	callback to process a pipe's worth of data
 * @private:	private data passed to @actor
 *
 * Read up to @count worth of data from @in at @pos, and call @actor
 * when the hidden pipe used to buffer the data is full. Ensures the
 * read is allowed using rw_verify_area() and emits fsnotify access
 * events. @in must be seekable (FMODE_LSEEK).
 *
 * Return: The number of bytes spliced, or a negative errno.
 */
ssize_t vfs_splice_to_actor(struct file *in, loff_t pos, size_t count,
			    splice_direct_actor *actor, void *private)
{
	struct splice_desc sd = {
		.total_len	= count,
		.pos		= pos,
		.u.data		= private,
	};
	ssize_t ret;

	ret = rw_verify_area(READ, in, &sd.pos, sd.total_len);
	if (ret < 0)
		return ret;

	ret = splice_direct_to_actor(in, &sd, actor);
	if (ret >= 0)
		fsnotify_access(in);
	return ret;
}
EXPORT_SYMBOL(vfs_splice_to_actor);

static int direct_splice_actor(struct pipe_inode_info *pipe,
			       struct splice_desc *sd)
{
	struct file *file = sd->u.file;
	long ret;

	file_start_write(file);
	ret = do_splice_from(pipe, file, sd->opos, sd->total_len, sd->flags);
	file_end_write(file);
	return ret;
}

static int splice_file_range_actor(struct pipe_inode_info *pipe,
					struct splice_desc *sd)
{
	struct file *file = sd->u.file;

	return do_splice_from(pipe, file, sd->opos, sd->total_len, sd->flags);
}

static void direct_file_splice_eof(struct splice_desc *sd)
{
	struct file *file = sd->u.file;

	if (file->f_op->splice_eof)
		file->f_op->splice_eof(file);
}

static ssize_t do_splice_direct_actor(struct file *in, loff_t *ppos,
				      struct file *out, loff_t *opos,
				      size_t len, unsigned int flags,
				      splice_direct_actor *actor)
{
	struct splice_desc sd = {
		.len		= len,
		.total_len	= len,
		.flags		= flags,
		.pos		= *ppos,
		.u.file		= out,
		.splice_eof	= direct_file_splice_eof,
		.opos		= opos,
	};
	ssize_t ret;

	if (unlikely(!(out->f_mode & FMODE_WRITE)))
		return -EBADF;

	if (unlikely(out->f_flags & O_APPEND))
		return -EINVAL;

	ret = splice_direct_to_actor(in, &sd, actor);
	if (ret > 0)
		*ppos = sd.pos;

	return ret;
}
/**
 * do_splice_direct - splices data directly between two files
 * @in:		file to splice from
 * @ppos:	input file offset
 * @out:	file to splice to
 * @opos:	output file offset
 * @len:	number of bytes to splice
 * @flags:	splice modifier flags
 *
 * Description:
 *    For use by do_sendfile(). splice can easily emulate sendfile, but
 *    doing it in the application would incur an extra system call
 *    (splice in + splice out, as compared to just sendfile()). So this helper
 *    can splice directly through a process-private pipe.
 *
 * Callers already called rw_verify_area() on the entire range.
 */
ssize_t do_splice_direct(struct file *in, loff_t *ppos, struct file *out,
			 loff_t *opos, size_t len, unsigned int flags)
{
	return do_splice_direct_actor(in, ppos, out, opos, len, flags,
				      direct_splice_actor);
}
EXPORT_SYMBOL(do_splice_direct);

/**
 * splice_file_range - splices data between two files for copy_file_range()
 * @in:		file to splice from
 * @ppos:	input file offset
 * @out:	file to splice to
 * @opos:	output file offset
 * @len:	number of bytes to splice
 *
 * Description:
 *    For use by ->copy_file_range() methods.
 *    Like do_splice_direct(), but vfs_copy_file_range() already holds
 *    start_file_write() on @out file.
 *
 * Callers already called rw_verify_area() on the entire range.
 */
ssize_t splice_file_range(struct file *in, loff_t *ppos, struct file *out,
			  loff_t *opos, size_t len)
{
	lockdep_assert(file_write_started(out));

	return do_splice_direct_actor(in, ppos, out, opos,
				      min_t(size_t, len, MAX_RW_COUNT),
				      0, splice_file_range_actor);
}
EXPORT_SYMBOL(splice_file_range);

static int wait_for_space(struct pipe_inode_info *pipe, unsigned flags)
{
	for (;;) {
		if (unlikely(!pipe->readers)) {
			send_sig(SIGPIPE, current, 0);
			return -EPIPE;
		}
		if (!pipe_is_full(pipe))
			return 0;
		if (flags & SPLICE_F_NONBLOCK) {
			pipe_set_nospace(pipe);
			return -EAGAIN;
		}
		if (signal_pending(current))
			return -ERESTARTSYS;
		pipe_wait_writable(pipe);
	}
}

static int splice_pipe_to_pipe(struct pipe_inode_info *ipipe,
			       struct pipe_inode_info *opipe,
			       size_t len, unsigned int flags);

#ifdef CONFIG_NET
/*
 * A socket whose protocol has its own ->splice_read() hands out the fragments
 * of its packets and not pages.
 */
static bool splice_reads_fragments(struct file *in)
{
	struct socket *sock = sock_from_file(in);

	return sock && READ_ONCE(sock->ops)->splice_read;
}
#else
static bool splice_reads_fragments(struct file *in)
{
	return false;
}
#endif

/*
 * Returns how many buffers a read of @len bytes from @in can fill. That's one
 * per page it touches, one more if it doesn't start at a page, and one for the
 * header of a /dev/fuse request. Fragments get all the space like they did with
 * the pipe locked.
 */
static unsigned int splice_read_slots(struct file *in, size_t len)
{
	if (splice_reads_fragments(in))
		return UINT_MAX;

	/* do_splice_read() doesn't read more than this at a time. */
	len = min_t(size_t, len, MAX_RW_COUNT);
	return DIV_ROUND_UP(len + PAGE_SIZE - 1, PAGE_SIZE) + 1;
}

/*
 * Let one read put up to @nr_slots buffers into the private pipe. That's a
 * reservation so it is up to PIPE_HOLD_BUFS. The ring only grows. If it can't
 * grow we don't read with less as /dev/fuse would fail a request that it has
 * taken off its queue.
 */
static int splice_private_pipe_size(struct pipe_inode_info *pipe,
				    unsigned int nr_slots)
{
	if (nr_slots > pipe->ring_size) {
		unsigned int size = roundup_pow_of_two(nr_slots);
		struct pipe_buffer *bufs;

		bufs = kzalloc_objs(*bufs, size, GFP_KERNEL_ACCOUNT | __GFP_NOWARN);
		if (!bufs)
			return -ENOMEM;
		kfree(pipe->bufs);
		pipe->bufs = bufs;
		pipe->ring_size = size;
	}
	pipe->max_usage = nr_slots;
	return 0;
}

/*
 * Move the buffers of the private pipe to @opipe, which is locked and has
 * slots reserved for them. If @opipe is empty and the buffers are in the same
 * slots of a ring of the same size just exchange the rings.
 */
static unsigned int splice_private_to_pipe(struct pipe_inode_info *pipe,
					   struct pipe_inode_info *opipe)
{
	unsigned int head = opipe->head, tail = pipe->tail;
	unsigned int nr = pipe_buf_usage(pipe), i;

	if (WARN_ON_ONCE(pipe_occupancy(head + nr, opipe->tail) >
			 opipe->max_usage))
		return 0;

	if (pipe_is_empty(opipe) && head == tail &&
	    opipe->ring_size == pipe->ring_size) {
		swap(opipe->bufs, pipe->bufs);
	} else {
		for (i = 0; i < nr; i++) {
			struct pipe_buffer *buf = pipe_buf(pipe, tail + i);

			*pipe_buf(opipe, head + i) = *buf;
			buf->ops = NULL;
		}
	}
	pipe->tail = tail + nr;
	opipe->head = head + nr;
	return nr;
}

/*
 * Fill @opipe from @in, which isn't a pipe. We reserve slots, read into the
 * private pipe of the task without the pipe lock and move what was read.
 */
ssize_t splice_file_to_pipe(struct file *in, struct pipe_inode_info *opipe,
			    loff_t *offset, size_t len, unsigned int flags)
{
	struct pipe_inode_info *pipe;
	unsigned int reserved, max_usage, nr;
	ssize_t ret;

	pipe = splice_private_pipe();
	if (unlikely(!pipe))
		return -ENOMEM;
	if (WARN_ON_ONCE(!pipe_is_empty(pipe)))
		return -EINVAL;

	pipe_lock(opipe);
	ret = wait_for_space(opipe, flags);
	if (ret) {
		pipe_unlock(opipe);
		return ret;
	}
	reserved = pipe_reserve(opipe, splice_read_slots(in, len));
	/* Read into the slots that the buffers will have in @opipe. */
	pipe->tail = pipe->head = opipe->head;
	pipe_unlock(opipe);

	max_usage = pipe->max_usage;
	ret = splice_private_pipe_size(pipe, reserved);
	if (!ret)
		ret = do_splice_read(in, offset, pipe, len, flags);
	pipe->max_usage = max_usage;

	/*
	 * Give the slots back and put in what was read no matter what happened.
	 */
	pipe_lock(opipe);
	pipe_unreserve(opipe, reserved);
	nr = splice_private_to_pipe(pipe, opipe);
	/*
	 * It came up short because the space ran out, even if a slot was left
	 * for other tasks.
	 */
	if (nr == reserved && ret > 0 && (size_t)ret < len)
		pipe_set_nospace(opipe);
	pipe_end_reserve(opipe);
	pipe_unlock(opipe);

	/* Nothing stays behind unless the reservation didn't hold. */
	if (unlikely(!pipe_is_empty(pipe)))
		splice_private_pipe_reset(pipe);
	pipe->tail = pipe->head = 0;

	if (nr)
		wakeup_pipe_readers(opipe);
	return ret;
}

/*
 * Determine where to splice to/from.
 */
ssize_t do_splice(struct file *in, loff_t *off_in, struct file *out,
		  loff_t *off_out, size_t len, unsigned int flags)
{
	struct pipe_inode_info *ipipe;
	struct pipe_inode_info *opipe;
	loff_t offset;
	ssize_t ret;

	if (unlikely(!(in->f_mode & FMODE_READ) ||
		     !(out->f_mode & FMODE_WRITE)))
		return -EBADF;

	ipipe = get_pipe_info(in, true);
	opipe = get_pipe_info(out, true);

	if (ipipe && opipe) {
		if (off_in || off_out)
			return -ESPIPE;

		/* Splicing to self would be fun, but... */
		if (ipipe == opipe)
			return -EINVAL;

		if ((in->f_flags | out->f_flags) & O_NONBLOCK)
			flags |= SPLICE_F_NONBLOCK;

		ret = splice_pipe_to_pipe(ipipe, opipe, len, flags);
	} else if (ipipe) {
		if (off_in)
			return -ESPIPE;
		if (off_out) {
			if (!(out->f_mode & FMODE_PWRITE))
				return -EINVAL;
			offset = *off_out;
		} else {
			offset = out->f_pos;
		}

		if (unlikely(out->f_flags & O_APPEND))
			return -EINVAL;

		ret = rw_verify_area(WRITE, out, &offset, len);
		if (unlikely(ret < 0))
			return ret;

		if (in->f_flags & O_NONBLOCK)
			flags |= SPLICE_F_NONBLOCK;

		file_start_write(out);
		ret = do_splice_from(ipipe, out, &offset, len, flags);
		file_end_write(out);

		if (off_out)
			*off_out = offset;
		else if (ret >= 0)
			out->f_pos = offset;
	} else if (opipe) {
		if (off_out)
			return -ESPIPE;
		if (off_in) {
			if (!(in->f_mode & FMODE_PREAD))
				return -EINVAL;
			offset = *off_in;
		} else {
			offset = in->f_pos;
		}

		ret = rw_verify_area(READ, in, &offset, len);
		if (unlikely(ret < 0))
			return ret;

		if (out->f_flags & O_NONBLOCK)
			flags |= SPLICE_F_NONBLOCK;

		ret = splice_file_to_pipe(in, opipe, &offset, len, flags);

		if (off_in)
			*off_in = offset;
		else if (ret >= 0)
			in->f_pos = offset;
	} else {
		ret = -EINVAL;
	}

	if (ret > 0) {
		/*
		 * Generate modify out before access in:
		 * do_splice_from() may've already sent modify out,
		 * and this ensures the events get merged.
		 */
		fsnotify_modify(out);
		fsnotify_access(in);
	}

	return ret;
}

static ssize_t __do_splice(struct file *in, loff_t __user *off_in,
			   struct file *out, loff_t __user *off_out,
			   size_t len, unsigned int flags)
{
	struct pipe_inode_info *ipipe;
	struct pipe_inode_info *opipe;
	loff_t offset, *__off_in = NULL, *__off_out = NULL;
	ssize_t ret;

	ipipe = get_pipe_info(in, true);
	opipe = get_pipe_info(out, true);

	if (ipipe) {
		if (off_in)
			return -ESPIPE;
		pipe_clear_nowait(in);
	}
	if (opipe) {
		if (off_out)
			return -ESPIPE;
		pipe_clear_nowait(out);
	}

	if (off_out) {
		if (copy_from_user(&offset, off_out, sizeof(loff_t)))
			return -EFAULT;
		__off_out = &offset;
	}
	if (off_in) {
		if (copy_from_user(&offset, off_in, sizeof(loff_t)))
			return -EFAULT;
		__off_in = &offset;
	}

	ret = do_splice(in, __off_in, out, __off_out, len, flags);
	if (ret < 0)
		return ret;

	if (__off_out && copy_to_user(off_out, __off_out, sizeof(loff_t)))
		return -EFAULT;
	if (__off_in && copy_to_user(off_in, __off_in, sizeof(loff_t)))
		return -EFAULT;

	return ret;
}

/*
 * iov_iter_get_pages2() for the pages that are there. It takes no page fault
 * and no mmap_lock so the pipe may stay locked. It stops at the first page that
 * isn't there.
 */
static ssize_t vmsplice_get_pages_fast(struct iov_iter *from,
				       struct page **pages,
				       unsigned int maxpages, size_t *start)
{
	size_t len = min(iter_iov_len(from), iov_iter_count(from));
	unsigned long addr = (unsigned long)iter_iov_addr(from);
	int got;

	if (!len)
		return 0;
	*start = offset_in_page(addr);
	maxpages = min_t(size_t, maxpages, DIV_ROUND_UP(len + *start, PAGE_SIZE));
	got = get_user_pages_fast_only(addr - *start, maxpages, 0, pages);
	if (got <= 0)
		return 0;
	len = min_t(size_t, len, got * PAGE_SIZE - *start);
	iov_iter_advance(from, len);
	return len;
}

/*
 * Add the pages behind @from to @pipe, which is locked and has space for @max
 * of them. No one sees the buffers before the head is stored at the end.
 * Returns how many there were and their bytes in @total, or 0 if one of the
 * pages isn't there. Nothing went in then.
 */
static unsigned int vmsplice_link_fast(struct pipe_inode_info *pipe,
				       struct iov_iter *from, unsigned int max,
				       size_t *total)
{
	unsigned int head = pipe->head, n = 0;
	size_t bytes = 0;

	while (n < max && iov_iter_count(from)) {
		struct page *pages[16];
		unsigned int maxpages;
		ssize_t left;
		size_t start;
		int i;

		maxpages = min_t(unsigned int, max - n, ARRAY_SIZE(pages));
		left = vmsplice_get_pages_fast(from, pages, maxpages, &start);
		if (left <= 0)
			goto fault;
		bytes += left;
		for (i = 0; left; i++) {
			size_t size = umin(left, PAGE_SIZE - start);

			*pipe_buf(pipe, head + n++) = (struct pipe_buffer) {
				.page	= pages[i],
				.offset	= start,
				.len	= size,
				.ops	= &user_page_pipe_buf_ops,
			};
			left -= size;
			start = 0;
		}
	}
	pipe->head = head + n;
	*total = bytes;
	return n;

fault:
	while (n)
		pipe_buf_release(pipe, pipe_buf(pipe, head + --n));
	iov_iter_revert(from, bytes);
	return 0;
}

/*
 * Take references on up to @max pages behind @from and note in @bvec what of
 * each goes into a pipe. Returns the error that stopped it early, if any.
 */
static ssize_t vmsplice_get_pages(struct iov_iter *from, struct bio_vec *bvec,
				  unsigned int max, unsigned int *nr)
{
	unsigned int n = 0;
	ssize_t left = 0;

	while (n < max && iov_iter_count(from)) {
		struct page *pages[16];
		unsigned int maxpages;
		size_t start;
		int i, npages;

		maxpages = min_t(unsigned int, max - n, ARRAY_SIZE(pages));
		left = iov_iter_get_pages2(from, pages, ~0UL, maxpages, &start);
		if (left <= 0)
			break;

		npages = DIV_ROUND_UP(left + start, PAGE_SIZE);
		for (i = 0; i < npages; i++) {
			size_t size = umin(left, PAGE_SIZE - start);

			bvec_set_page(&bvec[n++], pages[i], size, start);
			left -= size;
			start = 0;
		}
	}
	*nr = n;
	return left;
}

/*
 * Link the @nr pages in @bvec into @pipe, which is locked and has space for
 * them. They all show up at once.
 */
static size_t vmsplice_link_pages(struct pipe_inode_info *pipe,
				  const struct bio_vec *bvec, unsigned int nr)
{
	unsigned int head = pipe->head;
	size_t total = 0;
	unsigned int n;

	for (n = 0; n < nr; n++) {
		if (WARN_ON_ONCE(pipe_full(head, pipe->tail, pipe->max_usage))) {
			put_page(bvec[n].bv_page);
			continue;
		}
		*pipe_buf(pipe, head++) = (struct pipe_buffer) {
			.page	= bvec[n].bv_page,
			.offset	= bvec[n].bv_offset,
			.len	= bvec[n].bv_len,
			.ops	= &user_page_pipe_buf_ops,
		};
		total += bvec[n].bv_len;
	}
	pipe->head = head;
	return total;
}

static bool vmsplice_feed_user_consume(struct pipe_inode_info *pipe,
				       struct splice_desc *sd, size_t len)
{
	struct pipe_buffer *buf = pipe_buf(pipe, pipe->tail);

	buf->offset += len;
	buf->len -= len;

	sd->num_spliced += len;
	sd->pos += len;
	sd->total_len -= len;

	if (buf->len)
		return false;
	pipe_buf_release(pipe, buf);
	pipe->tail++;
	sd->need_wakeup = true;
	return true;
}

/* Copy a batch without the pipe lock. Returns like vmsplice_feed_user(). */
static noinline int vmsplice_feed_user_unlocked(struct pipe_inode_info *pipe,
						struct splice_desc *sd)
{
	struct pipe_buffer bufs[PIPE_DEF_BUFFERS] __uninitialized;
	unsigned int copied, nr, i;
	int error;

	nr = pipe_claim_tail(pipe, sd->total_len, sd->end, bufs);
	/* Wake the writers for the space made so far like read() does. */
	pipe_unlock(pipe);
	if (sd->need_wakeup) {
		pipe_wake_writers(pipe);
		sd->need_wakeup = false;
	}
	copied = pipe_copy_claimed(pipe, bufs, nr, sd->u.data, &error);
	pipe_lock(pipe);

	/* The ring may be a different one now. */
	for (i = 0; i < copied; i++) {
		/* Only the last buffer of a batch can have data left. */
		if (!vmsplice_feed_user_consume(pipe, sd, bufs[i].len) &&
		    WARN_ON_ONCE(i + 1 < copied))
			break;
	}
	pipe_unclaim(pipe);
	if (error == -ENODATA)
		return 0;
	if (error)
		return error;
	return sd->total_len ? 1 : 0;
}

/*
 * splice_from_pipe_feed() for user memory. A page fault there and waiting for
 * a buffer to be confirmed happen without the pipe lock.
 */
static int vmsplice_feed_user(struct pipe_inode_info *pipe,
			      struct splice_desc *sd)
{
	bool unlocked = false;

	/* Up to where the pipe ended when the splice started to take. */
	while (!pipe_empty(sd->end, pipe->tail)) {
		struct pipe_buffer *buf = pipe_buf(pipe, pipe->tail);
		size_t len = min_t(size_t, buf->len, sd->total_len);
		size_t copied = 0;
		int ret;

		if (!len)
			return 0;

		/*
		 * We copy up to PIPE_HOLD_BYTES with the pipe locked. Memory
		 * that needed a page fault once likely needs more.
		 */
		if (likely(!unlocked && sd->num_spliced < PIPE_HOLD_BYTES &&
			   !pipe_buf_try_confirm(pipe, buf)))
			copied = pipe_buf_copy_nofault(buf, len, sd->u.data);
		if (unlikely(copied < len)) {
			/* Copy this buffer and more without the pipe lock. */
			iov_iter_revert(sd->u.data, copied);
			unlocked = true;
			ret = vmsplice_feed_user_unlocked(pipe, sd);
			if (ret <= 0)
				return ret;
			continue;
		}

		vmsplice_feed_user_consume(pipe, sd, len);
		if (!sd->total_len)
			return 0;
	}

	return 1;
}

/*
 * For lack of a better implementation, implement vmsplice() to userspace
 * as a simple copy of the pipe's pages to the user iov.
 */
static ssize_t vmsplice_to_user(struct file *file, struct iov_iter *iter,
				unsigned int flags)
{
	struct pipe_inode_info *pipe = get_pipe_info(file, true);
	struct splice_desc sd = {
		.total_len = iov_iter_count(iter),
		.flags = flags,
		.u.data = iter
	};
	ssize_t ret = 0;

	if (!pipe)
		return -EBADF;

	pipe_clear_nowait(file);

	if (sd.total_len) {
		pipe_lock(pipe);

		splice_from_pipe_begin(&sd);
		do {
			ret = splice_from_pipe_next(pipe, &sd);
			if (ret > 0)
				ret = vmsplice_feed_user(pipe, &sd);
		} while (ret > 0);
		splice_from_pipe_end(pipe, &sd);
		pipe_unlock(pipe);

		if (sd.num_spliced)
			ret = sd.num_spliced;
	}

	if (ret > 0)
		fsnotify_access(file);

	return ret;
}

/*
 * vmsplice splices a user address range into a pipe. It can be thought of
 * as splice-from-memory, where the regular splice is splice-from-file (or
 * to file). In both cases the output is a pipe, naturally.
 *
 * Pages that are there go in with the pipe locked. If one isn't there we may
 * need a page fault to get at it and we don't take page faults with the pipe
 * locked. So we reserve slots for all of them in that case and one call stays
 * one piece in the pipe.
 */
static ssize_t vmsplice_to_pipe(struct file *file, struct iov_iter *iter,
				unsigned int flags)
{
	/* For a pipe of the usual size. vmsplice_get_pages() fills it in. */
	struct bio_vec stack[PIPE_DEF_BUFFERS] __uninitialized;
	struct bio_vec *bvec = stack;
	struct pipe_inode_info *pipe;
	unsigned int want, reserved = 0, nr;
	size_t total = 0;
	ssize_t ret;

	pipe = get_pipe_info(file, true);
	if (!pipe)
		return -EBADF;

	pipe_clear_nowait(file);

	pipe_lock(pipe);
	ret = wait_for_space(pipe, flags);
	if (ret) {
		pipe_unlock(pipe);
		return ret;
	}
	want = min_t(unsigned int, iov_iter_npages(iter, PIPE_HOLD_BUFS),
		     pipe_fill_slots(pipe));
	nr = vmsplice_link_fast(pipe, iter, want, &total);
	if (!nr) {
		/*
		 * There are still @want slots as nothing changed under the
		 * lock.
		 */
		reserved = pipe_reserve(pipe, want);
		pipe_unlock(pipe);

		/*
		 * A reservation is up to PIPE_HOLD_BUFS slots so this is up to
		 * 4k.
		 */
		if (reserved > ARRAY_SIZE(stack))
			bvec = kmalloc_objs(*bvec, reserved);
		if (bvec)
			ret = vmsplice_get_pages(iter, bvec, reserved, &nr);
		else
			ret = -ENOMEM;

		/* The reservation goes back no matter what happened. */
		pipe_lock(pipe);
		pipe_unreserve(pipe, reserved);
		total = vmsplice_link_pages(pipe, bvec, nr);
	}
	/*
	 * It came up short because the space ran out, even if a slot was left
	 * for other tasks.
	 */
	if (nr == want && iov_iter_count(iter))
		pipe_set_nospace(pipe);
	/* No task was kept out by a call that fit without a reservation. */
	if (reserved || iov_iter_count(iter))
		pipe_end_reserve(pipe);
	pipe_unlock(pipe);

	if (bvec != stack)
		kfree(bvec);
	if (total) {
		wakeup_pipe_readers(pipe);
		fsnotify_modify(file);
		return total;
	}
	return ret;
}

/*
 * Note that vmsplice only really supports true splicing _from_ user memory
 * to a pipe, not the other way around. Splicing from user memory is a simple
 * operation that can be supported without any funky alignment restrictions
 * or nasty vm tricks. We simply map in the user memory and fill them into
 * a pipe. The reverse isn't quite as easy, though. There are two possible
 * solutions for that:
 *
 *	- memcpy() the data internally, at which point we might as well just
 *	  do a regular read() on the buffer anyway.
 *	- Lots of nasty vm tricks, that are neither fast nor flexible (it
 *	  has restriction limitations on both ends of the pipe).
 *
 * Currently we punt and implement it as a normal copy, see
 * vmsplice_feed_user().
 *
 */
SYSCALL_DEFINE4(vmsplice, int, fd, const struct iovec __user *, uiov,
		unsigned long, nr_segs, unsigned int, flags)
{
	struct iovec iovstack[UIO_FASTIOV];
	struct iovec *iov = iovstack;
	struct iov_iter iter;
	ssize_t error;
	int type;

	if (unlikely(flags & ~SPLICE_F_ALL))
		return -EINVAL;

	CLASS(fd, f)(fd);
	if (fd_empty(f))
		return -EBADF;
	if (fd_file(f)->f_mode & FMODE_WRITE)
		type = ITER_SOURCE;
	else if (fd_file(f)->f_mode & FMODE_READ)
		type = ITER_DEST;
	else
		return -EBADF;

	error = import_iovec(type, uiov, nr_segs,
			     ARRAY_SIZE(iovstack), &iov, &iter);
	if (error < 0)
		return error;

	if (!iov_iter_count(&iter))
		error = 0;
	else if (type == ITER_SOURCE)
		error = vmsplice_to_pipe(fd_file(f), &iter, flags);
	else
		error = vmsplice_to_user(fd_file(f), &iter, flags);

	kfree(iov);
	return error;
}

SYSCALL_DEFINE6(splice, int, fd_in, loff_t __user *, off_in,
		int, fd_out, loff_t __user *, off_out,
		size_t, len, unsigned int, flags)
{
	if (unlikely(!len))
		return 0;

	if (unlikely(flags & ~SPLICE_F_ALL))
		return -EINVAL;

	CLASS(fd, in)(fd_in);
	if (fd_empty(in))
		return -EBADF;

	CLASS(fd, out)(fd_out);
	if (fd_empty(out))
		return -EBADF;

	return __do_splice(fd_file(in), off_in, fd_file(out), off_out,
					    len, flags);
}

/*
 * Make sure there's data to read. Wait for input if we can, otherwise
 * return an appropriate error.
 */
static int ipipe_prep(struct pipe_inode_info *pipe, unsigned int flags)
{
	int ret = 0;

	pipe_lock(pipe);

	while (pipe_is_empty(pipe)) {
		if (signal_pending(current)) {
			ret = -ERESTARTSYS;
			break;
		}
		if (!pipe->writers)
			break;
		if (flags & SPLICE_F_NONBLOCK) {
			ret = -EAGAIN;
			break;
		}
		pipe_wait_readable(pipe);
	}

	pipe_unlock(pipe);
	return ret;
}

/*
 * Wait for data in @ipipe and for space in @opipe if we can, lock both pipes
 * and wait for a claim on @ipipe to go away. If we found space with the lock of
 * @opipe held we count as sleeping for it until both pipes are locked. Returns
 * 0 with both pipes locked or an appropriate error with neither.
 */
static int splice_lock_pipes(struct pipe_inode_info *ipipe,
			     struct pipe_inode_info *opipe, unsigned int flags)
{
	bool counted = false;
	int ret;

	/*
	 * Check pipe occupancy without the inode lock first. This function
	 * is speculative anyways, so missing one is ok.
	 */
	if (pipe_is_empty_lockless(ipipe)) {
		ret = ipipe_prep(ipipe, flags);
		if (ret)
			return ret;
	}

	if (pipe_is_full_lockless(opipe)) {
		pipe_lock(opipe);
		ret = wait_for_space(opipe, flags);
		if (!ret) {
			opipe->space_waiters++;
			counted = true;
		}
		pipe_unlock(opipe);
		if (ret)
			return ret;
	}

	/*
	 * Potential ABBA deadlock, work around it by ordering lock
	 * grabbing by pipe info address. Otherwise two different processes
	 * could deadlock (one doing tee from A -> B, the other from B -> A).
	 */
	pipe_double_lock(ipipe, opipe);
	if (counted)
		opipe->space_waiters--;
	if (flags & SPLICE_F_NONBLOCK)
		return 0;
	return pipe_double_wait_unclaimed(ipipe, opipe);
}

/*
 * A splice between two pipes stops short or didn't move anything. If that was
 * because @opipe has no space we leave a mark so that the task that makes space
 * tells us.
 */
static ssize_t splice_pipe_stop(struct pipe_inode_info *opipe,
				unsigned int o_head, unsigned int o_tail,
				ssize_t ret)
{
	if (pipe_full(o_head, o_tail, opipe->max_usage))
		pipe_set_nospace(opipe);
	return ret ?: -EAGAIN;
}

/*
 * Splice contents of ipipe to opipe.
 */
static int splice_pipe_to_pipe(struct pipe_inode_info *ipipe,
			       struct pipe_inode_info *opipe,
			       size_t len, unsigned int flags)
{
	struct pipe_buffer *ibuf, *obuf;
	unsigned int i_head, o_head;
	unsigned int i_tail, o_tail;
	int ret = 0;
	bool input_wakeup = false;

	/*
	 * Both pipes stay locked for all of it so we only move this much per
	 * call.
	 */
	len = min_t(size_t, len, PIPE_HOLD_BUFS * PAGE_SIZE);

retry:
	ret = splice_lock_pipes(ipipe, opipe, flags);
	if (ret)
		return ret;

	i_tail = ipipe->tail;
	o_head = opipe->head;

	do {
		size_t o_len;

		if (!opipe->readers) {
			send_sig(SIGPIPE, current, 0);
			if (!ret)
				ret = -EPIPE;
			break;
		}

		i_head = ipipe->head;
		o_tail = opipe->tail;

		if (pipe_empty(i_head, i_tail) && !ipipe->writers)
			break;

		/*
		 * Cannot make any progress, because either the input
		 * pipe is empty or claimed or the output pipe is full.
		 */
		if (pipe_empty(i_head, i_tail) || pipe_claimed(ipipe) ||
		    pipe_full(o_head, o_tail, opipe->max_usage)) {
			/* Already processed some buffers or can't wait, break */
			if (ret || (flags & SPLICE_F_NONBLOCK)) {
				ret = splice_pipe_stop(opipe, o_head, o_tail, ret);
				break;
			}

			/*
			 * We raced with another reader/writer and haven't
			 * managed to process any buffers.  A zero return
			 * value means EOF, so retry instead.
			 */
			pipe_double_unlock(ipipe, opipe);
			goto retry;
		}

		ibuf = pipe_buf(ipipe, i_tail);
		obuf = pipe_buf(opipe, o_head);

		if (len >= ibuf->len) {
			/*
			 * Simply move the whole buffer from ipipe to opipe
			 */
			*obuf = *ibuf;
			ibuf->ops = NULL;
			i_tail++;
			ipipe->tail = i_tail;
			input_wakeup = true;
			o_len = obuf->len;
			o_head++;
			opipe->head = o_head;
		} else {
			/*
			 * Get a reference to this pipe buffer,
			 * so we can copy the contents over.
			 */
			if (!pipe_buf_get(ipipe, ibuf)) {
				if (ret == 0)
					ret = -EFAULT;
				break;
			}
			*obuf = *ibuf;

			/* The page is shared with ipipe: don't append to it */
			obuf->flags &= ~PIPE_BUF_FLAG_CAN_MERGE;

			obuf->len = len;
			ibuf->offset += len;
			ibuf->len -= len;
			o_len = len;
			o_head++;
			opipe->head = o_head;
		}
		ret += o_len;
		len -= o_len;
	} while (len);

	pipe_double_unlock(ipipe, opipe);

	/*
	 * If we put data in the output pipe, wakeup any potential readers.
	 */
	if (ret > 0)
		wakeup_pipe_readers(opipe);

	if (input_wakeup)
		wakeup_pipe_writers(ipipe);

	return ret;
}

/*
 * Link contents of ipipe to opipe.
 */
static ssize_t link_pipe(struct pipe_inode_info *ipipe,
			 struct pipe_inode_info *opipe,
			 size_t len, unsigned int flags)
{
	struct pipe_buffer *ibuf, *obuf;
	unsigned int i_head, o_head;
	unsigned int i_tail, o_tail;
	ssize_t ret = 0;

	/*
	 * Both pipes stay locked for all of it so we only move this much per
	 * call.
	 */
	len = min_t(size_t, len, PIPE_HOLD_BUFS * PAGE_SIZE);
retry:
	ret = splice_lock_pipes(ipipe, opipe, flags);
	if (ret)
		return ret;

	i_tail = ipipe->tail;
	o_head = opipe->head;

	do {
		if (!opipe->readers) {
			send_sig(SIGPIPE, current, 0);
			if (!ret)
				ret = -EPIPE;
			break;
		}

		i_head = ipipe->head;
		o_tail = opipe->tail;

		if (pipe_empty(i_head, i_tail) && !ipipe->writers)
			break;

		/*
		 * If we have iterated all input buffers, they are claimed or
		 * we have run out of output room, break.
		 */
		if (pipe_empty(i_head, i_tail) || pipe_claimed(ipipe) ||
		    pipe_full(o_head, o_tail, opipe->max_usage)) {
			if (ret || (flags & SPLICE_F_NONBLOCK)) {
				ret = splice_pipe_stop(opipe, o_head, o_tail, ret);
				break;
			}

			/*
			 * We raced with another reader/writer and haven't
			 * linked any buffers. A zero return value means EOF,
			 * so retry instead.
			 */
			pipe_double_unlock(ipipe, opipe);
			goto retry;
		}

		ibuf = pipe_buf(ipipe, i_tail);
		obuf = pipe_buf(opipe, o_head);

		/*
		 * Get a reference to this pipe buffer,
		 * so we can copy the contents over.
		 */
		if (!pipe_buf_get(ipipe, ibuf)) {
			if (ret == 0)
				ret = -EFAULT;
			break;
		}

		*obuf = *ibuf;

		/* The page is shared with ipipe: don't append to it */
		obuf->flags &= ~PIPE_BUF_FLAG_CAN_MERGE;

		if (obuf->len > len)
			obuf->len = len;
		ret += obuf->len;
		len -= obuf->len;

		o_head++;
		opipe->head = o_head;
		i_tail++;
	} while (len);

	pipe_double_unlock(ipipe, opipe);

	/*
	 * If we put data in the output pipe, wakeup any potential readers.
	 */
	if (ret > 0)
		wakeup_pipe_readers(opipe);

	return ret;
}

/*
 * This is a tee(1) implementation that works on pipes. It doesn't copy
 * any data, it simply references the 'in' pages on the 'out' pipe.
 * The 'flags' used are the SPLICE_F_* variants, currently the only
 * applicable one is SPLICE_F_NONBLOCK.
 */
ssize_t do_tee(struct file *in, struct file *out, size_t len,
	       unsigned int flags)
{
	struct pipe_inode_info *ipipe = get_pipe_info(in, true);
	struct pipe_inode_info *opipe = get_pipe_info(out, true);
	ssize_t ret = -EINVAL;

	if (unlikely(!(in->f_mode & FMODE_READ) ||
		     !(out->f_mode & FMODE_WRITE)))
		return -EBADF;

	/*
	 * Duplicate the contents of ipipe to opipe without actually
	 * copying the data.
	 */
	if (ipipe && opipe && ipipe != opipe) {
		if ((in->f_flags | out->f_flags) & O_NONBLOCK)
			flags |= SPLICE_F_NONBLOCK;

		ret = link_pipe(ipipe, opipe, len, flags);
	}

	if (ret > 0) {
		fsnotify_access(in);
		fsnotify_modify(out);
	}

	return ret;
}

SYSCALL_DEFINE4(tee, int, fdin, int, fdout, size_t, len, unsigned int, flags)
{
	if (unlikely(flags & ~SPLICE_F_ALL))
		return -EINVAL;

	if (unlikely(!len))
		return 0;

	CLASS(fd, in)(fdin);
	if (fd_empty(in))
		return -EBADF;

	CLASS(fd, out)(fdout);
	if (fd_empty(out))
		return -EBADF;

	return do_tee(fd_file(in), fd_file(out), len, flags);
}
