.. SPDX-License-Identifier: GPL-2.0

===================
Qualcomm dump table
===================

Overview
========

On Qualcomm SoCs the boot firmware can capture additional state after a crash that
ends in a warm reset, on top of the contents of DDR, such as CPU contexts, cache
contents or trace buffers, and make it available to a post-mortem tool. To find
that data the firmware walks a *dump table* that the kernel builds in RAM and whose
address the kernel publishes in IMEM. Each table entry has a firmware-defined
identifier and points at a buffer of a size given by the configuration.

Syntax
======

The regions are given by the ``regions`` parameter of the driver, as a list of
entries. The firmware of some SoCs tells apart entries sharing one ``id`` by an
instance number. Whether the ``instance`` field is required depends on the SoC:
it is required if the IMEM ``dump-table`` node is compatible with ``qcom,dump-table-56``
and not accepted if it is compatible with ``qcom,dump-table-48``. The syntax is::

	qcom_dump_table.regions=<name>:<id>:<size>[,<name>:<id>:<size>...]
	qcom_dump_table.regions=<name>:<id>:<size>:<instance>[,...]

``name``
	Name of the region, at most 31 characters. It must not contain ``:`` or
	``,``, which separate the fields and entries.

``id``
	Identifier of the dump data, as defined by the firmware's dump table format
	(see `Dump data identifiers`_ for the known ones).

``size``
	Size of the dump buffer in bytes. Must not be zero.

``instance``
	Instance number of the dump data, to tell apart the regions sharing one ``id``,
	for example the same kind of data of different CPUs.

``id``, ``size`` and ``instance`` accept decimal, octal or hexadecimal values.
The parameter can be repeated, and the entries of all occurrences are combined.
Entries which are malformed, which have an ``instance`` the SoC does not accept
or lack one it requires, or which reuse an ``id`` (together with the ``instance``,
where there is one), are skipped with a warning.

The driver can be built in or loaded as a module. When built in, the parameter
is taken from the kernel command line. When loaded as a module, it is passed
by the tool which loads the module: ``modprobe`` takes it from the kernel
command line, while ``insmod`` needs it on its own command line. The driver
cannot be loaded without a region, and when unloaded it withdraws the dump
table from the firmware before releasing the buffer.

Dump data identifiers
=====================

The identifiers below are part of the dump format consumed by the firmware.
The driver does not interpret them, they are passed on as given in the
``id`` field of the ``regions`` parameter. Which of them a SoC supports is
defined by its firmware.

CPU context and scan-dump
-------------------------

===============    ====================================================
``id``             Dump data
===============    ====================================================
``0x0-0x11``       CPU register context, one id per CPU (up to 18)
``0x130-0x137``    Scan-dump of CPU 0-7
``0x220``          Scan-dump of the SMMU
``0x221``          Scan-dump of the GPU
``0x250``          CPU context
===============    ====================================================

Caches and TLBs
---------------

===============    ====================================================
``id``             Dump data
===============    ====================================================
``0x24-0x27``      L1 instruction TLB of CPU 4-7
``0x44-0x47``      L1 data TLB of CPU 4-7
``0x60-0x67``      L1 instruction cache of CPU 0-7
``0x80-0x87``      L1 data cache of CPU 0-7
``0xC0-0xC7``      L2 cache of CPU 0-7
``0x120-0x127``    L2 TLB of CPU 0-7
``0x140-0x141``    LLCC data cache 1 and 2
``0x170-0x171``    L1 data cache dirty
``0x180-0x181``    L1 data cache MTE
``0x190-0x191``    L2 data cache MTE
``0x1A7``          L0 MOP cache
``0x1E7``          L2 victim cache
``0x202-0x206``    L2 TLDTCSP
``0x212-0x216``    L2 TLDTCMP
``0x230-0x23B``    Cache contents of CPU 0-11
``0x240-0x242``    Cache contents of cluster 0-2
===============    ====================================================

Trace, power and platform
-------------------------

===============    ====================================================
``id``             Dump data
===============    ====================================================
``0xE4``           PMIC register state
``0xE8``           Miscellaneous dump data
``0xEA``           Resource Power Manager (RPM) software state
``0xEC``           RPMh state
``0xEE``           FCM
``0xF0``           TMC-ETF trace buffer
``0xF1``           TMC-ETF trace buffer, always-on domain (SWAO)
``0xF3``           TMC-ETF trace buffer, SLPI
``0xF4``           TMC-ETF trace buffer, LPASS
``0xF5``           CPUCP
``0x100``          TMC-ETR registers
``0x101``          TMC-ETF registers
``0x102``          TMC-ETF registers, always-on domain (SWAO)
``0x103``          TMC-ETF registers, SLPI
``0x104``          TMC-ETF registers, LPASS
``0x105``          TMC-ETR 1 registers
``0x161``          MHM scan
``0x162``          GEMNOC
``0x163``          OSM registers
``0x164``          PCU registers
``0x165``          FSM data
===============    ====================================================

Examples
========

The command line can be extended with bootconfig (see Documentation/admin-guide/bootconfig.rst).
Each element of a bootconfig array becomes one occurrence of the parameter::

	kernel.qcom_dump_table.regions="c0-context:0x0:0x800",
				       "etr-reg:0x100:0x1000",
				       "etfswao-reg:0x102:0x1000"

The equivalent kernel command line is::

	qcom_dump_table.regions=c0-context:0x0:0x800,etr-reg:0x100:0x1000,etfswao-reg:0x102:0x1000

On a SoC whose entries carry an instance number, every region needs one::

	kernel.qcom_dump_table.regions="c0-context:0x0:0x800:0",
				       "c1-context:0x0:0x800:1",
				       "etfswao-reg:0x102:0x1000:0"

If no valid region is configured, nothing is allocated and the IMEM is left
untouched.
