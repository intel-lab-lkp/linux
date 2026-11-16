.. SPDX-License-Identifier: GPL-2.0

======================
TCM io_uring backstore
======================

target_core_uring is a LIO backstore whose block commands are served by a
userspace process, like TCM/USER (see tcmu-design.rst). It differs from
TCM/USER in three ways:

- The kernel emulates the SCSI commands. The server only reads, writes,
  flushes and unmaps blocks and never parses a CDB.
- A device has several queues. Each queue is served through its own
  io_uring, so that queues do not contend with each other.
- Data is copied once, with pread() and pwrite(), or not at all when the
  server registers the data pages of a command as a fixed buffer.

Creating a device
=================

A device is created through configfs like any other backstore::

    mkdir -p /sys/kernel/config/target/core/uring_0/disk0
    cd /sys/kernel/config/target/core/uring_0/disk0
    echo "dev_size=1073741824,nr_queues=4,queue_depth=128" > control
    echo 1 > enable

The ``control`` file takes these parameters:

``dev_size``
    Size of the device in bytes. It must be a multiple of the block size.

``block_size``
    Logical block size in bytes, 512 by default.

``nr_queues``
    Number of queues, 1 by default. A command goes to the queue selected by
    the CPU it was submitted on.

``queue_depth``
    Number of commands the server can work on per queue, 128 by default.

``cmd_time_out``
    Seconds after which a command the server has not completed fails. 30 by
    default; 0 waits forever.

Once the device is enabled, the ``info`` file shows the character device
the server has to open, for instance ``/dev/tcmur0``.

Serving a device
================

The interface is defined in ``include/uapi/linux/target_core_uring.h``.
Only one process can open the character device at a time. The server:

1. Reads the geometry with the ``TCMUR_GET_DEV_INFO`` ioctl.
2. Maps the descriptors of each queue read-only, at offset
   ``q_id * TCMUR_DESC_AREA_SIZE``. The area holds one
   ``struct tcmur_io_desc`` per tag.
3. Issues one ``TCMUR_IO_FETCH`` io_uring command (``IORING_OP_URING_CMD``)
   per tag. A fetch command completes with 0 once the descriptor of its tag
   holds a command.
4. Handles the command and issues ``TCMUR_IO_COMMIT_AND_FETCH`` with the
   result, which also waits for the next command of the tag.

The server owns a tag from the completion of the fetch command until it
commits the result. Meanwhile it accesses the data of the command in one of
two ways:

- pread() and pwrite() on the character device at the position returned by
  ``tcmur_buf_pos()``. Reading returns the data of a write command; writing
  fills the data of a read command.
- ``TCMUR_IO_REGISTER_BUF`` registers the data pages as a fixed buffer of
  the io_uring, which the server then passes to ``IORING_OP_READ_FIXED`` or
  ``IORING_OP_WRITE_FIXED`` on its backing store. The buffer has to be
  removed with ``TCMUR_IO_UNREGISTER_BUF``; the command only completes once
  it is gone.

Commands that arrive while no tag is waiting stay queued in the kernel.
When the server exits, the commands it was working on fail and the queued
ones wait for the next server, until they time out.

``tools/testing/selftests/target_core_uring/tcmur_server.c`` is a small
server that implements all of the above.
