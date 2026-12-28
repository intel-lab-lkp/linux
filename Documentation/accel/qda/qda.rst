.. SPDX-License-Identifier: GPL-2.0-only

=====================================
Qualcomm DSP Accelerator (QDA) Driver
=====================================

Introduction
============

The QDA driver is a DRM accel driver for Qualcomm's Hexagon DSPs. It provides
an interface for offloading workloads such as AI inference, computer vision,
audio processing and sensor processing to the DSPs on Qualcomm SoCs. It
speaks the FastRPC protocol to the DSP over RPMsg and uses the DRM GEM and
PRIME infrastructure for buffer management.

The driver binds to the devicetree nodes described by
``Documentation/devicetree/bindings/misc/qcom,fastrpc.yaml``.

Relationship to the FastRPC Driver
==================================

Qualcomm SoCs currently offload DSP work through ``drivers/misc/fastrpc.c``,
a misc character device driver that predates the DRM accel subsystem. QDA is
intended to replace it.

To keep existing user space working, the ``qda_fastrpc_shim`` module
(``CONFIG_DRM_ACCEL_QDA_FASTRPC_SHIM``) registers the same
``/dev/fastrpc-<dsp>`` (and, where applicable, ``/dev/fastrpc-<dsp>-secure``)
device nodes and translates the legacy ioctls onto QDA sessions. The shim
holds only the legacy ABI handling; the protocol, buffer and session logic
all live in the QDA core.

QDA and ``CONFIG_QCOM_FASTRPC`` bind the same devicetree nodes and create the
same device nodes, so the two drivers are mutually exclusive: ``QCOM_FASTRPC``
depends on ``DRM_ACCEL_QDA=n``. This Kconfig dependency is between the two
*drivers*; it does not apply to the shim.

With QDA and the shim built, a DSP domain therefore has both interfaces at
once: one ``/dev/accel/accelN`` node and the legacy ``/dev/fastrpc-*``
node or nodes. Both are backed by the same QDA core and the same DSP channel.
A session is one open file. Sessions are never shared between the two
interfaces, and a buffer or a DSP process created on one file is not
reachable from another, whichever node it was opened from. Once the shim has
reached parity with the legacy ABI, ``drivers/misc/fastrpc.c`` is to be
removed.

The shim keeps the legacy secure and non-secure node model. A DSP domain is
secure unless its devicetree node has ``qcom,non-secure-domain``. ADSP, MDSP
and SDSP get a single node, ``/dev/fastrpc-<dsp>`` or
``/dev/fastrpc-<dsp>-secure`` according to the domain. CDSP and GDSP, which
support unsigned protection domains, always get both nodes. On a secure
domain, a client that opened the non-secure node may only create an unsigned
protection domain, and only on a DSP that supports them. As in the legacy
driver, access to either node is controlled by the node's file permissions.

Architecture
============

The QDA driver consists of the following blocks:

1.  **Core driver** (``qda_drv``): device registration, per-open session
    state and DRM accel integration.
2.  **Transport** (``qda_rpmsg``): binds to the DSP's RPMsg channel and sends
    and receives FastRPC messages.
3.  **SoC data** (``qda_soc``): per-SoC parameters such as the position of
    the stream ID in a DSP address and the supported DMA address width.
4.  **Context banks** (``qda_cb``): a platform device for each
    ``qcom,fastrpc-compute-cb`` child node of the DSP's devicetree node.
    Each such device owns one SMMU context bank and is the device that
    buffers are allocated from. No driver binds to it: the driver sets its
    DMA configuration up itself, which is what gives it its IOMMU domain. A
    context bank whose SMMU has not probed yet defers the channel probe; one
    that cannot be configured at all is dropped, and the channel comes up
    with the remaining banks. The context bank devices are created before
    the accel device is registered and destroyed after it is unplugged, so
    user space can never reach a context bank that does not exist.
5.  **Memory manager** (``qda_memory_manager``, ``qda_memory_dma``): tracks
    the context banks and allocates DMA-coherent memory from the one
    assigned to a session.
6.  **GEM** (``qda_gem``, ``qda_prime``): GEM buffer objects, mmap and PRIME
    import.
7.  **FastRPC core** (``qda_fastrpc``): argument marshalling, invocation
    contexts and the DSP process management calls.
8.  **Legacy interface** (``qda_legacy_ops``, ``qda_fastrpc_shim``): the
    compatibility layer described above. The shim is a separate module, so
    the entry points it may call are collected in one exported table rather
    than reached individually; that way the driver does not depend on the
    shim, and neither has to reimplement what the other does.

Memory Management
=================

Buffers are GEM objects backed by DMA-coherent memory allocated through the
session's context bank device, so their DMA address is an address in that
context bank's SMMU address space.

A session is one open file: either an ``/dev/accel/accel*`` file or, with
the shim, a ``/dev/fastrpc-*`` one. It is assigned one context bank on its
first buffer allocation or import. If no context bank can take it, the
operation fails with ``-EBUSY``.

A context bank is exclusive to one session, so one session cannot reach
another's buffers through an address the DSP accepts. The ADSP is the one
exception: it has too few context banks to give every process one, and the
FastRPC daemons hold a session each, so its last context bank serves up to
five sessions rather than refuse them. Those sessions share that bank's SMMU
address space, and the DSP sees them under the same stream ID, so they are
not isolated from each other. A bank that may be shared is only used once
every exclusive bank is taken, so sessions are kept apart for as long as
there is a bank to keep them apart in.

Buffer arguments to every ioctl are identified by a GEM handle together with
an offset and a length within that buffer. No ioctl takes a user pointer to
buffer contents or a DMA-BUF file descriptor. To use a buffer from another
driver, user space imports its DMA-BUF with ``DRM_IOCTL_PRIME_FD_TO_HANDLE``
first. Imported buffers must be contiguous in the context bank's address
space, because the DSP is given a single base address per buffer; other
imports are rejected.

Every offset and length is checked against the size of the named buffer, and
an argument that has no buffer never carries an address to the DSP.

The DSP manages its own virtual address space. The AP side only maps buffers
into the SMMU context bank through the DMA API, so QDA does not use
``drm_gpuvm``.

Lifetime and Teardown
=====================

The DSP channel can disappear at any time, and buffers can outlive the file
they were allocated from, so the driver follows one set of rules:

* A GEM object holds a reference on the context bank it was allocated from,
  and on that context bank's device. A context bank is returned to the free
  pool only once the last buffer allocated or imported from it is gone, even
  if the session that owned it has already been closed. This is the normal
  case on process exit, where file descriptors are closed in ascending order
  and the device node is closed before the DMA-BUFs taken from it.
* A DSP mapping made with ``DRM_IOCTL_QDA_REMOTE_MMAP`` holds a reference on
  the buffer it maps, so the buffer cannot be freed while the DSP still has
  it mapped. Closing the GEM handle while a mapping exists is allowed; the
  memory is released when the mapping is removed, at the latest when the
  file is closed.
* Closing the file releases the DSP process, and the DSP drops every mapping
  it held for that process, so the mappings a session still has are not
  taken down one by one first: the DSP refuses an unmap issued for a process
  that is going away, and releasing the buffer after such a refusal would
  leave the DSP using memory that has been freed. The buffers are released
  once the process has gone.
* A request that takes DSP-side state down - releasing a process, removing a
  mapping - is waited for uninterruptibly, because the memory behind it is
  released as soon as the request returns and the close of a killed client
  runs with a fatal signal already pending. That wait is bounded by a
  timeout, so a DSP that never answers cannot hang the exiting task.
* Everything the driver needs for the lifetime of the accel device, the
  memory manager and its locks included, shares the ``drm_device``
  lifetime rather than the lifetime of the RPMsg binding.
* An ioctl runs inside a ``drm_dev_enter()`` section while it touches device
  resources, but not while it waits for the DSP, so an unplug is never
  stalled behind a DSP round trip. A wait that is interrupted by an unplug
  fails with ``-EPIPE``.
* On RPMsg removal the driver unplugs the accel device first, so no new
  ioctl can start, then fails the invocations that are still outstanding,
  then flushes the work that completes them, then releases the context banks
  and finally the memory manager. Nothing is freed while an ioctl can still
  reach it.

User-Space API
==============

The driver exposes the following ioctls, defined in
``include/uapi/drm/qda_accel.h``. Every argument structure has a fixed size,
and fields that the selected operation does not use must be zero. The driver
rejects a non-zero value in an unused field, and an unknown selector, with
``-EINVAL``, so user space can rely on an error rather than on silently
ignored input when it runs on an older kernel.

``DRM_IOCTL_QDA_QUERY``
    Query a property of the DSP selected by ``query_type``. The payload of
    each query type is a member of a fixed-size union, documented in the
    UAPI header together with the fields that type uses, so adding a query
    type never changes the size or layout of the structure.

    ``QDA_QUERY_DSP_NAME`` returns the domain name (for example ``cdsp``),
    which is how user space picks the right ``/dev/accel/accel*`` node.
    ``QDA_QUERY_DSP_CAPABILITIES`` returns the value of the DSP capability
    selected by ``attribute_id``. Capabilities are cached per device after
    the first successful query and the cache is dropped when the DSP
    restarts.

``DRM_IOCTL_QDA_GEM_CREATE``
    Allocate a GEM buffer object and return its handle.

``DRM_IOCTL_QDA_GEM_MMAP_OFFSET``
    Return the offset to pass to ``mmap()`` on the accel file descriptor to
    map a GEM buffer object. Imported buffers cannot be mapped this way.

``DRM_IOCTL_QDA_REMOTE_SESSION_CREATE``
    Create a user process on the DSP from an ELF image given as a GEM handle.
    The kernel does not parse, relocate or execute the image; it hands it to
    the DSP, which enforces its own signing policy.

    As in the legacy driver, the right to create a signed process comes from
    the permissions of the device node that was opened, not from a
    capability. The accel node corresponds to the legacy secure node: a
    client that can open ``/dev/accel/accel*`` may create a signed or an
    unsigned process, so distributions should give it the same permissions
    they give ``/dev/fastrpc-<dsp>-secure``. Clients that should be limited
    to unsigned processes use the shim's non-secure node.

``DRM_IOCTL_QDA_REMOTE_MMAP`` / ``DRM_IOCTL_QDA_REMOTE_MUNMAP``
    Create or remove a persistent mapping of a buffer in the DSP's address
    space. ``request`` selects between mapping a whole buffer, optionally at
    a hinted address (``QDA_REQUEST_MMAP``), and mapping a region with SMMU
    attributes (``QDA_REQUEST_MEM_MAP``).

    ``DRM_IOCTL_QDA_REMOTE_MMAP`` returns a mapping handle. The unmap takes
    that handle, not an address and a length, so the driver does not have to
    trust user space to describe a mapping it already knows about.

    A mapping holds a reference on the buffer it maps, so the GEM handle may
    be closed while the mapping exists. Mappings that are still present when
    the file is closed are dropped by the DSP when it releases the session's
    process, and their buffers are released after that.

``DRM_IOCTL_QDA_REMOTE_INVOKE``
    Call a method on the DSP. This is the main execution primitive.

    The scalars value ``sc`` selects the method and describes the arguments:
    bits 28..24 are the method index, bits 23..16 the number of input
    buffers, bits 15..8 the number of output buffers, bits 7..4 the number
    of input handles and bits 3..0 the number of output handles. ``args``
    points to an array with one entry per argument, in that order, each
    naming a buffer by GEM handle together with an offset and a length
    within it.

    The handles must stay open for the duration of the call. Buffers are
    given to the DSP by their SMMU addresses, so they do not need a prior
    ``REMOTE_MMAP``; use ``REMOTE_MMAP`` for buffers the DSP keeps using
    across calls.

    The call is synchronous. The ioctl returns once the DSP has replied,
    with the DSP's own status translated to an errno, so there is no
    submit-and-fence step: unlike the other accel drivers this UAPI has no
    job, queue or syncobj objects.

    Remote handle 1 is reserved for the process and protection domain
    management calls the kernel issues itself. An invocation on it from user
    space is rejected with ``-EPERM``.

``DRM_IOCTL_QDA_REMOTE_SESSION_ATTACH``
    Attach the session to an existing protection domain instead of creating
    a user process: ``QDA_ATTACH_ROOT_PD``, ``QDA_ATTACH_AUDIO_PD`` or
    ``QDA_ATTACH_SENSORS_PD``. These domains have no node-permission
    equivalent on a single accel node, so an attach requires
    ``CAP_SYS_ADMIN``. It fails with ``-EBUSY`` if a process has already been
    created on the session, and a create on a session that has attached
    fails the same way. The first Audio PD attach on a device additionally
    hands the DSP the remote heap reserved for it in the devicetree; later
    attaches reuse it.

``DRM_IOCTL_QDA_SET_OPTION``
    Set a session option. ``QDA_SET_OPTION_POLL_MODE`` switches a dynamic
    invocation in a user PD between waiting for an interrupt-based reply and
    polling shared memory for completion, trading CPU cycles for lower
    round-trip latency. Rejected with ``-EOPNOTSUPP`` on DSPs that do not
    support polling, and silently falls back to waiting for an invocation
    whose payload the DSP cannot write the completion flag into.

Usage Example
=============

The kernel never takes machine code. A compute kernel is a function in a
shared object built for the DSP and loaded *by the DSP*; QDA carries only the
request to load it and the requests to call into it. Every step below is a
call the client makes itself - the driver issues nothing on a client's behalf
except the process create and release.

Assume a compiled ``libexample_skel.so`` providing ``example_sum(in, out)``,
which reads one buffer and writes another.

1.  **Pick the node.** Open each ``/dev/accel/accel*`` in turn and issue
    ``DRM_IOCTL_QDA_QUERY`` with ``QDA_QUERY_DSP_NAME``; keep the one whose
    name is the wanted domain, for example ``cdsp``::

        fd = open("/dev/accel/accel0", O_RDWR);
        q = { .query_type = QDA_QUERY_DSP_NAME };
        ioctl(fd, DRM_IOCTL_QDA_QUERY, &q);     /* q.dsp_name == "cdsp" */

2.  **Create the DSP process.** The DSP's process loader needs its own ELF
    image, a separate artefact from the compute kernel. Put it in a buffer
    and hand the handle over::

        c = { .size = elf_size };
        ioctl(fd, DRM_IOCTL_QDA_GEM_CREATE, &c);
        o = { .handle = c.handle };
        ioctl(fd, DRM_IOCTL_QDA_GEM_MMAP_OFFSET, &o);
        p = mmap(NULL, elf_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, o.offset);
        memcpy(p, elf_image, elf_size);

        init = { .filehandle = c.handle, .filelen = elf_size };
        ioctl(fd, DRM_IOCTL_QDA_REMOTE_SESSION_CREATE, &init);

    The kernel does not parse, relocate or execute the image; the DSP does,
    and applies its own signing policy to it.

3.  **Load the shared object.** This is where the compute kernel arrives on
    the DSP, and it happens through ``DRM_IOCTL_QDA_REMOTE_INVOKE`` like any
    other call - there is no dedicated ioctl for it. Remote handle 0 is the
    DSP's loader interface; invoking its open method with the name of the
    shared object returns a remote handle for that object, which later
    invocations use::

        /* name in an input buffer, returned handle in an output buffer */
        args[0] = { .handle = name_bo,   .offset = 0, .length = strlen(name) + 1 };
        args[1] = { .handle = handle_bo, .offset = 0, .length = sizeof(__u32) };
        inv = { .handle = 0, .sc = SC(OPEN, 1, 1, 0, 0), .args = args };
        ioctl(fd, DRM_IOCTL_QDA_REMOTE_INVOKE, &inv);
        example_handle = *(__u32 *)handle_bo_map;

    The DSP resolves and loads ``libexample_skel.so`` itself, from its own
    search path or from a file the client has mapped for it with
    ``DRM_IOCTL_QDA_REMOTE_MMAP``. The kernel sees only the name.

4.  **Allocate the argument buffers.** Each is a GEM object, created as in
    step 2 or imported from another driver with
    ``DRM_IOCTL_PRIME_FD_TO_HANDLE``. There is no bind step: a buffer is
    reachable by the DSP for the duration of an invocation that names it,
    because the invocation carries its SMMU address.

5.  **Call the compute kernel.** One ``args`` entry per argument, in the
    order the scalars word describes, each naming a buffer by handle with an
    offset and a length inside it::

        args[0] = { .handle = in_bo,  .offset = 0, .length = n * sizeof(int) };
        args[1] = { .handle = out_bo, .offset = 0, .length = n * sizeof(int) };
        inv = { .handle = example_handle,
                .sc = SC(SUM, 1, 1, 0, 0),      /* 1 input, 1 output buffer */
                .args = args };
        ioctl(fd, DRM_IOCTL_QDA_REMOTE_INVOKE, &inv);

    The ioctl returns when the DSP has replied, so there is nothing to wait
    on afterwards: on return the output buffer holds the result and a client
    that mapped it simply reads it. A DSP-side failure is returned as an
    errno.

6.  **Keep a buffer mapped, if it is reused.** A buffer the DSP uses across
    many calls - a weight blob, or the shared object file itself - is mapped
    once with ``DRM_IOCTL_QDA_REMOTE_MMAP`` and removed with
    ``DRM_IOCTL_QDA_REMOTE_MUNMAP`` and the handle that returned.

7.  **Clean up.** Closing ``fd`` releases the DSP process, which makes the DSP
    drop any mapping still present, and frees the session's buffers and its
    context bank. ``DRM_IOCTL_QDA_REMOTE_SESSION_RELEASE`` does the process
    part on its own.

Steps 3 and 5 are the same ioctl with a different remote handle, which is the
whole of the execution model: an invocation is a synchronous remote procedure
call rather than a submission.

DSP Restart
===========

When the DSP's RPMsg channel goes away, for example because the remote
processor is stopped or crashes, invocations still waiting for a reply fail
with ``-EPIPE`` and later ioctls fail with ``-ENODEV``. The DSP comes back
as a new accel device, possibly with a different minor number, so user space
has to close the file descriptor and repeat discovery. Cached DSP
capabilities are dropped with the device, so a query on the new device
reaches the DSP again.

Debugging
=========

The driver's debug messages use the DRM driver debug category. Enable them
with:

.. code-block:: bash

    echo 0x2 > /sys/module/drm/parameters/debug

or, where ``drm`` is built in, with ``drm.debug=0x2`` on the kernel command
line.

Testing
=======

The driver is exercised with the ``fastrpc_test`` utility from the
open-source FastRPC user-space library, built with the open-source QAIC IDL
compiler:

* FastRPC library: https://github.com/qualcomm/fastrpc
* QAIC compiler: https://github.com/qualcomm/QAIC

For example, to run the tests on the CDSP with an unsigned process domain:

.. code-block:: bash

    fastrpc_test -d 3 -U 1 -t linux -a v68
