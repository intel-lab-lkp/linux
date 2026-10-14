/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_MEM_PROVIDER_H
#define _LINUX_MEM_PROVIDER_H

#include <linux/bits.h>
#include <linux/fs.h>
#include <linux/list.h>
#include <linux/rwsem.h>
#include <linux/types.h>

/*
 * Memory providers
 *
 * A provider owns physical memory that the page allocator does not manage,
 * and lends it to consumers through files that it hands to userspace.  A
 * consumer is given such a file, attaches to it, and asks the provider for
 * the frame behind each page.  The consumer makes every mapping of the
 * frames itself, including the mappings into userspace; the provider makes
 * none of them.
 *
 * When the frames or attributes behind a range change, the provider revokes
 * the range.  The core calls every consumer attached to the file, and each
 * one removes all its mappings of the range before the revoke returns.  A
 * frame therefore stays valid for a consumer until the revoke that removes
 * it has returned, and consumers hold no references.
 *
 * A consumer must not install a mapping of a frame after the revoke that
 * removes it has returned.  It either holds a lock across get_page() and
 * the map that its revoke callback also takes, or detects a revoke that ran
 * in between and retries, as KVM does with its invalidation sequence.
 *
 * A revoke may also change the contents behind the range, for example when
 * the provider moves a frame from one file to another.  A consumer that
 * reports the pages written through its mappings, for live migration, must
 * therefore treat the whole revoked range as written.
 *
 * A provider cannot take a frame back from one consumer only: a revoke
 * reaches every consumer of the file.
 *
 * A provider gives its files a struct mem_provider_fops, which holds their
 * file_operations, with FOP_MEM_PROVIDER and an owner set, and the provider's
 * operations.  It embeds a struct mem_provider_file in the state of each
 * file, returns it from attach(), and passes it to mem_provider_revoke().
 * An attachment holds a reference to the file, so neither the file's state
 * nor the module can go away while a consumer is attached.  MEM_PROVIDER
 * has no prompt: a provider selects it, or depends on a consumer that does.
 */

/*
 * Memory type of a frame, in the low bits of the attributes.  The provider
 * makes the host's memory type for its frames match what it reports: for
 * memory that is not System RAM, it reserves the type of the range, for
 * example with memremap() or ioremap_wc(), before it hands frames out.  The
 * architecture otherwise chooses the type of an unknown range, uncached on
 * x86, and the VMM's mapping of a guest_memfd would differ from the guest's.
 * On x86 the guest's type also depends on the host: KVM maps a frame uncached
 * for the guest unless it is RAM in the firmware's E820 map, or a struct-page
 * frame (DAX, ZONE_DEVICE) that PAT does not force uncached.  So the
 * reservation matters for the guest too, not only for the VMM's mapping.
 */
#define MEM_PROVIDER_ATTR_TYPE		GENMASK(3, 0)
#define MEM_PROVIDER_TYPE_RAM		0	/* cacheable system memory */
#define MEM_PROVIDER_TYPE_MMIO		1	/* uncached device memory */
#define MEM_PROVIDER_TYPE_MMIO_WC	2	/* write-combining device memory */
						/* 3 to 15 are reserved */

/*
 * No consumer may map the frame writable: not for a guest, a device or
 * userspace.
 */
#define MEM_PROVIDER_ATTR_READONLY	BIT(4)

/*
 * No consumer may map the frame into userspace.  Guest and device mappings
 * are not affected.  The provider decides this for each page.
 */
#define MEM_PROVIDER_ATTR_NO_USER_MAP	BIT(5)

#define MEM_PROVIDER_ATTR_VALID		(MEM_PROVIDER_ATTR_TYPE | \
					 MEM_PROVIDER_ATTR_READONLY | \
					 MEM_PROVIDER_ATTR_NO_USER_MAP)

static inline unsigned int mem_provider_type(u32 attrs)
{
	return attrs & MEM_PROVIDER_ATTR_TYPE;
}

/*
 * The provider side of one provider file, embedded in the provider's state
 * for the file and set up with mem_provider_file_init().  It must stay until
 * the file is released.  Its fields are private to the core.
 */
struct mem_provider_file {
	struct rw_semaphore lock;
	struct list_head consumers;
};

/**
 * struct mem_provider_ops - What a provider implements.
 */
struct mem_provider_ops {
	/**
	 * @attach: A consumer starts to use @file.
	 *
	 * Called once for each consumer, and possibly for several at once.
	 *
	 * @size is the end of the range of the file that the consumer will
	 * use, from offset 0, as the consumer's user asked for it: the size
	 * of a guest_memfd, or the end of an iommufd mapping.  Return the
	 * file's struct mem_provider_file, which is passed to the other
	 * operations, or an ERR_PTR().  Return ERR_PTR(-EINVAL) if the file
	 * is smaller than @size, so that the consumer fails the request at
	 * once.  May sleep.
	 */
	struct mem_provider_file *(*attach)(struct file *file, loff_t size);

	/**
	 * @detach: A consumer is gone.
	 *
	 * Called once for each successful attach().  The consumer has removed
	 * every mapping of the frames, and the core no longer calls its
	 * revoke callback.  May sleep.
	 */
	void (*detach)(struct mem_provider_file *mpf);

	/**
	 * @get_page: Return the frame behind page @index.
	 *
	 * @pfn:       [out] The frame.
	 * @max_order: [in, out] On entry, the largest order the consumer
	 *             can use.  On return, the largest order for which the
	 *             aligned block that contains @index is physically
	 *             contiguous and has the same attributes.  It must not
	 *             be larger than on entry.
	 * @attrs:     [out] MEM_PROVIDER_ATTR_* for the block.
	 *
	 * Return 0, -EFAULT if the provider does not back the page now, or
	 * another negative errno.
	 *
	 * May sleep, and may run at the same time as the provider changes
	 * its state.  A result that is out of date is harmless, because the
	 * provider revokes the range after the change.  Must not call into
	 * the consumer, must not call mem_provider_revoke(), and must not take
	 * a lock that the provider holds across mem_provider_revoke().
	 */
	int (*get_page)(struct mem_provider_file *mpf, pgoff_t index,
			unsigned long *pfn, int *max_order, u32 *attrs);
};

/*
 * The file_operations of a provider's files, with FOP_MEM_PROVIDER set in
 * fops.fop_flags, and the provider's operations.
 */
struct mem_provider_fops {
	struct file_operations fops;
	const struct mem_provider_ops *ops;
};

/**
 * struct mem_provider_attachment - One consumer's attachment to a provider
 * file.  Embedded in the consumer's object, set by mem_provider_attach() and
 * owned by the consumer until mem_provider_detach().  @ops must be NULL before
 * the first mem_provider_attach(), for example by zeroing the attachment, so
 * that mem_provider_detach() on an attachment that was never made does
 * nothing.
 * @ops: The provider's operations.  Read-only to the consumer.
 * @mpf: The provider's per-file state.  Read-only to the consumer.
 * @file: The provider file.  Read-only to the consumer.
 * @size: The end of the range the consumer uses.  Read-only to the consumer.
 * @revoke: Called when the frames behind a range change; see below.
 * @node: Private to the core.
 */
struct mem_provider_attachment {
	const struct mem_provider_ops *ops;
	struct mem_provider_file *mpf;
	struct file *file;
	loff_t size;

	/*
	 * @revoke: The frames behind [@offset, @offset + @len) changed.
	 *
	 * The consumer removes every mapping it made of the range and asks
	 * get_page() again when it next needs a page.  It must not return
	 * while a mapping of the old frames remains, including one being
	 * installed from an earlier get_page(): it excludes such a mapping or
	 * makes it retry.  Revokes of the same file may call this at the same
	 * time, and may call it before mem_provider_attach() returns.  May
	 * sleep, and may call get_page().  Must not call
	 * mem_provider_revoke(), and must not attach or detach any provider.
	 */
	void (*revoke)(struct mem_provider_attachment *att, loff_t offset,
		       loff_t len);

	struct list_head node;
};

/* Provider side. */
void mem_provider_file_init(struct mem_provider_file *mpf);
void mem_provider_revoke(struct mem_provider_file *mpf, loff_t offset,
			 loff_t len);

/* Consumer side. */
int mem_provider_attach(struct mem_provider_attachment *att, struct file *file,
			loff_t size,
			void (*revoke)(struct mem_provider_attachment *att,
				       loff_t offset, loff_t len));
void mem_provider_detach(struct mem_provider_attachment *att);
int mem_provider_get_page(struct mem_provider_attachment *att, pgoff_t index,
			  unsigned long *pfn, int *max_order, u32 *attrs);

#endif /* _LINUX_MEM_PROVIDER_H */
