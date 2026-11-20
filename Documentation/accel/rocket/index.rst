.. SPDX-License-Identifier: GPL-2.0-only

=====================================
 accel/rocket Rockchip NPU driver
=====================================

The accel/rocket driver supports the Neural Processing Units (NPUs) inside some
Rockchip SoCs such as the RK3588. Rockchip calls it RKNN and sometimes RKNPU.

The hardware is described in chapter 36 in the RK3588 TRM.

This driver just powers the hardware on and off, allocates and maps buffers to
the device and submits jobs to the frontend unit. Everything else is done in
userspace, as a Gallium driver (also called rocket) that is part of the Mesa3D
project.

Hardware currently supported:

* RK3588

.. _rocket-usage-stats:

Rocket DRM client usage stats implementation
============================================

The accel/rocket driver implements the DRM client usage stats specification as
documented in :ref:`drm-client-usage-stats`.

The NPU cores are reported as a single engine, npu, with a capacity equal to the
number of cores bound to the driver. The time is summed over all cores and is
accounted by the DRM GPU scheduler, from when a job is handed to a core until
its fence signals.

Example of the output showing the implemented key value pairs:

::

        pos:	0
        flags:	02400002
        mnt_id:	33
        ino:	755
        drm-driver:	rocket
        drm-client-id:	263
        drm-engine-npu:	2384122043 ns
        drm-engine-capacity-npu:	3
        drm-total-memory:	24216 KiB
        drm-shared-memory:	0
        drm-active-memory:	3000 KiB
