.. SPDX-License-Identifier: GPL-2.0

.. include:: ../disclaimer-zh_CN.rst

:Translator: Wang Wenhu <wenhu.wang@vivo.com>

.. _cn_filesystems_index:

========================
Linux Kernel中的文件系统
========================

这份仍在编写中的手册，希望有一天能全面介绍 Linux 虚拟文件系统（VFS）层及其下层
文件系统的工作方式。目前已有的内容如下。

核心 VFS 文档
=============

这些手册介绍 VFS 层本身及其算法的工作方式。

.. toctree::
   :maxdepth: 2

   dnotify

Todolist:

* vfs
* path-lookup
* api-summary
* splice
* locking
* directory-locking
* devpts
* fiemap
* files
* locks
* mmap_prepare
* multigrain-ts
* mount_api
* quota
* seq_file
* sharedsubtree
* idmappings
* iomap/index
* automount-support
* caching/index
* porting
* adding-new-filesystems

文件系统支持层
==============

这些文档介绍供文件系统实现使用的文件系统层支持代码。

Todolist:

* buffer
* journalling
* fscrypt
* fsverity
* netfs_library

文件系统
========

这些文档介绍各个文件系统的实现。

.. toctree::
   :maxdepth: 2

   debugfs
   gfs2/index
   inotify
   tmpfs
   ubifs
   ubifs-authentication
   virtiofs

Todolist:

* 9p
* adfs
* affs
* afs
* autofs
* autofs-mount-control
* befs
* bfs
* btrfs
* ceph
* coda
* configfs
* cramfs
* dax
* dlmfs
* ecryptfs
* efivarfs
* erofs
* ext2
* ext3
* ext4/index
* f2fs
* failfs
* hfs
* hfsplus
* hpfs
* fuse/index
* isofs
* nilfs2
* nfs/index
* ntfs
* ntfs3
* ocfs2
* ocfs2-online-filecheck
* omfs
* orangefs
* overlayfs
* proc
* qnx6
* ramfs-rootfs-initramfs
* relay
* resctrl
* romfs
* smb/index
* spufs/index
* squashfs
* sysfs
* udf
* vfat
* xfs/index
* zonefs
