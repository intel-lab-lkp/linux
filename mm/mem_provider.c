// SPDX-License-Identifier: GPL-2.0
/*
 * Memory providers: lend memory that the page allocator does not manage to
 * consumers that map it.  See include/linux/mem_provider.h.
 *
 * Locking: the @lock of a struct mem_provider_file protects its list of
 * consumers.  mem_provider_revoke() holds it for reading while it calls the
 * consumers, so a consumer cannot detach until every revoke of its file has
 * returned.  It follows that a revoke callback must not attach, detach or
 * revoke, and that a consumer must not detach while it holds a lock that its
 * revoke callback takes.  A revoke callback may call get_page(), which takes
 * no lock of the core.
 */
#include <linux/export.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/mem_provider.h>
#include <linux/mm.h>
#include <linux/rwsem.h>

/**
 * mem_provider_file_init() - Set up the provider side of a provider file.
 * @mpf: Embedded in the provider's state for the file.
 */
void mem_provider_file_init(struct mem_provider_file *mpf)
{
	init_rwsem(&mpf->lock);
	INIT_LIST_HEAD(&mpf->consumers);
}
EXPORT_SYMBOL_GPL(mem_provider_file_init);

/**
 * mem_provider_attach() - Attach a consumer to a provider file.
 * @att: The consumer's attachment, filled in on success.
 * @file: A file handed out by a provider.
 * @size: The end of the range of @file that the consumer will use, in bytes
 *        from offset 0.  The provider refuses a file that is smaller.
 * @revoke: Called when the frames behind a range of @file change.
 *
 * Holds a reference to @file, and so to the provider's module, until
 * mem_provider_detach().
 *
 * Return: 0, -EINVAL if @size or @revoke is invalid or the provider lacks an
 * operation, -ENODEV if @file is not a provider file, or the error returned
 * by the provider.
 */
int mem_provider_attach(struct mem_provider_attachment *att, struct file *file,
			loff_t size,
			void (*revoke)(struct mem_provider_attachment *att,
				       loff_t offset, loff_t len))
{
	const struct mem_provider_ops *ops;
	struct mem_provider_file *mpf;

	if (size <= 0 || !revoke)
		return -EINVAL;

	if (!(file->f_op->fop_flags & FOP_MEM_PROVIDER))
		return -ENODEV;
	ops = container_of(file->f_op, struct mem_provider_fops, fops)->ops;
	if (WARN_ON_ONCE(!ops->attach || !ops->detach || !ops->get_page))
		return -EINVAL;

	mpf = ops->attach(file, size);
	if (IS_ERR(mpf))
		return PTR_ERR(mpf);

	att->ops = ops;
	att->mpf = mpf;
	att->file = get_file(file);
	att->size = size;
	att->revoke = revoke;

	down_write(&mpf->lock);
	list_add_tail(&att->node, &mpf->consumers);
	up_write(&mpf->lock);
	return 0;
}
EXPORT_SYMBOL_GPL(mem_provider_attach);

/**
 * mem_provider_detach() - Detach a consumer from a provider file.
 * @att: An attachment from mem_provider_attach().
 *
 * The consumer must have removed every mapping of the provider's frames.
 * Waits for revokes of the file that are in progress.  Does nothing if @att
 * is not attached.
 */
void mem_provider_detach(struct mem_provider_attachment *att)
{
	struct mem_provider_file *mpf = att->mpf;

	if (!att->ops)
		return;

	down_write(&mpf->lock);
	list_del(&att->node);
	up_write(&mpf->lock);

	att->ops->detach(mpf);
	fput(att->file);

	att->ops = NULL;
	att->mpf = NULL;
	att->file = NULL;
}
EXPORT_SYMBOL_GPL(mem_provider_detach);

/**
 * mem_provider_get_page() - Get the frame behind a page of an attachment.
 * @att: The attachment.
 * @index: The page, in units of PAGE_SIZE from offset 0.
 * @pfn: [out] The frame.
 * @max_order: [in, out] See &mem_provider_ops.get_page.
 * @attrs: [out] MEM_PROVIDER_ATTR_* for the frame.
 *
 * On return, @max_order is also limited so that the block is aligned in
 * physical memory.  The frame stays valid until the consumer's revoke
 * callback for the page has returned.
 *
 * Return: 0, -EFAULT if the provider does not back the page now, -EINVAL if
 * @index is beyond the attachment, -EIO if the provider returned an invalid
 * result, or another negative errno from the provider.
 */
int mem_provider_get_page(struct mem_provider_attachment *att, pgoff_t index,
			  unsigned long *pfn, int *max_order, u32 *attrs)
{
	int order = *max_order;
	int ret;

	if (index >= DIV_ROUND_UP(att->size, PAGE_SIZE))
		return -EINVAL;

	*attrs = 0;
	ret = att->ops->get_page(att->mpf, index, pfn, max_order, attrs);
	if (ret)
		return ret;

	if (WARN_ON_ONCE(*max_order < 0 || *max_order > order ||
			 (*attrs & ~MEM_PROVIDER_ATTR_VALID) ||
			 mem_provider_type(*attrs) > MEM_PROVIDER_TYPE_MMIO_WC))
		return -EIO;

	/* A large mapping also needs the first frame of the block aligned. */
	if (*max_order && ((*pfn ^ index) & ((1UL << *max_order) - 1)))
		*max_order = __ffs(*pfn ^ index);
	return 0;
}
EXPORT_SYMBOL_GPL(mem_provider_get_page);

/**
 * mem_provider_revoke() - Tell the consumers that frames changed.
 * @mpf: The provider side of the file.
 * @offset: The start of the range, in bytes.
 * @len: The length of the range, in bytes.
 *
 * Call this after the provider has changed the frames or attributes behind
 * the range.  Returns when every consumer of the file has removed its
 * mappings of the range.  The provider must not hold a lock that its
 * get_page() takes, because a consumer may call get_page() before it
 * returns.  May sleep.
 */
void mem_provider_revoke(struct mem_provider_file *mpf, loff_t offset,
			 loff_t len)
{
	struct mem_provider_attachment *att;

	might_sleep();
	if (len <= 0)
		return;

	down_read(&mpf->lock);
	list_for_each_entry(att, &mpf->consumers, node)
		att->revoke(att, offset, len);
	up_read(&mpf->lock);
}
EXPORT_SYMBOL_GPL(mem_provider_revoke);
