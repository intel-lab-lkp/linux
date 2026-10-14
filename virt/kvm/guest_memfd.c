// SPDX-License-Identifier: GPL-2.0
#include <linux/anon_inodes.h>
#include <linux/backing-dev.h>
#include <linux/falloc.h>
#include <linux/fs.h>
#include <linux/kvm_host.h>
#include <linux/mem_provider.h>
#include <linux/mempolicy.h>
#include <linux/pseudo_fs.h>
#include <linux/pagemap.h>

#include "kvm_mm.h"

static struct vfsmount *kvm_gmem_mnt;

/*
 * A guest_memfd instance can be associated multiple VMs, each with its own
 * "view" of the underlying physical memory.
 *
 * The gmem's inode is effectively the raw underlying physical storage, and is
 * used to track properties of the physical memory, while each gmem file is
 * effectively a single VM's view of that storage, and is used to track assets
 * specific to its associated VM, e.g. memslots=>gmem bindings.
 */
struct gmem_file {
	/*
	 * MUST be first: file->private_data points here.
	 * is_kvm_gmem_file(file) proves this reinterpretation is safe.
	 */
	struct kvm_gmem_backing backing;

	struct kvm *kvm;
	struct xarray bindings;
	struct list_head entry;
};

static inline struct gmem_file *gmem_file_of(struct file *file)
{
	return container_of(file->private_data, struct gmem_file, backing);
}

struct gmem_inode {
	struct shared_policy policy;
	struct inode vfs_inode;
	struct list_head gmem_file_list;

	u64 flags;

	/* The provider of the pages, with GUEST_MEMFD_FLAG_USE_RESOURCE. */
	struct mem_provider_attachment att;
};

static __always_inline struct gmem_inode *GMEM_I(struct inode *inode)
{
	return container_of(inode, struct gmem_inode, vfs_inode);
}

#define kvm_gmem_for_each_file(f, inode) \
	list_for_each_entry(f, &GMEM_I(inode)->gmem_file_list, entry)

/**
 * folio_file_pfn - like folio_file_page, but return a pfn.
 * @folio: The folio which contains this index.
 * @index: The index we want to look up.
 *
 * Return: The pfn for this index.
 */
static inline kvm_pfn_t folio_file_pfn(struct folio *folio, pgoff_t index)
{
	return folio_pfn(folio) + (index & (folio_nr_pages(folio) - 1));
}

static pgoff_t kvm_gmem_get_index(struct kvm_memory_slot *slot, gfn_t gfn)
{
	return gfn - slot->base_gfn + slot->gmem.pgoff;
}

static int __kvm_gmem_prepare_folio(struct kvm *kvm, struct kvm_memory_slot *slot,
				    pgoff_t index, struct folio *folio)
{
#ifdef CONFIG_HAVE_KVM_ARCH_GMEM_PREPARE
	kvm_pfn_t pfn = folio_file_pfn(folio, index);
	gfn_t gfn = slot->base_gfn + index - slot->gmem.pgoff;
	int rc = kvm_arch_gmem_prepare(kvm, gfn, pfn, folio_order(folio));
	if (rc) {
		pr_warn_ratelimited("gmem: Failed to prepare folio for index %lx GFN %llx PFN %llx error %d.\n",
				    index, gfn, pfn, rc);
		return rc;
	}
#endif

	return 0;
}

/*
 * Process @folio, which contains @gfn, so that the guest can use it.
 * The folio must be locked and the gfn must be contained in @slot.
 * On successful return the guest sees a zero page so as to avoid
 * leaking host data and the up-to-date flag is set.
 */
static int kvm_gmem_prepare_folio(struct kvm *kvm, struct kvm_memory_slot *slot,
				  gfn_t gfn, struct folio *folio)
{
	pgoff_t index;

	/*
	 * Preparing huge folios should always be safe, since it should
	 * be possible to split them later if needed.
	 *
	 * Right now the folio order is always going to be zero, but the
	 * code is ready for huge folios.  The only assumption is that
	 * the base pgoff of memslots is naturally aligned with the
	 * requested page order, ensuring that huge folios can also use
	 * huge page table entries for GPA->HPA mapping.
	 *
	 * The order will be passed when creating the guest_memfd, and
	 * checked when creating memslots.
	 */
	WARN_ON(!IS_ALIGNED(slot->gmem.pgoff, folio_nr_pages(folio)));
	index = kvm_gmem_get_index(slot, gfn);
	index = ALIGN_DOWN(index, folio_nr_pages(folio));

	return __kvm_gmem_prepare_folio(kvm, slot, index, folio);
}

/*
 * Returns a locked folio on success.  The caller is responsible for
 * setting the up-to-date flag before the memory is mapped into the guest.
 * There is no backing storage for the memory, so the folio will remain
 * up-to-date until it's removed.
 *
 * Ignore accessed, referenced, and dirty flags.  The memory is
 * unevictable and there is no storage to write back to.
 */
static struct folio *kvm_gmem_get_folio(struct inode *inode, pgoff_t index)
{
	/* TODO: Support huge pages. */
	struct mempolicy *policy;
	struct folio *folio;

	/*
	 * Fast-path: See if folio is already present in mapping to avoid
	 * policy_lookup.
	 */
	folio = filemap_lock_folio(inode->i_mapping, index);
	if (!IS_ERR(folio))
		return folio;

	policy = mpol_shared_policy_lookup(&GMEM_I(inode)->policy, index);
	folio = __filemap_get_folio_mpol(inode->i_mapping, index,
					 FGP_LOCK | FGP_CREAT,
					 mapping_gfp_mask(inode->i_mapping), policy);
	mpol_cond_put(policy);

	/*
	 * External interfaces like kvm_gmem_get_pfn() support dealing
	 * with hugepages to a degree, but internally, guest_memfd currently
	 * assumes that all folios are order-0 and handling would need
	 * to be updated for anything otherwise (e.g. page-clearing
	 * operations).
	 */
	WARN_ON_ONCE(!IS_ERR(folio) && folio_order(folio));

	return folio;
}

static enum kvm_gfn_range_filter kvm_gmem_get_invalidate_filter(struct inode *inode)
{
	if (GMEM_I(inode)->flags & GUEST_MEMFD_FLAG_INIT_SHARED)
		return KVM_FILTER_SHARED;

	return KVM_FILTER_PRIVATE;
}

static void __kvm_gmem_invalidate_start(struct gmem_file *f, pgoff_t start,
					pgoff_t end,
					enum kvm_gfn_range_filter attr_filter)
{
	bool flush = false, found_memslot = false;
	struct kvm_memory_slot *slot;
	struct kvm *kvm = f->kvm;
	unsigned long index;

	xa_for_each_range(&f->bindings, index, slot, start, end - 1) {
		pgoff_t pgoff = slot->gmem.pgoff;

		struct kvm_gfn_range gfn_range = {
			.start = slot->base_gfn + max(pgoff, start) - pgoff,
			.end = slot->base_gfn + min(pgoff + slot->npages, end) - pgoff,
			.slot = slot,
			.may_block = true,
			.attr_filter = attr_filter,
		};

		if (!found_memslot) {
			found_memslot = true;

			KVM_MMU_LOCK(kvm);
			kvm_mmu_invalidate_start(kvm);
		}

		flush |= kvm_mmu_unmap_gfn_range(kvm, &gfn_range);
	}

	if (flush)
		kvm_flush_remote_tlbs(kvm);

	if (found_memslot)
		KVM_MMU_UNLOCK(kvm);
}

static void kvm_gmem_invalidate_start(struct inode *inode, pgoff_t start,
				      pgoff_t end)
{
	enum kvm_gfn_range_filter attr_filter;
	struct gmem_file *f;

	attr_filter = kvm_gmem_get_invalidate_filter(inode);

	kvm_gmem_for_each_file(f, inode)
		__kvm_gmem_invalidate_start(f, start, end, attr_filter);
}

static void __kvm_gmem_invalidate_end(struct gmem_file *f, pgoff_t start,
				      pgoff_t end)
{
	struct kvm *kvm = f->kvm;

	if (xa_find(&f->bindings, &start, end - 1, XA_PRESENT)) {
		KVM_MMU_LOCK(kvm);
		kvm_mmu_invalidate_end(kvm);
		KVM_MMU_UNLOCK(kvm);
	}
}

static void kvm_gmem_invalidate_end(struct inode *inode, pgoff_t start,
				    pgoff_t end)
{
	struct gmem_file *f;

	kvm_gmem_for_each_file(f, inode)
		__kvm_gmem_invalidate_end(f, start, end);
}

static long kvm_gmem_punch_hole(struct inode *inode, loff_t offset, loff_t len)
{
	pgoff_t start = offset >> PAGE_SHIFT;
	pgoff_t end = (offset + len) >> PAGE_SHIFT;

	/*
	 * Bindings must be stable across invalidation to ensure the start+end
	 * are balanced.
	 */
	filemap_invalidate_lock(inode->i_mapping);

	kvm_gmem_invalidate_start(inode, start, end);

	truncate_inode_pages_range(inode->i_mapping, offset, offset + len - 1);

	kvm_gmem_invalidate_end(inode, start, end);

	filemap_invalidate_unlock(inode->i_mapping);

	return 0;
}

static long kvm_gmem_allocate(struct inode *inode, loff_t offset, loff_t len)
{
	struct address_space *mapping = inode->i_mapping;
	pgoff_t start, index, end;
	int r;

	/* Dedicated guest is immutable by default. */
	if (offset + len > i_size_read(inode))
		return -EINVAL;

	filemap_invalidate_lock_shared(mapping);

	start = offset >> PAGE_SHIFT;
	end = (offset + len) >> PAGE_SHIFT;

	r = 0;
	for (index = start; index < end; ) {
		struct folio *folio;

		if (signal_pending(current)) {
			r = -EINTR;
			break;
		}

		folio = kvm_gmem_get_folio(inode, index);
		if (IS_ERR(folio)) {
			r = PTR_ERR(folio);
			break;
		}

		index = folio_next_index(folio);

		folio_unlock(folio);
		folio_put(folio);

		/* 64-bit only, wrapping the index should be impossible. */
		if (WARN_ON_ONCE(!index))
			break;

		cond_resched();
	}

	filemap_invalidate_unlock_shared(mapping);

	return r;
}

static long kvm_gmem_native_fallocate(struct file *file, int mode, loff_t offset,
			       loff_t len)
{
	int ret;

	if (!(mode & FALLOC_FL_KEEP_SIZE))
		return -EOPNOTSUPP;

	if (mode & ~(FALLOC_FL_KEEP_SIZE | FALLOC_FL_PUNCH_HOLE))
		return -EOPNOTSUPP;

	if (!PAGE_ALIGNED(offset) || !PAGE_ALIGNED(len))
		return -EINVAL;

	if (mode & FALLOC_FL_PUNCH_HOLE)
		ret = kvm_gmem_punch_hole(file_inode(file), offset, len);
	else
		ret = kvm_gmem_allocate(file_inode(file), offset, len);

	if (!ret)
		file_modified(file);
	return ret;
}

/*
 * @reclaim: write back the guest's caches once it has lost the frames, before
 * the file leaves the list that a revoke walks (see kvm_gmem_provider_revoke()).
 */
static void __kvm_gmem_release(struct file *file, bool reclaim)
{
	struct inode *inode = file_inode(file);
	struct gmem_file *f = gmem_file_of(file);
	struct kvm_memory_slot *slot;
	struct kvm *kvm = f->kvm;
	unsigned long index;

	/*
	 * Prevent concurrent attempts to *unbind* a memslot.  This is the last
	 * reference to the file and thus no new bindings can be created, but
	 * dereferencing the slot for existing bindings needs to be protected
	 * against memslot updates, specifically so that unbind doesn't race
	 * and free the memslot (kvm_gmem_get_file() will return NULL).
	 *
	 * Since .release is called only when the reference count is zero,
	 * after which file_ref_get() and get_file_active() fail,
	 * kvm_gmem_get_pfn() cannot be using the file concurrently.
	 * file_ref_put() provides a full barrier, and get_file_active() the
	 * matching acquire barrier.
	 */
	mutex_lock(&kvm->slots_lock);

	filemap_invalidate_lock(inode->i_mapping);

	xa_for_each(&f->bindings, index, slot)
		WRITE_ONCE(slot->gmem.file, NULL);

	/*
	 * All in-flight operations are gone and new bindings can be created.
	 * Zap all SPTEs pointed at by this file.  Do not free the backing
	 * memory, as its lifetime is associated with the inode, not the file.
	 */
	__kvm_gmem_invalidate_start(f, 0, -1ul,
				    kvm_gmem_get_invalidate_filter(inode));
	__kvm_gmem_invalidate_end(f, 0, -1ul);
	if (reclaim)
		kvm_arch_guest_memory_reclaimed(kvm);

	list_del(&f->entry);

	filemap_invalidate_unlock(inode->i_mapping);

	mutex_unlock(&kvm->slots_lock);

	xa_destroy(&f->bindings);
	kfree(f);

	kvm_put_kvm(kvm);

}

static void kvm_gmem_native_release(struct file *file)
{
	__kvm_gmem_release(file, false);
}

static inline struct file *kvm_gmem_get_file(struct kvm_memory_slot *slot)
{
	/*
	 * Do not return slot->gmem.file if it has already been closed;
	 * there might be some time between the last fput() and when
	 * kvm_gmem_release() clears slot->gmem.file.
	 */
	return get_file_active(&slot->gmem.file);
}

DEFINE_CLASS(gmem_get_file, struct file *, if (_T) fput(_T),
	     kvm_gmem_get_file(slot), struct kvm_memory_slot *slot);

static bool kvm_gmem_supports_mmap(struct inode *inode)
{
	return GMEM_I(inode)->flags & GUEST_MEMFD_FLAG_MMAP;
}

static vm_fault_t kvm_gmem_fault_user_mapping(struct vm_fault *vmf)
{
	struct inode *inode = file_inode(vmf->vma->vm_file);
	struct folio *folio;
	vm_fault_t ret = VM_FAULT_LOCKED;

	if (((loff_t)vmf->pgoff << PAGE_SHIFT) >= i_size_read(inode))
		return VM_FAULT_SIGBUS;

	if (!(GMEM_I(inode)->flags & GUEST_MEMFD_FLAG_INIT_SHARED))
		return VM_FAULT_SIGBUS;

	folio = kvm_gmem_get_folio(inode, vmf->pgoff);
	if (IS_ERR(folio)) {
		if (PTR_ERR(folio) == -EAGAIN)
			return VM_FAULT_RETRY;

		return vmf_error(PTR_ERR(folio));
	}

	if (WARN_ON_ONCE(folio_test_large(folio))) {
		ret = VM_FAULT_SIGBUS;
		goto out_folio;
	}

	if (!folio_test_uptodate(folio)) {
		clear_highpage(folio_page(folio, 0));
		folio_mark_uptodate(folio);
	}

	vmf->page = folio_file_page(folio, vmf->pgoff);

out_folio:
	if (ret != VM_FAULT_LOCKED) {
		folio_unlock(folio);
		folio_put(folio);
	}

	return ret;
}

#ifdef CONFIG_NUMA
static int kvm_gmem_set_policy(struct vm_area_struct *vma, struct mempolicy *mpol)
{
	struct inode *inode = file_inode(vma->vm_file);

	return mpol_set_shared_policy(&GMEM_I(inode)->policy, vma, mpol);
}

static struct mempolicy *kvm_gmem_get_policy(struct vm_area_struct *vma,
					     unsigned long addr, pgoff_t *ilx)
{
	pgoff_t pgoff = vma->vm_pgoff + ((addr - vma->vm_start) >> PAGE_SHIFT);
	struct inode *inode = file_inode(vma->vm_file);

	*ilx = inode->i_ino;

	/*
	 * Return the memory policy for this index, or NULL if none is set.
	 *
	 * Returning NULL, e.g. instead of the current task's memory policy, is
	 * important for the .get_policy kernel ABI: it indicates that no
	 * explicit policy has been set via mbind() for this memory. The caller
	 * can then replace NULL with the default memory policy instead of the
	 * current task's memory policy.
	 */
	return mpol_shared_policy_lookup(&GMEM_I(inode)->policy, pgoff);
}
#endif /* CONFIG_NUMA */

static const struct vm_operations_struct kvm_gmem_vm_ops = {
	.fault		= kvm_gmem_fault_user_mapping,
#ifdef CONFIG_NUMA
	.get_policy	= kvm_gmem_get_policy,
	.set_policy	= kvm_gmem_set_policy,
#endif
};

static int kvm_gmem_native_mmap(struct file *file, struct vm_area_struct *vma)
{
	if (!kvm_gmem_supports_mmap(file_inode(file)))
		return -ENODEV;

	if ((vma->vm_flags & (VM_SHARED | VM_MAYSHARE)) !=
	    (VM_SHARED | VM_MAYSHARE)) {
		return -EINVAL;
	}

	vma->vm_ops = &kvm_gmem_vm_ops;

	return 0;
}

/* File-op dispatchers — thin: they all go through the backing's ops table. */

static int kvm_gmem_fops_release(struct inode *inode, struct file *file)
{
	struct kvm_gmem_backing *b = file->private_data;

	if (b && b->ops && b->ops->release)
		b->ops->release(file);
	return 0;
}

static int kvm_gmem_fops_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct kvm_gmem_backing *b = file->private_data;

	if (!b || !b->ops || !b->ops->mmap)
		return -ENODEV;
	return b->ops->mmap(file, vma);
}

static long kvm_gmem_fops_fallocate(struct file *file, int mode,
				    loff_t offset, loff_t len)
{
	struct kvm_gmem_backing *b = file->private_data;

	if (!b || !b->ops || !b->ops->fallocate)
		return -EOPNOTSUPP;
	return b->ops->fallocate(file, mode, offset, len);
}

static long kvm_gmem_fops_ioctl(struct file *file, unsigned int cmd,
				unsigned long arg)
{
	struct kvm_gmem_backing *b = file->private_data;

	if (!b || !b->ops || !b->ops->ioctl)
		return -ENOTTY;
	return b->ops->ioctl(file, cmd, arg);
}

/*
 * A single struct file_operations for every guest_memfd-backing file --
 * KVM's built-in gmem and any subsystem-supplied backing alike.  All
 * callbacks that can vary per implementation dispatch through the
 * kvm_gmem_backing at file->private_data.
 */
struct file_operations kvm_gmem_fops = {
	.open		= generic_file_open,
	.release	= kvm_gmem_fops_release,
	.mmap		= kvm_gmem_fops_mmap,
	.fallocate	= kvm_gmem_fops_fallocate,
	.unlocked_ioctl	= kvm_gmem_fops_ioctl,
	.compat_ioctl	= kvm_gmem_fops_ioctl,
};
EXPORT_SYMBOL_FOR_KVM_INTERNAL(kvm_gmem_fops);

static int kvm_gmem_migrate_folio(struct address_space *mapping,
				  struct folio *dst, struct folio *src,
				  enum migrate_mode mode)
{
	WARN_ON_ONCE(1);
	return -EINVAL;
}

static int kvm_gmem_error_folio(struct address_space *mapping, struct folio *folio)
{
	pgoff_t start, end;

	filemap_invalidate_lock_shared(mapping);

	start = folio->index;
	end = start + folio_nr_pages(folio);

	kvm_gmem_invalidate_start(mapping->host, start, end);

	/*
	 * Do not truncate the range, what action is taken in response to the
	 * error is userspace's decision (assuming the architecture supports
	 * gracefully handling memory errors).  If/when the guest attempts to
	 * access a poisoned page, kvm_gmem_get_pfn() will return -EHWPOISON,
	 * at which point KVM can either terminate the VM or propagate the
	 * error to userspace.
	 */

	kvm_gmem_invalidate_end(mapping->host, start, end);

	filemap_invalidate_unlock_shared(mapping);

	return MF_DELAYED;
}

#ifdef CONFIG_HAVE_KVM_ARCH_GMEM_INVALIDATE
static void kvm_gmem_free_folio(struct folio *folio)
{
	struct page *page = folio_page(folio, 0);
	kvm_pfn_t pfn = page_to_pfn(page);
	int order = folio_order(folio);

	kvm_arch_gmem_invalidate(pfn, pfn + (1ul << order));
}
#endif

static const struct address_space_operations kvm_gmem_aops = {
	.dirty_folio = noop_dirty_folio,
	.migrate_folio	= kvm_gmem_migrate_folio,
	.error_remove_folio = kvm_gmem_error_folio,
#ifdef CONFIG_HAVE_KVM_ARCH_GMEM_INVALIDATE
	.free_folio = kvm_gmem_free_folio,
#endif
};

static int kvm_gmem_setattr(struct mnt_idmap *idmap, struct dentry *dentry,
			    struct iattr *attr)
{
	return -EINVAL;
}
static const struct inode_operations kvm_gmem_iops = {
	.setattr	= kvm_gmem_setattr,
};

bool __weak kvm_arch_supports_gmem_init_shared(struct kvm *kvm)
{
	return true;
}

static int  kvm_gmem_native_bind(struct file *file, struct kvm *kvm,
				 struct kvm_memory_slot *slot, loff_t offset);
static void kvm_gmem_native_unbind(struct file *slot_file, struct kvm *kvm,
				   struct kvm_memory_slot *slot);
static int  kvm_gmem_native_get_pfn(struct file *file, struct kvm *kvm,
				    struct kvm_memory_slot *slot, gfn_t gfn,
				    kvm_pfn_t *pfn, struct page **page,
				    int *max_order, bool *writable);
static void kvm_gmem_native_release(struct file *file);
static int  kvm_gmem_native_mmap(struct file *file,
				 struct vm_area_struct *vma);
static long kvm_gmem_native_fallocate(struct file *file, int mode,
				      loff_t offset, loff_t len);

static const struct kvm_gmem_ops kvm_gmem_native_ops = {
	/* Memory operations. */
	.bind      = kvm_gmem_native_bind,
	.unbind    = kvm_gmem_native_unbind,
	.get_pfn   = kvm_gmem_native_get_pfn,
	/*
	 * .populate is deliberately NULL: kvm_gmem_populate() has an inline
	 * fast path that drives post_populate() with the folio locked and
	 * the memory-attribute check in the right place; that flow doesn't
	 * fit the current ops signature cleanly.  Wiring it through ops
	 * is a separate cleanup.
	 *
	 * .invalidate is deliberately NULL: invalidations for the built-in
	 * implementation flow through inode->i_mapping (truncate, hwpoison,
	 * free_folio) and don't need an out-of-band callback from KVM.
	 */

	/* File-level operations (dispatched by kvm_gmem_fops). */
	.release   = kvm_gmem_native_release,
	.mmap      = kvm_gmem_native_mmap,
	.fallocate = kvm_gmem_native_fallocate,
};

/*
 * Can @kvm use a memory provider?  @kvm is NULL for the system-wide capability.
 * An architecture opts in by overriding this.  VMs with private memory are not
 * supported: each frame would need preparing before use.
 */
bool __weak kvm_arch_gmem_supports_provider(struct kvm *kvm)
{
	return false;
}

/*
 * A guest_memfd backed by a memory provider (include/linux/mem_provider.h).
 *
 * The provider owns the frames, and guest_memfd keeps no state for them.  A
 * guest fault asks the provider for the frame each time.  A fault that
 * races with a change in the provider is retried by KVM, because the
 * provider revokes the range after the change and the revoke opens and
 * closes KVM's invalidation window.  Host mappings are made by guest_memfd
 * from the same frames and attributes, and removed by the revoke.
 *
 * Bindings and release are the same as for the native guest_memfd.
 */
static void kvm_gmem_provider_revoke(struct mem_provider_attachment *att,
				     loff_t offset, loff_t len)
{
	struct gmem_inode *gi = container_of(att, struct gmem_inode, att);
	struct inode *inode = &gi->vfs_inode;
	pgoff_t start, end;
	struct gmem_file *f;

	if (offset >= att->size)
		return;
	len = min(len, att->size - offset);
	start = offset >> PAGE_SHIFT;
	end = DIV_ROUND_UP(offset + len, PAGE_SIZE);

	/*
	 * The bindings must be stable so that each start is matched by an
	 * end.  Only VMs without private memory use a provider, but remove
	 * both kinds of mapping so that none is missed.
	 */
	filemap_invalidate_lock(inode->i_mapping);
	kvm_gmem_for_each_file(f, inode)
		__kvm_gmem_invalidate_start(f, start, end,
					    KVM_FILTER_SHARED | KVM_FILTER_PRIVATE);
	unmap_mapping_range(inode->i_mapping, (loff_t)start << PAGE_SHIFT,
			    (loff_t)(end - start) << PAGE_SHIFT, 1);
	kvm_gmem_for_each_file(f, inode)
		__kvm_gmem_invalidate_end(f, start, end);
	/*
	 * The provider may give the frames to someone else once this returns.
	 * A legacy SEV guest is a VM of the default type, and may have written
	 * them with its key: write its caches back, as the mmu notifiers do.
	 */
	kvm_gmem_for_each_file(f, inode)
		kvm_arch_guest_memory_reclaimed(f->kvm);
	filemap_invalidate_unlock(inode->i_mapping);
}

static int kvm_gmem_provider_get_pfn(struct file *file, struct kvm *kvm,
				     struct kvm_memory_slot *slot, gfn_t gfn,
				     kvm_pfn_t *pfn, struct page **page,
				     int *max_order, bool *writable)
{
	struct gmem_inode *gi = GMEM_I(file_inode(file));
	pgoff_t index = kvm_gmem_get_index(slot, gfn);
	unsigned long frame;
	int order, ret;
	u32 attrs;

	if (file != READ_ONCE(slot->gmem.file))
		return -EFAULT;
	if (xa_load(&gmem_file_of(file)->bindings, index) != slot)
		return -EIO;

	/* A large mapping needs the block aligned in both index and gfn. */
	order = PUD_ORDER;
	if (index != gfn)
		order = min_t(int, order, __ffs(index ^ gfn));

	ret = mem_provider_get_page(&gi->att, index, &frame, &order, &attrs);
	if (ret)
		return ret;

	/*
	 * KVM decides the guest's memory type itself, so accept RAM only.
	 * -EFAULT, so that the VMM gets a memory fault exit for the access.
	 */
	if (mem_provider_type(attrs) != MEM_PROVIDER_TYPE_RAM)
		return -EFAULT;

	if (attrs & MEM_PROVIDER_ATTR_READONLY) {
		if (!writable)
			return -EPERM;
		*writable = false;
	}

	*pfn = frame;
	if (max_order)
		*max_order = order;
	return 0;
}

/* The protection for a host mapping of a frame with @attrs. */
static pgprot_t kvm_gmem_provider_prot(struct vm_area_struct *vma, u32 attrs)
{
	vm_flags_t flags = vma->vm_flags;

	if (attrs & MEM_PROVIDER_ATTR_READONLY)
		flags &= ~VM_WRITE;
	return vm_get_page_prot(flags);
}

/*
 * Map page @vmf->pgoff of a provider-backed guest_memfd for the host.
 *
 * The invalidate lock is held shared across get_page() and the insert, and
 * a revoke holds it exclusive while it unmaps the range, so a frame is never
 * mapped after the revoke that removes it.  A writable page is mapped
 * writable, and a read-only page without write permission.  With @mkwrite,
 * the PTE is read only and the write must be checked: replace it under the
 * lock, so that a change to read only cannot slip between the check and the
 * upgrade.
 */
static vm_fault_t kvm_gmem_provider_map_host(struct vm_fault *vmf, bool mkwrite)
{
	struct vm_area_struct *vma = vmf->vma;
	struct inode *inode = file_inode(vma->vm_file);
	unsigned long uaddr = vmf->address & PAGE_MASK;
	bool write = vmf->flags & FAULT_FLAG_WRITE;
	unsigned long pfn;
	int order = 0;
	vm_fault_t ret;
	u32 attrs;

	if (((loff_t)vmf->pgoff << PAGE_SHIFT) >= i_size_read(inode))
		return VM_FAULT_SIGBUS;

	filemap_invalidate_lock_shared(inode->i_mapping);
	if (mem_provider_get_page(&GMEM_I(inode)->att, vmf->pgoff, &pfn,
				  &order, &attrs)) {
		ret = VM_FAULT_SIGBUS;
	} else if (mem_provider_type(attrs) != MEM_PROVIDER_TYPE_RAM ||
		   (attrs & MEM_PROVIDER_ATTR_NO_USER_MAP) ||
		   (write && (attrs & MEM_PROVIDER_ATTR_READONLY))) {
		ret = VM_FAULT_SIGBUS;
	} else {
		if (mkwrite)
			zap_special_vma_range(vma, uaddr, PAGE_SIZE);
		ret = vmf_insert_pfn_prot(vma, uaddr, pfn,
					  kvm_gmem_provider_prot(vma, attrs));
	}
	filemap_invalidate_unlock_shared(inode->i_mapping);
	return ret;
}

static vm_fault_t kvm_gmem_provider_fault(struct vm_fault *vmf)
{
	return kvm_gmem_provider_map_host(vmf, false);
}

/* A write to a page that a read fault, or mprotect(), left read only. */
static vm_fault_t kvm_gmem_provider_pfn_mkwrite(struct vm_fault *vmf)
{
	return kvm_gmem_provider_map_host(vmf, true);
}

static const struct vm_operations_struct kvm_gmem_provider_vm_ops = {
	.fault		= kvm_gmem_provider_fault,
	.pfn_mkwrite	= kvm_gmem_provider_pfn_mkwrite,
};

static int kvm_gmem_provider_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct inode *inode = file_inode(file);
	pgoff_t npages = i_size_read(inode) >> PAGE_SHIFT;

	if (!kvm_gmem_supports_mmap(inode))
		return -ENODEV;

	if ((vma->vm_flags & (VM_SHARED | VM_MAYSHARE)) !=
	    (VM_SHARED | VM_MAYSHARE))
		return -EINVAL;

	if (vma->vm_pgoff >= npages || vma_pages(vma) > npages - vma->vm_pgoff)
		return -EINVAL;

	/*
	 * The frames may have no struct page.  They are inserted on fault, so
	 * that a range that is revoked and comes back is reached again.
	 */
	vm_flags_set(vma, VM_PFNMAP | VM_IO | VM_DONTEXPAND | VM_DONTDUMP);
	vma->vm_ops = &kvm_gmem_provider_vm_ops;
	return 0;
}

/*
 * Once the file is closed, a revoke no longer finds it and cannot write back
 * the guest's caches, so write them back on release, while a revoke would
 * still find the file.
 */
static void kvm_gmem_provider_release(struct file *file)
{
	__kvm_gmem_release(file, true);
}

static const struct kvm_gmem_ops kvm_gmem_provider_ops = {
	.bind    = kvm_gmem_native_bind,
	.unbind  = kvm_gmem_native_unbind,
	.get_pfn = kvm_gmem_provider_get_pfn,
	.release = kvm_gmem_provider_release,
	.mmap    = kvm_gmem_provider_mmap,
	/* The provider decides which pages exist: no fallocate(). */
};

static int kvm_gmem_attach_resource(struct inode *inode, int resource_fd)
{
	struct file *file;
	int ret;

	file = fget(resource_fd);
	if (!file)
		return -EBADF;

	/* Memory provider files are the only resource supported so far. */
	if (file->f_op->fop_flags & FOP_MEM_PROVIDER)
		ret = mem_provider_attach(&GMEM_I(inode)->att, file,
					  i_size_read(inode),
					  kvm_gmem_provider_revoke);
	else
		ret = -EOPNOTSUPP;
	fput(file);
	return ret;
}

static int __kvm_gmem_create(struct kvm *kvm, loff_t size, u64 flags,
			     int resource_fd)
{
	static const char *name = "[kvm-gmem]";
	struct gmem_file *f;
	struct inode *inode;
	struct file *file;
	int fd, err;

	fd = get_unused_fd_flags(0);
	if (fd < 0)
		return fd;

	f = kzalloc_obj(*f);
	if (!f) {
		err = -ENOMEM;
		goto err_fd;
	}

	/* __fput() will take care of fops_put(). */
	if (!fops_get(&kvm_gmem_fops)) {
		err = -ENOENT;
		goto err_gmem;
	}

	inode = anon_inode_make_secure_inode(kvm_gmem_mnt->mnt_sb, name, NULL);
	if (IS_ERR(inode)) {
		err = PTR_ERR(inode);
		goto err_fops;
	}

	inode->i_op = &kvm_gmem_iops;
	inode->i_mapping->a_ops = &kvm_gmem_aops;
	inode->i_mode |= S_IFREG;
	inode->i_size = size;
	mapping_set_gfp_mask(inode->i_mapping, GFP_HIGHUSER);
	mapping_set_inaccessible(inode->i_mapping);
	/* Unmovable mappings are supposed to be marked unevictable as well. */
	WARN_ON_ONCE(!mapping_unevictable(inode->i_mapping));

	GMEM_I(inode)->flags = flags;

	if (flags & GUEST_MEMFD_FLAG_USE_RESOURCE) {
		err = kvm_gmem_attach_resource(inode, resource_fd);
		if (err)
			goto err_inode;
	}

	file = alloc_file_pseudo(inode, kvm_gmem_mnt, name, O_RDWR, &kvm_gmem_fops);
	if (IS_ERR(file)) {
		err = PTR_ERR(file);
		goto err_inode;
	}

	file->f_flags |= O_LARGEFILE;
	file->private_data = &f->backing;
	if (flags & GUEST_MEMFD_FLAG_USE_RESOURCE)
		f->backing.ops = &kvm_gmem_provider_ops;
	else
		f->backing.ops = &kvm_gmem_native_ops;

	kvm_get_kvm(kvm);
	f->kvm = kvm;
	xa_init(&f->bindings);
	/* A provider can revoke, and walk the list, as soon as it is attached. */
	filemap_invalidate_lock(inode->i_mapping);
	list_add(&f->entry, &GMEM_I(inode)->gmem_file_list);
	filemap_invalidate_unlock(inode->i_mapping);

	fd_install(fd, file);
	return fd;

err_inode:
	iput(inode);
err_fops:
	fops_put(&kvm_gmem_fops);
err_gmem:
	kfree(f);
err_fd:
	put_unused_fd(fd);
	return err;
}

int kvm_gmem_create(struct kvm *kvm, struct kvm_create_guest_memfd *args)
{
	loff_t size = args->size;
	u64 flags = args->flags;

	if (flags & ~kvm_gmem_get_supported_flags(kvm))
		return -EINVAL;

	if (size <= 0 || !PAGE_ALIGNED(size))
		return -EINVAL;

	if (args->pad ||
	    (!(flags & GUEST_MEMFD_FLAG_USE_RESOURCE) && args->resource_fd))
		return -EINVAL;

	/*
	 * Without MMAP the memslot is not gmem-only, and a VM without private
	 * memory would fault through the slot's userspace address instead of
	 * the provider.
	 */
	if ((flags & GUEST_MEMFD_FLAG_USE_RESOURCE) &&
	    !(flags & GUEST_MEMFD_FLAG_MMAP))
		return -EINVAL;

	return __kvm_gmem_create(kvm, size, flags, args->resource_fd);
}

static const struct kvm_gmem_ops *kvm_gmem_get_ops(struct file *file)
{
	if (!is_kvm_gmem_file(file))
		return NULL;
	return ((struct kvm_gmem_backing *)file->private_data)->ops;
}

static int kvm_gmem_native_bind(struct file *file, struct kvm *kvm,
				struct kvm_memory_slot *slot, loff_t offset)
{
	uoff_t size = slot->npages << PAGE_SHIFT;
	struct gmem_file *f = gmem_file_of(file);
	struct inode *inode = file_inode(file);
	unsigned long start, end;
	int r = -EINVAL;

	if (f->kvm != kvm)
		return -EINVAL;

	if (offset < 0 || !PAGE_ALIGNED(offset) || offset + size > i_size_read(inode))
		return -EINVAL;

	filemap_invalidate_lock(inode->i_mapping);

	start = offset >> PAGE_SHIFT;
	end = start + slot->npages;

	if (!xa_empty(&f->bindings) &&
	    xa_find(&f->bindings, &start, end - 1, XA_PRESENT)) {
		r = -EEXIST;
		goto out;
	}

	/*
	 * memslots of flag KVM_MEM_GUEST_MEMFD are immutable, so bind must
	 * occur on a new memslot.  Because the memslot is not visible yet,
	 * kvm_gmem_get_pfn() is guaranteed to see the file.
	 */
	WRITE_ONCE(slot->gmem.file, file);
	slot->gmem.pgoff = start;
	if (kvm_gmem_supports_mmap(inode))
		slot->flags |= KVM_MEMSLOT_GMEM_ONLY;

	xa_store_range(&f->bindings, start, end - 1, slot, GFP_KERNEL);
	r = 0;
out:
	filemap_invalidate_unlock(inode->i_mapping);
	return r;
}

int kvm_gmem_bind(struct kvm *kvm, struct kvm_memory_slot *slot,
		  unsigned int fd, uoff_t offset)
{
	const struct kvm_gmem_ops *ops;
	struct file *file;
	int r;

	BUILD_BUG_ON(sizeof(gpa_t) != sizeof(offset));
	BUILD_BUG_ON(sizeof(gfn_t) != sizeof(slot->gmem.pgoff));

	file = fget(fd);
	if (!file)
		return -EBADF;

	ops = kvm_gmem_get_ops(file);
	if (!ops || !ops->bind || !ops->get_pfn) {
		r = -EINVAL;
		goto out;
	}

	if (!PAGE_ALIGNED(offset)) {
		r = -EINVAL;
		goto out;
	}

	/*
	 * On success .bind() associates the fd with @kvm and (if the
	 * implementation needs it) records the reference that makes the fd
	 * pin the VM.  A .bind() that returns success is trusted to have
	 * done so; there is no separate ownership check here.
	 */
	r = ops->bind(file, kvm, slot, offset);
out:
	/*
	 * Drop the reference to the file even on success.  The file pins
	 * KVM, not the other way 'round: it is the implementation's job to
	 * invalidate its bindings if the fd is closed before the memslots
	 * are destroyed.
	 */
	fput(file);
	return r;
}

static void __kvm_gmem_unbind(struct kvm_memory_slot *slot, struct gmem_file *f)
{
	unsigned long start = slot->gmem.pgoff;
	unsigned long end = start + slot->npages;

	xa_store_range(&f->bindings, start, end - 1, NULL, GFP_KERNEL);

	/*
	 * synchronize_srcu(&kvm->srcu) ensured that kvm_gmem_get_pfn()
	 * cannot see this memslot.
	 */
	WRITE_ONCE(slot->gmem.file, NULL);
}

static void kvm_gmem_native_unbind(struct file *slot_file, struct kvm *kvm,
				   struct kvm_memory_slot *slot)
{
	CLASS(gmem_get_file, file)(slot);

	/*
	 * If the file is _being_ closed, then the bindings need to be removed
	 * as kvm_gmem_release() might not run until after the memslot is
	 * freed.  Note, modifying the bindings is safe even though the file
	 * is dying as kvm_gmem_release() nullifies slot->gmem.file under
	 * slots_lock, and only puts its reference to KVM after destroying all
	 * bindings.  I.e. reaching this point means kvm_gmem_release() hasn't
	 * yet destroyed the bindings or freed the gmem_file, and can't do so
	 * until the caller drops slots_lock.
	 *
	 * A memory provider can still revoke, and walk the bindings, until
	 * the inode is evicted, so take the invalidate lock in this case too.
	 */
	if (!file) {
		filemap_invalidate_lock(slot_file->f_mapping);
		__kvm_gmem_unbind(slot, gmem_file_of(slot_file));
		filemap_invalidate_unlock(slot_file->f_mapping);
		return;
	}

	filemap_invalidate_lock(file->f_mapping);
	__kvm_gmem_unbind(slot, gmem_file_of(file));
	filemap_invalidate_unlock(file->f_mapping);
}

void kvm_gmem_unbind(struct kvm *kvm, struct kvm_memory_slot *slot)
{
	const struct kvm_gmem_ops *ops;
	struct file *file;

	/*
	 * Nothing to do if the underlying file was _already_ closed, as
	 * kvm_gmem_release() invalidates and nullifies all bindings.
	 */
	file = READ_ONCE(slot->gmem.file);
	if (!file)
		return;

	ops = kvm_gmem_get_ops(file);
	if (ops && ops->unbind)
		ops->unbind(file, kvm, slot);

	/*
	 * .unbind() may clear slot->gmem.file itself (as the built-in gmem
	 * ops do, under filemap_invalidate_lock, to serialise against
	 * release/invalidate); catch the ones that don't.
	 */
	if (READ_ONCE(slot->gmem.file))
		WRITE_ONCE(slot->gmem.file, NULL);
}

/* Returns a locked folio on success.  */
static struct folio *__kvm_gmem_get_pfn(struct file *file,
					struct kvm_memory_slot *slot,
					pgoff_t index, kvm_pfn_t *pfn,
					int *max_order)
{
	struct file *slot_file = READ_ONCE(slot->gmem.file);
	struct gmem_file *f = gmem_file_of(file);
	struct folio *folio;

	if (file != slot_file) {
		WARN_ON_ONCE(slot_file);
		return ERR_PTR(-EFAULT);
	}

	if (xa_load(&f->bindings, index) != slot) {
		WARN_ON_ONCE(xa_load(&f->bindings, index));
		return ERR_PTR(-EIO);
	}

	folio = kvm_gmem_get_folio(file_inode(file), index);
	if (IS_ERR(folio))
		return folio;

	if (folio_test_hwpoison(folio)) {
		folio_unlock(folio);
		folio_put(folio);
		return ERR_PTR(-EHWPOISON);
	}

	*pfn = folio_file_pfn(folio, index);
	if (max_order)
		*max_order = 0;

	return folio;
}

static int kvm_gmem_native_get_pfn(struct file *file, struct kvm *kvm,
				   struct kvm_memory_slot *slot, gfn_t gfn,
				   kvm_pfn_t *pfn, struct page **page,
				   int *max_order, bool *writable)
{
	pgoff_t index = kvm_gmem_get_index(slot, gfn);
	struct folio *folio;
	int r;

	folio = __kvm_gmem_get_pfn(file, slot, index, pfn, max_order);
	if (IS_ERR(folio))
		return PTR_ERR(folio);

	if (!folio_test_uptodate(folio)) {
		clear_highpage(folio_page(folio, 0));
		folio_mark_uptodate(folio);
	}

	r = kvm_gmem_prepare_folio(kvm, slot, gfn, folio);
	folio_unlock(folio);

	if (!r)
		*page = folio_file_page(folio, index);
	else
		folio_put(folio);

	return r;
}

int kvm_gmem_get_pfn(struct kvm *kvm, struct kvm_memory_slot *slot,
		     gfn_t gfn, kvm_pfn_t *pfn, struct page **page,
		     int *max_order, bool *writable)
{
	const struct kvm_gmem_ops *ops;

	CLASS(gmem_get_file, file)(slot);
	if (!file)
		return -EFAULT;

	ops = kvm_gmem_get_ops(file);
	if (!ops || !ops->get_pfn)
		return -EFAULT;

	*page = NULL;
	if (writable)
		*writable = true;
	return ops->get_pfn(file, kvm, slot, gfn, pfn, page, max_order,
			    writable);
}
EXPORT_SYMBOL_FOR_KVM_INTERNAL(kvm_gmem_get_pfn);

#ifdef CONFIG_HAVE_KVM_ARCH_GMEM_POPULATE

static long __kvm_gmem_populate(struct kvm *kvm, struct kvm_memory_slot *slot,
				struct file *file, gfn_t gfn, struct page *src_page,
				kvm_gmem_populate_cb post_populate, void *opaque)
{
	pgoff_t index = kvm_gmem_get_index(slot, gfn);
	struct folio *folio;
	kvm_pfn_t pfn;
	int ret;

	filemap_invalidate_lock(file->f_mapping);

	folio = __kvm_gmem_get_pfn(file, slot, index, &pfn, NULL);
	if (IS_ERR(folio)) {
		ret = PTR_ERR(folio);
		goto out_unlock;
	}

	folio_unlock(folio);

	if (!kvm_range_has_memory_attributes(kvm, gfn, gfn + 1,
					     KVM_MEMORY_ATTRIBUTE_PRIVATE,
					     KVM_MEMORY_ATTRIBUTE_PRIVATE)) {
		ret = -EINVAL;
		goto out_put_folio;
	}

	ret = post_populate(kvm, gfn, pfn, src_page, opaque);
	if (!ret)
		folio_mark_uptodate(folio);

out_put_folio:
	folio_put(folio);
out_unlock:
	filemap_invalidate_unlock(file->f_mapping);
	return ret;
}

static int kvm_gmem_populate_one(const struct kvm_gmem_ops *ops,
				      struct file *file, struct kvm *kvm,
				      struct kvm_memory_slot *slot, gfn_t gfn,
				      struct page *src_page,
				      kvm_gmem_populate_cb post_populate,
				      void *opaque)
{
	struct page *ignored_page = NULL;
	bool writable = true;
	kvm_pfn_t pfn;
	int ret;

	/*
	 * Resolve the PFN via the ops.  A populate() op may also copy
	 * @src_page into the backing before the arch post_populate() step
	 * (e.g. SNP LAUNCH_UPDATE); otherwise fall back to get_pfn().
	 */
	if (ops->populate)
		ret = ops->populate(file, kvm, slot, gfn, &pfn,
				    src_page, 0);
	else
		ret = ops->get_pfn(file, kvm, slot, gfn, &pfn,
				   &ignored_page, NULL, &writable);
	if (ret)
		return ret;

	/* post_populate() writes the page, so it cannot be read-only. */
	if (!writable) {
		if (ignored_page)
			put_page(ignored_page);
		return -EPERM;
	}

	ret = post_populate(kvm, gfn, pfn, src_page, opaque);

	/*
	 * Populate does not consume a refcount on the destination page.
	 * Drop @page (if any) AFTER post_populate() so the PFN cannot be
	 * freed and reallocated behind an arch hook (e.g. RMPUPDATE) that
	 * is still operating on it.
	 */
	if (ignored_page)
		put_page(ignored_page);

	return ret;
}

long kvm_gmem_populate(struct kvm *kvm, gfn_t start_gfn, void __user *src,
		       long npages, bool may_writeback_src,
		       kvm_gmem_populate_cb post_populate, void *opaque)
{
	struct kvm_memory_slot *slot;
	const struct kvm_gmem_ops *ops;
	int ret = 0;
	long i;

	lockdep_assert_held(&kvm->slots_lock);

	if (WARN_ON_ONCE(npages <= 0))
		return -EINVAL;

	if (WARN_ON_ONCE(!PAGE_ALIGNED(src)))
		return -EINVAL;

	slot = gfn_to_memslot(kvm, start_gfn);
	if (!kvm_slot_has_gmem(slot))
		return -EINVAL;

	CLASS(gmem_get_file, file)(slot);
	if (!file)
		return -EFAULT;

	ops = kvm_gmem_get_ops(file);

	npages = min_t(ulong, slot->npages - (start_gfn - slot->base_gfn), npages);
	for (i = 0; i < npages; i++) {
		struct page *src_page = NULL;

		if (signal_pending(current)) {
			ret = -EINTR;
			break;
		}

		if (src) {
			unsigned long uaddr = (unsigned long)src + i * PAGE_SIZE;
			unsigned int flags = may_writeback_src ? FOLL_WRITE : 0;

			ret = get_user_pages_fast(uaddr, 1, flags, &src_page);
			if (ret < 0)
				break;
			if (ret != 1) {
				ret = -ENOMEM;
				break;
			}
		}

		if (ops && (ops->populate || ops->get_pfn != kvm_gmem_native_get_pfn))
			ret = kvm_gmem_populate_one(ops, file, kvm, slot,
						    start_gfn + i, src_page,
						    post_populate, opaque);
		else
			ret = __kvm_gmem_populate(kvm, slot, file, start_gfn + i,
						  src_page, post_populate, opaque);

		if (src_page)
			put_page(src_page);

		if (ret)
			break;
	}

	return ret && !i ? ret : i;
}
EXPORT_SYMBOL_FOR_KVM_INTERNAL(kvm_gmem_populate);
#endif

static struct kmem_cache *kvm_gmem_inode_cachep;

static void kvm_gmem_init_inode_once(void *__gi)
{
	struct gmem_inode *gi = __gi;

	/*
	 * Note!  Don't initialize the inode with anything specific to the
	 * guest_memfd instance, or that might be specific to how the inode is
	 * used (from the VFS-layer's perspective).  This hook is called only
	 * during the initial slab allocation, i.e. only fields/state that are
	 * idempotent across _all_ use of the inode _object_ can be initialized
	 * at this time!
	 */
	inode_init_once(&gi->vfs_inode);
}

static struct inode *kvm_gmem_alloc_inode(struct super_block *sb)
{
	struct gmem_inode *gi;

	gi = alloc_inode_sb(sb, kvm_gmem_inode_cachep, GFP_KERNEL);
	if (!gi)
		return NULL;

	mpol_shared_policy_init(&gi->policy, NULL);

	gi->flags = 0;
	gi->att.ops = NULL;
	INIT_LIST_HEAD(&gi->gmem_file_list);
	return &gi->vfs_inode;
}

static void kvm_gmem_destroy_inode(struct inode *inode)
{
	mpol_free_shared_policy(&GMEM_I(inode)->policy);
}

static void kvm_gmem_free_inode(struct inode *inode)
{
	kmem_cache_free(kvm_gmem_inode_cachep, GMEM_I(inode));
}

static void kvm_gmem_evict_inode(struct inode *inode)
{
	/* Every file is closed, so nothing maps the provider's frames. */
	mem_provider_detach(&GMEM_I(inode)->att);
	truncate_inode_pages_final(&inode->i_data);
	clear_inode(inode);
}

static const struct super_operations kvm_gmem_super_operations = {
	.statfs		= simple_statfs,
	.alloc_inode	= kvm_gmem_alloc_inode,
	.destroy_inode	= kvm_gmem_destroy_inode,
	.evict_inode	= kvm_gmem_evict_inode,
	.free_inode	= kvm_gmem_free_inode,
};

static int kvm_gmem_init_fs_context(struct fs_context *fc)
{
	struct pseudo_fs_context *ctx;

	if (!init_pseudo(fc, GUEST_MEMFD_MAGIC))
		return -ENOMEM;

	ctx = fc->fs_private;
	ctx->ops = &kvm_gmem_super_operations;

	return 0;
}

static struct file_system_type kvm_gmem_fs = {
	.name		 = "guest_memfd",
	.init_fs_context = kvm_gmem_init_fs_context,
	.kill_sb	 = kill_anon_super,
};

static int kvm_gmem_init_mount(void)
{
	kvm_gmem_mnt = kern_mount(&kvm_gmem_fs);

	if (IS_ERR(kvm_gmem_mnt))
		return PTR_ERR(kvm_gmem_mnt);

	kvm_gmem_mnt->mnt_flags |= MNT_NOEXEC;
	return 0;
}

int kvm_gmem_init(struct module *module)
{
	struct kmem_cache_args args = {
		.align = 0,
		.ctor = kvm_gmem_init_inode_once,
	};
	int ret;

	kvm_gmem_fops.owner = module;
	kvm_gmem_inode_cachep = kmem_cache_create("kvm_gmem_inode_cache",
						  sizeof(struct gmem_inode),
						  &args, SLAB_ACCOUNT);
	if (!kvm_gmem_inode_cachep)
		return -ENOMEM;

	ret = kvm_gmem_init_mount();
	if (ret) {
		kmem_cache_destroy(kvm_gmem_inode_cachep);
		return ret;
	}
	return 0;
}

void kvm_gmem_exit(void)
{
	kern_unmount(kvm_gmem_mnt);
	kvm_gmem_mnt = NULL;
	rcu_barrier();
	kmem_cache_destroy(kvm_gmem_inode_cachep);
}
