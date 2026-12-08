.. SPDX-License-Identifier: GPL-2.0

====================
I3C device interface
====================

The i3cdev driver (``CONFIG_I3CDEV``) gives userspace access to selected
I3C targets through character devices, so that a userspace program can
talk to a target that has no kernel driver of its own.

Which targets are exposed
=========================

i3cdev is a regular I3C device driver. It binds only to targets that match
its ID table, which currently covers OCP Secure Firmware Recovery targets
(DCR 0xBD). A target that matches no entry, or that is bound to another
driver, is not exposed. The I3C controller, CCCs and dynamic address
assignment are never exposed.

Device nodes
============

Each bound target gets a character device named after the target's device
in sysfs::

  /dev/bus/i3c/<bus>-<pid>

where ``<bus>`` is the bus number and ``<pid>`` is the target's 48-bit
Provisioned ID in hexadecimal, for example ``/dev/bus/i3c/0-4cc00000001``.
The device belongs to the ``i3cdev`` class, so udev rules can match on
``SUBSYSTEM=="i3cdev"`` to set permissions.

If the target goes away while the node is open, further calls on it fail
with ``ENODEV``.

read() and write()
==================

``read()`` and ``write()`` each perform a single private SDR transfer to the
target. A call with a count of zero returns 0 without a transfer. Transfers
have no file position, so ``pread()`` and ``pwrite()`` fail with ``ESPIPE``.

``read()`` transfers at most 65535 bytes and asks for at most
``max_read_len`` bytes, so a larger buffer is not an error. It returns the
number of bytes the target actually sent, which can be fewer than requested.

``write()`` fails with ``EMSGSIZE`` if the data is longer than 65535 bytes
or longer than ``max_write_len``, rather than send a truncated message.
Both limits are described below.

ioctl() commands
================

The commands and structures are defined in ``<linux/i3c/i3cdev.h>``.

I3C_IOC_GET_CAPS
----------------

Reports what the interface supports for this target::

  struct i3c_ioc_caps caps = { .size = sizeof(caps) };

  ioctl(fd, I3C_IOC_GET_CAPS, &caps);

Before the call, set ``size`` to the size of ``struct i3c_ioc_caps`` as the
program knows it. Values smaller than ``I3C_IOC_CAPS_SIZE_VER0`` fail with
``EINVAL``, and values larger than the page size fail with ``E2BIG``. The
kernel fills in at most ``size`` bytes, zeroes any trailing bytes it does not
know about, and sets ``size`` to the number of bytes it filled in. This lets
new fields be appended to the structure later.

``xfer_modes``
  Bit N is set if ``I3C_IOC_XFER`` can use transfer mode N
  (``enum i3c_xfer_mode``) with this target. ``1U << I3C_SDR`` is always set.
  An HDR mode is set only if the target and its controller both support it
  and the bus configuration allows it.

``features``
  Bitmask of ``I3C_CAP_*`` values. ``I3C_CAP_XFER`` means ``I3C_IOC_XFER``
  is supported.

``max_xfers``
  Maximum number of transfers in one ``I3C_IOC_XFER`` call.

``max_total_len``
  Maximum total length, in bytes, of the data buffers of all transfers in
  one ``I3C_IOC_XFER`` call.

``max_write_len``
  Maximum length, in bytes, of one SDR write: the smaller of the target's
  maximum write length (MWL) and the controller's limit, or 0 if neither
  reports one. Longer SDR writes fail with ``EMSGSIZE``.

``max_read_len``
  Maximum length, in bytes, of one SDR read: the smaller of the target's
  maximum read length (MRL) and the controller's limit, or 0 if neither
  reports one. Longer SDR reads in ``I3C_IOC_XFER`` fail with ``EMSGSIZE``,
  and ``read()`` asks for at most this many bytes. The target may still end
  a read early, so check ``actual_len``.

``max_write_len`` and ``max_read_len`` apply to each transfer on its own, and
a value of 0 means no such limit is enforced. A controller may not be able to
handle several transfers in one ``I3C_IOC_XFER`` call even if each of them
fits, in which case it fails the call.

I3C_IOC_XFER(N)
---------------

Performs ``N`` transfers to the target as one sequence. In SDR mode there is
a repeated START between transfers and a STOP after the last one. For
example, a program can write a register address and then read the register
without releasing the bus::

  struct i3c_ioc_xfer xfers[N];

  ioctl(fd, I3C_IOC_XFER(N), xfers);

One call can carry at most ``max_xfers`` transfers and at most
``max_total_len`` bytes of data in total, as reported by
``I3C_IOC_GET_CAPS``. More transfers fail with ``EINVAL``, and more data
fails with ``EMSGSIZE``. In SDR mode, writes longer than ``max_write_len``
and reads longer than ``max_read_len`` also fail with ``EMSGSIZE``.

Each element of ``xfers`` describes one transfer:

``data``
  Pointer to the transmit or receive buffer, cast to ``__u64``.

``len``
  Length of the buffer, in bytes. Must not be zero.

``actual_len``
  Set by the kernel after a read to the number of bytes actually received.

``direction``
  In SDR mode, ``I3C_DEV_DIR_WRITE`` or ``I3C_DEV_DIR_READ``.

``cmd``
  In HDR modes, the command code: ``0x00`` to ``0x7f`` for a write and
  ``0x80`` to ``0xff`` for a read. Shares storage with ``direction``.

``mode``
  The transfer mode, one of ``enum i3c_xfer_mode``. All transfers in one
  call must use the same mode.

``pad``
  Reserved, must be zero.

Return values
=============

On success, ``read()`` and ``write()`` return the number of bytes
transferred and the ioctl commands return 0. On failure, they return -1 and
set ``errno``:

``EINVAL``
  Invalid arguments, for example an unknown or mixed transfer mode, a zero
  length, an invalid direction, non-zero ``pad``, more than ``max_xfers``
  transfers or a ``size`` that is too small.

``EMSGSIZE``
  The transfers in one call carry more than ``max_total_len`` bytes in
  total, an SDR write is longer than ``max_write_len``, an SDR read in
  ``I3C_IOC_XFER`` is longer than ``max_read_len``, or ``write()`` was given
  more than 65535 bytes.

``E2BIG``
  The ``size`` passed to ``I3C_IOC_GET_CAPS`` is too large.

``EOPNOTSUPP``
  The requested HDR mode is not set in ``xfer_modes``, or the controller
  cannot handle that many transfers, or that much data, in one call.

``ENODEV``
  The target is gone.

``EFAULT``
  A userspace pointer is invalid.

``ENOMEM``
  Out of memory.

``EIO``, ``ETIMEDOUT``
  The transfer failed on the bus, for example because the target did not
  acknowledge it.

``ENOTTY``
  Unknown ioctl command.

``ESPIPE``
  ``pread()`` or ``pwrite()`` was used.

Other errors reported by the controller driver are passed through, for
example ``ENXIO`` when a target does not acknowledge its address on some
controllers.

Example
=======

Write a one-byte register address to a target, then read two bytes back::

  #include <fcntl.h>
  #include <stdint.h>
  #include <stdio.h>
  #include <sys/ioctl.h>
  #include <unistd.h>
  #include <linux/i3c/i3cdev.h>

  int main(void)
  {
          uint8_t reg = 0x10, val[2];
          struct i3c_ioc_xfer xfers[2] = {
                  {
                          .data = (uintptr_t)&reg,
                          .len = sizeof(reg),
                          .direction = I3C_DEV_DIR_WRITE,
                          .mode = I3C_SDR,
                  },
                  {
                          .data = (uintptr_t)val,
                          .len = sizeof(val),
                          .direction = I3C_DEV_DIR_READ,
                          .mode = I3C_SDR,
                  },
          };
          unsigned int i;
          int fd;

          fd = open("/dev/bus/i3c/0-4cc00000001", O_RDWR);
          if (fd < 0) {
                  perror("open");
                  return 1;
          }

          if (ioctl(fd, I3C_IOC_XFER(2), xfers) < 0) {
                  perror("I3C_IOC_XFER");
                  close(fd);
                  return 1;
          }

          /* The target may end the read early */
          printf("read %u bytes:", xfers[1].actual_len);
          for (i = 0; i < xfers[1].actual_len; i++)
                  printf(" %02x", val[i]);
          printf("\n");
          close(fd);
          return 0;
  }

Sharing a target
================

Several processes can open the same node. Each ``I3C_IOC_XFER`` call runs as
one sequence on the bus, but separate calls are not atomic with respect to
each other. Programs that share a target and depend on state kept in it
between calls must coordinate, for example with ``flock(2)`` on the device
node.
