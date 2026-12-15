.. SPDX-License-Identifier: GPL-2.0-or-later

=====================================================
Huaqin HQWI platform profile driver (huaqin-hqwi-wmi)
=====================================================

Introduction
============

Some Huaqin-built laptops (such as the TIMI A29R / TM2127) control
platform profiles through the Huaqin HQWI WMI interface together with EC
control methods. Because the HQWI GUID does not indicate which methods
or mode encodings a model supports, the driver matches supported systems
via DMI.

WMI interface description
=========================

The WMI interface description can be decoded from the embedded binary MOF (bmof)
data using the `bmfdec <https://github.com/pali/bmfdec>`_ utility:

::

  [WMI, Dynamic, Provider("WmiProv"), Locale("MS\\0x409"), Description("Class used to send HQ wmi request"), guid("657B6048-310C-4a90-A211-10A17922A0AF")]
  class HQWmiCommonInterface {
    [key, read] string InstanceName;
    [read] boolean Active;

    [WmiMethodId(1), Implemented, Description("Method used to send HQ wmi request")] void ChangeBootOption([in] string req, [out] string ret);
    [WmiMethodId(2), Implemented, Description("Method used to send HQ wmi request")] void LoadDefault([in] string req, [out] string ret);
    [WmiMethodId(3), Implemented, Description("Method used to send HQ wmi request")] void S5RTCWakeEnable([in] string req, [out] string ret);
    [WmiMethodId(4), Implemented, Description("Method used to send HQ wmi request")] void EnablePXEBoot([in] string req, [out] string ret);
    [WmiMethodId(5), Implemented, Description("Method used to send HQ wmi request")] void LoadDefaultKey([in] string req, [out] string ret);
    [WmiMethodId(6), Implemented, Description("Method used to send HQ wmi request")] void ClearKey([in] string req, [out] string ret);
    [WmiMethodId(7), Implemented, Description("Method used to send HQ wmi request")] void SetOOBTestMode([in] string req, [out] string ret);
    [WmiMethodId(8), Implemented, Description("Method used to send HQ wmi request")] void ClearOOBTestMode([in] string req, [out] string ret);
    [WmiMethodId(9), Implemented, Description("Method used to set performance mode")] void SetPerformanceMode([in] string req, [out] string ret);
    [WmiMethodId(10), Implemented, Description("Method used to set wifi country code")] void WifiCountryCode([in] string req, [out] string ret);
    [WmiMethodId(11), Implemented, Description("Method used to set shipping country code")] void ShippingCountryCode([in] string req, [out] string ret);
  };

WMI method SetPerformanceMode()
-------------------------------

Takes an ASCII digit string for the target profile, writes ``STNM`` in
the EC via ``ECWT``, and calls ``NTDP``:

+-------+------------------+
| Input | Platform profile |
+=======+==================+
| ``0`` | ``performance``  |
+-------+------------------+
| ``1`` | ``balanced``     |
+-------+------------------+
| ``2`` | ``low-power``    |
+-------+------------------+

The method returns the same success string even if it skips the EC
write, so callers must read back the EC state to verify the change.

EC state and notifications
==========================

HQWI provides no getter; the active mode is read from EC method
``FUNR(0x16)`` (which reads ``STNM`` via ``ECRD``). Profile changes made
with ``Fn+K`` are reported through ``bitland-mifs-wmi`` (``HID_EVENT20``,
event ID ``0x16``).

Reverse-Engineering
===================

.. warning:: Invoking undocumented HQWI or EC methods may modify BIOS
             settings or cause unwanted side effects.

Method behavior, EC dependencies, and mode values were determined by
disassembling the ACPI DSDT and SSDT tables with ACPICA (``iasl``).
