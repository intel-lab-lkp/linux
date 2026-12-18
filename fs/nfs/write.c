// SPDX-License-Identifier: GPL-2.0-only
/*
 * linux/fs/nfs/write.c
 *
 * Write file data over NFS.
 *
 * Copyright (C) 1996, 1997, Olaf Kirch <okir@monad.swb.de>
 */

#include <linux/types.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/pagemap.h>
#include <linux/file.h>
#include <linux/writeback.h>
#include <linux/swap.h>
#include <linux/migrate.h>

#include <linux/sunrpc/clnt.h>
#include <linux/nfs_fs.h>
#include <linux/nfs_mount.h>
#include <linux/nfs_page.h>
#include <linux/backing-dev.h>
#include <linux/export.h>
#include <linux/freezer.h>
#include <linux/wait.h>
#include <linux/iversion.h>
#include <linux/filelock.h>

#include <linux/uaccess.h>
#include <linux/sched/mm.h>

#include "delegation.h"
#include "internal.h"
#include "iostat.h"
#include "nfs4_fs.h"
#include "fscache.h"
#include "pnfs.h"

#include "nfstrace.h"

#define NFSDBG_FACILITY		NFSDBG_PAGECACHE

#define MIN_POOL_WRITE		(32)
#define MIN_POOL_COMMIT		(4)

struct nfs_io_completion {
	void (*complete)(void *data);
	void *data;
	struct kref refcount;
};

/*
 * Local function declarations
 */
static void nfs_redirty_request(struct nfs_page *req);
static const struct rpc_call_ops nfs_commit_ops;
static const struct nfs_pgio_completion_ops nfs_async_write_completion_ops;
static const struct nfs_commit_completion_ops nfs_commit_completion_ops;
static const struct nfs_rw_ops nfs_rw_write_ops;
static void nfs_inode_remove_request(struct nfs_page *req);
static void nfs_clear_request_commit(struct nfs_commit_info *cinfo,
				     struct nfs_page *req);
static void nfs_init_cinfo_from_inode(struct nfs_commit_info *cinfo,
				      struct inode *inode);

static struct kmem_cache *nfs_wdata_cachep;
static mempool_t *nfs_wdata_mempool;
static struct kmem_cache *nfs_cdata_cachep;
static mempool_t *nfs_commit_mempool;

struct nfs_commit_data *nfs_commitdata_alloc(void)
{
	struct nfs_commit_data *p;

	p = kmem_cache_zalloc(nfs_cdata_cachep, nfs_io_gfp_mask());
	if (!p) {
		p = mempool_alloc(nfs_commit_mempool, GFP_NOWAIT);
		if (!p)
			return NULL;
		memset(p, 0, sizeof(*p));
	}
	INIT_LIST_HEAD(&p->pages);
	return p;
}
EXPORT_SYMBOL_GPL(nfs_commitdata_alloc);

void nfs_commit_free(struct nfs_commit_data *p)
{
	mempool_free(p, nfs_commit_mempool);
}
EXPORT_SYMBOL_GPL(nfs_commit_free);

static struct nfs_pgio_header *nfs_writehdr_alloc(void)
{
	struct nfs_pgio_header *p;

	p = kmem_cache_zalloc(nfs_wdata_cachep, nfs_io_gfp_mask());
	if (!p) {
		p = mempool_alloc(nfs_wdata_mempool, GFP_NOWAIT);
		if (!p)
			return NULL;
		memset(p, 0, sizeof(*p));
	}
	p->rw_mode = FMODE_WRITE;
	return p;
}

static void nfs_writehdr_free(struct nfs_pgio_header *hdr)
{
	mempool_free(hdr, nfs_wdata_mempool);
}

static struct nfs_io_completion *nfs_io_completion_alloc(gfp_t gfp_flags)
{
	return kmalloc_obj(struct nfs_io_completion, gfp_flags);
}

static void nfs_io_completion_init(struct nfs_io_completion *ioc,
		void (*complete)(void *), void *data)
{
	ioc->complete = complete;
	ioc->data = data;
	kref_init(&ioc->refcount);
}

static void nfs_io_completion_release(struct kref *kref)
{
	struct nfs_io_completion *ioc = container_of(kref,
			struct nfs_io_completion, refcount);
	ioc->complete(ioc->data);
	kfree(ioc);
}

static void nfs_io_completion_get(struct nfs_io_completion *ioc)
{
	if (ioc != NULL)
		kref_get(&ioc->refcount);
}

static void nfs_io_completion_put(struct nfs_io_completion *ioc)
{
	if (ioc != NULL)
		kref_put(&ioc->refcount, nfs_io_completion_release);
}

static void nfs_flush_notify_done(struct inode *inode);

/*
 * The requests that an inode holds, which nrequests counts, are also
 * counted in two parts: those made before the last close() under a write
 * delegation (see nfs_requests_mark_closed()), and those made since. A
 * request leaves the count once its data is on the server, written
 * FILE_SYNC or committed, or once its WRITE or COMMIT has failed. The
 * subrequests of a page group take the head's generation, so that joining
 * the group can't move data from one part to the other.
 */
void nfs_request_count(struct inode *inode, struct nfs_page *req)
{
	struct nfs_inode *nfsi = NFS_I(inode);

	spin_lock(&inode->i_mapping->i_private_lock);
	if (req->wb_gen == nfsi->req_gen)
		nfsi->nreq_since_close++;
	else
		WRITE_ONCE(nfsi->nreq_before_close,
			   nfsi->nreq_before_close + 1);
	spin_unlock(&inode->i_mapping->i_private_lock);
	atomic_long_inc(&nfsi->nrequests);
}

static void nfs_request_uncount(struct inode *inode, struct nfs_page *req)
{
	struct nfs_inode *nfsi = NFS_I(inode);
	bool drained = false;

	atomic_long_dec(&nfsi->nrequests);
	spin_lock(&inode->i_mapping->i_private_lock);
	if (req->wb_gen == nfsi->req_gen) {
		nfsi->nreq_since_close--;
	} else {
		WRITE_ONCE(nfsi->nreq_before_close,
			   nfsi->nreq_before_close - 1);
		drained = !nfsi->nreq_before_close;
	}
	spin_unlock(&inode->i_mapping->i_private_lock);
	if (drained)
		nfs_flush_notify_done(inode);
}

static void
nfs_page_set_inode_ref(struct nfs_page *req, struct inode *inode)
{
	if (!test_and_set_bit(PG_INODE_REF, &req->wb_flags)) {
		kref_get(&req->wb_kref);
		nfs_request_count(inode, req);
	}
}

static void nfs_cancel_remove_inode(struct nfs_page *req, struct inode *inode)
{
	if (test_and_clear_bit(PG_REMOVE, &req->wb_flags))
		nfs_page_set_inode_ref(req, inode);
}

/**
 * nfs_folio_find_head_request - find head request associated with a folio
 * @folio: pointer to folio
 *
 * must be called while holding the inode lock.
 *
 * returns matching head request with reference held, or NULL if not found.
 */
static struct nfs_page *nfs_folio_find_head_request(struct folio *folio)
{
	struct address_space *mapping = folio->mapping;
	struct nfs_page *req;

	if (!folio_test_private(folio))
		return NULL;
	spin_lock(&mapping->i_private_lock);
	req = folio->private;
	if (req) {
		WARN_ON_ONCE(req->wb_head != req);
		kref_get(&req->wb_kref);
	}
	spin_unlock(&mapping->i_private_lock);
	return req;
}

/* Adjust the file length if we're writing beyond the end */
static void nfs_grow_file(struct folio *folio, unsigned int offset,
			  unsigned int count)
{
	struct inode *inode = folio->mapping->host;
	loff_t end, i_size;
	pgoff_t end_index;

	spin_lock(&inode->i_lock);
	i_size = i_size_read(inode);
	end_index = ((i_size - 1) >> folio_shift(folio)) << folio_order(folio);
	if (i_size > 0 && folio->index < end_index)
		goto out;
	end = folio_pos(folio) + (loff_t)offset + (loff_t)count;
	if (i_size >= end)
		goto out;
	trace_nfs_size_grow(inode, end);
	i_size_write(inode, end);
	NFS_I(inode)->cache_validity &= ~NFS_INO_INVALID_SIZE;
	nfs_inc_stats(inode, NFSIOS_EXTENDWRITE);
out:
	/* Atomically update timestamps if they are delegated to us. */
	nfs_update_delegated_mtime_locked(inode);
	spin_unlock(&inode->i_lock);
	nfs_fscache_invalidate(inode, 0);
}

/* A writeback failed: mark the page as bad, and invalidate the page cache */
static void nfs_set_pageerror(struct address_space *mapping)
{
	struct inode *inode = mapping->host;

	nfs_zap_mapping(mapping->host, mapping);
	/* Force file size revalidation */
	spin_lock(&inode->i_lock);
	nfs_set_cache_invalid(inode, NFS_INO_REVAL_FORCED |
					     NFS_INO_INVALID_CHANGE |
					     NFS_INO_INVALID_SIZE);
	spin_unlock(&inode->i_lock);
}

static void nfs_mapping_set_error(struct folio *folio, int error)
{
	struct address_space *mapping = folio->mapping;

	filemap_set_wb_err(mapping, error);
	if (mapping->host)
		errseq_set(&mapping->host->i_sb->s_wb_err,
			   error == -ENOSPC ? -ENOSPC : -EIO);
	nfs_set_pageerror(mapping);
}

/*
 * nfs_page_covers_folio
 * @req: struct nfs_page
 *
 * Return true if the request covers the whole folio.
 * Note that the caller should ensure all subrequests have been joined
 */
static bool nfs_page_group_covers_page(struct nfs_page *req)
{
	unsigned int len = nfs_folio_length(nfs_page_to_folio(req));

	return req->wb_pgbase == 0 && req->wb_bytes == len;
}

/* We can set the PG_uptodate flag if we see that a write request
 * covers the full page.
 */
static void nfs_mark_uptodate(struct nfs_page *req)
{
	struct folio *folio = nfs_page_to_folio(req);

	if (folio_test_uptodate(folio))
		return;
	if (!nfs_page_group_covers_page(req))
		return;
	folio_mark_uptodate(folio);
}

static int wb_priority(struct writeback_control *wbc)
{
	int ret = 0;

	if (wbc->sync_mode == WB_SYNC_ALL)
		ret = FLUSH_COND_STABLE;
	return ret;
}

/*
 * NFS congestion control
 *
 * Each nfs_client counts the bytes in WRITE RPCs it has outstanding. The
 * count is charged when a WRITE is sent (nfs_initiate_pgio()) and
 * uncharged when its header is freed. Above nfs_congestion_kb the client
 * is marked congested, and buffered writers to it wait until the count
 * drops back to three quarters of the limit.
 */

int nfs_congestion_kb;

static s64 nfs_congestion_on_thresh(void)
{
	int kb = READ_ONCE(nfs_congestion_kb);

	if (kb <= 0)
		return 0;
	return (s64)kb << 10;
}

static s64 nfs_congestion_off_thresh(void)
{
	s64 on = nfs_congestion_on_thresh();

	return on - (on >> 2);
}

static bool nfs_write_congested(struct nfs_client *clp)
{
	return test_bit(NFS_WCONG_CONGESTED, &clp->cl_wcong.flags);
}

static s64 nfs_write_inflight(struct nfs_client *clp)
{
	return atomic64_read(&clp->cl_wcong.inflight);
}

/**
 * nfs_write_congestion_charge - account a WRITE against its target client
 * @hdr: header of the WRITE about to be sent
 *
 * Charge the WRITE's byte count to the client it is sent to: the pNFS
 * data server if there is one, otherwise the MDS. O_DIRECT writes are
 * not charged, and neither is a header that has been charged already.
 *
 * If the header came from a descriptor that asked for congestion
 * feedback (pg_throttle) and the target client is congested, record the
 * client in the descriptor, unless an earlier WRITE already did. The
 * descriptor's slot is only touched here, synchronously during
 * submission, while the descriptor is known to be alive.
 */
void nfs_write_congestion_charge(struct nfs_pgio_header *hdr)
{
	struct nfs_client **feedback = hdr->wcong_feedback;
	struct nfs_write_congestion *wcong;
	struct nfs_client *clp;
	s64 inflight, limit;

	hdr->wcong_feedback = NULL;
	if (!(hdr->rw_mode & FMODE_WRITE) || hdr->dreq || hdr->wcong_clp ||
	    !hdr->args.count)
		return;

	clp = hdr->ds_clp ?: NFS_SERVER(hdr->inode)->nfs_client;
	refcount_inc(&clp->cl_count);
	hdr->wcong_clp = clp;
	hdr->wcong_bytes = hdr->args.count;

	wcong = &clp->cl_wcong;
	inflight = atomic64_add_return(hdr->wcong_bytes, &wcong->inflight);
	limit = nfs_congestion_on_thresh();
	if (inflight > limit &&
	    !test_and_set_bit(NFS_WCONG_CONGESTED, &wcong->flags))
		trace_nfs_write_congestion_on(clp, inflight, limit);

	if (feedback && !*feedback && nfs_write_congested(clp)) {
		refcount_inc(&clp->cl_count);
		*feedback = clp;
	}
}

/* Drop the descriptor's reference to a congested client, if any */
static void nfs_pageio_clear_congested(struct nfs_pageio_descriptor *pgio)
{
	struct nfs_client *clp = pgio->pg_congested_clp;

	if (clp) {
		pgio->pg_congested_clp = NULL;
		nfs_put_client(clp);
	}
}

/*
 * A WRITE from @pgio went to a congested client, but the writer won't
 * wait for it: report why, and drop the reference to the client.
 */
static void nfs_pageio_skip_congested(struct nfs_pageio_descriptor *pgio,
				      const struct writeback_control *wbc,
				      enum nfs_wcong_skip_reason reason)
{
	struct nfs_client *clp = pgio->pg_congested_clp;

	if (!clp)
		return;
	trace_nfs_write_congestion_skip(clp, pgio->pg_inode, wbc,
					nfs_write_inflight(clp), reason);
	nfs_pageio_clear_congested(pgio);
}

/* The longest that integrity writeback waits for congestion at a time */
#define NFS_WCONG_INTEGRITY_WAIT	HZ

/*
 * How long a writer waits for congestion to clear before it sends its
 * next WRITE anyway. Mounts that share a client share its congestion,
 * so the WRITEs that keep it congested may not be the writer's own:
 *
 * - A soft mount can share a client with a hard mount of the same
 *   server, whose WRITEs to a server that stopped responding are retried
 *   forever. Wait no longer than one of the soft mount's own requests
 *   would take to time out, so that its next WRITE times out and the
 *   writer sees the error.
 * - Integrity writeback sends its last WRITE without waiting (see
 *   nfs_writepages_wait_last()), so enough fsync() callers of small files
 *   can keep a client congested while a writer of a large one waits for
 *   it to clear. Send another WRITE at least once a second.
 */
static long nfs_write_congestion_timeout(struct inode *inode,
					 const struct writeback_control *wbc)
{
	struct nfs_server *server = NFS_SERVER(inode);
	const struct rpc_timeout *to = server->client->cl_timeout;
	long timeout = MAX_SCHEDULE_TIMEOUT;

	if (server->flags & (NFS_MOUNT_SOFT | NFS_MOUNT_SOFTERR))
		timeout = min_t(unsigned long, to->to_initval *
				(to->to_retries + 1), MAX_SCHEDULE_TIMEOUT);
	if (wbc->sync_mode == WB_SYNC_ALL)
		timeout = min_t(long, timeout, NFS_WCONG_INTEGRITY_WAIT);
	return timeout;
}

/*
 * Wait for the congestion that a WRITE from @pgio ran into to clear, or
 * for nfs_write_congestion_timeout().
 *
 * Return: 0, also if the wait timed out, or -ERESTARTSYS if it was
 * interrupted by a fatal signal.
 */
static int nfs_pageio_wait_congested(struct nfs_pageio_descriptor *pgio,
				     const struct writeback_control *wbc)
{
	struct nfs_client *clp = pgio->pg_congested_clp;
	struct inode *inode = pgio->pg_inode;
	ktime_t start = ktime_get();
	long ret;

	pgio->pg_congested_clp = NULL;
	trace_nfs_write_congestion_wait(clp, inode, wbc,
					nfs_write_inflight(clp),
					nfs_congestion_off_thresh());
	ret = wait_event_killable_timeout(clp->cl_wcong.wait,
					  !nfs_write_congested(clp),
					  nfs_write_congestion_timeout(inode, wbc));
	if (ret > 0)
		ret = 0;
	else if (ret == 0)
		ret = -ETIMEDOUT;
	trace_nfs_write_congestion_wait_done(clp, inode, wbc,
					     nfs_write_inflight(clp),
					     start, ret);
	nfs_put_client(clp);
	return ret == -ETIMEDOUT ? 0 : ret;
}

/*
 * A WRITE sent from @pgio went to a congested client. Send what the
 * descriptor still holds first: those requests are locked and their
 * folios are under writeback, so anyone waiting on them would otherwise
 * also wait out the congestion. Then wait for the congestion to clear.
 * Nothing is held across the wait.
 *
 * Return: 0; the error from sending, without waiting; or -ERESTARTSYS
 * if the wait was interrupted by a fatal signal.
 */
static int nfs_writepages_throttle(struct nfs_pageio_descriptor *pgio,
				   const struct writeback_control *wbc)
{
	pgio->pg_moreio = 1;
	nfs_pageio_complete(pgio);

	/*
	 * Report a failure to send now. The next nfs_do_writepage() would
	 * report it too, but this may have been the last folio.
	 */
	if (pgio->pg_error < 0) {
		nfs_pageio_skip_congested(pgio, wbc,
					  NFS_WCONG_SKIP_SEND_ERROR);
		return pgio->pg_error;
	}
	return nfs_pageio_wait_congested(pgio, wbc);
}

/*
 * The last WRITE of a pass, sent by the final nfs_pageio_complete(), may
 * have gone to a congested client too. In background writeback, wait for
 * that: otherwise a flusher working through small files, each sent in a
 * single WRITE from there, would never wait. The same goes for @eager
 * writeback: write() on a write=eager mount sends a write of up to wsize
 * in this one WRITE, and doesn't wait for it. Other integrity writeback
 * goes on to wait for its own WRITEs, so don't make it wait for other
 * files' as well. Nor wait if the final send failed, just as
 * nfs_writepages_throttle() doesn't, or after a fatal signal, or if the
 * caller asked not to wait (@nowait, a flush through nfs_flush_mapping()).
 *
 * Return: true if a fatal signal interrupted the wait.
 */
static bool nfs_writepages_wait_last(struct nfs_pageio_descriptor *pgio,
				     const struct writeback_control *wbc,
				     bool killed, bool eager, bool nowait)
{
	enum nfs_wcong_skip_reason reason;

	if (!pgio->pg_congested_clp)
		return false;
	if (killed)
		reason = NFS_WCONG_SKIP_SIGNAL;
	else if (pgio->pg_error)
		reason = NFS_WCONG_SKIP_SEND_ERROR;
	else if (nowait)
		reason = NFS_WCONG_SKIP_NOWAIT;
	else if (wbc->sync_mode != WB_SYNC_NONE && !eager)
		reason = NFS_WCONG_SKIP_INTEGRITY;
	else
		return nfs_pageio_wait_congested(pgio, wbc) != 0;
	nfs_pageio_skip_congested(pgio, wbc, reason);
	return false;
}

/**
 * nfs_write_congestion_uncharge - release the charge taken for a WRITE
 * @hdr: header being freed
 */
void nfs_write_congestion_uncharge(struct nfs_pgio_header *hdr)
{
	struct nfs_client *clp = hdr->wcong_clp;
	struct nfs_write_congestion *wcong;
	s64 inflight, limit;

	if (!clp)
		return;
	hdr->wcong_clp = NULL;

	wcong = &clp->cl_wcong;
	inflight = atomic64_sub_return(hdr->wcong_bytes, &wcong->inflight);
	limit = nfs_congestion_off_thresh();
	if (inflight <= limit &&
	    test_and_clear_bit(NFS_WCONG_CONGESTED, &wcong->flags)) {
		trace_nfs_write_congestion_off(clp, inflight, limit);
		wake_up_all(&wcong->wait);
	}
	nfs_put_client(clp);
}

static void nfs_page_end_writeback(struct nfs_page *req)
{
	if (nfs_page_group_sync_on_bit(req, PG_WB_END)) {
		nfs_unlock_request(req);
		folio_end_writeback_no_dropbehind(nfs_page_to_folio(req));
	} else
		nfs_unlock_request(req);
}

/*
 * nfs_destroy_unlinked_subrequests - destroy recently unlinked subrequests
 *
 * @destroy_list - request list (using wb_this_page) terminated by @old_head
 * @old_head - the old head of the list
 *
 * All subrequests must be locked and removed from all lists, so at this point
 * they are only "active" in this function, and possibly in nfs_wait_on_request
 * with a reference held by some other context.
 */
static void
nfs_destroy_unlinked_subrequests(struct nfs_page *destroy_list,
				 struct nfs_page *old_head,
				 struct inode *inode)
{
	while (destroy_list) {
		struct nfs_page *subreq = destroy_list;

		destroy_list = (subreq->wb_this_page == old_head) ?
				   NULL : subreq->wb_this_page;

		/* Note: lock subreq in order to change subreq->wb_head */
		nfs_page_set_headlock(subreq);
		WARN_ON_ONCE(old_head != subreq->wb_head);

		/* make sure old group is not used */
		subreq->wb_this_page = subreq;
		subreq->wb_head = subreq;

		clear_bit(PG_REMOVE, &subreq->wb_flags);

		/* Note: races with nfs_page_group_destroy() */
		if (!kref_read(&subreq->wb_kref)) {
			/* Check if we raced with nfs_page_group_destroy() */
			if (test_and_clear_bit(PG_TEARDOWN, &subreq->wb_flags)) {
				nfs_page_clear_headlock(subreq);
				nfs_free_request(subreq);
			} else
				nfs_page_clear_headlock(subreq);
			continue;
		}
		nfs_page_clear_headlock(subreq);

		nfs_release_request(old_head);

		if (test_and_clear_bit(PG_INODE_REF, &subreq->wb_flags)) {
			nfs_release_request(subreq);
			nfs_request_uncount(inode, subreq);
		}

		/* subreq is now totally disconnected from page group or any
		 * write / commit lists. last chance to wake any waiters */
		nfs_unlock_and_release_request(subreq);
	}
}

/*
 * nfs_join_page_group - destroy subrequests of the head req
 * @head: the page used to lookup the "page group" of nfs_page structures
 * @inode: Inode to which the request belongs.
 *
 * This function joins all sub requests to the head request by first
 * locking all requests in the group, cancelling any pending operations
 * and finally updating the head request to cover the whole range covered by
 * the (former) group.  All subrequests are removed from any write or commit
 * lists, unlinked from the group and destroyed.
 */
void nfs_join_page_group(struct nfs_page *head, struct nfs_commit_info *cinfo,
			 struct inode *inode)
{
	struct nfs_page *subreq;
	struct nfs_page *destroy_list = NULL;
	unsigned int pgbase, off, bytes;

	pgbase = head->wb_pgbase;
	bytes = head->wb_bytes;
	off = head->wb_offset;
	for (subreq = head->wb_this_page; subreq != head;
			subreq = subreq->wb_this_page) {
		/* Subrequests should always form a contiguous range */
		if (pgbase > subreq->wb_pgbase) {
			off -= pgbase - subreq->wb_pgbase;
			bytes += pgbase - subreq->wb_pgbase;
			pgbase = subreq->wb_pgbase;
		}
		bytes = max(subreq->wb_pgbase + subreq->wb_bytes
				- pgbase, bytes);
	}

	/* Set the head request's range to cover the former page group */
	head->wb_pgbase = pgbase;
	head->wb_bytes = bytes;
	head->wb_offset = off;

	/* Now that all requests are locked, make sure they aren't on any list.
	 * Commit list removal accounting is done after locks are dropped */
	subreq = head;
	do {
		nfs_clear_request_commit(cinfo, subreq);
		subreq = subreq->wb_this_page;
	} while (subreq != head);

	/* unlink subrequests from head, destroy them later */
	if (head->wb_this_page != head) {
		/* destroy list will be terminated by head */
		destroy_list = head->wb_this_page;
		head->wb_this_page = head;
	}

	nfs_destroy_unlinked_subrequests(destroy_list, head, inode);
}

/**
 * nfs_wait_on_request - Wait for a request to complete.
 * @req: request to wait upon.
 *
 * Interruptible by fatal signals only.
 * The user is responsible for holding a count on the request.
 */
static int nfs_wait_on_request(struct nfs_page *req)
{
	if (!test_bit(PG_BUSY, &req->wb_flags))
		return 0;
	set_bit(PG_CONTENDED2, &req->wb_flags);
	smp_mb__after_atomic();
	return wait_on_bit_io(&req->wb_flags, PG_BUSY,
			      TASK_UNINTERRUPTIBLE);
}

/*
 * nfs_unroll_locks -  unlock all newly locked reqs and wait on @req
 * @head: head request of page group, must be holding head lock
 * @req: request that couldn't lock and needs to wait on the req bit lock
 *
 * This is a helper function for nfs_lock_and_join_requests
 * returns 0 on success, < 0 on error.
 */
static void
nfs_unroll_locks(struct nfs_page *head, struct nfs_page *req)
{
	struct nfs_page *tmp;

	/* relinquish all the locks successfully grabbed this run */
	for (tmp = head->wb_this_page ; tmp != req; tmp = tmp->wb_this_page) {
		if (!kref_read(&tmp->wb_kref))
			continue;
		nfs_unlock_and_release_request(tmp);
	}
}

/*
 * nfs_page_group_lock_subreq -  try to lock a subrequest
 * @head: head request of page group
 * @subreq: request to lock
 * @nonblock: fail with -EAGAIN instead of waiting for a locked request
 *
 * This is a helper function for nfs_lock_and_join_requests which
 * must be called with the head request and page group both locked.
 * On error, it returns with the page group unlocked.
 */
static int
nfs_page_group_lock_subreq(struct nfs_page *head, struct nfs_page *subreq,
			   bool nonblock)
{
	int ret;

	if (!kref_get_unless_zero(&subreq->wb_kref))
		return 0;
	while (!nfs_lock_request(subreq)) {
		nfs_page_group_unlock(head);
		ret = -EAGAIN;
		if (!nonblock)
			ret = nfs_wait_on_request(subreq);
		if (!ret)
			ret = nfs_page_group_lock(head);
		if (ret < 0) {
			nfs_unroll_locks(head, subreq);
			nfs_release_request(subreq);
			return ret;
		}
	}
	return 0;
}

/*
 * nfs_lock_and_join_requests - join all subreqs to the head req
 * @folio: the folio used to lookup the "page group" of nfs_page structures
 * @nonblock: fail with -EAGAIN instead of waiting for a locked request
 *
 * This function joins all sub requests to the head request by first
 * locking all requests in the group, cancelling any pending operations
 * and finally updating the head request to cover the whole range covered by
 * the (former) group.  All subrequests are removed from any write or commit
 * lists, unlinked from the group and destroyed.
 *
 * Returns a locked, referenced pointer to the head request - which after
 * this call is guaranteed to be the only request associated with the page.
 * Returns NULL if no requests are found for @folio, or a ERR_PTR if an
 * error was encountered.
 */
static struct nfs_page *nfs_lock_and_join_requests(struct folio *folio,
						   bool nonblock)
{
	struct inode *inode = folio->mapping->host;
	struct nfs_page *head, *subreq;
	struct nfs_commit_info cinfo;
	int ret;

	/*
	 * A reference is taken only on the head request which acts as a
	 * reference to the whole page group - the group will not be destroyed
	 * until the head reference is released.
	 */
retry:
	head = nfs_folio_find_head_request(folio);
	if (!head)
		return NULL;

	while (!nfs_lock_request(head)) {
		ret = -EAGAIN;
		if (!nonblock)
			ret = nfs_wait_on_request(head);
		if (ret < 0) {
			nfs_release_request(head);
			return ERR_PTR(ret);
		}
	}

	ret = nfs_page_group_lock(head);
	if (ret < 0)
		goto out_unlock;

	/* Ensure that nobody removed the request before we locked it */
	if (head != folio->private) {
		nfs_page_group_unlock(head);
		nfs_unlock_and_release_request(head);
		goto retry;
	}

	/*
	 * Waiting for a subrequest drops the page group lock. Cancel the
	 * removal first, so that the group isn't torn down meanwhile. Once
	 * cancelled, it can't be undone: a nonblocking call, which may fail
	 * here, holds the page group lock throughout, and cancels after.
	 */
	if (!nonblock)
		nfs_cancel_remove_inode(head, inode);

	/* lock each request in the page group */
	for (subreq = head->wb_this_page;
	     subreq != head;
	     subreq = subreq->wb_this_page) {
		ret = nfs_page_group_lock_subreq(head, subreq, nonblock);
		if (ret < 0)
			goto out_unlock;
	}
	if (nonblock)
		nfs_cancel_remove_inode(head, inode);

	nfs_page_group_unlock(head);

	nfs_init_cinfo_from_inode(&cinfo, inode);
	nfs_join_page_group(head, &cinfo, inode);
	return head;

out_unlock:
	nfs_unlock_and_release_request(head);
	return ERR_PTR(ret);
}

static void nfs_write_error(struct nfs_page *req, int error)
{
	struct nfs_open_context *ctx;

	/* The caller may be writeback, which must not release the context */
	ctx = get_nfs_open_context(nfs_req_openctx(req));
	trace_nfs_write_error(nfs_page_to_inode(req), req, error);
	nfs_mapping_set_error(nfs_page_to_folio(req), error);
	nfs_inode_remove_request(req);
	nfs_page_end_writeback(req);
	nfs_release_request(req);
	put_nfs_open_context_async(ctx);
}

/*
 * Find an associated nfs write request, and prepare to flush it out
 * May return an error if the user signalled nfs_wait_on_request().
 */
static int nfs_do_writepage(struct folio *folio, struct writeback_control *wbc,
		struct nfs_pageio_descriptor *pgio)
{
	struct nfs_page *req;
	int ret;

	nfs_pageio_cond_complete(pgio, folio->index);

	req = nfs_lock_and_join_requests(folio, false);
	if (!req)
		return 0;
	if (IS_ERR(req))
		return PTR_ERR(req);

	trace_nfs_do_writepage(req);
	folio_start_writeback(folio);
	WARN_ON_ONCE(test_bit(PG_CLEAN, &req->wb_flags));

	/* If there is a fatal error that covers this write, just exit */
	ret = pgio->pg_error;
	if (nfs_error_is_fatal_on_server(ret))
		goto out_launder;

	if (!nfs_pageio_add_request(pgio, req)) {
		ret = pgio->pg_error;
		/*
		 * Remove the problematic req upon fatal errors on the server
		 */
		if (nfs_error_is_fatal_on_server(ret))
			goto out_launder;
		folio_redirty_for_writepage(wbc, folio);
		nfs_redirty_request(req);
		pgio->pg_error = 0;
		return ret;
	}

	nfs_add_stats(folio->mapping->host, NFSIOS_WRITEPAGES, 1);
	return 0;

out_launder:
	nfs_write_error(req, ret);
	return 0;
}

/*
 * Write an mmapped page to the server.
 */
static int nfs_writepage_locked(struct folio *folio,
				struct writeback_control *wbc)
{
	struct nfs_pageio_descriptor pgio;
	struct inode *inode = folio->mapping->host;
	int err;

	nfs_inc_stats(inode, NFSIOS_VFSWRITEPAGE);
	nfs_pageio_init_write(&pgio, inode, 0, false,
			      &nfs_async_write_completion_ops);
	err = nfs_do_writepage(folio, wbc, &pgio);
	pgio.pg_error = 0;
	nfs_pageio_complete(&pgio);
	return err;
}

static void nfs_io_completion_commit(void *inode)
{
	nfs_commit_inode(inode, 0);
}

/*
 * A flush that stops at write congestion instead of waiting for it:
 * nfs_flush_nowait(), and the work items that finish what it leaves. With
 * @unthrottled, it neither waits nor stops.
 * Writeback has to go through do_writepages(), which maintains the bdi's
 * bandwidth estimate, so nfs_flush_mapping() can only hand this to
 * nfs_writepages() through the inode. It is found by task.
 */
struct nfs_flush_ctx {
	struct list_head	list;		/* on nfs_inode->flush_ctxs */
	struct task_struct	*task;		/* task doing the flush */
	int			how;		/* FLUSH_* flags to add, as wb_priority() */
	bool			unthrottled;	/* ignore congestion */
	struct nfs_client	*congested_clp;	/* set if the flush stopped */
};

/* Find the flush context that the current task set up for @inode, if any */
static struct nfs_flush_ctx *nfs_flush_ctx_find(struct inode *inode)
{
	struct nfs_inode *nfsi = NFS_I(inode);
	struct nfs_flush_ctx *pos, *ctx = NULL;

	/* A task adds its own context before it gets here */
	if (list_empty(&nfsi->flush_ctxs))
		return NULL;
	spin_lock(&inode->i_lock);
	list_for_each_entry(pos, &nfsi->flush_ctxs, list) {
		if (pos->task == current) {
			ctx = pos;
			break;
		}
	}
	spin_unlock(&inode->i_lock);
	return ctx;
}

/*
 * Stop instead of waiting for congestion, and pass the reference to the
 * congested client on to @ctx, so that the caller can wait for it.
 */
static void nfs_writepages_stop(struct nfs_pageio_descriptor *pgio,
				struct writeback_control *wbc,
				struct nfs_flush_ctx *ctx)
{
	struct nfs_client *clp = pgio->pg_congested_clp;

	trace_nfs_write_congestion_stop(clp, nfs_write_inflight(clp),
					nfs_congestion_on_thresh());
	if (!ctx->congested_clp) {
		ctx->congested_clp = clp;
		pgio->pg_congested_clp = NULL;
	} else {
		nfs_pageio_clear_congested(pgio);
	}
	wbc->nr_to_write = 0;
}

int nfs_writepages(struct address_space *mapping, struct writeback_control *wbc)
{
	struct inode *inode = mapping->host;
	struct nfs_flush_ctx *ctx = nfs_flush_ctx_find(inode);
	struct nfs_pageio_descriptor pgio;
	struct nfs_io_completion *ioc = NULL;
	unsigned int mntflags = NFS_SERVER(inode)->flags;
	/*
	 * On a write=eager mount, writeback other than the flusher's and
	 * sync(2)'s: that started by write(), and also by fsync() and close()
	 */
	bool eager = mntflags & NFS_MOUNT_WRITE_EAGER && !wbc->for_kupdate &&
		     !wbc->for_background && !wbc->for_sync;
	bool killed = false, stopped = false;
	int priority = 0;
	int err;

	trace_nfs_writepages(inode, wbc->range_start, wbc->range_end - wbc->range_start);

	nfs_inc_stats(inode, NFSIOS_VFSWRITEPAGES);

	if (!eager) {
		ioc = nfs_io_completion_alloc(GFP_KERNEL);
		if (ioc)
			nfs_io_completion_init(ioc, nfs_io_completion_commit,
					       inode);
		priority = wb_priority(wbc) | (ctx ? ctx->how : 0);
	}

	/* A flush through nfs_flush_mapping() doesn't chase new folios */
	if (ctx)
		wbc->tagged_writepages = 1;

	do {
		struct folio *folio = NULL;

		nfs_pageio_init_write(&pgio, inode, priority, false,
				      &nfs_async_write_completion_ops);
		pgio.pg_io_completion = ioc;
		pgio.pg_throttle = !(ctx && ctx->unthrottled);
		while ((folio = writeback_iter(mapping, wbc, folio, &err))) {
			err = nfs_do_writepage(folio, wbc, &pgio);
			folio_unlock(folio);
			if (!pgio.pg_congested_clp)
				continue;
			/*
			 * Stop instead of waiting: with nr_to_write at zero,
			 * writeback_iter() releases its batch and returns
			 * NULL. Folios not reached stay dirty.
			 */
			if (ctx) {
				nfs_writepages_stop(&pgio, wbc, ctx);
				stopped = true;
				continue;
			}
			/*
			 * Throttle before sending more. On a fatal signal,
			 * stop waiting and let writeback_iter() see the
			 * error so that it releases its folio batch.
			 */
			if (err || killed) {
				nfs_pageio_skip_congested(&pgio, wbc, killed ?
						NFS_WCONG_SKIP_SIGNAL :
						NFS_WCONG_SKIP_WB_ERROR);
				continue;
			}
			err = nfs_writepages_throttle(&pgio, wbc);
			if (err == -ERESTARTSYS)
				killed = true;
		}
		pgio.pg_error = 0;
		nfs_pageio_complete(&pgio);
		if (nfs_writepages_wait_last(&pgio, wbc, killed, eager, ctx))
			killed = true;
		if (err == -EAGAIN && mntflags & NFS_MOUNT_SOFTERR)
			break;
	} while (err < 0 && !nfs_error_is_fatal(err) && !killed && !stopped);
	nfs_io_completion_put(ioc);

	/*
	 * In integrity writeback, writeback_iter() reports the first error
	 * it saw, which may hide the signal.
	 */
	if (killed)
		err = -ERESTARTSYS;

	if (err > 0)
		err = 0;
	trace_nfs_writepages_done(inode, wbc->range_start, wbc->range_end - wbc->range_start, err);
	return err;
}

/*
 * WB_SYNC_NONE writeback of the whole of @mapping, which stops, instead
 * of waiting, once a WRITE goes to a congested client. If it stops, it
 * leaves a reference to that client in @ctx->congested_clp.
 */
static int nfs_flush_mapping(struct address_space *mapping,
			     struct nfs_flush_ctx *ctx)
{
	struct inode *inode = mapping->host;
	int ret;

	ctx->congested_clp = NULL;
	if (!mapping_tagged(mapping, PAGECACHE_TAG_DIRTY))
		return 0;

	ctx->task = current;
	spin_lock(&inode->i_lock);
	list_add(&ctx->list, &NFS_I(inode)->flush_ctxs);
	spin_unlock(&inode->i_lock);

	ret = filemap_flush(mapping);

	spin_lock(&inode->i_lock);
	list_del(&ctx->list);
	spin_unlock(&inode->i_lock);
	return ret;
}

/*
 * nfs_flush_async() work items can run long writeback passes. Keep them
 * off the system workqueues, and let module exit wait for them. They
 * write back dirty data, which reclaim may be waiting for, so give the
 * workqueue a rescuer, as bdi_wq has.
 */
static struct workqueue_struct *nfs_flush_wq;

static struct inode *nfs_flush_async_inode(struct nfs_flush_async *fa)
{
	return &container_of(fa, struct nfs_inode, flush_async)->vfs_inode;
}

/* The congestion on fa->wait_clp has cleared: run the work item again */
static int nfs_flush_async_wake(struct wait_queue_entry *wait,
				unsigned int mode, int sync, void *key)
{
	struct nfs_flush_async *fa =
		container_of(wait, struct nfs_flush_async, wait);

	list_del_init(&wait->entry);
	queue_work(nfs_flush_wq, &fa->work);
	return 1;
}

/*
 * Wait for the congestion on @clp to clear without tying up a worker: put
 * @fa on the client's waitqueue, and let the wakeup queue the work item.
 * Takes over the caller's reference to @clp. Once this returns true, the
 * caller must not touch @fa again, except to return from the work item.
 *
 * Return: true if @fa waits for the wakeup, false if the congestion has
 * already cleared.
 */
static bool nfs_flush_async_park(struct nfs_flush_async *fa,
				 struct nfs_client *clp)
{
	struct wait_queue_head *wq = &clp->cl_wcong.wait;

	/*
	 * Check and add under the waitqueue lock: once @fa is on the queue,
	 * a wakeup can run the work item, which may drop the last reference
	 * to @clp, and to the inode that holds @fa.
	 * nfs_write_congestion_uncharge() clears the flag before it takes
	 * the lock to wake us, so either we see the flag clear or the wakeup
	 * sees the entry.
	 */
	spin_lock_irq(&wq->lock);
	if (nfs_write_congested(clp)) {
		fa->wait_clp = clp;
		__add_wait_queue_entry_tail(wq, &fa->wait);
		spin_unlock_irq(&wq->lock);
		return true;
	}
	spin_unlock_irq(&wq->lock);
	nfs_put_client(clp);
	return false;
}

static void nfs_flush_notify_commit(struct inode *inode);

static void nfs_flush_async_work(struct work_struct *work)
{
	struct nfs_flush_async *fa =
		container_of(work, struct nfs_flush_async, work);
	struct inode *inode = nfs_flush_async_inode(fa);
	struct super_block *sb = inode->i_sb;
	unsigned long *flags = &NFS_I(inode)->flags;
	struct nfs_flush_ctx ctx = { };
	int ret;

	/* Queued by nfs_flush_async_wake(), which can't drop the reference */
	if (fa->wait_clp) {
		nfs_put_client(fa->wait_clp);
		fa->wait_clp = NULL;
	}

	for (;;) {
		clear_bit(NFS_INO_FLUSH_ASYNC_AGAIN, flags);
		/*
		 * Clear the bit before looking for dirty folios, so that a
		 * request for data dirtied after this pass started its
		 * lookup is seen by the check below.
		 */
		smp_mb__after_atomic();
		/* A recalled delegation's return waits for this */
		ctx.unthrottled = test_bit(NFS_INO_FLUSH_UNTHROTTLED, flags);
		ret = nfs_flush_mapping(inode->i_mapping, &ctx);
		trace_nfs_flush_async_done(inode, ret);
		/*
		 * Stopped at congestion: carry on when it clears. Requests
		 * made meanwhile find NFS_INO_FLUSH_ASYNC still set.
		 */
		if (ctx.congested_clp) {
			if (nfs_flush_async_park(fa, ctx.congested_clp))
				return;
			continue;
		}
		if (test_bit(NFS_INO_FLUSH_ASYNC_AGAIN, flags))
			continue;
		/*
		 * Give up ownership, then look again: a request that set
		 * the AGAIN bit before we cleared NFS_INO_FLUSH_ASYNC found
		 * it set and relies on us. If someone else has already taken
		 * NFS_INO_FLUSH_ASYNC, they will do it.
		 */
		clear_bit(NFS_INO_FLUSH_ASYNC, flags);
		/* Pairs with set_bit() + test_and_set_bit() in nfs_flush_async() */
		smp_mb__after_atomic();
		if (!test_bit(NFS_INO_FLUSH_ASYNC_AGAIN, flags) ||
		    test_and_set_bit(NFS_INO_FLUSH_ASYNC, flags))
			break;
	}
	/* Send the COMMITs that a notification waits for */
	nfs_flush_notify_commit(inode);
	/*
	 * @fa may be gone after the iput(). If NFS_INO_FLUSH_ASYNC has been
	 * taken again, the new owner holds its own reference, and its run
	 * of the work item waits until this one returns.
	 */
	iput(inode);
	nfs_sb_deactive(sb);
}

/* nfs_flush_async(), even if nothing is dirty: the work item sends COMMITs */
static void __nfs_flush_async(struct inode *inode, struct nfs_client *clp)
{
	unsigned long *flags = &NFS_I(inode)->flags;
	struct nfs_flush_async *fa = &NFS_I(inode)->flush_async;

	if (!S_ISREG(inode->i_mode))
		goto out_put;

	set_bit(NFS_INO_FLUSH_ASYNC_AGAIN, flags);
	if (test_and_set_bit(NFS_INO_FLUSH_ASYNC, flags))
		goto out_put;

	/* The caller holds a reference, so an iput() here can't be the last */
	if (!igrab(inode))
		goto out_clear;
	/* Keep the superblock alive too: an inode reference doesn't */
	if (!nfs_sb_active(inode->i_sb))
		goto out_iput;
	trace_nfs_flush_async_queue(inode, 0);
	if (!clp || !nfs_flush_async_park(fa, clp))
		queue_work(nfs_flush_wq, &fa->work);
	return;

out_iput:
	iput(inode);
out_clear:
	clear_bit(NFS_INO_FLUSH_ASYNC, flags);
out_put:
	nfs_put_client(clp);
}

/*
 * nfs_flush_async - finish a stopped flush from a work item
 * @inode: inode to write back
 * @clp: congested client that stopped the flush, or NULL; its reference
 *	passes to this function
 *
 * Once the congestion on @clp clears, or right away if @clp is NULL,
 * write back the whole file from a work item. Like nfs_flush_nowait(),
 * the work item stops when a WRITE goes to a congested client, and then
 * waits for that congestion to clear on the client's waitqueue rather
 * than in a worker, so that an unreachable server can't tie up the
 * workqueue. Each inode has at most
 * one such work item; a request made while one is queued, running or
 * waiting makes it go round again instead of queueing another.
 *
 * The work item is embedded in the nfs_inode, so that queueing it needs
 * no allocation: a return of a write delegation waits for this writeback.
 * It fails only if the inode or the superblock is going away. The caller
 * must hold a reference to @inode.
 */
static void nfs_flush_async(struct inode *inode, struct nfs_client *clp)
{
	if (!mapping_tagged(inode->i_mapping, PAGECACHE_TAG_DIRTY)) {
		nfs_put_client(clp);
		return;
	}
	__nfs_flush_async(inode, clp);
}

/* Set up an nfs_inode's nfs_flush_async() work item */
void nfs_flush_async_init(struct nfs_inode *nfsi)
{
	struct nfs_flush_async *fa = &nfsi->flush_async;

	INIT_WORK(&fa->work, nfs_flush_async_work);
	init_waitqueue_func_entry(&fa->wait, nfs_flush_async_wake);
	INIT_LIST_HEAD(&fa->wait.entry);
	fa->wait_clp = NULL;
}

/**
 * nfs_flush_nowait - start writeback without waiting on congestion
 * @mapping: address space to flush
 *
 * Start writeback of all dirty data in @mapping, like filemap_flush(),
 * but never wait for write congestion to clear. Once a WRITE goes to a
 * congested client, stop, and leave the folios not yet reached to a work
 * item that writes them back once the congestion has cleared.
 *
 * A file that fits in one WRITE is sent FILE_SYNC, as WB_SYNC_ALL
 * writeback would, so that it needs no COMMIT, except on a mount with
 * write=eager or write=wait, where it is sent UNSTABLE.
 *
 * Return: 0, or a negative errno if starting writeback failed.
 */
int nfs_flush_nowait(struct address_space *mapping)
{
	struct nfs_flush_ctx ctx = { .how = FLUSH_COND_STABLE };
	int ret;

	ret = nfs_flush_mapping(mapping, &ctx);
	if (ctx.congested_clp)
		nfs_flush_async(mapping->host, ctx.congested_clp);
	return ret;
}
EXPORT_SYMBOL_GPL(nfs_flush_nowait);

/**
 * nfs_requests_mark_closed - note a close() under a write delegation
 * @inode: inode of the file being closed
 *
 * Mark the requests that @inode holds now as holding data written before
 * a close(), which nfs_requests_before_close() counts until they are
 * gone. Every byte written before the close() is in one of them, or
 * already on the server: write() puts its data in a request at once, and
 * so does a store through a shared mapping, which faults again once its
 * folio's writeback has started. A request also goes once its WRITE or
 * COMMIT has failed.
 */
void nfs_requests_mark_closed(struct inode *inode)
{
	struct nfs_inode *nfsi = NFS_I(inode);

	spin_lock(&inode->i_mapping->i_private_lock);
	nfsi->req_gen++;
	WRITE_ONCE(nfsi->nreq_before_close,
		   nfsi->nreq_before_close + nfsi->nreq_since_close);
	nfsi->nreq_since_close = 0;
	spin_unlock(&inode->i_mapping->i_private_lock);
}
EXPORT_SYMBOL_GPL(nfs_requests_mark_closed);

/**
 * nfs_requests_before_close - count requests from before the last close()
 * @inode: inode to check
 *
 * Return: the number of requests that @inode holds that were made before
 * the last nfs_requests_mark_closed(). Once it is 0, all data written
 * before that close() is on the server, or its WRITE or COMMIT failed and
 * the error has been recorded in the open context or the mapping.
 */
unsigned long nfs_requests_before_close(struct inode *inode)
{
	return READ_ONCE(NFS_I(inode)->nreq_before_close);
}
EXPORT_SYMBOL_GPL(nfs_requests_before_close);

/* Tell whoever set NFS_INO_WB_NOTIFY, once */
static void nfs_flush_notify_done(struct inode *inode)
{
	unsigned long *flags = &NFS_I(inode)->flags;

	/*
	 * Pairs with smp_mb__after_atomic() in nfs_flush_notify(): either
	 * it sees the count at 0, or we see the bit set.
	 */
	smp_mb();
	if (test_bit(NFS_INO_WB_NOTIFY, flags) &&
	    test_and_clear_bit(NFS_INO_WB_NOTIFY, flags) &&
	    NFS_PROTO(inode)->writeback_done)
		NFS_PROTO(inode)->writeback_done(inode);
}

/*
 * Can the requests from before the last close() all be waiting for a
 * COMMIT, with none in flight? Another writer to the file can keep it
 * under writeback without a break, and then the page cache tags never
 * show that those requests have been written: count them instead.
 * ncommit also counts requests made since the close(), so this can be
 * true early, and a COMMIT then goes out before those requests are all
 * on the commit list. But it is never false once they are all there.
 */
static bool nfs_flush_notify_commit_due(struct inode *inode)
{
	struct nfs_mds_commit_info *cinfo = &NFS_I(inode)->commit_info;

	return !atomic_read(&cinfo->rpcs_out) &&
	       atomic_long_read(&cinfo->ncommit) >=
	       nfs_requests_before_close(inode);
}

/*
 * If someone asked to hear when the data written before the last close()
 * is on the server (NFS_INO_WB_NOTIFY), and it is, tell them. Otherwise,
 * with @kick set, and nothing under writeback or a COMMIT due, move it
 * along: run the nfs_flush_async() work item, which flushes data that is
 * dirty, as when it was dirtied again under writeback, which WB_SYNC_NONE
 * writeback skips, and then sends the COMMITs that are left. Called when
 * WRITEs and COMMITs complete, and by nfs_flush_notify().
 *
 * Never send a COMMIT from here. This runs in the state manager, and in
 * the completion of a COMMIT, and LOCALIO would run the COMMIT inline in
 * either: an fsync() on the server's file, which could stall the state
 * manager for every other file of the client, or recurse through this
 * function again. The work item runs on a WQ_MEM_RECLAIM workqueue, from
 * which LOCALIO hands its COMMITs to nfslocaliod instead.
 */
static void nfs_flush_notify_check(struct inode *inode, bool kick)
{
	/* Pairs with smp_mb__after_atomic() in nfs_flush_notify() */
	smp_mb();
	if (!test_bit(NFS_INO_WB_NOTIFY, &NFS_I(inode)->flags))
		return;
	if (!nfs_requests_before_close(inode)) {
		nfs_flush_notify_done(inode);
		return;
	}
	if (!kick)
		return;
	if (mapping_tagged(inode->i_mapping, PAGECACHE_TAG_WRITEBACK) &&
	    !nfs_flush_notify_commit_due(inode))
		return;
	__nfs_flush_async(inode, NULL);
}

/*
 * The end of an nfs_flush_async() work item: check as
 * nfs_flush_notify_check() does, and send the COMMITs that are left if
 * nothing is under writeback or dirty, or if a COMMIT is due anyway.
 * Don't flush again: if this pass left data dirty, a WRITE completion
 * kicks, and if it failed, flushing again at once would just spin.
 */
static void nfs_flush_notify_commit(struct inode *inode)
{
	struct address_space *mapping = inode->i_mapping;

	/* Pairs with smp_mb__after_atomic() in nfs_flush_notify() */
	smp_mb();
	if (!test_bit(NFS_INO_WB_NOTIFY, &NFS_I(inode)->flags))
		return;
	if (!nfs_requests_before_close(inode)) {
		nfs_flush_notify_done(inode);
		return;
	}
	if ((mapping_tagged(mapping, PAGECACHE_TAG_WRITEBACK) ||
	     mapping_tagged(mapping, PAGECACHE_TAG_DIRTY)) &&
	    !nfs_flush_notify_commit_due(inode))
		return;
	nfs_commit_inode(inode, 0);
}

/**
 * nfs_flush_notify - write back a file, and report when it is done
 * @inode: inode to write back
 *
 * Start writeback of @inode as nfs_flush_async_start() does, and once all
 * data written before the last close() under a write delegation is on the
 * server, written FILE_SYNC or committed, or its WRITE or COMMIT has
 * failed, call ->writeback_done(). That may be before this returns.
 * Nothing waits: the WRITE and COMMIT completions check. Data written
 * since that close() isn't waited for. The caller must hold a reference
 * to @inode.
 */
void nfs_flush_notify(struct inode *inode)
{
	set_bit(NFS_INO_WB_NOTIFY, &NFS_I(inode)->flags);
	/* Pairs with smp_mb() in nfs_flush_notify_check(), _commit(), _done() */
	smp_mb__after_atomic();
	nfs_flush_async(inode, NULL);
	nfs_flush_notify_check(inode, true);
}
EXPORT_SYMBOL_GPL(nfs_flush_notify);

/**
 * nfs_flush_async_start - write back a file from a work item
 * @inode: inode to write back
 *
 * Start writeback of all dirty data in @inode from the work item that
 * finishes what nfs_flush_nowait() leaves, for callers that can't take
 * folio locks. It is throttled, but waits for congestion without tying
 * up a worker. The caller must hold a reference to @inode.
 */
void nfs_flush_async_start(struct inode *inode)
{
	nfs_flush_async(inode, NULL);
}
EXPORT_SYMBOL_GPL(nfs_flush_async_start);

/*
 * Insert a write request into an inode
 */
static void nfs_inode_add_request(struct nfs_page *req)
{
	struct folio *folio = nfs_page_to_folio(req);
	struct address_space *mapping = folio->mapping;
	struct nfs_inode *nfsi = NFS_I(mapping->host);

	WARN_ON_ONCE(req->wb_this_page != req);

	/* Lock the request! */
	nfs_lock_request(req);
	spin_lock(&mapping->i_private_lock);
	set_bit(PG_MAPPED, &req->wb_flags);
	folio->private = req;
	req->wb_gen = nfsi->req_gen;
	nfsi->nreq_since_close++;
	spin_unlock(&mapping->i_private_lock);
	atomic_long_inc(&nfsi->nrequests);
	/* this a head request for a page group - mark it as having an
	 * extra reference so sub groups can follow suit.
	 * This flag also informs pgio layer when to bump nrequests when
	 * adding subrequests. */
	WARN_ON(test_and_set_bit(PG_INODE_REF, &req->wb_flags));
	kref_get(&req->wb_kref);
}

/*
 * Remove a write request from an inode
 */
static void nfs_inode_remove_request(struct nfs_page *req)
{
	struct inode *inode = nfs_page_to_inode(req);

	nfs_page_group_lock(req);
	if (nfs_page_group_sync_on_bit_locked(req, PG_REMOVE)) {
		struct folio *folio = nfs_page_to_folio(req->wb_head);

		if (likely(folio)) {
			struct address_space *mapping = folio->mapping;

			spin_lock(&mapping->i_private_lock);
			folio->private = NULL;
			clear_bit(PG_MAPPED, &req->wb_head->wb_flags);
			spin_unlock(&mapping->i_private_lock);

			folio_end_dropbehind(folio);
		}
	}
	nfs_page_group_unlock(req);

	if (test_and_clear_bit(PG_INODE_REF, &req->wb_flags)) {
		nfs_request_uncount(inode, req);
		nfs_release_request(req);
	}
}

static void nfs_mark_request_dirty(struct nfs_page *req)
{
	struct folio *folio = nfs_page_to_folio(req);
	if (folio)
		filemap_dirty_folio(folio_mapping(folio), folio);
}

/**
 * nfs_request_add_commit_list_locked - add request to a commit list
 * @req: pointer to a struct nfs_page
 * @dst: commit list head
 * @cinfo: holds list lock and accounting info
 *
 * This sets the PG_CLEAN bit, updates the cinfo count of
 * number of outstanding requests requiring a commit as well as
 * the MM page stats.
 *
 * The caller must hold NFS_I(cinfo->inode)->commit_mutex, and the
 * nfs_page lock.
 */
void
nfs_request_add_commit_list_locked(struct nfs_page *req, struct list_head *dst,
			    struct nfs_commit_info *cinfo)
{
	set_bit(PG_CLEAN, &req->wb_flags);
	nfs_list_add_request(req, dst);
	atomic_long_inc(&cinfo->mds->ncommit);
}
EXPORT_SYMBOL_GPL(nfs_request_add_commit_list_locked);

/**
 * nfs_request_add_commit_list - add request to a commit list
 * @req: pointer to a struct nfs_page
 * @cinfo: holds list lock and accounting info
 *
 * This sets the PG_CLEAN bit, updates the cinfo count of
 * number of outstanding requests requiring a commit as well as
 * the MM page stats.
 *
 * The caller must _not_ hold the cinfo->lock, but must be
 * holding the nfs_page lock.
 */
void
nfs_request_add_commit_list(struct nfs_page *req, struct nfs_commit_info *cinfo)
{
	mutex_lock(&NFS_I(cinfo->inode)->commit_mutex);
	nfs_request_add_commit_list_locked(req, &cinfo->mds->list, cinfo);
	mutex_unlock(&NFS_I(cinfo->inode)->commit_mutex);
	nfs_folio_mark_unstable(req, cinfo);
}
EXPORT_SYMBOL_GPL(nfs_request_add_commit_list);

/**
 * nfs_request_remove_commit_list - Remove request from a commit list
 * @req: pointer to a nfs_page
 * @cinfo: holds list lock and accounting info
 *
 * This clears the PG_CLEAN bit, and updates the cinfo's count of
 * number of outstanding requests requiring a commit
 * It does not update the MM page stats.
 *
 * The caller _must_ hold the cinfo->lock and the nfs_page lock.
 */
void
nfs_request_remove_commit_list(struct nfs_page *req,
			       struct nfs_commit_info *cinfo)
{
	if (!test_and_clear_bit(PG_CLEAN, &(req)->wb_flags))
		return;
	nfs_list_remove_request(req);
	atomic_long_dec(&cinfo->mds->ncommit);
}
EXPORT_SYMBOL_GPL(nfs_request_remove_commit_list);

static void nfs_init_cinfo_from_inode(struct nfs_commit_info *cinfo,
				      struct inode *inode)
{
	cinfo->inode = inode;
	cinfo->mds = &NFS_I(inode)->commit_info;
	cinfo->ds = pnfs_get_ds_info(inode);
	cinfo->dreq = NULL;
	cinfo->completion_ops = &nfs_commit_completion_ops;
}

void nfs_init_cinfo(struct nfs_commit_info *cinfo,
		    struct inode *inode,
		    struct nfs_direct_req *dreq)
{
	if (dreq)
		nfs_init_cinfo_from_dreq(cinfo, dreq);
	else
		nfs_init_cinfo_from_inode(cinfo, inode);
}
EXPORT_SYMBOL_GPL(nfs_init_cinfo);

/*
 * Add a request to the inode's commit list.
 */
void
nfs_mark_request_commit(struct nfs_page *req, struct pnfs_layout_segment *lseg,
			struct nfs_commit_info *cinfo, u32 ds_commit_idx)
{
	if (pnfs_mark_request_commit(req, lseg, cinfo, ds_commit_idx))
		return;
	nfs_request_add_commit_list(req, cinfo);
}

static void nfs_folio_clear_commit(struct nfs_page *req)
{
	struct folio *folio = nfs_page_to_folio(req);

	if (folio) {
		long nr = DIV_ROUND_UP(req->wb_bytes, PAGE_SIZE);

		node_stat_mod_folio(folio, NR_WRITEBACK, -nr);
		bdi_wb_stat_mod(folio->mapping->host, WB_WRITEBACK, -nr);
	}
}

/* Called holding the request lock on @req */
static void nfs_clear_request_commit(struct nfs_commit_info *cinfo,
				     struct nfs_page *req)
{
	if (test_bit(PG_CLEAN, &req->wb_flags)) {
		struct nfs_open_context *ctx = nfs_req_openctx(req);
		struct inode *inode = d_inode(ctx->dentry);

		mutex_lock(&NFS_I(inode)->commit_mutex);
		if (!pnfs_clear_request_commit(req, cinfo)) {
			nfs_request_remove_commit_list(req, cinfo);
		}
		mutex_unlock(&NFS_I(inode)->commit_mutex);
		nfs_folio_clear_commit(req);
	}
}

int nfs_write_need_commit(struct nfs_pgio_header *hdr)
{
	if (hdr->verf.committed == NFS_DATA_SYNC)
		return hdr->lseg == NULL;
	return hdr->verf.committed != NFS_FILE_SYNC;
}

static void nfs_async_write_init(struct nfs_pgio_header *hdr)
{
	nfs_io_completion_get(hdr->io_completion);
}

static void nfs_write_completion(struct nfs_pgio_header *hdr)
{
	struct nfs_commit_info cinfo;
	unsigned long bytes = 0;

	if (test_bit(NFS_IOHDR_REDO, &hdr->flags))
		goto out;
	nfs_init_cinfo_from_inode(&cinfo, hdr->inode);
	while (!list_empty(&hdr->pages)) {
		struct nfs_page *req = nfs_list_entry(hdr->pages.next);

		bytes += req->wb_bytes;
		nfs_list_remove_request(req);
		if (test_bit(NFS_IOHDR_ERROR, &hdr->flags) &&
		    (hdr->good_bytes < bytes)) {
			trace_nfs_comp_error(hdr->inode, req, hdr->error);
			nfs_mapping_set_error(nfs_page_to_folio(req),
					      hdr->error);
			goto remove_req;
		}
		if (nfs_write_need_commit(hdr)) {
			struct nfs_open_context *ctx =
				req->wb_lock_context->open_context;

			/* Reset wb_nio, since the write was successful. */
			req->wb_nio = 0;
			memcpy(&req->wb_verf, &hdr->verf.verifier, sizeof(req->wb_verf));
			clear_bit(NFS_CONTEXT_WRITE_SYNC, &ctx->flags);
			nfs_mark_request_commit(req, hdr->lseg, &cinfo,
				hdr->ds_commit_idx);
			goto next;
		}
remove_req:
		nfs_inode_remove_request(req);
next:
		nfs_page_end_writeback(req);
		nfs_release_request(req);
	}
out:
	/* Even after a resend failed, which redirties the requests */
	nfs_flush_notify_check(hdr->inode, true);
	nfs_io_completion_put(hdr->io_completion);
	hdr->release(hdr);
}

unsigned long
nfs_reqs_to_commit(struct nfs_commit_info *cinfo)
{
	return atomic_long_read(&cinfo->mds->ncommit);
}

/* NFS_I(cinfo->inode)->commit_mutex held by caller */
int
nfs_scan_commit_list(struct list_head *src, struct list_head *dst,
		     struct nfs_commit_info *cinfo, int max)
{
	struct nfs_page *req, *tmp;
	int ret = 0;

	list_for_each_entry_safe(req, tmp, src, wb_list) {
		kref_get(&req->wb_kref);
		if (!nfs_lock_request(req)) {
			nfs_release_request(req);
			continue;
		}
		nfs_request_remove_commit_list(req, cinfo);
		clear_bit(PG_COMMIT_TO_DS, &req->wb_flags);
		nfs_list_add_request(req, dst);
		ret++;
		if ((ret == max) && !cinfo->dreq)
			break;
		cond_resched();
	}
	return ret;
}
EXPORT_SYMBOL_GPL(nfs_scan_commit_list);

/*
 * nfs_scan_commit - Scan an inode for commit requests
 * @inode: NFS inode to scan
 * @dst: mds destination list
 * @cinfo: mds and ds lists of reqs ready to commit
 *
 * Moves requests from the inode's 'commit' request list.
 * The requests are *not* checked to ensure that they form a contiguous set.
 */
int
nfs_scan_commit(struct inode *inode, struct list_head *dst,
		struct nfs_commit_info *cinfo)
{
	int ret = 0;

	if (!atomic_long_read(&cinfo->mds->ncommit))
		return 0;
	mutex_lock(&NFS_I(cinfo->inode)->commit_mutex);
	if (atomic_long_read(&cinfo->mds->ncommit) > 0) {
		const int max = INT_MAX;

		ret = nfs_scan_commit_list(&cinfo->mds->list, dst,
					   cinfo, max);
		ret += pnfs_scan_commit_lists(inode, cinfo, max - ret);
	}
	mutex_unlock(&NFS_I(cinfo->inode)->commit_mutex);
	return ret;
}

/*
 * Search for an existing write request, and attempt to update
 * it to reflect a new dirty region on a given page.
 *
 * If the attempt fails, then the existing request is flushed out
 * to disk.
 */
static struct nfs_page *nfs_try_to_update_request(struct folio *folio,
						  unsigned int offset,
						  unsigned int bytes)
{
	struct nfs_page *req;
	unsigned int rqend;
	unsigned int end;
	int error;

	trace_nfs_try_to_update_request(folio_inode(folio), offset, bytes);
	end = offset + bytes;

	req = nfs_lock_and_join_requests(folio, false);
	if (IS_ERR_OR_NULL(req))
		goto out;

	rqend = req->wb_offset + req->wb_bytes;
	/*
	 * Tell the caller to flush out the request if
	 * the offsets are non-contiguous.
	 * Note: nfs_flush_incompatible() will already
	 * have flushed out requests having wrong owners.
	 */
	if (offset > rqend || end < req->wb_offset)
		goto out_flushme;

	/* Okay, the request matches. Update the region */
	if (offset < req->wb_offset) {
		req->wb_offset = offset;
		req->wb_pgbase = offset;
	}
	if (end > rqend)
		req->wb_bytes = end - req->wb_offset;
	else
		req->wb_bytes = rqend - req->wb_offset;
	req->wb_nio = 0;
out:
	trace_nfs_try_to_update_request_done(folio_inode(folio), offset, bytes,
					     PTR_ERR_OR_ZERO(req));
	return req;
out_flushme:
	/*
	 * Note: we mark the request dirty here because
	 * nfs_lock_and_join_requests() cannot preserve
	 * commit flags, so we have to replay the write.
	 */
	nfs_mark_request_dirty(req);
	nfs_unlock_and_release_request(req);
	error = nfs_wb_folio(folio->mapping->host, folio);
	trace_nfs_try_to_update_request_done(folio_inode(folio), offset, bytes, error);
	return (error < 0) ? ERR_PTR(error) : NULL;
}

/*
 * Try to update an existing write request, or create one if there is none.
 *
 * Note: Should always be called with the Page Lock held to prevent races
 * if we have to add a new request. Also assumes that the caller has
 * already called nfs_flush_incompatible() if necessary.
 */
static struct nfs_page *nfs_setup_write_request(struct nfs_open_context *ctx,
						struct folio *folio,
						unsigned int offset,
						unsigned int bytes)
{
	struct nfs_page *req;

	req = nfs_try_to_update_request(folio, offset, bytes);
	if (req != NULL)
		goto out;
	req = nfs_page_create_from_folio(ctx, folio, false, offset, bytes);
	if (IS_ERR(req))
		goto out;
	nfs_inode_add_request(req);
out:
	return req;
}

static int nfs_writepage_setup(struct nfs_open_context *ctx,
			       struct folio *folio, unsigned int offset,
			       unsigned int count)
{
	struct nfs_page *req;

	req = nfs_setup_write_request(ctx, folio, offset, count);
	if (IS_ERR(req))
		return PTR_ERR(req);
	trace_nfs_writepage_setup(req);
	/* Update file length */
	nfs_grow_file(folio, offset, count);
	nfs_mark_uptodate(req);
	nfs_mark_request_dirty(req);
	nfs_unlock_and_release_request(req);
	return 0;
}

int nfs_flush_incompatible(struct file *file, struct folio *folio)
{
	struct nfs_open_context *ctx = nfs_file_open_context(file);
	struct nfs_lock_context *l_ctx;
	struct file_lock_context *flctx = locks_inode_context(file_inode(file));
	struct nfs_page	*req;
	int do_flush, status;
	/*
	 * Look for a request corresponding to this page. If there
	 * is one, and it belongs to another file, we flush it out
	 * before we try to copy anything into the page. Do this
	 * due to the lack of an ACCESS-type call in NFSv2.
	 * Also do the same if we find a request from an existing
	 * dropped page.
	 */
	do {
		req = nfs_folio_find_head_request(folio);
		if (req == NULL)
			return 0;
		l_ctx = req->wb_lock_context;
		do_flush = nfs_page_to_folio(req) != folio ||
			   !nfs_match_open_context(nfs_req_openctx(req), ctx);
		if (l_ctx && flctx &&
		    !(list_empty_careful(&flctx->flc_posix) &&
		      list_empty_careful(&flctx->flc_flock))) {
			do_flush |= l_ctx->lockowner != current->files;
		}
		nfs_release_request(req);
		if (!do_flush)
			return 0;
		status = nfs_wb_folio(folio->mapping->host, folio);
	} while (status == 0);
	return status;
}

/*
 * Avoid buffered writes when a open context credential's key would
 * expire soon.
 *
 * Returns -EACCES if the key will expire within RPC_KEY_EXPIRE_FAIL.
 *
 * Return 0 and set a credential flag which triggers the inode to flush
 * and performs  NFS_FILE_SYNC writes if the key will expired within
 * RPC_KEY_EXPIRE_TIMEO.
 */
int
nfs_key_timeout_notify(struct file *filp, struct inode *inode)
{
	struct nfs_open_context *ctx = nfs_file_open_context(filp);

	if (nfs_ctx_key_to_expire(ctx, inode) &&
	    !rcu_access_pointer(ctx->ll_cred))
		/* Already expired! */
		return -EACCES;
	return 0;
}

/*
 * Test if the open context credential key is marked to expire soon.
 */
bool nfs_ctx_key_to_expire(struct nfs_open_context *ctx, struct inode *inode)
{
	struct rpc_auth *auth = NFS_SERVER(inode)->client->cl_auth;
	struct rpc_cred *cred, *new, *old = NULL;
	struct auth_cred acred = {
		.cred = ctx->cred,
	};
	bool ret = false;

	rcu_read_lock();
	cred = rcu_dereference(ctx->ll_cred);
	if (cred && !(cred->cr_ops->crkey_timeout &&
		      cred->cr_ops->crkey_timeout(cred)))
		goto out;
	rcu_read_unlock();

	new = auth->au_ops->lookup_cred(auth, &acred, 0);
	if (new == cred) {
		put_rpccred(new);
		return true;
	}
	if (IS_ERR_OR_NULL(new)) {
		new = NULL;
		ret = true;
	} else if (new->cr_ops->crkey_timeout &&
		   new->cr_ops->crkey_timeout(new))
		ret = true;

	rcu_read_lock();
	old = rcu_dereference_protected(xchg(&ctx->ll_cred,
					     RCU_INITIALIZER(new)), 1);
out:
	rcu_read_unlock();
	put_rpccred(old);
	return ret;
}

/*
 * If the page cache is marked as unsafe or invalid, then we can't rely on
 * the PageUptodate() flag. In this case, we will need to turn off
 * write optimisations that depend on the page contents being correct.
 */
static bool nfs_folio_write_uptodate(struct folio *folio, unsigned int pagelen)
{
	struct inode *inode = folio->mapping->host;
	struct nfs_inode *nfsi = NFS_I(inode);

	if (nfs_have_delegated_attributes(inode))
		goto out;
	if (nfsi->cache_validity &
	    (NFS_INO_INVALID_CHANGE | NFS_INO_INVALID_SIZE))
		return false;
	smp_rmb();
	if (test_bit(NFS_INO_INVALIDATING, &nfsi->flags) && pagelen != 0)
		return false;
out:
	if (nfsi->cache_validity & NFS_INO_INVALID_DATA && pagelen != 0)
		return false;
	return folio_test_uptodate(folio) != 0;
}

static bool
is_whole_file_wrlock(struct file_lock *fl)
{
	return fl->fl_start == 0 && fl->fl_end == OFFSET_MAX &&
			lock_is_write(fl);
}

/* If we know the page is up to date, and we're not using byte range locks (or
 * if we have the whole file locked for writing), it may be more efficient to
 * extend the write to cover the entire page in order to avoid fragmentation
 * inefficiencies.
 *
 * If the file is opened for synchronous writes then we can just skip the rest
 * of the checks.
 */
static int nfs_can_extend_write(struct file *file, struct folio *folio,
				unsigned int pagelen)
{
	struct inode *inode = file_inode(file);
	struct file_lock_context *flctx = locks_inode_context(inode);
	struct file_lock *fl;
	int ret;
	unsigned int mntflags = NFS_SERVER(inode)->flags;

	if (mntflags & NFS_MOUNT_NO_ALIGNWRITE)
		return 0;
	if (file->f_flags & O_DSYNC)
		return 0;
	if (!nfs_folio_write_uptodate(folio, pagelen))
		return 0;
	if (nfs_have_write_delegation(inode))
		return 1;
	if (!flctx || (list_empty_careful(&flctx->flc_flock) &&
		       list_empty_careful(&flctx->flc_posix)))
		return 1;

	/* Check to see if there are whole file write locks */
	ret = 0;
	spin_lock(&flctx->flc_lock);
	if (!list_empty(&flctx->flc_posix)) {
		fl = list_first_entry(&flctx->flc_posix, struct file_lock,
					c.flc_list);
		if (is_whole_file_wrlock(fl))
			ret = 1;
	} else if (!list_empty(&flctx->flc_flock)) {
		fl = list_first_entry(&flctx->flc_flock, struct file_lock,
					c.flc_list);
		if (lock_is_write(fl))
			ret = 1;
	}
	spin_unlock(&flctx->flc_lock);
	return ret;
}

/*
 * Update and possibly write a cached page of an NFS file.
 *
 * XXX: Keep an eye on generic_file_read to make sure it doesn't do bad
 * things with a page scheduled for an RPC call (e.g. invalidate it).
 */
int nfs_update_folio(struct file *file, struct folio *folio,
		     unsigned int offset, unsigned int count)
{
	struct nfs_open_context *ctx = nfs_file_open_context(file);
	struct address_space *mapping = folio->mapping;
	struct inode *inode = mapping->host;
	unsigned int pagelen = nfs_folio_length(folio);
	int		status = 0;

	nfs_inc_stats(inode, NFSIOS_VFSUPDATEPAGE);

	trace_nfs_update_folio(inode, offset, count);

	dprintk("NFS:       nfs_update_folio(%pD2 %d@%lld)\n", file, count,
		(long long)(folio_pos(folio) + offset));

	if (!count)
		goto out;

	if (nfs_can_extend_write(file, folio, pagelen)) {
		unsigned int end = count + offset;

		offset = round_down(offset, PAGE_SIZE);
		if (end < pagelen)
			end = min(round_up(end, PAGE_SIZE), pagelen);
		count = end - offset;
	}

	status = nfs_writepage_setup(ctx, folio, offset, count);
	if (status < 0)
		nfs_set_pageerror(mapping);
out:
	trace_nfs_update_folio_done(inode, offset, count, status);
	dprintk("NFS:       nfs_update_folio returns %d (isize %lld)\n",
			status, (long long)i_size_read(inode));
	return status;
}

static int flush_task_priority(int how)
{
	switch (how & (FLUSH_HIGHPRI|FLUSH_LOWPRI)) {
		case FLUSH_HIGHPRI:
			return RPC_PRIORITY_HIGH;
		case FLUSH_LOWPRI:
			return RPC_PRIORITY_LOW;
	}
	return RPC_PRIORITY_NORMAL;
}

static void nfs_initiate_write(struct nfs_pgio_header *hdr,
			       struct rpc_message *msg,
			       const struct nfs_rpc_ops *rpc_ops,
			       struct rpc_task_setup *task_setup_data, int how)
{
	int priority = flush_task_priority(how);

	if (IS_SWAPFILE(hdr->inode))
		task_setup_data->flags |= RPC_TASK_SWAPPER;
	task_setup_data->priority = priority;
	rpc_ops->write_setup(hdr, msg, &task_setup_data->rpc_client);
	trace_nfs_initiate_write(hdr);
}

/* If a nfs_flush_* function fails, it should remove reqs from @head and
 * call this on each, which will prepare them to be retried on next
 * writeback using standard nfs.
 */
static void nfs_redirty_request(struct nfs_page *req)
{
	struct nfs_inode *nfsi = NFS_I(nfs_page_to_inode(req));

	/* Bump the transmission count */
	req->wb_nio++;
	nfs_mark_request_dirty(req);
	atomic_long_inc(&nfsi->redirtied_pages);
	nfs_page_end_writeback(req);
	nfs_release_request(req);
}

static void nfs_async_write_error(struct list_head *head, int error)
{
	struct nfs_page	*req;

	while (!list_empty(head)) {
		req = nfs_list_entry(head->next);
		nfs_list_remove_request(req);
		if (nfs_error_is_fatal_on_server(error))
			nfs_write_error(req, error);
		else
			nfs_redirty_request(req);
	}
}

static void nfs_async_write_reschedule_io(struct nfs_pgio_header *hdr)
{
	nfs_async_write_error(&hdr->pages, 0);
}

static const struct nfs_pgio_completion_ops nfs_async_write_completion_ops = {
	.init_hdr = nfs_async_write_init,
	.error_cleanup = nfs_async_write_error,
	.completion = nfs_write_completion,
	.reschedule_io = nfs_async_write_reschedule_io,
};

void nfs_pageio_init_write(struct nfs_pageio_descriptor *pgio,
			       struct inode *inode, int ioflags, bool force_mds,
			       const struct nfs_pgio_completion_ops *compl_ops)
{
	struct nfs_server *server = NFS_SERVER(inode);
	const struct nfs_pageio_ops *pg_ops = &nfs_pgio_rw_ops;

#if IS_ENABLED(CONFIG_NFS_V4)
	if (server->pnfs_curr_ld && !force_mds)
		pg_ops = server->pnfs_curr_ld->pg_write_ops;
#endif
	nfs_pageio_init(pgio, inode, pg_ops, compl_ops, &nfs_rw_write_ops,
			server->wsize, ioflags);
}
EXPORT_SYMBOL_GPL(nfs_pageio_init_write);

void nfs_pageio_reset_write_mds(struct nfs_pageio_descriptor *pgio)
{
	struct nfs_pgio_mirror *mirror;

	if (pgio->pg_ops && pgio->pg_ops->pg_cleanup)
		pgio->pg_ops->pg_cleanup(pgio);

	pgio->pg_ops = &nfs_pgio_rw_ops;

	nfs_pageio_stop_mirroring(pgio);

	mirror = &pgio->pg_mirrors[0];
	mirror->pg_bsize = NFS_SERVER(pgio->pg_inode)->wsize;
}
EXPORT_SYMBOL_GPL(nfs_pageio_reset_write_mds);


void nfs_commit_prepare(struct rpc_task *task, void *calldata)
{
	struct nfs_commit_data *data = calldata;

	NFS_PROTO(data->inode)->commit_rpc_prepare(task, data);
}

static void nfs_writeback_check_extend(struct nfs_pgio_header *hdr,
		struct nfs_fattr *fattr)
{
	struct nfs_pgio_args *argp = &hdr->args;
	struct nfs_pgio_res *resp = &hdr->res;
	u64 size = argp->offset + resp->count;

	if (!(fattr->valid & NFS_ATTR_FATTR_SIZE))
		fattr->size = size;
	if (nfs_size_to_loff_t(fattr->size) < i_size_read(hdr->inode)) {
		fattr->valid &= ~NFS_ATTR_FATTR_SIZE;
		return;
	}
	if (size != fattr->size)
		return;
	/* Set attribute barrier */
	nfs_fattr_set_barrier(fattr);
	/* ...and update size */
	fattr->valid |= NFS_ATTR_FATTR_SIZE;
}

void nfs_writeback_update_inode(struct nfs_pgio_header *hdr)
{
	struct nfs_fattr *fattr = &hdr->fattr;
	struct inode *inode = hdr->inode;

	if (nfs_have_delegated_mtime(inode)) {
		spin_lock(&inode->i_lock);
		nfs_set_cache_invalid(inode, NFS_INO_INVALID_BLOCKS);
		spin_unlock(&inode->i_lock);
		return;
	}

	spin_lock(&inode->i_lock);
	nfs_writeback_check_extend(hdr, fattr);
	nfs_post_op_update_inode_force_wcc_locked(inode, fattr);
	spin_unlock(&inode->i_lock);
}
EXPORT_SYMBOL_GPL(nfs_writeback_update_inode);

/*
 * This function is called when the WRITE call is complete.
 */
static int nfs_writeback_done(struct rpc_task *task,
			      struct nfs_pgio_header *hdr,
			      struct inode *inode)
{
	int status;

	/*
	 * ->write_done will attempt to use post-op attributes to detect
	 * conflicting writes by other clients.  A strict interpretation
	 * of close-to-open would allow us to continue caching even if
	 * another writer had changed the file, but some applications
	 * depend on tighter cache coherency when writing.
	 */
	status = NFS_PROTO(inode)->write_done(task, hdr);
	if (status != 0)
		return status;

	nfs_add_stats(inode, NFSIOS_SERVERWRITTENBYTES, hdr->res.count);
	trace_nfs_writeback_done(task, hdr);

	if (task->tk_status >= 0) {
		enum nfs3_stable_how committed = hdr->res.verf->committed;

		if (committed == NFS_UNSTABLE) {
			/*
			 * We have some uncommitted data on the server at
			 * this point, so ensure that we keep track of that
			 * fact irrespective of what later writes do.
			 */
			set_bit(NFS_IOHDR_UNSTABLE_WRITES, &hdr->flags);
		}

		if (committed < hdr->args.stable) {
			/* We tried a write call, but the server did not
			 * commit data to stable storage even though we
			 * requested it.
			 * Note: There is a known bug in Tru64 < 5.0 in which
			 *	 the server reports NFS_DATA_SYNC, but performs
			 *	 NFS_FILE_SYNC. We therefore implement this checking
			 *	 as a dprintk() in order to avoid filling syslog.
			 */
			static unsigned long    complain;

			/* Note this will print the MDS for a DS write */
			if (time_before(complain, jiffies)) {
				dprintk("NFS:       faulty NFS server %s:"
					" (committed = %d) != (stable = %d)\n",
					NFS_SERVER(inode)->nfs_client->cl_hostname,
					committed, hdr->args.stable);
				complain = jiffies + 300 * HZ;
			}
		}
	}

	/* Deal with the suid/sgid bit corner case */
	if (nfs_should_remove_suid(inode)) {
		spin_lock(&inode->i_lock);
		nfs_set_cache_invalid(inode, NFS_INO_INVALID_MODE
				| NFS_INO_REVAL_FORCED);
		spin_unlock(&inode->i_lock);
	}
	return 0;
}

/*
 * This function is called when the WRITE call is complete.
 */
static void nfs_writeback_result(struct rpc_task *task,
				 struct nfs_pgio_header *hdr)
{
	struct nfs_pgio_args	*argp = &hdr->args;
	struct nfs_pgio_res	*resp = &hdr->res;

	if (resp->count < argp->count && !list_empty(&hdr->pages)) {
		static unsigned long    complain;
		struct nfs_open_context *ctx =
			hdr->req->wb_lock_context->open_context;

		set_bit(NFS_CONTEXT_WRITE_SYNC, &ctx->flags);
		/* This a short write! */
		nfs_inc_stats(hdr->inode, NFSIOS_SHORTWRITE);

		/* Has the server at least made some progress? */
		if (resp->count == 0) {
			if (time_before(complain, jiffies)) {
				printk(KERN_WARNING
				       "NFS: Server wrote zero bytes, expected %u.\n",
				       argp->count);
				complain = jiffies + 300 * HZ;
			}
			nfs_set_pgio_error(hdr, -EIO, argp->offset);
			task->tk_status = -EIO;
			return;
		}

		/* For non rpc-based layout drivers, retry-through-MDS */
		if (!task->tk_ops) {
			hdr->pnfs_error = -EAGAIN;
			return;
		}

		/* Was this an NFSv2 write or an NFSv3 stable write? */
		if (resp->verf->committed != NFS_UNSTABLE) {
			/* Resend from where the server left off */
			hdr->mds_offset += resp->count;
			argp->offset += resp->count;
			argp->pgbase += resp->count;
			argp->count -= resp->count;
		} else {
			/* Resend as a stable write in order to avoid
			 * headaches in the case of a server crash.
			 */
			argp->stable = NFS_FILE_SYNC;
		}
		resp->count = 0;
		resp->verf->committed = 0;
		rpc_restart_call_prepare(task);
	}
}

static int wait_on_commit(struct nfs_mds_commit_info *cinfo)
{
	return wait_var_event_killable(&cinfo->rpcs_out,
				       !atomic_read(&cinfo->rpcs_out));
}

void nfs_commit_begin(struct nfs_mds_commit_info *cinfo)
{
	atomic_inc(&cinfo->rpcs_out);
}

bool nfs_commit_end(struct nfs_mds_commit_info *cinfo)
{
	if (atomic_dec_and_test(&cinfo->rpcs_out)) {
		wake_up_var(&cinfo->rpcs_out);
		return true;
	}
	return false;
}

void nfs_commitdata_release(struct nfs_commit_data *data)
{
	put_nfs_open_context(data->context);
	nfs_commit_free(data);
}
EXPORT_SYMBOL_GPL(nfs_commitdata_release);

int nfs_initiate_commit(struct rpc_clnt *clnt, struct nfs_commit_data *data,
			const struct nfs_rpc_ops *nfs_ops,
			const struct rpc_call_ops *call_ops,
			int how, int flags,
			struct nfsd_file *localio)
{
	struct rpc_task *task;
	int priority = flush_task_priority(how);
	struct rpc_message msg = {
		.rpc_argp = &data->args,
		.rpc_resp = &data->res,
		.rpc_cred = data->cred,
	};
	struct rpc_task_setup task_setup_data = {
		.task = &data->task,
		.rpc_client = clnt,
		.rpc_message = &msg,
		.callback_ops = call_ops,
		.callback_data = data,
		.workqueue = nfsiod_workqueue,
		.flags = RPC_TASK_ASYNC | flags,
		.priority = priority,
	};

	if (nfs_server_capable(data->inode, NFS_CAP_MOVEABLE))
		task_setup_data.flags |= RPC_TASK_MOVEABLE;

	/* Set up the initial task struct.  */
	nfs_ops->commit_setup(data, &msg, &task_setup_data.rpc_client);
	trace_nfs_initiate_commit(data);

	dprintk("NFS: initiated commit call\n");

	if (localio)
		return nfs_local_commit(localio, data, call_ops);

	task = rpc_run_task(&task_setup_data);
	if (IS_ERR(task))
		return PTR_ERR(task);
	if (how & FLUSH_SYNC)
		rpc_wait_for_completion_task(task);
	/* The caller may be writeback: don't run rpc_release() here */
	rpc_put_task_async(task);
	return 0;
}
EXPORT_SYMBOL_GPL(nfs_initiate_commit);

static loff_t nfs_get_lwb(struct list_head *head)
{
	loff_t lwb = 0;
	struct nfs_page *req;

	list_for_each_entry(req, head, wb_list)
		if (lwb < (req_offset(req) + req->wb_bytes))
			lwb = req_offset(req) + req->wb_bytes;

	return lwb;
}

/*
 * Set up the argument/result storage required for the RPC call.
 */
void nfs_init_commit(struct nfs_commit_data *data,
		     struct list_head *head,
		     struct pnfs_layout_segment *lseg,
		     struct nfs_commit_info *cinfo)
{
	struct nfs_page *first;
	struct nfs_open_context *ctx;
	struct inode *inode;

	/* Set up the RPC argument and reply structs
	 * NB: take care not to mess about with data->commit et al. */

	if (head)
		list_splice_init(head, &data->pages);

	first = nfs_list_entry(data->pages.next);
	ctx = nfs_req_openctx(first);
	inode = d_inode(ctx->dentry);

	data->inode	  = inode;
	data->cred	  = ctx->cred;
	data->lseg	  = lseg; /* reference transferred */
	/* only set lwb for pnfs commit */
	if (lseg)
		data->lwb = nfs_get_lwb(&data->pages);
	data->mds_ops     = &nfs_commit_ops;
	data->completion_ops = cinfo->completion_ops;
	data->dreq	  = cinfo->dreq;

	data->args.fh     = NFS_FH(data->inode);
	/* Note: we always request a commit of the entire inode */
	data->args.offset = 0;
	data->args.count  = 0;
	data->context     = get_nfs_open_context(ctx);
	data->res.fattr   = &data->fattr;
	data->res.verf    = &data->verf;
	nfs_fattr_init(&data->fattr);
	nfs_commit_begin(cinfo->mds);
}
EXPORT_SYMBOL_GPL(nfs_init_commit);

void nfs_retry_commit(struct list_head *page_list,
		      struct pnfs_layout_segment *lseg,
		      struct nfs_commit_info *cinfo,
		      u32 ds_commit_idx)
{
	struct nfs_page *req;

	while (!list_empty(page_list)) {
		req = nfs_list_entry(page_list->next);
		nfs_list_remove_request(req);
		nfs_mark_request_commit(req, lseg, cinfo, ds_commit_idx);
		nfs_folio_clear_commit(req);
		nfs_unlock_and_release_request(req);
	}
}
EXPORT_SYMBOL_GPL(nfs_retry_commit);

static void nfs_commit_resched_write(struct nfs_commit_info *cinfo,
				     struct nfs_page *req)
{
	struct folio *folio = nfs_page_to_folio(req);

	filemap_dirty_folio(folio_mapping(folio), folio);
}

/*
 * Commit dirty pages
 */
static int
nfs_commit_list(struct inode *inode, struct list_head *head, int how,
		struct nfs_commit_info *cinfo)
{
	struct nfs_commit_data	*data;
	struct nfsd_file *localio;
	unsigned short task_flags = 0;

	/* another commit raced with us */
	if (list_empty(head))
		return 0;

	data = nfs_commitdata_alloc();
	if (!data) {
		nfs_retry_commit(head, NULL, cinfo, -1);
		return -ENOMEM;
	}

	/* Set up the argument struct */
	nfs_init_commit(data, head, NULL, cinfo);
	if (NFS_SERVER(inode)->nfs_client->cl_minorversion)
		task_flags = RPC_TASK_MOVEABLE;

	localio = nfs_local_open_fh(NFS_SERVER(inode)->nfs_client, data->cred,
				    data->args.fh, &data->context->nfl,
				    data->context->mode);
	return nfs_initiate_commit(NFS_CLIENT(inode), data, NFS_PROTO(inode),
				   data->mds_ops, how,
				   RPC_TASK_CRED_NOREF | task_flags, localio);
}

/*
 * COMMIT call returned
 */
static void nfs_commit_done(struct rpc_task *task, void *calldata)
{
	struct nfs_commit_data	*data = calldata;

	/* Call the NFS version-specific code */
	NFS_PROTO(data->inode)->commit_done(task, data);
	trace_nfs_commit_done(task, data);
}

static void nfs_commit_release_pages(struct nfs_commit_data *data)
{
	const struct nfs_writeverf *verf = data->res.verf;
	struct nfs_page	*req;
	int status = data->task.tk_status;
	struct nfs_commit_info cinfo;
	struct folio *folio;

	while (!list_empty(&data->pages)) {
		req = nfs_list_entry(data->pages.next);
		nfs_list_remove_request(req);
		folio = nfs_page_to_folio(req);
		nfs_folio_clear_commit(req);

		dprintk("NFS:       commit (%s/%llu %d@%lld)",
			nfs_req_openctx(req)->dentry->d_sb->s_id,
			(unsigned long long)d_inode(nfs_req_openctx(req)->dentry)->i_ino,
			req->wb_bytes,
			(long long)req_offset(req));
		if (status < 0) {
			if (folio) {
				trace_nfs_commit_error(data->inode, req,
						       status);
				nfs_mapping_set_error(folio, status);
				nfs_inode_remove_request(req);
			}
			dprintk(", error = %d\n", status);
			goto next;
		}

		/* Okay, COMMIT succeeded, apparently. Check the verifier
		 * returned by the server against all stored verfs. */
		if (nfs_write_match_verf(verf, req)) {
			/* We have a match */
			if (folio)
				nfs_inode_remove_request(req);
			dprintk(" OK\n");
			goto next;
		}
		/* We have a mismatch. Write the page again */
		dprintk(" mismatch\n");
		nfs_mark_request_dirty(req);
		set_bit(NFS_CONTEXT_WRITE_SYNC,
			&req->wb_lock_context->open_context->flags);
		atomic_long_inc(&NFS_I(data->inode)->redirtied_pages);
	next:
		nfs_unlock_and_release_request(req);
		/* Latency breaker */
		cond_resched();
	}

	nfs_init_cinfo(&cinfo, data->inode, data->dreq);
	nfs_commit_end(cinfo.mds);
	/* After nfs_commit_end(): with no COMMIT in flight, one may be due */
	nfs_flush_notify_check(data->inode, true);
}

static void nfs_commit_release(void *calldata)
{
	struct nfs_commit_data *data = calldata;

	data->completion_ops->completion(data);
	nfs_commitdata_release(calldata);
}

static const struct rpc_call_ops nfs_commit_ops = {
	.rpc_call_prepare = nfs_commit_prepare,
	.rpc_call_done = nfs_commit_done,
	.rpc_release = nfs_commit_release,
};

static const struct nfs_commit_completion_ops nfs_commit_completion_ops = {
	.completion = nfs_commit_release_pages,
	.resched_write = nfs_commit_resched_write,
};

int nfs_generic_commit_list(struct inode *inode, struct list_head *head,
			    int how, struct nfs_commit_info *cinfo)
{
	int status;

	status = pnfs_commit_list(inode, head, how, cinfo);
	if (status == PNFS_NOT_ATTEMPTED)
		status = nfs_commit_list(inode, head, how, cinfo);
	return status;
}

static int __nfs_commit_inode(struct inode *inode, int how,
		struct writeback_control *wbc)
{
	LIST_HEAD(head);
	struct nfs_commit_info cinfo;
	int may_wait = how & FLUSH_SYNC;
	int ret, nscan;

	how &= ~FLUSH_SYNC;
	nfs_init_cinfo_from_inode(&cinfo, inode);
	nfs_commit_begin(cinfo.mds);
	for (;;) {
		ret = nscan = nfs_scan_commit(inode, &head, &cinfo);
		if (ret <= 0)
			break;
		ret = nfs_generic_commit_list(inode, &head, how, &cinfo);
		if (ret < 0)
			break;
		ret = 0;
		if (wbc && wbc->sync_mode == WB_SYNC_NONE) {
			if (nscan < wbc->nr_to_write)
				wbc->nr_to_write -= nscan;
			else
				wbc->nr_to_write = 0;
		}
		if (nscan < INT_MAX)
			break;
		cond_resched();
	}
	nfs_commit_end(cinfo.mds);
	if (ret || !may_wait)
		return ret;
	return wait_on_commit(cinfo.mds);
}

int nfs_commit_inode(struct inode *inode, int how)
{
	return __nfs_commit_inode(inode, how, NULL);
}
EXPORT_SYMBOL_GPL(nfs_commit_inode);

int nfs_write_inode(struct inode *inode, struct writeback_control *wbc)
{
	struct nfs_inode *nfsi = NFS_I(inode);
	int flags = FLUSH_SYNC;
	int ret = 0;

	if (wbc->sync_mode == WB_SYNC_NONE) {
		/* no commits means nothing needs to be done */
		if (!atomic_long_read(&nfsi->commit_info.ncommit))
			goto check_requests_outstanding;

		/* Don't commit yet if this is a non-blocking flush and there
		 * are a lot of outstanding writes for this mapping.
		 */
		if (mapping_tagged(inode->i_mapping, PAGECACHE_TAG_WRITEBACK))
			goto out_mark_dirty;

		/* don't wait for the COMMIT response */
		flags = 0;
	}

	ret = __nfs_commit_inode(inode, flags, wbc);
	if (!ret) {
		if (flags & FLUSH_SYNC)
			return 0;
	} else if (atomic_long_read(&nfsi->commit_info.ncommit))
		goto out_mark_dirty;

check_requests_outstanding:
	if (!atomic_read(&nfsi->commit_info.rpcs_out))
		return ret;
out_mark_dirty:
	__mark_inode_dirty(inode, I_DIRTY_DATASYNC);
	return ret;
}
EXPORT_SYMBOL_GPL(nfs_write_inode);

/*
 * Wrapper for filemap_write_and_wait_range()
 *
 * Needed for pNFS in order to ensure data becomes visible to the
 * client.
 */
int nfs_filemap_write_and_wait_range(struct address_space *mapping,
		loff_t lstart, loff_t lend)
{
	int ret;

	ret = filemap_write_and_wait_range(mapping, lstart, lend);
	if (ret == 0)
		ret = pnfs_sync_inode(mapping->host, true);
	return ret;
}
EXPORT_SYMBOL_GPL(nfs_filemap_write_and_wait_range);

/*
 * flush the inode to disk.
 */
int nfs_wb_all(struct inode *inode)
{
	int ret;

	trace_nfs_writeback_inode_enter(inode);

	ret = filemap_write_and_wait(inode->i_mapping);
	if (ret)
		goto out;
	ret = nfs_commit_inode(inode, FLUSH_SYNC);
	if (ret < 0)
		goto out;
	pnfs_sync_inode(inode, true);
	ret = 0;

out:
	trace_nfs_writeback_inode_exit(inode, ret);
	return ret;
}
EXPORT_SYMBOL_GPL(nfs_wb_all);

/*
 * Cancel all write requests of @folio, which must be locked and not under
 * writeback, and clear its dirty bit. With @nonblock, fail with -EAGAIN
 * instead of waiting for a request that I/O in flight has locked.
 */
static int nfs_folio_cancel_requests(struct folio *folio, bool nonblock)
{
	struct nfs_page *req;

	/* cancel all requests and join them to a single (head) request */
	req = nfs_lock_and_join_requests(folio, nonblock);
	if (IS_ERR(req))
		return PTR_ERR(req);
	if (req) {
		/* all requests from this folio have been cancelled by
		 * nfs_lock_and_join_requests, so just remove the head
		 * request from the inode / page_private pointer and
		 * release it */
		nfs_inode_remove_request(req);
		nfs_unlock_and_release_request(req);
		folio_cancel_dirty(folio);
	}
	return 0;
}

int nfs_wb_folio_cancel(struct inode *inode, struct folio *folio)
{
	folio_wait_writeback(folio);
	return nfs_folio_cancel_requests(folio, false);
}

/**
 * nfs_discard_folios - drop a file's cached writes without waiting
 * @inode: inode of a file whose data nothing can read again
 *
 * Cancel the write requests that are dirty or waiting on the commit list,
 * and drop the folios that are then clean. Skip a folio whose WRITE is in
 * flight, whose requests are locked by a WRITE or COMMIT in flight, or that
 * someone else has locked: that I/O completes on its own. A COMMIT then
 * releases its requests, but an UNSTABLE WRITE leaves them on the commit
 * list, for a later COMMIT or the eviction of the inode to release.
 * Waiting for it would mean waiting for the server to commit data that is
 * about to be deleted.
 */
void nfs_discard_folios(struct inode *inode)
{
	struct address_space *mapping = inode->i_mapping;
	struct folio_batch fbatch;
	pgoff_t index = 0;
	unsigned int i;

	folio_batch_init(&fbatch);
	while (filemap_get_folios(mapping, &index, (pgoff_t)-1, &fbatch)) {
		for (i = 0; i < folio_batch_count(&fbatch); i++) {
			struct folio *folio = fbatch.folios[i];

			if (!folio_trylock(folio))
				continue;
			if (folio->mapping == mapping &&
			    !folio_test_writeback(folio))
				nfs_folio_cancel_requests(folio, true);
			folio_unlock(folio);
		}
		folio_batch_release(&fbatch);
		cond_resched();
	}
	invalidate_mapping_pages(mapping, 0, -1);
}
EXPORT_SYMBOL_GPL(nfs_discard_folios);

/**
 * nfs_wb_folio_reclaim - Write back all requests on one page
 * @inode: pointer to page
 * @folio: pointer to folio
 *
 * Assumes that the folio has been locked by the caller
 */
int nfs_wb_folio_reclaim(struct inode *inode, struct folio *folio)
{
	loff_t range_start = folio_pos(folio);
	size_t len = folio_size(folio);
	struct writeback_control wbc = {
		.sync_mode = WB_SYNC_ALL,
		.nr_to_write = 0,
		.range_start = range_start,
		.range_end = range_start + len - 1,
		.for_sync = 1,
	};
	int ret;

	if (folio_test_writeback(folio))
		return -EBUSY;
	if (folio_clear_dirty_for_io(folio)) {
		trace_nfs_writeback_folio_reclaim(inode, range_start, len);
		ret = nfs_writepage_locked(folio, &wbc);
		trace_nfs_writeback_folio_reclaim_done(inode, range_start, len,
						       ret);
		return ret;
	}
	nfs_commit_inode(inode, 0);
	return 0;
}

/**
 * nfs_wb_folio - Write back all requests on one page
 * @inode: pointer to page
 * @folio: pointer to folio
 *
 * Assumes that the folio has been locked by the caller, and will
 * not unlock it.
 */
int nfs_wb_folio(struct inode *inode, struct folio *folio)
{
	loff_t range_start = folio_pos(folio);
	size_t len = folio_size(folio);
	struct writeback_control wbc = {
		.sync_mode = WB_SYNC_ALL,
		.nr_to_write = 0,
		.range_start = range_start,
		.range_end = range_start + len - 1,
	};
	int ret;

	trace_nfs_writeback_folio(inode, range_start, len);

	for (;;) {
		folio_wait_writeback(folio);
		if (folio_clear_dirty_for_io(folio)) {
			ret = nfs_writepage_locked(folio, &wbc);
			if (ret < 0)
				goto out_error;
			continue;
		}
		ret = 0;
		if (!folio_test_private(folio))
			break;
		ret = nfs_commit_inode(inode, FLUSH_SYNC);
		if (ret < 0)
			goto out_error;
	}
out_error:
	trace_nfs_writeback_folio_done(inode, range_start, len, ret);
	return ret;
}

#ifdef CONFIG_MIGRATION
int nfs_migrate_folio(struct address_space *mapping, struct folio *dst,
		struct folio *src, enum migrate_mode mode)
{
	/*
	 * If the private flag is set, the folio is currently associated with
	 * an in-progress read or write request. Don't try to migrate it.
	 *
	 * FIXME: we could do this in principle, but we'll need a way to ensure
	 *        that we can safely release the inode reference while holding
	 *        the folio lock.
	 */
	if (folio_test_private(src)) {
		if (mode == MIGRATE_SYNC)
			nfs_wb_folio(src->mapping->host, src);
		if (folio_test_private(src))
			return -EBUSY;
	}

	if (folio_test_private_2(src)) { /* [DEPRECATED] */
		if (mode == MIGRATE_ASYNC)
			return -EBUSY;
		folio_wait_private_2(src);
	}

	return migrate_folio(mapping, dst, src, mode);
}
#endif

int __init nfs_init_writepagecache(void)
{
	nfs_wdata_cachep = kmem_cache_create("nfs_write_data",
					     sizeof(struct nfs_pgio_header),
					     0, SLAB_HWCACHE_ALIGN,
					     NULL);
	if (nfs_wdata_cachep == NULL)
		return -ENOMEM;

	nfs_wdata_mempool = mempool_create_slab_pool(MIN_POOL_WRITE,
						     nfs_wdata_cachep);
	if (nfs_wdata_mempool == NULL)
		goto out_destroy_write_cache;

	nfs_cdata_cachep = kmem_cache_create("nfs_commit_data",
					     sizeof(struct nfs_commit_data),
					     0, SLAB_HWCACHE_ALIGN,
					     NULL);
	if (nfs_cdata_cachep == NULL)
		goto out_destroy_write_mempool;

	nfs_commit_mempool = mempool_create_slab_pool(MIN_POOL_COMMIT,
						      nfs_cdata_cachep);
	if (nfs_commit_mempool == NULL)
		goto out_destroy_commit_cache;

	nfs_flush_wq = alloc_workqueue("nfs_flush",
				       WQ_UNBOUND | WQ_MEM_RECLAIM, 0);
	if (!nfs_flush_wq)
		goto out_destroy_commit_mempool;

	/*
	 * NFS congestion size, scale with available memory.
	 *
	 *  64MB:    8192k
	 * 128MB:   11585k
	 * 256MB:   16384k
	 * 512MB:   23170k
	 *   1GB:   32768k
	 *   2GB:   46340k
	 *   4GB:   65536k
	 *   8GB:   92681k
	 *  16GB:  131072k
	 *
	 * This allows larger machines to have larger/more transfers.
	 * Limit the default to 256M
	 */
	nfs_congestion_kb = (16*int_sqrt(totalram_pages())) << (PAGE_SHIFT-10);
	if (nfs_congestion_kb > 256*1024)
		nfs_congestion_kb = 256*1024;

	return 0;

out_destroy_commit_mempool:
	mempool_destroy(nfs_commit_mempool);
out_destroy_commit_cache:
	kmem_cache_destroy(nfs_cdata_cachep);
out_destroy_write_mempool:
	mempool_destroy(nfs_wdata_mempool);
out_destroy_write_cache:
	kmem_cache_destroy(nfs_wdata_cachep);
	return -ENOMEM;
}

void nfs_destroy_writepagecache(void)
{
	/* Waits for a work item that dropped the last superblock reference */
	destroy_workqueue(nfs_flush_wq);
	mempool_destroy(nfs_commit_mempool);
	kmem_cache_destroy(nfs_cdata_cachep);
	mempool_destroy(nfs_wdata_mempool);
	kmem_cache_destroy(nfs_wdata_cachep);
}

static const struct nfs_rw_ops nfs_rw_write_ops = {
	.rw_alloc_header	= nfs_writehdr_alloc,
	.rw_free_header		= nfs_writehdr_free,
	.rw_done		= nfs_writeback_done,
	.rw_result		= nfs_writeback_result,
	.rw_initiate		= nfs_initiate_write,
};
