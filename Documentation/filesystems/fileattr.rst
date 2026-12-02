.. SPDX-License-Identifier: GPL-2.0

============
Fileattr API
============

Overview
========

The fileattr API provides a modern way to query and modify file attributes and
it should be used instead of the older ``FS_IOC_[GS]ETFLAGS``
(:manpage:`fs_ioc_getflags(2const)` / :manpage:`fs_ioc_setflags(2const)`) and
``FS_IOC_FS[GS]ETXATTR`` (:manpage:`ioctl_xfs_fsgetxattr(2)` /
:manpage:`ioctl_xfs_fssetxattr(2)`) ioctls.

The "file attributes" that this document refers to are an overlap of the ones
reported by :manpage:`statx(2)` in its ``stx_attributes`` field (e.g. immutable
or append-only). Not to be confused with "Extended attributes", which are
the ones managed by :manpage:`getxattr(2)` and :manpage:`setxattr(2)`.

.. note::
    For usage by userspace, see :manpage:`file_getattr(2)`,
    :manpage:`file_setattr(2)` and :manpage:`file_attr(2type)`.

Userspace API Summary
=====================

struct file_attr is versioned by size:

- ``VER0``: The base structure, equivalent to struct fsxattr.
- ``VER1``: Adds the ``fa_xflags_rw_mask`` and ``fa_xflags_ro_mask`` fields,
  see :ref:`Masks <masks>` for more details.

.. kernel-doc:: include/uapi/linux/fs.h
   :identifiers: file_attr

.. _fileattr_flags:

Flag Reference
==============

This is the full list of currently implemented xflags.

.. note::
   In the Mode column, "RO/RW" means that the flag is read-only via the xflags
   APIs (``FS_IOC_FSSETXATTR`` and file_setattr()), while some filesystems
   allow modifying its ``FS_*_FL`` counterpart via ``FS_IOC_SETFLAGS``.

   "RW" means the flag is writable via file_setattr() (and via
   ``FS_IOC_FSSETXATTR`` / ``FS_IOC_SETFLAGS`` where applicable), and "RO"
   means it is read-only across all fileattr userspace APIs. Filesystem support
   may still vary.

+--------------------------------+------------+--------+-------------------------------------------------------+
| Flag Macro                     | Hex Value  | Mode   | Description and Constraints                           |
+================================+============+========+=======================================================+
| ``FS_XFLAG_REALTIME``          | 0x00000001 | RW     | Realtime volume storage (XFS).                        |
+--------------------------------+------------+--------+-------------------------------------------------------+
| ``FS_XFLAG_PREALLOC``          | 0x00000002 | RO     | File has preallocated extents.                        |
+--------------------------------+------------+--------+-------------------------------------------------------+
| ``FS_XFLAG_IMMUTABLE``         | 0x00000008 | RW     | Inode cannot be modified. Requires                    |
|                                |            |        | ``CAP_LINUX_IMMUTABLE``.                              |
+--------------------------------+------------+--------+-------------------------------------------------------+
| ``FS_XFLAG_APPEND``            | 0x00000010 | RW     | All writes append only. Requires                      |
|                                |            |        | ``CAP_LINUX_IMMUTABLE``.                              |
+--------------------------------+------------+--------+-------------------------------------------------------+
| ``FS_XFLAG_SYNC``              | 0x00000020 | RW     | File writes are synchronous.                          |
+--------------------------------+------------+--------+-------------------------------------------------------+
| ``FS_XFLAG_NOATIME``           | 0x00000040 | RW     | Do not update inode access time (atime).              |
+--------------------------------+------------+--------+-------------------------------------------------------+
| ``FS_XFLAG_NODUMP``            | 0x00000080 | RW     | Exclude file from dump/backup utilities.              |
+--------------------------------+------------+--------+-------------------------------------------------------+
| ``FS_XFLAG_RTINHERIT``         | 0x00000100 | RW     | Inherit realtime bit on newly created files           |
|                                |            |        | (directories only).                                   |
+--------------------------------+------------+--------+-------------------------------------------------------+
| ``FS_XFLAG_PROJINHERIT``       | 0x00000200 | RW     | Inherit project ID on newly created files             |
|                                |            |        | (directories only).                                   |
|                                |            |        | Updates require ``init_user_ns``.                     |
+--------------------------------+------------+--------+-------------------------------------------------------+
| ``FS_XFLAG_NOSYMLINKS``        | 0x00000400 | RW     | Disallow creation of symlinks (directories only).     |
+--------------------------------+------------+--------+-------------------------------------------------------+
| ``FS_XFLAG_EXTSIZE``           | 0x00000800 | RW     | Extent size allocator hint (regular files only).      |
+--------------------------------+------------+--------+-------------------------------------------------------+
| ``FS_XFLAG_EXTSZINHERIT``      | 0x00001000 | RW     | Inherit extent size allocator hint                    |
|                                |            |        | (directories only).                                   |
+--------------------------------+------------+--------+-------------------------------------------------------+
| ``FS_XFLAG_NODEFRAG``          | 0x00002000 | RW     | Disable filesystem defragmentation for file.          |
+--------------------------------+------------+--------+-------------------------------------------------------+
| ``FS_XFLAG_FILESTREAM``        | 0x00004000 | RW     | Enable filestream allocator (directories only; XFS).  |
+--------------------------------+------------+--------+-------------------------------------------------------+
| ``FS_XFLAG_DAX``               | 0x00008000 | RW     | Direct Access (DAX) I/O (regular files and            |
|                                |            |        | directories only); mutually exclusive with            |
|                                |            |        | ``FS_XFLAG_VERITY``.                                  |
+--------------------------------+------------+--------+-------------------------------------------------------+
| ``FS_XFLAG_COWEXTSIZE``        | 0x00010000 | RW     | Copy-on-Write extent size allocator hint              |
|                                |            |        | (regular files and directories only).                 |
+--------------------------------+------------+--------+-------------------------------------------------------+
| ``FS_XFLAG_VERITY``            | 0x00020000 | RO     | fs-verity enabled, read-only (set via verity ioctl).  |
+--------------------------------+------------+--------+-------------------------------------------------------+
| ``FS_XFLAG_CASEFOLD``          | 0x00040000 | RO/RW  | Case-insensitive lookups.                             |
+--------------------------------+------------+--------+-------------------------------------------------------+
| ``FS_XFLAG_CASENONPRESERVING`` | 0x00080000 | RO     | Case not preserved in directory lookups.              |
+--------------------------------+------------+--------+-------------------------------------------------------+
| ``FS_XFLAG_PROJID``            | 0x00100000 | RW     | Project ID value flag (VER1).                         |
|                                |            |        | Updates require ``init_user_ns``.                     |
+--------------------------------+------------+--------+-------------------------------------------------------+
| ``FS_XFLAG_COMPR``             | 0x00200000 | RO/RW  | Compressed file flag.                                 |
+--------------------------------+------------+--------+-------------------------------------------------------+
| ``FS_XFLAG_ENCRYPT``           | 0x00400000 | RO     | Encrypted file flag (fscrypt). Read-only.             |
+--------------------------------+------------+--------+-------------------------------------------------------+
| ``FS_XFLAG_HASATTR``           | 0x80000000 | RO     | Inode has extended attributes. Read-only.             |
+--------------------------------+------------+--------+-------------------------------------------------------+


.. _masks:

Masks
=====

In ``VER1``, the fileattr API introduced the ``fa_xflags_rw_mask`` and
``fa_xflags_ro_mask`` fields, to enable its usage without needing a
Read-Modify-Write cycle like ``FS_IOC_SETFLAGS`` and ``FS_IOC_FSSETXATTR``
require.

To use this feature ``AT_FILEATTR_MASKS`` needs to be set in the ``at_flags``
argument of file_getattr() / file_setattr(), otherwise the normal behaviour is kept.

.. note::
   For filesystems that don't support masks (and for userspace without
   ``AT_FILEATTR_MASKS``), conversion between the two formats on set is handled
   by the VFS as described :ref:`below <conversion>`.

On file_getattr()
-----------------

- If the filesystem supports mask reporting, file_getattr() populates
  ``fa_xflags_rw_mask`` with all xflags it supports modifying on this inode,
  and ``fa_xflags_ro_mask`` with all read-only xflags it supports reporting.
- If the filesystem does not support masks, file_getattr() sets to ``0``
  both ``fa_xflags_rw_mask`` and ``fa_xflags_ro_mask``.

.. caution::

   Passing the result of file_getattr() directly into file_setattr()
   like this (e.g. in backup/sync workloads)::

       file_getattr(file1, &fa, ..., AT_FILEATTR_MASKS);
       file_setattr(file2, &fa, ..., AT_FILEATTR_MASKS);

   is a change of behaviour compared to the old RMW APIs, where unsupported
   flags were often silently dropped:

   - on filesystems without mask support, file_getattr() returns
     ``fa_xflags_rw_mask = 0``, causing file_setattr() to fail with
     ``-EINVAL``;
   - on filesystems with mask support, file_getattr() returns all supported
     writable xflags in ``fa_xflags_rw_mask``, so file_setattr() tries to set
     all of them on ``file2`` and fails with ``-EOPNOTSUPP`` if ``file2``
     doesn't support all of them, instead of silently dropping them.

   With masks, the program can inspect ``file2``'s masks first and decide how
   to handle unsupported flags.

On file_setattr()
-----------------

- Userspace populates ``fa_xflags_rw_mask`` with the xflags it wishes to
  change. If ``fa_xflags_rw_mask`` is ``0``, the request fails with
  ``-EINVAL``.
- Any valid flag outside ``fa_xflags_rw_mask`` is ignored and left unmodified.
- For boolean attributes:

  - Setting the xflag bit in both ``fa_xflags_rw_mask`` and ``fa_xflags``
    enables the feature.
  - Setting the xflag bit in ``fa_xflags_rw_mask`` and clearing the bit in
    ``fa_xflags`` disables the feature.

- For value attributes (like ``FS_XFLAG_PROJID`` and ``FS_XFLAG_COWEXTSIZE``):

  - Setting the flag bit in both ``fa_xflags_rw_mask`` and ``fa_xflags`` sets
    the attribute, taking the value from the corresponding field in the struct.
  - Setting the flag bit in ``fa_xflags_rw_mask``, clearing the bit in
    ``fa_xflags`` and setting the field value to ``0`` unsets/clears the
    attribute. If instead the field value is left non-zero, the request fails
    with ``-EINVAL``.

- Validation:

  - If the filesystem supports masks, requesting modification of any flag not
    advertised in the filesystem's writable mask fails with ``-EOPNOTSUPP``.
  - If the filesystem does not support masks, requesting modification of any
    flag outside ``FSX_FSXATTR_SET_MASK`` fails with ``-EOPNOTSUPP``.

Usage Examples
--------------

See :manpage:`file_setattr(2)` for examples.

Behaviour without ``AT_FILEATTR_MASKS``
=======================================

When not using ``AT_FILEATTR_MASKS``, file_getattr() and file_setattr() behave
in the same way as ``FS_IOC_FSGETXATTR`` and ``FS_IOC_FSSETXATTR``
respectively.

In-Kernel Filesystem Interface
==============================

Filesystem Operations
---------------------

Filesystems wanting to implement this API, need to set the ``fileattr_get`` and
``fileattr_set`` functions in ``struct inode_operations``:

.. code-block:: c

    struct inode_operations {
        ...
        int (*fileattr_get)(struct dentry *dentry, struct file_kattr *fa);
        int (*fileattr_set)(const struct mnt_idmap *idmap, struct dentry *dentry,
                            struct file_kattr *fa);
        ...
    };

Internal Structure: struct file_kattr
-------------------------------------

Defined in ``<linux/fileattr.h>``:

.. code-block:: c

    struct file_kattr {
        u32  flags;              /* FS_*_FL legacy flags */
        u32  fsx_xflags;         /* FS_XFLAG_* modern flags */
        u32  fsx_xflags_rw_mask; /* Supported writable flags (get) / flags to set (set) */
        u32  fsx_xflags_ro_mask; /* Supported read-only flags (get) */
        u32  fsx_extsize;        /* Extent size hint */
        u32  fsx_nextents;       /* Extent count */
        u32  fsx_projid;         /* Project ID */
        u32  fsx_cowextsize;     /* CoW extent size hint */
        bool flags_valid:1;      /* Legacy flags valid */
        bool fsx_valid:1;        /* Modern xflags valid */
        bool has_masks:1;        /* Struct has valid masks */
        bool use_masks:1;        /* Set request uses masks (AT_FILEATTR_MASKS) */
        bool get_only_masks:1;   /* Transitional: fs supports ro_mask on get, RMW on set */
    };

Fields of struct file_kattr have the same semantics as their user-facing
counterparts in struct file_attr above.
In addition, struct file_kattr has:

``flags``
    Bit mask of the ``FS_*_FL`` flags, used by ``FS_IOC_GETFLAGS`` and ``FS_IOC_SETFLAGS``.

``flags_valid`` / ``fsx_valid``
    Selector indicating whether the field to be used is ``flags`` or
    ``fsx_xflags``. They should be treated as mutually exclusive.

``has_masks``
    Indicates whether ``fsx_xflags_rw_mask`` and ``fsx_xflags_ro_mask`` contain
    valid masks.

``use_masks``
    Indicates whether the set request uses mask semantics (the in-kernel
    equivalent of ``AT_FILEATTR_MASKS``).

``get_only_masks``
    Transitional flag indicating that the filesystem supports ``fsx_xflags_ro_mask``
    on get, but still expects unmasked RMW input in ``->fileattr_set()``.

VFS Helpers
-----------

When implementing ``->fileattr_get()``, filesystems can populate struct
file_kattr using either fileattr_fill_xflags() or fileattr_fill_flags()::

    void fileattr_fill_xflags(struct file_kattr *fa, u32 xflags);

    void fileattr_fill_flags(struct file_kattr *fa, u32 flags);

This way filesystems can handle flags internally either as ``FS_*_FL`` flags or
``FS_XFLAG_*`` xflags and let VFS translate the common ones (defined in
``FS_COMMON_FL`` / ``FSX_COMMON``).

New and mask-aware drivers should use fileattr_fill_xflags() and set
``fa->has_masks = true`` along with their supported masks, while
``FS_*_FL``-only drivers use fileattr_fill_flags().

Drivers that only support ``FS_*_FL`` flags can check for unsupported
xflags in ``->fileattr_set()`` using fileattr_has_fsx(), while
mask-aware drivers can validate against their allowed xflags masks with
fileattr_has_invalid_fsx_masks()::

    bool fileattr_has_fsx(const struct file_kattr *fa);

    bool fileattr_has_invalid_fsx_masks(const struct file_kattr *fa,
                                        const u32 allowed_rw,
                                        const u32 allowed_ro);

The table below lists all ``FS_*_FL`` and ``FS_XFLAG_*`` flags and their
corresponding translations:

+------------------------+--------------------------------+
| ``FS_*_FL``            | ``FS_XFLAG_*``                 |
+========================+================================+
| ``FS_IMMUTABLE_FL``    | ``FS_XFLAG_IMMUTABLE``         |
+------------------------+--------------------------------+
| ``FS_APPEND_FL``       | ``FS_XFLAG_APPEND``            |
+------------------------+--------------------------------+
| ``FS_SYNC_FL``         | ``FS_XFLAG_SYNC``              |
+------------------------+--------------------------------+
| ``FS_NOATIME_FL``      | ``FS_XFLAG_NOATIME``           |
+------------------------+--------------------------------+
| ``FS_NODUMP_FL``       | ``FS_XFLAG_NODUMP``            |
+------------------------+--------------------------------+
| ``FS_DAX_FL``          | ``FS_XFLAG_DAX``               |
+------------------------+--------------------------------+
| ``FS_PROJINHERIT_FL``  | ``FS_XFLAG_PROJINHERIT``       |
+------------------------+--------------------------------+
| ``FS_VERITY_FL``       | ``FS_XFLAG_VERITY``            |
+------------------------+--------------------------------+
| ``FS_CASEFOLD_FL``     | ``FS_XFLAG_CASEFOLD``          |
+------------------------+--------------------------------+
| ``FS_COMPR_FL``        | ``FS_XFLAG_COMPR``             |
+------------------------+--------------------------------+
| ``FS_ENCRYPT_FL``      | ``FS_XFLAG_ENCRYPT``           |
+------------------------+--------------------------------+
| ``FS_SECRM_FL``        |                                |
+------------------------+--------------------------------+
| ``FS_UNRM_FL``         |                                |
+------------------------+--------------------------------+
| ``FS_DIRTY_FL``        |                                |
+------------------------+--------------------------------+
| ``FS_COMPRBLK_FL``     |                                |
+------------------------+--------------------------------+
| ``FS_NOCOMP_FL``       |                                |
+------------------------+--------------------------------+
| ``FS_BTREE_FL`` /      |                                |
| ``FS_INDEX_FL``        |                                |
+------------------------+--------------------------------+
| ``FS_IMAGIC_FL``       |                                |
+------------------------+--------------------------------+
| ``FS_JOURNAL_DATA_FL`` |                                |
+------------------------+--------------------------------+
| ``FS_NOTAIL_FL``       |                                |
+------------------------+--------------------------------+
| ``FS_DIRSYNC_FL``      |                                |
+------------------------+--------------------------------+
| ``FS_TOPDIR_FL``       |                                |
+------------------------+--------------------------------+
| ``FS_HUGE_FILE_FL``    |                                |
+------------------------+--------------------------------+
| ``FS_EXTENT_FL``       |                                |
+------------------------+--------------------------------+
| ``FS_EA_INODE_FL``     |                                |
+------------------------+--------------------------------+
| ``FS_EOFBLOCKS_FL``    |                                |
+------------------------+--------------------------------+
| ``FS_NOCOW_FL``        |                                |
+------------------------+--------------------------------+
| ``FS_INLINE_DATA_FL``  |                                |
+------------------------+--------------------------------+
| ``FS_RESERVED_FL``     |                                |
+------------------------+--------------------------------+
|                        | ``FS_XFLAG_REALTIME``          |
+------------------------+--------------------------------+
|                        | ``FS_XFLAG_PREALLOC``          |
+------------------------+--------------------------------+
|                        | ``FS_XFLAG_RTINHERIT``         |
+------------------------+--------------------------------+
|                        | ``FS_XFLAG_NOSYMLINKS``        |
+------------------------+--------------------------------+
|                        | ``FS_XFLAG_EXTSIZE``           |
+------------------------+--------------------------------+
|                        | ``FS_XFLAG_EXTSZINHERIT``      |
+------------------------+--------------------------------+
|                        | ``FS_XFLAG_NODEFRAG``          |
+------------------------+--------------------------------+
|                        | ``FS_XFLAG_FILESTREAM``        |
+------------------------+--------------------------------+
|                        | ``FS_XFLAG_COWEXTSIZE``        |
+------------------------+--------------------------------+
|                        | ``FS_XFLAG_CASENONPRESERVING`` |
+------------------------+--------------------------------+
|                        | ``FS_XFLAG_PROJID``            |
+------------------------+--------------------------------+
|                        | ``FS_XFLAG_HASATTR``           |
+------------------------+--------------------------------+

.. _conversion:

VFS Conversion Helpers
----------------------

With fileattr_set_convert(), the VFS bridges differing caller and driver
capabilities automatically using the inode's current attributes retrieved via
vfs_fileattr_get():

- fileattr_set_to_masks(): Converts non-masked requests (``FS_IOC_SETFLAGS``,
  ``FS_IOC_FSSETXATTR``, file_setattr() without ``AT_FILEATTR_MASKS``, or
  in-kernel callers with ``use_masks = false``) to a masked request when
  targeting a filesystem that accepts masks on set.
- fileattr_set_from_masks(): Converts masked requests (file_setattr() with
  ``AT_FILEATTR_MASKS``) to unmasked format when targeting a
  filesystem that doesn't accept masks on set.
- flags_to_xflags() / xflags_to_flags(): Convert between ``FS_XFLAG_*`` xflags
  and ``FS_*_FL`` flags.

Adding New Flags
----------------

When adding new xflags or value attributes:

- New flags should target the ``VER1+`` syscall API (``FSX_FILEATTR_MASK``)
  only, keeping ``FSX_FSXATTR_MASK`` and ``FSX_RDONLY_MASK`` frozen except
  when exposing xflag counterparts for existing ``FS_*_FL`` flags.
- Add a flag to ``FSX_COMMON`` / ``FS_COMMON_FL`` only if it has the same
  read-only / read-write behaviour across both ``FS_IOC_SETFLAGS`` and the
  xflags APIs, for example ``FS_XFLAG_CASEFOLD`` and ``FS_XFLAG_COMPR``, which
  are writable via ``FS_IOC_SETFLAGS`` but read-only in xflags must not be
  added to ``FSX_COMMON``.
- Filesystems that only want to report new read-only flags on get without
  converting ``->fileattr_set()`` to masks have to change their
  ``->fileattr_get()`` so that it:

  - sets ``has_masks = true``,
  - sets ``get_only_masks = true``,
  - sets the xflag bit(s) they want to report as read-only in
    ``fsx_xflags_ro_mask``.

Mask-Aware Driver Example
-------------------------

An example of a filesystem that supports masks can be found in ``fs/ntfs/file.c``.

Locking
-------

- vfs_fileattr_set() takes inode_lock(), so no external locking is required.

Permissions
-----------

- Inode ownership or ``CAP_FOWNER`` in the owning user namespace is required.
- Modifying ``FS_XFLAG_IMMUTABLE`` or ``FS_XFLAG_APPEND`` requires
  ``CAP_LINUX_IMMUTABLE`` in the initial user namespace.
- Modifying ``FS_XFLAG_PROJID`` (when ``fsx_projid`` changes) or
  ``FS_XFLAG_PROJINHERIT`` requires the caller to reside in the initial user
  namespace.

Error Codes
===========

``-EINVAL``
    Invalid structure size, ``AT_FILEATTR_MASKS`` passed with non-mask struct,
    ``AT_FILEATTR_MASKS`` passed to file_setattr() with ``fa_xflags_rw_mask = 0``,
    non-zero masks passed to file_setattr() without ``AT_FILEATTR_MASKS``,
    unknown flags in ``at_flags``, unknown bits in ``fa_xflags`` or
    ``fa_xflags_rw_mask``, invalid inode type for the specified xflags,
    incompatible attribute combinations (e.g. DAX on fs-verity), invalid
    project ID or changing ``FS_XFLAG_PROJID`` / ``FS_XFLAG_PROJINHERIT``
    outside the host namespace, specifying xflags added in or after ``VER1``
    without ``AT_FILEATTR_MASKS``, or clearing a value attribute with a
    non-zero field value.

``-EOPNOTSUPP``
    The filesystem does not implement ``fileattr`` operations for this inode,
    or userspace requested modification of an attribute not writable by the
    filesystem.
