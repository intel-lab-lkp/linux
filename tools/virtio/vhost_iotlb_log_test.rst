.. SPDX-License-Identifier: GPL-2.0-only

Vhost IOTLB used-ring log test
==============================

``vhost_iotlb_log_test`` checks that vhost-net marks both guest pages
dirty when a used-ring element crosses two device IOTLB mappings. It
also checks a one-mapping control. The test needs ``/dev/vhost-net`` and
an up TAP device named ``vhost-log-tap`` owned by the test user. Run it in
a disposable VM, where an administrator can prepare the device::

  ip tuntap add dev vhost-log-tap mode tap user testuser
  ip link set vhost-log-tap up
  chmod 666 /dev/vhost-net

Build and run as ``testuser``::

  make -C tools/virtio vhost_iotlb_log_test
  tools/virtio/vhost_iotlb_log_test

The test user acts as the vhost owner and writes the ring in place of a
guest. It enables ``VHOST_F_LOG_ALL``, ``VHOST_VRING_F_LOG`` and
``VIRTIO_F_ACCESS_PLATFORM``. A failed bitmap assertion returns nonzero.
