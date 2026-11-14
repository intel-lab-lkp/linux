.. SPDX-License-Identifier: GPL-2.0

Kernel driver marvel-env
========================

Supported systems:

  * Marvel (EV7) AlphaServers: the GS1280, ES80 and ES47 families,
    booted from the SRM console

Author: Matt Turner <mattst88@gmail.com>

Description
-----------

The management firmware of these machines monitors temperatures, fans,
voltages and power supplies, and the SRM console describes each sensor in
its configuration tree (GCT). This driver asks the console to refresh the
readings and exports them.

The console has no sensor names, so the labels are built from the reporting
unit (such as ``CMM0`` or ``MBM/PBM``) and the sensor's position in that
unit. On systems with more than one drawer the label starts with the
cabinet and drawer numbers.

A refresh keeps the boot CPU in the console with interrupts disabled for up
to 300 ms per unit, so a unit is refreshed at most once every
``update_interval`` milliseconds (10000 by default).

The firmware also reports every change of state as a system event machine
check. When one arrives, the driver refreshes all units and notifies
userspace through the alarm attributes.

Sysfs entries
-------------

=========================== =================================================
``update_interval``         Minimum time between refreshes of a unit, in ms

``temp[1-*]_input``         Temperature
``temp[1-*]_max``           Warning threshold
``temp[1-*]_crit``          Fault threshold
``temp[1-*]_max_alarm``     Sensor is in the warning or fault state
``temp[1-*]_crit_alarm``    Sensor is in the fault state
``temp[1-*]_label``         Sensor label

``fan[1-*]_input``          Fan speed
``fan[1-*]_min``            Warning threshold
``fan[1-*]_min_alarm``      Fan is in the warning or fault state
``fan[1-*]_fault``          Fan is in the fault state
``fan[1-*]_label``          Fan label

``in[0-*]_input``           Voltage
``in[0-*]_alarm``           Sensor is in the warning or fault state
``in[0-*]_label``           Sensor label

``power[1-*]_alarm``        Power supply is in the warning or fault state
``power[1-*]_label``        Power supply label
=========================== =================================================

Sensors that the console reports as unknown or not present when the driver
loads are not exported. If a sensor becomes unknown later, reading its input
attribute fails with ``-ENODATA``, as does reading the alarm of a voltage
sensor or power supply.
