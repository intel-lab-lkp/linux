.. SPDX-License-Identifier: GPL-2.0

=====
BTRFS
=====

Btrfs is a copy on write filesystem for Linux aimed at implementing advanced
features while focusing on fault tolerance, repair and easy administration.
Jointly developed by several companies, licensed under the GPL and open for
contribution from anyone.

The main Btrfs features include:

    * Extent based file storage (2^64 max file size)
    * Space efficient packing of small files
    * Space efficient indexed directories
    * Dynamic inode allocation
    * Writable snapshots
    * Subvolumes (separate internal filesystem roots)
    * Object level mirroring and striping
    * Checksums on data and metadata (multiple algorithms available)
    * Compression (multiple algorithms available)
    * Reflink, deduplication
    * Scrub (on-line checksum verification)
    * Hierarchical quota groups (subvolume and snapshot support)
    * Integrated multiple device support, with several raid algorithms
    * Offline filesystem check
    * Efficient incremental backup and FS mirroring (send/receive)
    * Trim/discard
    * Online filesystem defragmentation
    * Swapfile support
    * Zoned mode
    * Read/write metadata verification
    * Online resize (shrink, grow)

Multi-device root filesystem without an initrd
----------------------------------------------

A multi-device btrfs filesystem is normally assembled by the device scanner in
userspace, which the initrd runs before mounting the root filesystem.  Without
an initrd there is nothing to run that scanner, so the root filesystem is
mounted from the single device named by ``root=`` and the remaining devices are
left out.

Given ``rootwait``, btrfs finds the rest of them during the root mount.

    root=/dev/sda1 rootwait

The devices are then given the time ``rootwait=`` specifies, or indefinite for
``rootwait`` with no value.  The search repeats at the interval set by
CONFIG_BTRFS_ROOT_SCAN_INTERVAL_MS (100 ms by default) until they are
all found, and is not made for any other mount: a filesystem mounted later has
been given the devices it needs, or is being mounted degraded on purpose.

When the wait runs out btrfs mounts whatever it has, which for a redundant
profile usually means the mount fails and the kernel panics; a warning is
printed before that happens.  Without ``rootwait`` there is no wait at all, and
an incomplete filesystem is mounted as usual.

The search needs the device nodes in ``/dev``, which come from devtmpfs.  Where
that is not mounted the search cannot start, and btrfs says so and gives up
rather than waiting for something it can never find.

The search is built with ``CONFIG_BTRFS_ROOT_SCAN``, which depends on
``CONFIG_DEVTMPFS`` and is on by default.

For more information please refer to the documentation site or wiki

  https://btrfs.readthedocs.io


that maintains information about administration tasks, frequently asked
questions, use cases, mount options, comprehensible changelogs, features,
manual pages, source code repositories, contacts etc.
