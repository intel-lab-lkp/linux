.. SPDX-License-Identifier: GPL-2.0

===================================
Altera SoCFPGA Crypto Service (FCS)
===================================

Overview
========

The Secure Device Manager (SDM) is the hardware security controller in Altera
SoCFPGA devices. It offers a runtime cryptographic interface, the FPGA Crypto
Service (FCS), which the host reaches through the stratix10-svc mailbox using
Arm Trusted Firmware SIP SMC calls.

The caller owns the crypto session lifecycle: open it once with
``FCS_IOC_OPEN_SESSION`` and close it with ``FCS_IOC_CLOSE_SESSION`` (also
performed automatically when the file descriptor is closed, including on
process exit). Only one session may be open at a time across the whole
device, and it belongs to the file description that opened it: other files
cannot run commands on it or close it. Opens from other files fail with
``EBUSY`` until the session is closed. A descriptor shared through ``fork()``
or ``dup()`` refers to the same file description and therefore shares the
session. The per-request context ID is managed by the kernel internally
and is not part of the user ABI.

This driver exposes two FCS operations:

1. The Secure Data Object Service (SDOS) encrypts and decrypts data at rest.
   The SDM derives the working key from a device-unique SDOS root key that is
   provisioned in the factory and never leaves the secure boundary, so the host
   never handles raw key material. A primary use case is black-key
   provisioning.

2. The RNG reads random bytes from the SDM SP 800-90A DRBG.

Why a dedicated ioctl
=====================

SDOS seals and unseals arbitrary application data of up to 32 KiB, not keys of
a bounded size, so the keyring payload limits of the trusted-keys subsystem do
not apply to it. The object it produces is a firmware-defined container rather
than a generic AEAD output, no key is ever set from the host so the crypto API
has nothing to bind a transform to, and the SDM returns per-operation status
values that must reach the caller alongside a valid result.

On Agilex 5 the random number generator uses the same single crypto session as
SDOS, so it is not registered with hw_random. ``/dev/hwrng`` would return data
only while some process held that session, and holding the session for the
generator would block SDOS. ``FCS_IOC_RANDOM`` serves the owner of the session
instead.

Device node
===========

The driver registers a misc device::

    /dev/socfpga-fcs

Opening it takes a reference on the driver state. If the driver is unbound
while the file is open, ``FCS_IOC_OPEN_SESSION``, ``FCS_IOC_SDOS`` and
``FCS_IOC_RANDOM`` fail with ``ENODEV`` rather than tearing the file
descriptor out from under the caller. ``FCS_IOC_CLOSE_SESSION`` does not
return ``ENODEV``.

Session Management
=================================

FCS_IOC_OPEN_SESSION
--------------------

.. c:macro:: FCS_IOC_OPEN_SESSION

.. kernel-doc:: include/uapi/misc/socfpga-fcs-crypto.h
   :doc: FCS_IOC_OPEN_SESSION

FCS_IOC_CLOSE_SESSION
---------------------

.. c:macro:: FCS_IOC_CLOSE_SESSION

.. kernel-doc:: include/uapi/misc/socfpga-fcs-crypto.h
   :doc: FCS_IOC_CLOSE_SESSION

Secure Data Object Service (SDOS)
=================================

The SDM derives the working key from a device-unique SDOS root key that is
provisioned in the factory and never leaves the secure boundary, so the host
never handles raw key material. A primary use case is black-key provisioning.

An SDOS object consists of a 40-byte firmware-defined header, the payload, and
for an encrypted object a trailing 48-byte HMAC. The payload is between 32 and
32672 bytes.

==================  ==================  ==============
``op_mode``         ``src_size`` range  Maximum output
==================  ==================  ==============
``1`` (encrypt)     72 .. 32712 bytes   32760 bytes
``0`` (decrypt)     120 .. 32760 bytes  32712 bytes
==================  ==================  ==============

Size the output buffer for the maximum shown above. On success the kernel
writes the exact produced length to ``dst_size``. On failure ``dst_size`` is
left unchanged.

.. kernel-doc:: include/uapi/misc/socfpga-fcs-crypto.h
   :identifiers: fcs_ioc_sdos

FCS_IOC_SDOS
------------

.. c:macro:: FCS_IOC_SDOS

.. kernel-doc:: include/uapi/misc/socfpga-fcs-crypto.h
   :doc: FCS_IOC_SDOS

``FCS_IOC_SDOS`` returns ``EINVAL`` when ``dst`` is NULL, ``src_size`` is
outside the range above for ``op_mode``, ``op_mode`` is other than ``0`` or
``1``, or ``flags`` or ``reserved`` is not zero.

``EMSGSIZE`` means the output did not fit in ``dst``. The operation itself
succeeded and ``error_code`` holds the SDM status, but the result is
discarded and ``dst_size`` is left unchanged.

SDOS status values
------------------

``error_code`` carries the SDM status. Set it to 0 before the call. The
kernel writes it when the request reached the SDM and leaves it unchanged
otherwise. SDOS is the only command where a non-zero status can still mean
success: the two decrypt statuses below are successes with a warning and
are handled like status 0, so ``dst_size`` is the produced length and the
plaintext is in ``dst``.

======= ================================================================
Status  Description
======= ================================================================
0x000   The operation completed successfully.
0x102   Decryption succeeded; reprovisioning the key is recommended.
0x103   Decryption succeeded, but not with the latest key.
======= ================================================================

Any other non-zero status is fatal and the ioctl fails with ``EIO``.

Random Number Generator (RNG)
=================================

``FCS_IOC_RANDOM`` reads random bytes from the SDM SP 800-90A DRBG. It runs
on the same session as SDOS: the file must have opened it with
``FCS_IOC_OPEN_SESSION``.

The SDM puts a 12-byte header in front of the random bytes, inside the
requested ``size``. The kernel checks and removes it, so request 12 bytes
more than you need. Every non-zero SDM status fails with ``EIO``; unlike
SDOS, this ioctl has no warning status.

.. kernel-doc:: include/uapi/misc/socfpga-fcs-crypto.h
   :identifiers: fcs_ioc_random

FCS_IOC_RANDOM
--------------

.. c:macro:: FCS_IOC_RANDOM

.. kernel-doc:: include/uapi/misc/socfpga-fcs-crypto.h
   :doc: FCS_IOC_RANDOM

Common errors
=============

On success the ioctl returns 0. On error it returns -1 and ``errno`` is set.

=========== ================================================================
Error       Description
=========== ================================================================
EFAULT      One of the supplied addresses was not accessible.
ENOMEM      Staging buffers could not be allocated.
ENODEV      The device was unbound while the file descriptor was open.
            Returned by ``FCS_IOC_OPEN_SESSION``, ``FCS_IOC_SDOS`` and
            ``FCS_IOC_RANDOM``. ``FCS_IOC_CLOSE_SESSION`` is unaffected.
ENOTCONN    ``FCS_IOC_SDOS`` or ``FCS_IOC_RANDOM`` was issued with no
            crypto session open. Open one first with ``FCS_IOC_OPEN_SESSION``.
EPERM       ``FCS_IOC_SDOS``, ``FCS_IOC_RANDOM``, or
            ``FCS_IOC_CLOSE_SESSION`` was issued on a session owned by
            another file.
EBUSY       ``FCS_IOC_OPEN_SESSION`` was issued while a session was already
            open. Retry once that session is closed.
EIO         The SDM reported a fatal error after the request reached it.
            ``error_code`` holds the status. A transport failure that never
            reaches the SDM leaves ``error_code`` unchanged.
ETIMEDOUT   The SDM did not complete the request within the service
            request timeout. ``error_code`` is left unchanged because no
            SDM status was reported.
EINTR       A signal arrived while waiting for another request to finish.
            Only one SDM transaction is in flight at a time.
ENOTTY      ``cmd`` was not one of the ioctls documented here.
=========== ================================================================

Userspace usage
===============

A sample userspace application demonstrating these ioctls can be found at
`Git Repository - altera-fpga/libfcs <https://github.com/altera-fpga/libfcs>`_

Each example opens its own session, runs one ioctl, and closes the session.
Add a further operation as another example here.

SDOS Decrypting an object
-------------------------

.. code-block:: c

    #include <fcntl.h>
    #include <stdint.h>
    #include <stdio.h>
    #include <unistd.h>
    #include <sys/ioctl.h>
    #include <misc/socfpga-fcs-crypto.h>

    int decrypt_object(const void *in, __u32 in_len)
    {
            __u8 out[32712];                /* maximum decrypt output */
            int ret = 0;
            int fd;

            struct fcs_ioc_sdos arg = {
                    .src        = (__u64)(uintptr_t)in,
                    .src_size   = in_len,
                    .dst        = (__u64)(uintptr_t)out,
                    .dst_size   = sizeof(out),
                    .op_mode    = 0,        /* decrypt */
                    .error_code = 0,        /* set to 0; kernel writes the SDM status */
                    .flags      = 0,
                    .reserved   = 0,
            };

            fd = open("/dev/socfpga-fcs", O_RDWR);
            if (fd < 0) {
                    fprintf(stderr, "open failed: %m\n");
                    return -1;
            }

            if (ioctl(fd, FCS_IOC_OPEN_SESSION, NULL) != 0) {
                    fprintf(stderr, "open session failed: %m\n");
                    ret = -1;
                    goto done;
            }

            if (ioctl(fd, FCS_IOC_SDOS, &arg) == 0)
                    /* arg.dst_size bytes of plaintext in out */
                    write(STDOUT_FILENO, out, arg.dst_size);
            else {
                    fprintf(stderr, "SDOS failed: %m, SDM status 0x%x\n",
                            arg.error_code);
                    ret = -1;
            }

            ioctl(fd, FCS_IOC_CLOSE_SESSION, NULL);

    done:
            close(fd);
            return ret;
    }

Reading random bytes
--------------------

``size`` includes the 12-byte SDM header. On success it is the number of
random bytes written:

.. code-block:: c

    #include <fcntl.h>
    #include <stdint.h>
    #include <stdio.h>
    #include <unistd.h>
    #include <sys/ioctl.h>
    #include <misc/socfpga-fcs-crypto.h>

    int read_random(void)
    {
            __u8 rng[64];
            int ret = 0;
            int fd;

            struct fcs_ioc_random rnd = {
                    .dst        = (__u64)(uintptr_t)rng,
                    .size       = sizeof(rng) + 12, /* header plus random bytes */
                    .error_code = 0,
                    .flags      = 0,
                    .reserved   = 0,
            };

            fd = open("/dev/socfpga-fcs", O_RDWR);
            if (fd < 0) {
                    fprintf(stderr, "open failed: %m\n");
                    return -1;
            }

            if (ioctl(fd, FCS_IOC_OPEN_SESSION, NULL) != 0) {
                    fprintf(stderr, "open session failed: %m\n");
                    ret = -1;
                    goto done;
            }

            if (ioctl(fd, FCS_IOC_RANDOM, &rnd) == 0)
                    /* rnd.size random bytes in rng */
                    write(STDOUT_FILENO, rng, rnd.size);
            else {
                    fprintf(stderr, "RNG failed: %m, SDM status 0x%x\n",
                            rnd.error_code);
                    ret = -1;
            }

            ioctl(fd, FCS_IOC_CLOSE_SESSION, NULL);

    done:
            close(fd);
            return ret;
    }
