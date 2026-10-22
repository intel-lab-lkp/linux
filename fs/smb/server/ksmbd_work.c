// SPDX-License-Identifier: GPL-2.0-or-later
/*
 *   Copyright (C) 2019 Samsung Electronics Co., Ltd.
 */

#include <linux/list.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <linux/module.h>

#include "server.h"
#include "connection.h"
#include "ksmbd_work.h"
#include "vfs_cache.h"
#include "mgmt/ksmbd_ida.h"

static struct kmem_cache *work_cache;
static struct workqueue_struct *ksmbd_wq;

/* Load-time switch for the WRITE request routing policy. */
bool ksmbd_write_wq_enabled;
module_param_named(write_wq, ksmbd_write_wq_enabled, bool, 0444);
MODULE_PARM_DESC(write_wq,
		 "Route eligible WRITEs to an unbound workqueue; load-time only");

static struct workqueue_struct *ksmbd_write_wq;

/* Only the sole receiver calls this for newly admitted requests. */
bool ksmbd_queue_request(struct ksmbd_work *work, bool use_write_wq)
{
	struct workqueue_struct *wq = use_write_wq ? ksmbd_write_wq : ksmbd_wq;

	/* No work/conn access after publication: the consumer may free both. */
	return queue_work(wq, &work->work);
}

struct aux_read *ksmbd_alloc_read_buf(size_t length, bool allow_splice)
{
	struct aux_read *ar;
	size_t alloc_size = ALIGN(length, 8);

	ar = kzalloc_obj(*ar, KSMBD_DEFAULT_GFP);
	if (!ar)
		return NULL;

	if (allow_splice && length) {
		unsigned int order = get_order(alloc_size);

		/* TCP references to tails must keep the whole allocation alive. */
		if (order <= MAX_PAGE_ORDER)
			ar->page = alloc_pages(GFP_KERNEL | __GFP_COMP |
					       __GFP_NORETRY | __GFP_NOWARN, order);
	}
	if (ar->page)
		ar->buf = page_address(ar->page);
	else
		ar->buf = kvmalloc(alloc_size, KSMBD_DEFAULT_GFP);
	if (!ar->buf) {
		kfree(ar);
		return NULL;
	}
	return ar;
}

void ksmbd_free_read_buf(struct aux_read *ar)
{
	if (!ar)
		return;
	if (ar->page) {
		/* TCP may still own references; never reuse or modify these pages. */
		put_page(ar->page);
	} else {
		kvfree(ar->buf);
	}
	kfree(ar);
}

static int ksmbd_reserve_iov(struct ksmbd_work *work, int need_iov_cnt)
{
	struct kvec *new;
	int new_alloc_cnt = work->iov_alloc_cnt;

	if (work->iov_alloc_cnt >= work->iov_cnt + need_iov_cnt)
		return 0;

	do {
		new_alloc_cnt += KSMBD_WORK_INLINE_IOVS;
	} while (new_alloc_cnt < work->iov_cnt + need_iov_cnt);

	if (work->iov == work->iov_inline) {
		new = kzalloc_objs(*new, new_alloc_cnt, KSMBD_DEFAULT_GFP);
		if (!new)
			return -ENOMEM;

		memcpy(new, work->iov_inline, sizeof(work->iov_inline));
	} else {
		new = krealloc(work->iov, sizeof(*new) * new_alloc_cnt,
			       KSMBD_DEFAULT_GFP | __GFP_ZERO);
		if (!new)
			return -ENOMEM;
	}

	work->iov = new;
	work->iov_alloc_cnt = new_alloc_cnt;
	return 0;
}

struct ksmbd_work *ksmbd_alloc_work_struct(void)
{
	struct ksmbd_work *work = kmem_cache_zalloc(work_cache, KSMBD_DEFAULT_GFP);

	if (work) {
		work->compound_fid = KSMBD_NO_FID;
		work->compound_pfid = KSMBD_NO_FID;
		INIT_LIST_HEAD(&work->request_entry);
		INIT_LIST_HEAD(&work->async_request_entry);
		INIT_LIST_HEAD(&work->fp_entry);
		INIT_LIST_HEAD(&work->notify_entry);
		INIT_LIST_HEAD(&work->aux_read_list);
		work->iov_alloc_cnt = ARRAY_SIZE(work->iov_inline);
		work->iov = work->iov_inline;
	}
	return work;
}

void ksmbd_free_work_struct(struct ksmbd_work *work)
{
	struct aux_read *ar, *tmp;

	WARN_ON(work->saved_cred != NULL);

	kvfree(work->response_buf);

	list_for_each_entry_safe(ar, tmp, &work->aux_read_list, entry) {
		list_del(&ar->entry);
		ksmbd_free_read_buf(ar);
	}

	kfree(work->tr_buf);
	kvfree(work->compress_buf);
	kvfree(work->request_buf);
	if (work->iov != work->iov_inline)
		kfree(work->iov);

	if (work->async_id)
		ksmbd_release_id(&work->conn->async_ida, work->async_id);
	if (work->owns_conn_ref)
		ksmbd_conn_put(work->conn);
	ksmbd_fd_put(work, work->request_open);
	kmem_cache_free(work_cache, work);
}

void ksmbd_work_pool_destroy(void)
{
	kmem_cache_destroy(work_cache);
}

int ksmbd_work_pool_init(void)
{
	work_cache = kmem_cache_create("ksmbd_work_cache",
				       sizeof(struct ksmbd_work), 0,
				       SLAB_HWCACHE_ALIGN, NULL);
	if (!work_cache)
		return -ENOMEM;
	return 0;
}

int ksmbd_workqueue_init(void)
{
	struct workqueue_attrs *attrs;
	int ret = -ENOMEM;

	ksmbd_wq = alloc_workqueue("ksmbd-io", WQ_PERCPU, 0);
	if (!ksmbd_wq)
		return -ENOMEM;
	if (!ksmbd_write_wq_enabled)
		return 0;

	ksmbd_write_wq = alloc_workqueue("ksmbd-write", WQ_UNBOUND, 0);
	if (!ksmbd_write_wq)
		goto destroy_io_wq;
	attrs = alloc_workqueue_attrs();
	if (!attrs)
		goto destroy_write_wq;
	attrs->affn_scope = WQ_AFFN_CPU;
	attrs->affn_strict = false;
	ret = apply_workqueue_attrs(ksmbd_write_wq, attrs);
	free_workqueue_attrs(attrs);
	if (ret)
		goto destroy_write_wq;

	/* Set the initial policy before exposing writable sysfs attributes. */
	ret = workqueue_sysfs_register(ksmbd_write_wq);
	if (ret)
		goto destroy_write_wq;
	return 0;

destroy_write_wq:
	destroy_workqueue(ksmbd_write_wq);
	ksmbd_write_wq = NULL;
destroy_io_wq:
	destroy_workqueue(ksmbd_wq);
	ksmbd_wq = NULL;
	return ret;
}

void ksmbd_workqueue_destroy(void)
{
	if (ksmbd_write_wq) {
		destroy_workqueue(ksmbd_write_wq);
		ksmbd_write_wq = NULL;
	}
	destroy_workqueue(ksmbd_wq);
	ksmbd_wq = NULL;
}

bool ksmbd_queue_work(struct ksmbd_work *work)
{
	return queue_work(ksmbd_wq, &work->work);
}

static inline void __ksmbd_iov_pin(struct ksmbd_work *work, void *ib,
				   unsigned int ib_len)
{
	work->iov[++work->iov_idx].iov_base = ib;
	work->iov[work->iov_idx].iov_len = ib_len;
	work->iov_cnt++;
}

/* On success, work owns ar, including a buffer with no response payload. */
int ksmbd_iov_pin_rsp_read(struct ksmbd_work *work, void *ib, int len,
			   struct aux_read *ar, unsigned int aux_size)
{
	int need_iov_cnt = aux_size ? 2 : 1;

	if (ksmbd_reserve_iov(work, need_iov_cnt))
		return -ENOMEM;

	/* Plus rfc_length size on first iov */
	if (!work->iov_idx) {
		work->iov[work->iov_idx].iov_base = work->response_buf;
		*(__be32 *)work->iov[0].iov_base = 0;
		work->iov[work->iov_idx].iov_len = 4;
		work->iov_cnt++;
	}

	__ksmbd_iov_pin(work, ib, len);
	inc_rfc1001_len(work->iov[0].iov_base, len);

	if (aux_size) {
		__ksmbd_iov_pin(work, ar->buf, aux_size);
		inc_rfc1001_len(work->iov[0].iov_base, aux_size);
	}
	if (ar)
		list_add(&ar->entry, &work->aux_read_list);

	return 0;
}

int ksmbd_iov_pin_rsp(struct ksmbd_work *work, void *ib, int len)
{
	return ksmbd_iov_pin_rsp_read(work, ib, len, NULL, 0);
}

int ksmbd_iov_pin_rsp_data(struct ksmbd_work *work, void *ib, int len,
			   void *aux_buf, unsigned int aux_size)
{
	struct aux_read *ar;
	int ret;

	if (!aux_size)
		return ksmbd_iov_pin_rsp(work, ib, len);
	ar = kzalloc_obj(*ar, KSMBD_DEFAULT_GFP);
	if (!ar)
		return -ENOMEM;
	ar->buf = aux_buf;
	ret = ksmbd_iov_pin_rsp_read(work, ib, len, ar, aux_size);
	if (ret)
		kfree(ar); /* The caller still owns aux_buf. */
	return ret;
}

int allocate_interim_rsp_buf(struct ksmbd_work *work)
{
	work->response_buf = kzalloc(MAX_CIFS_SMALL_BUFFER_SIZE, KSMBD_DEFAULT_GFP);
	if (!work->response_buf)
		return -ENOMEM;
	work->response_sz = MAX_CIFS_SMALL_BUFFER_SIZE;
	return 0;
}
