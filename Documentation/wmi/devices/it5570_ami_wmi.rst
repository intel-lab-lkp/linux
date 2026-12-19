.. SPDX-License-Identifier: GPL-2.0-or-later

=====================================================
ITE IT5570 AMI WMI power mode driver (it5570_ami_wmi)
=====================================================

Introduction
============

The ``it5570_ami_wmi`` driver allows control of the platform power modes on
systems using the ITE IT5570 embedded controller. The power modes are exposed by
an ACPI WMI interface implemented in the AMI BIOS. The following boards are
currently supported:

- GMKTec NucBox EVO-T1
- GMKTec NucBox EVO-X2
- GMKTec EVO-X2S
- GMKTec NucBox K8
- GMKTec NucBox K9
- GMKTec NucBox K12
- GMKTec NucBox K15
- GMKTec M6 Ultra
- Bosgame BeyondMax Series
- FEVM FAEX9
- Six United AXB35-02
- CORSAIR AI WORKSTATION 300

WMI interface description
=========================

The WMI interface description can be decoded from the embedded binary MOF (bmof)
data using the `bmfdec <https://github.com/pali/bmfdec>`_ utility:

::

  [WMI, Dynamic, Provider("WmiProv"), Locale("MS\\0x409"),
   Description("Ip3PowerSwitch"), guid("{99D89064-8D50-42BB-BEA9-155B2E5D0FCD}")]
  class PowerSwitchInterface {
    [key, read] string InstanceName;
    [read] boolean Active;

    [WmiMethodId(1), Implemented, read, write, Description("Set Power Mode")]
    void SetPowerMode([in] uint8 PowerMode, [out] uint8 ResultStatus);

    [WmiMethodId(2), Implemented, read, write, Description("Get Power Mode")]
    void GetPowerMode([out] uint8 CurrentPowerMode);
  };

The interface is a plain ACPI method block, so all commands are issued through
the ``WMAA`` method. Its three arguments are the instance index, the method ID
above and an input buffer. The buffer bytes map onto the ``[in]`` parameters of
the matching MOF method.

Power modes
-----------

=========  ========================
Value      Platform profile
=========  ========================
0          balanced
1          performance
2          quiet (silent)
=========  ========================

Platform profile
================

The driver registers a platform profile device. See
:doc:`/userspace-api/sysfs-platform_profile` for the interface. The WMI power
modes are mapped to the ``quiet``, ``balanced`` and ``performance`` profiles.
