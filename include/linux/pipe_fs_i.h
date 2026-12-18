/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_PIPE_FS_I_H
#define _LINUX_PIPE_FS_I_H

#define PIPE_DEF_BUFFERS	16

#define PIPE_BUF_FLAG_ATOMIC	0x02	/* was atomically mapped */
#define PIPE_BUF_FLAG_PACKET	0x08	/* read() as a packet */
#define PIPE_BUF_FLAG_CAN_MERGE	0x10	/* can merge buffers */
#define PIPE_BUF_FLAG_WHOLE	0x20	/* read() must return entire buffer or error */
#ifdef CONFIG_WATCH_QUEUE
#define PIPE_BUF_FLAG_LOSS	0x40	/* Message loss happened after this buffer */
#endif

#define PIPE_PREALLOC_MAX	8	/* max pages in prealloc pool */
#define PIPE_PREALLOC_KEEP	2	/* keep at least this many after trim */

/**
 *	struct pipe_buffer - a linux kernel pipe buffer
 *	@page: the page containing the data for the pipe buffer
 *	@offset: offset of data inside the @page
 *	@len: length of data inside the @page
 *	@ops: operations associated with this buffer. See @pipe_buf_operations.
 *	@flags: pipe buffer flags. See above.
 *	@private: private data owned by the ops.
 **/
struct pipe_buffer {
	struct page *page;
	unsigned int offset, len;
	const struct pipe_buf_operations *ops;
	unsigned int flags;
	unsigned long private;
};

/*
 * Really only alpha needs 32-bit fields, but
 * might as well do it for 64-bit architectures
 * since that's what we've historically done,
 * and it makes 'head_tail' always be a simple
 * 'unsigned long'.
 */
#ifdef CONFIG_64BIT
typedef unsigned int pipe_index_t;
#else
typedef unsigned short pipe_index_t;
#endif

/**
 *	struct pipe_index - pipe indeces
 *	@head: The point of buffer production
 *	@tail: The point of buffer consumption
 *	@head_tail: unsigned long union of @head and @tail
 */
union pipe_index {
	unsigned long head_tail;
	struct {
		pipe_index_t head;
		pipe_index_t tail;
	};
};

/**
 *	struct anon_pipe_prealloc - per-pipe page preallocation pool
 *	@pages: array of cached pages (pool)
 *	@count: number of pages currently in the pool
 *
 * Each pipe keeps a small bounded pool of preallocated pages to reduce
 * allocation overhead during writes. The pool is bounded at PIPE_PREALLOC_MAX
 * and trimmed down to PIPE_PREALLOC_KEEP when a read or a write completes
 * unless a task sleeps for space.
 */
struct anon_pipe_prealloc {
	/* Before @pages so it doesn't share a cacheline with pipe->bufs. */
	unsigned int __data_racy count;

	struct page *pages[PIPE_PREALLOC_MAX];
};

/*
 * Bits in pipe->flags. Some of them are set without the pipe lock so they are
 * only changed with atomic bitops.
 *
 * PIPE_PSEUDO_EDGETRIGGER: has an EPOLLET consumer, enable per-write wakeups
 * PIPE_RESERVE_WAITERS: a resize waits for a reservation to be given back
 * PIPE_NOSPACE: a task was told that there is no space
 * PIPE_ASYNC_NOSPACE: the same, and the write end wants SIGIO
 * PIPE_CLAIM_WAITERS: a task was turned away by a claim
 */
enum pipe_flags {
	PIPE_PSEUDO_EDGETRIGGER,
	PIPE_RESERVE_WAITERS,
	PIPE_NOSPACE,
	PIPE_ASYNC_NOSPACE,
	PIPE_CLAIM_WAITERS,
};

/**
 * struct pipe_miss - copies with the pipe locked that came up short
 * @streak: how many consecutive calls had one
 * @skip: how many calls don't try before the next one does
 */
struct pipe_miss {
	u8 streak;
	u8 skip;
};

/**
 *	struct pipe_inode_info - a linux kernel pipe
 *	@lock: spinlock protecting the whole thing
 *	@rd_wait: reader wait point in case of empty pipe
 *	@wr_wait: writer wait point in case of full pipe
 *	@user: the user who created this pipe
 *	@pipe_index: the pipe indeces
 *	@note_loss: The next read() should insert a data-lost message
 *	@max_usage: The maximum number of slots that may be used in the ring,
 *		    less what is reserved
 *	@ring_size: total number of buffers (should be a power of 2)
 *	@nr_accounted: The amount this pipe accounts for in user->pipe_bufs
 *	@prealloc: per-pipe page preallocation pool
 *	@readers: number of current readers of this pipe
 *	@writers: number of current writers of this pipe
 *	@files: number of struct file referring this pipe (protected by ->i_lock)
 *	@claimed: number of buffers at the tail that a consumer has claimed
 *	@reserved: number of free slots that are reserved
 *	@space_waiters: number of tasks that sleep for space
 *	@flags: PIPE_* bits, see enum pipe_flags
 *	@wake_pending: wakeups to perform when the pipe is unlocked
 *	@read_miss: the reads that couldn't copy with the pipe locked
 *	@write_miss: the same for writes
 *	@r_counter: reader counter
 *	@w_counter: writer counter
 *	@fasync_readers: reader side fasync
 *	@fasync_writers: writer side fasync
 *	@bufs: the circular array of pipe buffers
 *	@watch_queue: If this pipe is a watch_queue, this is the stuff for that
 **/
struct pipe_inode_info {
	/* The lock and the wait queues. */
	__cacheline_group_begin(pipe_wait);
	spinlock_t lock;
	wait_queue_head_t rd_wait, wr_wait;
	/* Cold. It fills what is left of the cacheline of the lock. */
	struct user_struct *user;
	__cacheline_group_end(pipe_wait);

	/*
	 * What a read or a write looks at or changes with the pipe locked. It
	 * starts its own cacheline so head and tail aren't on the cacheline of
	 * the lock.
	 */
	__cacheline_group_begin(pipe_rw) ____cacheline_aligned;
	union pipe_index;

	unsigned int max_usage;
	unsigned int ring_size;
	unsigned int readers;
	unsigned int writers;
	unsigned int files;
	unsigned int claimed;
	unsigned int reserved;
	unsigned int space_waiters;
	unsigned long flags;
	u8 wake_pending;
	struct pipe_miss read_miss, write_miss;
#ifdef CONFIG_WATCH_QUEUE
	bool note_loss;
#endif
	__cacheline_group_end(pipe_rw);

	/* Its count is on the cacheline of head and tail. */
	struct anon_pipe_prealloc prealloc;

	/* Read by every read and write, changed by fcntl() and ioctl() only. */
	__cacheline_group_begin(pipe_read_mostly);
	struct fasync_struct *fasync_readers;
	struct fasync_struct *fasync_writers;
	struct pipe_buffer *bufs;
#ifdef CONFIG_WATCH_QUEUE
	struct watch_queue *watch_queue;
#endif
	__cacheline_group_end(pipe_read_mostly);

	/* Reads and writes don't use these. */
	__cacheline_group_begin(pipe_cold);
	unsigned int nr_accounted;
	unsigned int r_counter;
	unsigned int w_counter;
	__cacheline_group_end(pipe_cold);
};

struct pipe_buf_operations {
	/*
	 * ->confirm() verifies that the data in the pipe buffer is there
	 * and that the contents are good. If the pages in the pipe belong
	 * to a file system, we may need to wait for IO completion in this
	 * hook. Returns 0 for good, or a negative error value in case of
	 * error.  If not present all pages are considered good.  With
	 * @nonblock it returns -EAGAIN instead of waiting.
	 */
	int (*confirm)(struct pipe_inode_info *pipe, struct pipe_buffer *buf,
		       bool nonblock);

	/*
	 * When the contents of this pipe buffer has been completely
	 * consumed by a reader, ->release() is called. It must not sleep
	 * as the reader holds the pipe lock.
	 */
	void (*release)(struct pipe_inode_info *, struct pipe_buffer *);

	/*
	 * Get a reference to the pipe buffer.
	 */
	bool (*get)(struct pipe_inode_info *, struct pipe_buffer *);
};

/**
 * pipe_has_watch_queue - Check whether the pipe is a watch_queue,
 * i.e. it was created with O_NOTIFICATION_PIPE
 * @pipe: The pipe to check
 *
 * Return: true if pipe is a watch queue, false otherwise.
 */
static inline bool pipe_has_watch_queue(const struct pipe_inode_info *pipe)
{
#ifdef CONFIG_WATCH_QUEUE
	return pipe->watch_queue != NULL;
#else
	return false;
#endif
}

/**
 * pipe_occupancy - Return number of slots used in the pipe
 * @head: The pipe ring head pointer
 * @tail: The pipe ring tail pointer
 */
static inline unsigned int pipe_occupancy(unsigned int head, unsigned int tail)
{
	return (pipe_index_t)(head - tail);
}

/**
 * pipe_empty - Return true if the pipe is empty
 * @head: The pipe ring head pointer
 * @tail: The pipe ring tail pointer
 */
static inline bool pipe_empty(unsigned int head, unsigned int tail)
{
	return !pipe_occupancy(head, tail);
}

/**
 * pipe_full - Return true if the pipe is full
 * @head: The pipe ring head pointer
 * @tail: The pipe ring tail pointer
 * @limit: The maximum amount of slots available.
 */
static inline bool pipe_full(unsigned int head, unsigned int tail,
			     unsigned int limit)
{
	return pipe_occupancy(head, tail) >= limit;
}

/**
 * pipe_is_full - Return true if the pipe is full
 * @pipe: the pipe
 */
static inline bool pipe_is_full(const struct pipe_inode_info *pipe)
{
	return pipe_full(pipe->head, pipe->tail, pipe->max_usage);
}

/**
 * pipe_is_empty - Return true if the pipe is empty
 * @pipe: the pipe
 */
static inline bool pipe_is_empty(const struct pipe_inode_info *pipe)
{
	return pipe_empty(pipe->head, pipe->tail);
}

/**
 * pipe_is_empty_lockless - Check if the pipe is empty without the pipe lock
 * @pipe: the pipe
 *
 * Head and tail are read in one go. The answer may be stale.
 */
static inline bool pipe_is_empty_lockless(const struct pipe_inode_info *pipe)
{
	union pipe_index idx = { .head_tail = READ_ONCE(pipe->head_tail) };

	return pipe_empty(idx.head, idx.tail);
}

/**
 * pipe_is_full_lockless - Check if the pipe is full without the pipe lock
 * @pipe: the pipe
 *
 * Like pipe_is_empty_lockless(). ->max_usage is loaded first. A task that
 * raises it wakes the writers so a pipe that looks full was full or they were
 * woken.
 */
static inline bool pipe_is_full_lockless(const struct pipe_inode_info *pipe)
{
	unsigned int max_usage = READ_ONCE(pipe->max_usage);
	union pipe_index idx;

	/* A lowered ->max_usage comes with the tail of the reads before it. */
	smp_rmb();
	idx.head_tail = READ_ONCE(pipe->head_tail);
	return pipe_full(idx.head, idx.tail, max_usage);
}

/**
 * pipe_buf_usage_lockless - The number of buffers without the pipe lock
 * @pipe: the pipe
 *
 * Like pipe_is_empty_lockless(), for an estimate.
 */
static inline unsigned int pipe_buf_usage_lockless(const struct pipe_inode_info *pipe)
{
	union pipe_index idx = { .head_tail = READ_ONCE(pipe->head_tail) };

	return pipe_occupancy(idx.head, idx.tail);
}

/**
 * pipe_buf_usage - Return how many pipe buffers are in use
 * @pipe: the pipe
 */
static inline unsigned int pipe_buf_usage(const struct pipe_inode_info *pipe)
{
	return pipe_occupancy(pipe->head, pipe->tail);
}

/**
 * pipe_buf - Return the pipe buffer for the specified slot in the pipe ring
 * @pipe: The pipe to access
 * @slot: The slot of interest
 */
static inline struct pipe_buffer *pipe_buf(const struct pipe_inode_info *pipe,
					   unsigned int slot)
{
	return &pipe->bufs[slot & (pipe->ring_size - 1)];
}

/**
 * pipe_head_buf - Return the pipe buffer at the head of the pipe ring
 * @pipe: The pipe to access
 */
static inline struct pipe_buffer *pipe_head_buf(const struct pipe_inode_info *pipe)
{
	return pipe_buf(pipe, pipe->head);
}

/**
 * pipe_buf_get - get a reference to a pipe_buffer
 * @pipe:	the pipe that the buffer belongs to
 * @buf:	the buffer to get a reference to
 *
 * Return: %true if the reference was successfully obtained.
 */
static inline __must_check bool pipe_buf_get(struct pipe_inode_info *pipe,
				struct pipe_buffer *buf)
{
	return buf->ops->get(pipe, buf);
}

void __pipe_buf_release_nosleep(struct pipe_inode_info *pipe,
				struct pipe_buffer *buf,
				const struct pipe_buf_operations *ops);

/**
 * pipe_buf_release - put a reference to a pipe_buffer
 * @pipe:	the pipe that the buffer belongs to
 * @buf:	the buffer to put a reference to
 *
 * ->release() must not sleep. With CONFIG_DEBUG_ATOMIC_SLEEP that is checked
 * for every caller, also for one that doesn't hold the pipe lock.
 */
static inline void pipe_buf_release(struct pipe_inode_info *pipe,
				    struct pipe_buffer *buf)
{
	const struct pipe_buf_operations *ops = buf->ops;

	buf->ops = NULL;
	if (IS_ENABLED(CONFIG_DEBUG_ATOMIC_SLEEP))
		__pipe_buf_release_nosleep(pipe, buf, ops);
	else
		ops->release(pipe, buf);
}

/**
 * pipe_buf_confirm - verify contents of the pipe buffer
 * @pipe:	the pipe that the buffer belongs to
 * @buf:	the buffer to confirm
 */
static inline int pipe_buf_confirm(struct pipe_inode_info *pipe,
				   struct pipe_buffer *buf)
{
	if (!buf->ops->confirm)
		return 0;
	return buf->ops->confirm(pipe, buf, false);
}

/**
 * pipe_buf_try_confirm - verify contents of the pipe buffer without waiting
 * @pipe:	the pipe that the buffer belongs to
 * @buf:	the buffer to confirm
 *
 * Return: what pipe_buf_confirm() returns, or -EAGAIN if that would wait.
 */
static inline int pipe_buf_try_confirm(struct pipe_inode_info *pipe,
				       struct pipe_buffer *buf)
{
	if (!buf->ops->confirm)
		return 0;
	return buf->ops->confirm(pipe, buf, true);
}

/* Differs from PIPE_BUF in that PIPE_SIZE is the length of the actual
   memory allocation, whereas PIPE_BUF makes atomicity guarantees.  */
#define PIPE_SIZE		PAGE_SIZE

/* Pipe lock and unlock operations */
void pipe_lock(struct pipe_inode_info *);
void pipe_unlock(struct pipe_inode_info *);

/* Wait for a pipe to be readable/writable while dropping the pipe lock */
void pipe_wait_readable(struct pipe_inode_info *);
void pipe_wait_writable(struct pipe_inode_info *);

int __must_check pipe_wait_unclaimed(struct pipe_inode_info *pipe, bool nonblock);
unsigned int pipe_claim_bytes(struct pipe_inode_info *pipe, size_t len,
			      struct pipe_buffer *bufs);
void pipe_consume_claimed(struct pipe_inode_info *pipe, size_t bytes);

struct pipe_inode_info *alloc_pipe_info(void);
void free_pipe_info(struct pipe_inode_info *);

/* Generic pipe buffer ops functions */
bool generic_pipe_buf_get(struct pipe_inode_info *, struct pipe_buffer *);
void generic_pipe_buf_release(struct pipe_inode_info *, struct pipe_buffer *);

unsigned long account_pipe_buffers(struct user_struct *user,
				   unsigned long old, unsigned long new);
bool too_many_pipe_buffers_soft(unsigned long user_bufs);
bool too_many_pipe_buffers_hard(unsigned long user_bufs);
bool pipe_is_unprivileged_user(void);

/* for F_SETPIPE_SZ and F_GETPIPE_SZ */
struct pipe_buffer *pipe_alloc_ring(unsigned int nr_slots);
int pipe_resize_ring(struct pipe_inode_info *pipe, unsigned int nr_slots,
		     struct pipe_buffer **ring);
long pipe_fcntl(struct file *, unsigned int, unsigned int arg);
struct pipe_inode_info *get_pipe_info(struct file *file, bool for_splice);

int create_pipe_files(struct file **, int);
unsigned int round_pipe_size(unsigned int size);

#endif
