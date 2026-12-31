.. SPDX-License-Identifier: GPL-2.0

=====================
Thermal hardware bins
=====================

:Author: Amit Kucheria

Overview
========

Differences in SoC packaging let a vendor ship several SKUs built from the
same silicon but with different thermal characteristics.  Better packaging
dissipates more heat, so the temperature at which a SKU must be throttled (or
shut down) differs between SKUs.  This SKU-specific information is typically
burned into eFUSEs during manufacturing and can be read back at runtime.

Thermal "hardware binning" lets a single device tree describe the trip points
for every SKU of an SoC and have the kernel pick the values that match the
silicon it is actually running on.  The mechanism is modelled on the
``opp-supported-hw`` property used by the OPP framework: the platform supplies
one or more 32-bit hardware-version words decoded from fuses, and each trip
point declares the hardware bitmasks for which it is valid.

Hardware-bin trip parsing is part of the thermal OF helpers.

Device tree properties
=======================

Two properties are added to a trip-point node (see
``Documentation/devicetree/bindings/thermal/thermal-zones.yaml`` for the
authoritative schema):

``temperature-bin-millicelsius``
  An array of trip temperatures in millicelsius, one entry per
  ``thermal-hw-bin`` sub-group.  It takes precedence over the plain
  ``temperature`` property when a ``thermal-hw-bin`` sub-group matches.  At
  least one of ``temperature`` or ``temperature-bin-millicelsius`` must be
  present in a trip node.  Keeping ``temperature`` as well provides the value
  used by kernels without hardware-bin support, by hardware that matches no
  sub-group and when no hardware-version information is available.

``thermal-hw-bin``
  One or more groups of N 32-bit masks selecting which
  ``temperature-bin-millicelsius`` entry applies to the hardware, where N is
  the number of hardware-version words supplied by the platform
  (``supported_hw_bin_count``, see below).  Only the mask format and the
  matching rule are shared with ``opp-supported-hw``: a sub-group matches
  when, for every word ``i`` in ``[0 .. N-1]``, the bitwise AND of the ``i``-th
  mask and the ``i``-th platform hardware value is non-zero.  The number of
  sub-groups must equal the number of ``temperature-bin-millicelsius``
  entries, and the first matching sub-group selects the entry that is used.
  ``thermal-hw-bin`` and ``temperature-bin-millicelsius`` must be used
  together.

Example::

    trips {
        cpu-critical {
            /* bin 0 throttles at 95C, bin 1 at 105C */
            temperature-bin-millicelsius = <95000 105000>;
            thermal-hw-bin = <0x1>, <0x2>;
            hysteresis = <1000>;
            type = "critical";
        };
    };

Here the platform registers a single hardware-version word (N = 1).  If that
word ANDed with ``0x1`` is non-zero, the first sub-group matches and the trip
uses 95000 mC; if it ANDed with ``0x2`` is non-zero, the second sub-group
matches and the trip uses 105000 mC.  If neither matches the trip is skipped,
unless it also has a plain ``temperature`` property, which is then used.

Platform driver API
===================

A platform driver decodes the SoC fuses into hardware-version words and hands
them to the thermal core, which makes them available to the OF trip parser.
The words are carried in ``struct thermal_hw_bin_info``::

    struct thermal_hw_bin_info {
            const u32       *supported_hw_bin;
            unsigned int     supported_hw_bin_count;
    };

``supported_hw_bin``
  Array of N bitfields identifying the running hardware version.

``supported_hw_bin_count``
  Number of valid entries in ``supported_hw_bin`` (the N above).  Must be in
  the range ``1 .. THERMAL_HW_BIN_MAX_LEVELS``.

Pass a filled ``struct thermal_hw_bin_info`` to
``devm_thermal_of_zone_register_with_bin()`` when registering the thermal zone.
The hardware-version information must be available at registration time because
the OF trip points are parsed synchronously during zone registration::

    struct thermal_zone_device *
    devm_thermal_of_zone_register_with_bin(struct device *dev, int id,
                                           void *data,
                                           const struct thermal_zone_device_ops *ops,
                                           const struct thermal_hw_bin_info *hw_bin_info);

The caller owns the storage referenced by ``hw_bin_info``.  It only needs to
remain valid for the duration of ``devm_thermal_of_zone_register_with_bin()``,
because the OF parser consumes the values before the function returns.

If a trip uses ``thermal-hw-bin`` but no bin info has been provided for the
zone, the core warns once and ignores the hardware filter.  If the trip also
uses ``temperature-bin-millicelsius``, the core cannot select a bin-specific
entry and uses the plain ``temperature`` property if present, otherwise the
first ``temperature-bin-millicelsius`` value.
Platform drivers should therefore provide the bin info before the zone's trips
are parsed.

The Qualcomm tsens driver is the reference user: it reads the named nvmem
cells described by a per-SoC ``struct tsens_hw_bin_desc``, converts the raw
fuse values into hardware-version words, and passes the result to
``devm_thermal_of_zone_register_with_bin()``.
