.. SPDX-License-Identifier: GPL-2.0

=====================================
Compute Express Link: Type2 unwinding
=====================================

The CXL subsystem relies on the linux kernel device abstraction for representing
the different componentes building up the subsystem itself. The core or root
devices of the subsystem are created from data coming through ACPI and are not
discussed in this document, with the target being Type2 devices and the binding
and unbinding of those physical devices into the CXL subsystem.

Along with logical devices come CXL drivers which allow to perform this binding
and unbinding through usual kernel probe mechanisms. Moreover, current CXL
subsystem design relies on devres (managed resources) kernel functionality
linking actions to device unbinding from drivers helping with all the unwinding
required.

When a device is unbound the kernel will first invoke those devm actions linked
to the device and then, if there is no further references to the device kobject,
it will be released or freed. This implies actions linked to the unbinding
happen at the unbinding time but the final device release can happen at a later
time. Furthermore, those actions can lead to other related objects to be removed
as well as their existence depends on the current one being removed. For a Type2
device doing CXL initialization, these are the objects created with order from
left to right and with dependencies in the opposite direction:


  cxl_memdev --> endpoint (cxl_port) --> cxl_decoder --> cxl_region


A CXL region defines the Host physical range where the device memory (HDM) is
mapped and someone, a client, will likely be using it somehow. For a Type2 this
client is the Type2 "generic" driver, like a network driver using CXL for some
kind of acceleration. For a Type3 the client could be the kernel memory
management or some user space functionality using such a physical range through
a dax device, with the driver taking over the device being the CXL core mem
driver. Note this last driver is also used in Type2 for the cxl_memdev created,
as next paragraph does explain.

The above object chain is created when a new memdev device is added to the
kernel device core and such a device binding to the cxl_mem driver. This will
trigger port(s) creation, at least one, a cxl_port device which will bind to
the cxl_port driver when added to the kernel device core. For a decoder only a
device is created (or as many as decoders advertises the Type2 device) but no
binding as there is no decoder driver to bind to. Finally, the region device
will be automatically created during initialization for current Type2 devices
expectation (this is called autodiscovery and relies on the system BIOS doing
the proper physical HDM decoders programming, but work for supporting adhoc
region creation is in the way) and it will bind to the cxl_region driver. Once
there exists a driver bound to a device, it can be unbound through the sysfs
files created by default by the kernel device core.


Unwinding expectation
=====================

One could think a Type2 driver creating all those objects should control the
unwinding of all of them, not necessarily because some driver action but maybe
because the kernel signals the driver about that necessity. However, with the
current design those objects can end up being unbound through different paths:

 1) The pci device owning the Type2 CXL "device" unbinds from its driver.
 2) The type2 driver is removed triggering the pci device unbinding.
 3) The cxl memdev is unbound from the cxl mem driver through sysfs.
 4) The cxl endpoint port is unbound from the cxl port driver through systfs.
 5) The cxl_region is unbound from the cxl region driver through sysfs.
 8) Root port linked to the device is unbound frmo the cxl port through sysfs.
 9) cxl acpi kernel module is removed.

The first two cases go through the driver remove code path allowing a Type2
aware driver to stop using the CXL region memory range while all the CXL
objects are still there. Devm actions will start the CXL unwinding just after
that code path is executed with the cxl_memdev object being the first one
getting the unwinding signal, but the order here is not relevant as there is
no client using the CXL region after the driver exit code path execution.

The next cases rely on devm actions linked to those logical CXL devices created
and depending on each of them, the order changes ... for a Type3 device. A Type2
needs the first step in any unwinding chain to be the Type2 driver stopping
the consumption of the HPA, so devm action are different for obtaining just
this deterministic order in any case. This implies the code linked to some
devm actions are explicitly invoked by the unwinding code at the right point.
In other words, the unwinding relies on both, devm and explicit calls.


Visualizing the different unwinding cases
=========================================

For helping with the debugging and/or understanding of current Type2, or even
Type3 devices, unwinding some tracepoints are available for enabling them all:


   # echo 1 > /sys/kernel/debug/tracing/events/cxl_unwinding/enable

or individually as for example:

   # echo 1 > /sys/kernel/debug/tracing/events/cxl_unwinding/cxl_memdev_release/enable

	or

   # echo "cxl_unwinding:cxl_memdev_release" > /sys/kernel/debug/tracing/set_event
