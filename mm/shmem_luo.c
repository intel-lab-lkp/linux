// SPDX-License-Identifier: GPL-2.0

/*
 * Copyright (c) 2025, Google LLC.
 * Pasha Tatashin <pasha.tatashin@soleen.com>
 *
 * Copyright (C) 2025 Amazon.com Inc. or its affiliates.
 * Pratyush Yadav <ptyadav@amazon.de>
 */

/**
 * DOC: Memfd and Tmpfs Preservation via LUO
 *
 * Overview
 * ========
 *
 * Memory file descriptors (memfd) and tmpfs files can be preserved over a kexec
 * using the Live Update Orchestrator (LUO) file preservation. This allows
 * userspace to transfer its memory contents to the next kernel after a kexec.
 *
 * In this document, "memfd" means a memfd created without ``MFD_HUGETLB``, i.e.
 * a shmem file on the kernel's internal shmem mount, and "tmpfs file" means a
 * file on any other tmpfs mount. Memfds created with ``MFD_HUGETLB`` and other
 * files on hugetlbfs are not shmem files, and this file handler doesn't
 * preserve them. Preserving them fails with ``-ENOENT``.
 *
 * The preservation is not intended to be transparent. Only select properties of
 * the file are preserved. All others are reset to default. The preserved
 * properties are described below.
 *
 * Preserving a file requires it to be opened for reading and the caller to have
 * permission to write to it, but it doesn't need to be opened for writing. The
 * owner of a file that is immutable or on a read-only superblock may also
 * preserve it. Append-only files can't be preserved.
 *
 * While a file is preserved, its size can't change and no holes can be punched
 * into it: Truncating the file, ``fallocate()`` and writes past the end of the
 * file fail with ``-EPERM``. This applies to all users of the file.
 *
 * .. note::
 *    The serialization format is not stabilized yet, so the preserved
 *    properties of a memfd or tmpfs file are also not stable and are subject
 *    to backwards incompatible changes.
 *
 * Preserved Properties
 * ====================
 *
 * The following properties of the file are preserved across kexec:
 *
 * File Contents
 *   All data stored in the file is preserved.
 *
 * File Size
 *   The size of the file is preserved. Holes in the file are filled by
 *   allocating pages for them during preservation.
 *
 * File Position
 *   The current file position of a memfd is preserved, allowing applications to
 *   continue reading/writing from their last position. The position of a tmpfs
 *   file is not restored, since it is retrieved into a file that userspace
 *   opened, as described in "Retrieving Tmpfs Files" below.
 *
 * File Status Flags
 *   memfds are always opened with ``O_RDWR`` and ``O_LARGEFILE``. This property
 *   is maintained. The file status flags of tmpfs files are not preserved.
 *   They are those of the file that userspace retrieves them into.
 *
 * Seals
 *   The seals of a memfd are preserved and re-applied on restore.
 *   Only seals known to this LUO version (see ``SHMEM_LUO_ALL_SEALS``) may
 *   be present; preservation fails with ``-EOPNOTSUPP`` otherwise. Files on
 *   tmpfs mounts always have exactly ``F_SEAL_SEAL``.
 *
 * Non-Preserved Properties
 * ========================
 *
 * All properties which are not preserved must be assumed to be reset to
 * default. This section describes some of those properties which may be more of
 * note.
 *
 * ``FD_CLOEXEC`` flag
 *   A memfd can be created with the ``MFD_CLOEXEC`` flag that sets the
 *   ``FD_CLOEXEC`` on the file. This flag is not preserved and must be set
 *   again after restore via ``fcntl()``.
 *
 * Inode Attributes
 *   The name, path, owner, mode, timestamps and extended attributes of the
 *   file are not preserved.
 *
 * Retrieving Tmpfs Files
 * ======================
 *
 * A tmpfs file is retrieved into an empty file that userspace creates on a
 * tmpfs mount of its choice, and passes in ``struct
 * liveupdate_shmem_retrieve_arg`` to ``LIVEUPDATE_SESSION_RETRIEVE_FD`` (see
 * its documentation). The kernel only restores the contents and size of the
 * preserved file. Userspace decides everything else about the file, e.g. its
 * path, owner and mode. The blocks of the file are charged to that mount, so
 * its size limit and quotas apply.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/bits.h>
#include <linux/err.h>
#include <linux/fcntl.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/fsnotify.h>
#include <linux/io.h>
#include <linux/kexec_handover.h>
#include <linux/kho/abi/shmem.h>
#include <linux/liveupdate.h>
#include <linux/shmem_fs.h>
#include <linux/vmalloc.h>
#include <linux/memfd.h>
#include <uapi/linux/memfd.h>

#include "internal.h"

static int shmem_luo_preserve_folios(struct file *file,
				     struct kho_vmalloc *kho_vmalloc,
				     struct shmem_luo_folio_ser **out_folios_ser,
				     u64 *nr_foliosp)
{
	struct inode *inode = file_inode(file);
	struct shmem_luo_folio_ser *folios_ser;
	unsigned int max_folios;
	long i, size, nr_pinned;
	struct folio **folios;
	int err = -EINVAL;
	pgoff_t offset;
	u64 nr_folios;

	size = i_size_read(inode);
	/*
	 * If the file has zero size, then the folios and nr_folios properties
	 * are not set.
	 */
	if (!size) {
		*nr_foliosp = 0;
		*out_folios_ser = NULL;
		return 0;
	}

	/*
	 * Guess the number of folios based on inode size. Real number might end
	 * up being smaller if there are higher order folios.
	 */
	max_folios = PAGE_ALIGN(size) / PAGE_SIZE;
	folios = kvmalloc_objs(*folios, max_folios);
	if (!folios)
		return -ENOMEM;

	/*
	 * Pin the folios so they don't move around behind our back. This also
	 * ensures none of the folios are in CMA -- which ensures they don't
	 * fall in KHO bootmem. It also moves swapped out folios back to memory.
	 *
	 * A side effect of doing this is that it allocates a folio for all
	 * indices in the file. This might waste memory on sparse memfds. If
	 * that is really a problem in the future, we can have a
	 * memfd_pin_folios() variant that does not allocate a page on empty
	 * slots.
	 */
	nr_pinned = memfd_pin_folios(file, 0, size - 1, folios, max_folios,
				     &offset);
	if (nr_pinned < 0) {
		err = nr_pinned;
		pr_err("failed to pin folios: %d\n", err);
		goto err_free_folios;
	}
	nr_folios = nr_pinned;

	folios_ser = vcalloc(nr_folios, sizeof(*folios_ser));
	if (!folios_ser) {
		err = -ENOMEM;
		goto err_unpin;
	}

	for (i = 0; i < nr_folios; i++) {
		struct shmem_luo_folio_ser *pfolio = &folios_ser[i];
		struct folio *folio = folios[i];

		err = kho_preserve_folio(folio);
		if (err)
			goto err_unpreserve;

		folio_lock(folio);

		/*
		 * A dirty folio is one which has been written to. A clean folio
		 * is its opposite. Since a clean folio does not carry user
		 * data, it can be freed by page reclaim under memory pressure.
		 *
		 * Saving the dirty flag at prepare() time doesn't work since it
		 * can change later. Saving it at freeze() also won't work
		 * because the dirty bit is normally synced at unmap and there
		 * might still be a mapping of the file at freeze().
		 *
		 * To see why this is a problem, say a folio is clean at
		 * preserve, but gets dirtied later. The pfolio flags will mark
		 * it as clean. After retrieve, the next kernel might try to
		 * reclaim this folio under memory pressure, losing user data.
		 *
		 * Unconditionally mark it dirty to avoid this problem. This
		 * comes at the cost of making clean folios un-reclaimable after
		 * live update.
		 */
		folio_mark_dirty(folio);

		/*
		 * If the folio is not uptodate, it was fallocated but never
		 * used. Saving this flag at prepare() doesn't work since it
		 * might change later when someone uses the folio.
		 *
		 * Since we have taken the performance penalty of allocating,
		 * zeroing, and pinning all the folios in the holes, take a bit
		 * more and zero all non-uptodate folios too.
		 *
		 * NOTE: For someone looking to improve preserve performance,
		 * this is a good place to look.
		 */
		if (!folio_test_uptodate(folio)) {
			folio_zero_range(folio, 0, folio_size(folio));
			flush_dcache_folio(folio);
			folio_mark_uptodate(folio);
		}

		folio_unlock(folio);

		pfolio->pfn = folio_pfn(folio);
		pfolio->flags = SHMEM_LUO_FOLIO_DIRTY | SHMEM_LUO_FOLIO_UPTODATE;
		pfolio->index = folio->index;
	}

	err = kho_preserve_vmalloc(folios_ser, kho_vmalloc);
	if (err)
		goto err_unpreserve;

	kvfree(folios);
	*nr_foliosp = nr_folios;
	*out_folios_ser = folios_ser;

	/*
	 * Note: folios_ser is purposely not freed here. It is preserved
	 * memory (via KHO). In the 'unpreserve' path, we use the vmap pointer
	 * that is passed via private_data.
	 */
	return 0;

err_unpreserve:
	for (i = i - 1; i >= 0; i--)
		kho_unpreserve_folio(folios[i]);
	vfree(folios_ser);
err_unpin:
	unpin_folios(folios, nr_folios);
err_free_folios:
	kvfree(folios);

	return err;
}

static void shmem_luo_unpreserve_folios(struct kho_vmalloc *kho_vmalloc,
					struct shmem_luo_folio_ser *folios_ser,
					u64 nr_folios)
{
	long i;

	if (!nr_folios)
		return;

	kho_unpreserve_vmalloc(kho_vmalloc);

	for (i = 0; i < nr_folios; i++) {
		const struct shmem_luo_folio_ser *pfolio = &folios_ser[i];
		struct folio *folio;

		if (!pfolio->pfn)
			continue;

		folio = pfn_folio(pfolio->pfn);

		kho_unpreserve_folio(folio);
		unpin_folio(folio);
	}

	vfree(folios_ser);
}

/*
 * Preserving a file freezes its size for all of its users, and the retrieved
 * file can be read. So require a file opened for reading, and permission to
 * write to the file or ownership of a file whose size can't change anyway.
 * Reject append-only files, since freezing their size would stop all writes.
 */
static int shmem_luo_may_preserve(struct file *file)
{
	const struct mnt_idmap *idmap = file_mnt_idmap(file);
	struct inode *inode = file_inode(file);

	if (!(file->f_mode & FMODE_READ))
		return -EBADF;

	if (IS_APPEND(inode))
		return -EPERM;

	if ((sb_rdonly(inode->i_sb) || IS_IMMUTABLE(inode)) &&
	    inode_owner_or_capable(idmap, inode))
		return 0;

	return inode_permission(idmap, inode, MAY_WRITE);
}

static int shmem_luo_preserve(struct liveupdate_file_op_args *args)
{
	struct inode *inode = file_inode(args->file);
	struct shmem_luo_folio_ser *folios_ser;
	struct shmem_luo_ser *ser;
	u64 nr_folios, inode_size;
	int err = 0, seals;

	inode_lock(inode);

	err = shmem_luo_may_preserve(args->file);
	if (err)
		goto err_unlock_inode;

	shmem_freeze(inode, true);

	/* Allocate the main serialization structure in preserved memory */
	ser = kho_alloc_preserve(sizeof(*ser));
	if (IS_ERR(ser)) {
		err = PTR_ERR(ser);
		goto err_unlock;
	}

	seals = memfd_get_seals(args->file);
	if (seals < 0) {
		err = seals;
		goto err_free_ser;
	}

	/* Make sure the file only has the seals supported by this version. */
	if (seals & ~SHMEM_LUO_ALL_SEALS) {
		err = -EOPNOTSUPP;
		goto err_free_ser;
	}

	ser->pos = args->file->f_pos;
	inode_size = i_size_read(inode);

	/*
	 * memfd_pin_folios() caps at UINT_MAX folios; refuse larger
	 * files to avoid silently preserving only a prefix.
	 */
	if (DIV_ROUND_UP_ULL(inode_size, PAGE_SIZE) > UINT_MAX) {
		err = -EFBIG;
		goto err_free_ser;
	}

	ser->size = inode_size;
	ser->seals = seals;
	if (!shmem_inode_internal(inode))
		ser->flags |= SHMEM_LUO_FLAG_TMPFS;

	err = shmem_luo_preserve_folios(args->file, &ser->folios,
					&folios_ser, &nr_folios);
	if (err)
		goto err_free_ser;

	ser->nr_folios = nr_folios;
	inode_unlock(inode);

	args->private_data = folios_ser;
	args->serialized_data = virt_to_phys(ser);

	return 0;

err_free_ser:
	kho_unpreserve_free(ser);
err_unlock:
	shmem_freeze(inode, false);
err_unlock_inode:
	inode_unlock(inode);
	return err;
}

static int shmem_luo_freeze(struct liveupdate_file_op_args *args)
{
	struct shmem_luo_ser *ser;

	if (WARN_ON_ONCE(!args->serialized_data))
		return -EINVAL;

	ser = phys_to_virt(args->serialized_data);

	/*
	 * The pos might have changed since prepare. Everything else stays the
	 * same.
	 */
	ser->pos = args->file->f_pos;

	return 0;
}

static void shmem_luo_unpreserve(struct liveupdate_file_op_args *args)
{
	struct inode *inode = file_inode(args->file);
	struct shmem_luo_ser *ser;

	if (WARN_ON_ONCE(!args->serialized_data))
		return;

	inode_lock(inode);
	shmem_freeze(inode, false);

	ser = phys_to_virt(args->serialized_data);

	shmem_luo_unpreserve_folios(&ser->folios, args->private_data,
				    ser->nr_folios);

	kho_unpreserve_free(ser);
	inode_unlock(inode);
}

static void shmem_luo_discard_folios(const struct shmem_luo_folio_ser *folios_ser,
				     u64 nr_folios)
{
	u64 i;

	for (i = 0; i < nr_folios; i++) {
		const struct shmem_luo_folio_ser *pfolio = &folios_ser[i];
		struct folio *folio;
		phys_addr_t phys;

		if (!pfolio->pfn)
			continue;

		phys = PFN_PHYS(pfolio->pfn);
		folio = kho_restore_folio(phys);
		if (!folio) {
			pr_warn_ratelimited("Unable to restore folio at physical address: %llx\n",
					    phys);
			continue;
		}

		folio_put(folio);
	}
}

static void shmem_luo_finish(struct liveupdate_file_op_args *args)
{
	struct shmem_luo_folio_ser *folios_ser;
	struct shmem_luo_ser *ser;

	/*
	 * If retrieve was successful, nothing to do. If it failed, retrieve()
	 * already cleaned up everything it could. So nothing to do there
	 * either. Only need to clean up when retrieve was not called.
	 */
	if (args->retrieve_status)
		return;

	ser = phys_to_virt(args->serialized_data);
	if (!ser)
		return;

	if (ser->nr_folios) {
		folios_ser = kho_restore_vmalloc(&ser->folios);
		if (!folios_ser)
			goto out;

		shmem_luo_discard_folios(folios_ser, ser->nr_folios);
		vfree(folios_ser);
	}

out:
	kho_restore_free(ser);
}

static int shmem_luo_retrieve_folios(struct file *file,
				     struct shmem_luo_folio_ser *folios_ser,
				     u64 nr_folios)
{
	struct inode *inode = file_inode(file);
	struct address_space *mapping = inode->i_mapping;
	struct folio *folio;
	long npages, nr_added_pages = 0;
	int err = -EIO;
	long i;

	for (i = 0; i < nr_folios; i++) {
		const struct shmem_luo_folio_ser *pfolio = &folios_ser[i];
		phys_addr_t phys;
		u64 index;
		int flags;

		if (!pfolio->pfn)
			continue;

		phys = PFN_PHYS(pfolio->pfn);
		folio = kho_restore_folio(phys);
		if (!folio) {
			pr_err("Unable to restore folio at physical address: %llx\n",
			       phys);
			err = -EIO;
			goto put_folios;
		}
		index = pfolio->index;
		flags = pfolio->flags;

		/* Set up the folio for insertion. */
		__folio_set_locked(folio);
		__folio_set_swapbacked(folio);

		err = mem_cgroup_charge(folio, NULL, mapping_gfp_mask(mapping));
		if (err) {
			pr_err("shmem: failed to charge folio index %ld: %d\n",
			       i, err);
			goto unlock_folio;
		}

		err = shmem_add_to_page_cache(folio, mapping, index, NULL,
					      mapping_gfp_mask(mapping));
		if (err) {
			pr_err("shmem: failed to add to page cache folio index %ld: %d\n",
			       i, err);
			goto unlock_folio;
		}

		if (flags & SHMEM_LUO_FOLIO_UPTODATE)
			folio_mark_uptodate(folio);
		if (flags & SHMEM_LUO_FOLIO_DIRTY)
			folio_mark_dirty(folio);

		npages = folio_nr_pages(folio);
		err = shmem_inode_acct_blocks(inode, npages);
		if (err) {
			pr_err("shmem: failed to account folio index %ld(%ld pages): %d\n",
			       i, npages, err);
			goto remove_from_cache;
		}

		nr_added_pages += npages;
		folio_add_lru(folio);
		folio_unlock(folio);
		folio_put(folio);
	}

	shmem_recalc_inode(inode, nr_added_pages, 0);

	return 0;

remove_from_cache:
	filemap_remove_folio(folio);
unlock_folio:
	folio_unlock(folio);
	folio_put(folio);
put_folios:
	/*
	 * Note: don't free the folios already added to the file. They will be
	 * freed when the file is freed. Free the ones not added yet here.
	 */
	for (long j = i + 1; j < nr_folios; j++) {
		const struct shmem_luo_folio_ser *pfolio = &folios_ser[j];
		phys_addr_t phys;

		if (!pfolio->pfn)
			continue;

		phys = PFN_PHYS(pfolio->pfn);
		folio = kho_restore_folio(phys);
		if (folio)
			folio_put(folio);
	}

	shmem_recalc_inode(inode, nr_added_pages, 0);

	return err;
}

/*
 * Restore a preserved tmpfs file into the file that userspace passed in the
 * retrieve argument.
 */
static int shmem_luo_retrieve_into(struct liveupdate_file_op_args *args,
				   struct shmem_luo_ser *ser)
{
	const struct liveupdate_shmem_retrieve_arg *arg = args->arg;
	struct shmem_luo_folio_ser *folios_ser;
	struct shmem_inode_info *info;
	pgoff_t fallocend;
	struct inode *inode;
	struct file *file;
	int err;

	if (!arg)
		return -EINVAL;

	CLASS(fd, target)(arg->fd);
	if (fd_empty(target))
		return -EBADF;

	file = fd_file(target);
	inode = file_inode(file);
	info = SHMEM_I(inode);

	/* Like the preserved file, the file must be on a tmpfs mount. */
	if (!shmem_file(file) || shmem_inode_internal(inode))
		return -EINVAL;

	if (!(file->f_mode & FMODE_WRITE))
		return -EBADF;

	/* Fill the file like a write, which also takes these locks. */
	file_start_write(file);
	inode_lock(inode);

	err = -EPERM;
	if (IS_IMMUTABLE(inode))
		goto unlock;

	err = -EINVAL;
	if (i_size_read(inode) || !mapping_empty(inode->i_mapping))
		goto unlock;

	err = liveupdate_claim_file(args, file);
	if (err)
		goto unlock;

	err = file_modified(file);
	if (err)
		goto unclaim;

	/* The preserved state is consumed from here on. */
	args->retryable = false;

	fallocend = info->fallocend;
	if (ser->nr_folios) {
		folios_ser = kho_restore_vmalloc(&ser->folios);
		if (!folios_ser) {
			err = -EINVAL;
			goto free_ser;
		}

		/*
		 * The folios are past the end of the file until i_size is set
		 * below, so reads, page faults and memfd_pin_folios() don't see
		 * them, and they can be removed again if adding one fails. Like
		 * fallocate(), raise fallocend meanwhile, so that splitting a
		 * large folio doesn't drop its pages past i_size.
		 */
		info->fallocend = ULONG_MAX;
		err = shmem_luo_retrieve_folios(file, folios_ser,
						ser->nr_folios);
		vfree(folios_ser);
		if (err)
			goto truncate;
	}

	i_size_write(inode, ser->size);
	info->fallocend = fallocend;
	inode_unlock(inode);
	file_end_write(file);
	fsnotify_modify(file);

	args->file = get_file(file);
	kho_restore_free(ser);
	return 0;

truncate:
	shmem_truncate_range(inode, 0, (uoff_t)-1);
	info->fallocend = fallocend;
free_ser:
	kho_restore_free(ser);
unclaim:
	liveupdate_unclaim_file(args, file);
unlock:
	inode_unlock(inode);
	file_end_write(file);
	return err;
}

static int shmem_luo_retrieve(struct liveupdate_file_op_args *args)
{
	struct shmem_luo_folio_ser *folios_ser;
	struct shmem_luo_ser *ser;
	struct file *file;
	int err;

	ser = phys_to_virt(args->serialized_data);
	if (!ser)
		return -EINVAL;

	/* Make sure the file only has flags this version supports. */
	if (ser->flags & ~SHMEM_LUO_ALL_FLAGS) {
		err = -EOPNOTSUPP;
		goto free_ser;
	}

	/* Files on tmpfs mounts can only have F_SEAL_SEAL. */
	if ((ser->flags & SHMEM_LUO_FLAG_TMPFS) && ser->seals != F_SEAL_SEAL) {
		err = -EINVAL;
		goto free_ser;
	}

	/* Make sure the file only has seals supported by this version. */
	if (ser->seals & ~SHMEM_LUO_ALL_SEALS) {
		err = -EOPNOTSUPP;
		goto free_ser;
	}

	/*
	 * Nothing consumes the preserved state until the folios are restored
	 * below. If the retrieve fails before that, leave the state for another
	 * retrieve, or for finish() to free. The checks above can't succeed on
	 * a retry, so they fail permanently.
	 */
	args->retryable = true;

	if (ser->flags & SHMEM_LUO_FLAG_TMPFS)
		return shmem_luo_retrieve_into(args, ser);

	/* Memfds are restored into a new memfd, so they take no argument. */
	if (args->arg)
		return -EINVAL;

	/*
	 * The seals are preserved. Allow sealing here so they can be added
	 * later.
	 */
	file = memfd_alloc_file("", MFD_ALLOW_SEALING);
	if (IS_ERR(file)) {
		pr_err("failed to setup file: %pe\n", file);
		return PTR_ERR(file);
	}

	err = memfd_add_seals(file, ser->seals);
	if (err) {
		pr_err("failed to add seals: %pe\n", ERR_PTR(err));
		fput(file);
		return err;
	}

	vfs_setpos(file, ser->pos, MAX_LFS_FILESIZE);
	i_size_write(file_inode(file), ser->size);

	/* The preserved state is consumed from here on. */
	args->retryable = false;

	if (ser->nr_folios) {
		folios_ser = kho_restore_vmalloc(&ser->folios);
		if (!folios_ser) {
			err = -EINVAL;
			goto put_file;
		}

		err = shmem_luo_retrieve_folios(file, folios_ser, ser->nr_folios);
		vfree(folios_ser);
		if (err)
			goto put_file;
	}

	args->file = file;
	kho_restore_free(ser);

	return 0;

put_file:
	fput(file);
free_ser:
	kho_restore_free(ser);
	return err;
}

static bool shmem_luo_can_preserve(struct liveupdate_file_handler *handler,
				   struct file *file)
{
	struct inode *inode = file_inode(file);

	return shmem_file(file) && !inode->i_nlink;
}

static unsigned long shmem_luo_get_id(struct file *file)
{
	return (unsigned long)file_inode(file);
}

static const struct liveupdate_file_ops shmem_luo_file_ops = {
	.freeze = shmem_luo_freeze,
	.finish = shmem_luo_finish,
	.retrieve = shmem_luo_retrieve,
	.preserve = shmem_luo_preserve,
	.unpreserve = shmem_luo_unpreserve,
	.can_preserve = shmem_luo_can_preserve,
	.get_id = shmem_luo_get_id,
	.rarg = LIVEUPDATE_ARG(struct liveupdate_shmem_retrieve_arg, fd),
	.owner = THIS_MODULE,
};

static struct liveupdate_file_handler shmem_luo_handler = {
	.ops = &shmem_luo_file_ops,
	.compatible = SHMEM_LUO_FH_COMPATIBLE,
};

static int __init shmem_luo_init(void)
{
	int err = liveupdate_register_file_handler(&shmem_luo_handler);

	if (err && err != -EOPNOTSUPP) {
		pr_err("Could not register luo filesystem handler: %pe\n",
		       ERR_PTR(err));

		return err;
	}

	return 0;
}
late_initcall(shmem_luo_init);
