.. SPDX-License-Identifier: GPL-2.0-only

========================================
Intel NUC LED driver (intel-wmi-nuc-led)
========================================

Introduction
============

The Intel NUC Kits NUC6CAY and NUC7i[x]BN have a power button LED and a
ring LED on the front panel. In the BIOS setup (Advanced > Power > Secondary
Power Settings), each LED can show the power state, disk activity and other
states, or be set to "SW control". In "SW control" the firmware leaves the
LED to the OS, which sets it through a WMI interface that Intel documented in
its support article 000023426, "Use WMI Explorer to Program the Ring LED and
Button LED".

The driver registers each LED that is in "SW control" as a multicolor LED;
see Documentation/leds/leds-intel-wmi-nuc.rst. It only binds on the NUC6CAY
(board NUC6CAYB), the only one tested so far.

WMI interface description
=========================

The WMI interface description can be decoded from the embedded binary MOF (bmof)
data using the `bmfdec <https://github.com/pali/bmfdec>`_ utility:

::

  [WMI, Locale("MS\0x409"),
   Description("This class contains the definition of the package used in other classes"),
   guid("{53FAF357-C2BE-44f3-AF46-7A7A6AA9ADAE}")]
  class CISD_Package {
    [WmiDataId(1), read, write, Description("128 bytes of data")] uint8 Bytes[128];
  };

  [WMI, Dynamic, Provider("WmiProv"), Locale("MS\0x409"), Description("CISD WMI - EC"),
   guid("{8C5DA44C-CDC3-46b3-8619-4E26D34390B7}")]
  class CISD_WMI {
    [key, read] string InstanceName;
    [read] boolean Active;

    [WmiMethodId(1), Implemented, read, write, Description("Return the contents of a package")]
    void GetState([in, Description("Command")] uint32 Cmd,
                  [out, Description("Package Data")] CISD_Package Data);

    [WmiMethodId(2), Implemented, read, write, Description("Return the contents of a package")]
    void SetState([in, Description("Command")] uint32 Cmd,
                  [out, Description("Package Data")] CISD_Package Data);
  };

``GetState`` reads an LED's setting and ``SetState`` changes it. The 4 bytes
of ``Cmd`` hold the arguments, and only the first 4 bytes of the returned
package are used.

GetState
--------

Input byte 0 selects the LED: 1 for the power button LED, 2 for the ring LED.
Bytes 1 to 3 are reserved.

The output is ``[status, brightness, behavior, color]``.

SetState
--------

The input is ``[led, brightness, behavior, color]``. The output has a status
for each field, ``[brightness status, behavior status, color status, 0]``.
The firmware checks and stores each field on its own: if one field is out of
range, the other two are still applied.

Values
------

Status:

==== ==========================================================
0x00 Success
0xE1 Function not supported (also returned for an unknown LED)
0xE2 Undefined device: the LED isn't set to "SW control"
0xE3 The embedded controller doesn't respond
0xE4 Invalid parameter
0xEF Unexpected error
==== ==========================================================

Brightness: 0 to 100 (percent).

Behavior:

==== =================
0x01 Blink at 1 Hz
0x02 Blink at 0.25 Hz
0x03 Fade at 1 Hz
0x04 Always on
0x05 Blink at 0.5 Hz
0x06 Fade at 0.25 Hz
0x07 Fade at 0.5 Hz
==== =================

According to Intel, BIOS versions before AY0038 (NUC6CAY) and BN0043
(NUC7i[x]BN) have only behaviors 1 to 4, and behavior 3 is just "Fade".

Color, power button LED:

==== =======
0x00 Off
0x01 Blue
0x02 Amber
==== =======

The firmware also accepts 0x03, which shows amber.

Color, ring LED:

==== =======
0x00 Off
0x01 Cyan
0x02 Pink
0x03 Yellow
0x04 Blue
0x05 Red
0x06 Green
0x07 White
==== =======

Behavior 0 is rejected, so an LED is turned off with brightness 0 or color 0.

Things to keep in mind
======================

- Right after an LED is switched to "SW control" in the BIOS setup,
  GetState returns 0 for the brightness, behavior and color, which isn't a
  valid setting.
- Other NUCs use the same GUID: the NUC8 and later for a different
  interface, and some (e.g. the NUC6i7KYB) answer with all zeros. Zeros are
  also what ``GetState`` returns for an LED that was just switched to
  "SW control", so the interface can't be probed, and the driver matches
  the board with DMI instead.
- The firmware keeps an LED's setting through reboots, through the BIOS setup
  and while the system is off (S5).
- On the NUC6CAY (BIOS 0076), the ``WMAA`` method only stores the values in
  memory shared with the embedded controller. It doesn't call into SMM.
