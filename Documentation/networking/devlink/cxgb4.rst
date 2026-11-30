.. SPDX-License-Identifier: GPL-2.0

=====================
cxgb4 devlink support
=====================

This document describes the devlink features implemented by the ``cxgb4``
device driver.

Parameters
==========

.. list-table:: Generic parameters implemented
   :widths: 5 5 90

   * - Name
     - Mode
     - Notes
   * - ``enable_rdma``
     - runtime
     - Controls whether the RDMA upper layer driver (iw_cxgb4) is attached
       to the adapter. Disabling it has the same effect as unloading
       iw_cxgb4, but only for this adapter, the netdevs and their
       configuration stay. There's one RDMA device for all ports of the
       adapter. If iw_cxgb4 isn't loaded, enabling it lets iw_cxgb4 attach
       once it's loaded. Disabling it is refused while user space
       applications use an RDMA device of iw_cxgb4, as iw_cxgb4 can't detach
       them, also if they use the RDMA device of another adapter; an
       application opening the device during the detach makes it wait until
       the device is closed. Only available for adapters with offload
       support.
