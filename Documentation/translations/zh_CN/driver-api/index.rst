.. SPDX-License-Identifier: GPL-2.0

.. include:: ../disclaimer-zh_CN.rst

:翻译:

 司延腾 Yanteng Si <siyanteng@loongson.cn>

:校译:

========================
Linux驱动实现者的API指南
========================

内核提供了各种各样的接口来支持设备驱动的开发。这份文档只是对其中一些接口进行了
一定程度的整理——希望随着时间的推移，它能变得更好！可用的小节可以在下面看到。

驱动程序作者的一般信息
======================

本节收录的文档，在设备驱动开发过程中大多会有用处。

Todolist:

* basics
* driver-model/index
* device_link
* infrastructure
* ioctl
* pm/index

实用的支持库
============

本节收录的文档，在设备驱动开发过程中大多会有用处。

.. toctree::
   :maxdepth: 1

   io_ordering

Todolist:

* early-userspace/index
* connector
* device-io
* devfreq
* dma-buf
* component
* io-mapping
* uio-howto
* vfio-mediated-device
* vfio
* vfio-pci-device-specific-driver-acceptance

总线级文档
==========

Todolist:

* auxiliary_bus
* cxl/index
* eisa
* firewire
* i3c/index
* isa
* men-chameleon-bus
* pci/index
* rapidio/index
* slimbus
* usb/index
* virtio/index
* vme
* w1
* xillybus

特定子系统的 API
================

.. toctree::
   :maxdepth: 1

   gpio/index
   media/index
   phy/index

Todolist:

* 80211/index
* acpi/index
* backlight/lp855x-driver.rst
* clk
* coco/index
* console
* crypto/index
* dmaengine/index
* dpll
* edac
* extcon
* firmware/index
* fpga/index
* frame-buffer
* aperture
* generic-counter
* generic_pt
* hsi
* hte/index
* hw-recoverable-errors
* i2c
* iio/index
* infiniband
* input
* interconnect
* ipmb
* ipmi
* issei/index
* libata
* mailbox
* md/index
* mei/index
* memory-devices/index
* message-based
* misc_devices
* miscellaneous
* mmc/index
* mtd/index
* mtdnand
* nfc/index
* ntb
* nvdimm/index
* nvmem
* parport-lowlevel
* pin-control
* pldmfw/index
* pps
* ptp
* pwm
* pwrseq
* regulator
* reset
* rfkill
* s390-drivers
* scsi
* serial/index
* sm501
* soundwire/index
* spi
* surface_aggregator/index
* switchtec
* sync_file
* target
* tee
* thermal/index
* tty/index
* wbrf
* wmi
* xilinx/index
* zorro

.. only::  subproject and html

   Indices
   =======

   * :ref:`genindex`
