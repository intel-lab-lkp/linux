.. SPDX-License-Identifier: GPL-2.0

============================================================
ARM Virtual Generic Interrupt Controller v5 ITS (VGICv5 ITS)
============================================================

Device types supported:
  KVM_DEV_TYPE_ARM_VGIC_V5_ITS    ARM GICv5 Interrupt Translation Service

The GICv5 ITS translates MSI(-X) interrupts into LPIs. It is optional and
requires a GICv5 host and a KVM_DEV_TYPE_ARM_VGIC_V5 device for the VM. The
ITS and VGIC devices may be created in either order, but their models must
match. Userspace should assign each ITS a separate, non-overlapping MMIO
region.

MSIs injected through KVM_SIGNAL_MSI must provide a DeviceID using
KVM_MSI_VALID_DEVID. The MSI address should target ITS_TRANSLATER in the
ITS_TRANSLATE_FRAME. KVM uses the address to identify the virtual ITS, and
the MSI data supplies the EventID. The virtual ITS supports 16-bit EventIDs;
the upper 16 bits of the MSI data must be zero.


Groups
======

KVM_DEV_ARM_VGIC_GRP_ADDR
-------------------------

  Attributes:
    KVM_VGIC_V5_ADDR_TYPE_ITS (rw, 64-bit)
      Base address of the ITS in the guest physical address space. The address
      must be 64K aligned. The region covers 128K: a 64K control frame and a
      64K translation frame. The address must be set before accessing ITS
      registers through KVM_DEV_ARM_VGIC_GRP_ITS_REGS. It can only be set once.

  Errors:

    =======  =========================================================
    -E2BIG   Address outside the guest's addressable IPA range
    -EINVAL  Address is not 64K aligned, or the 128K range wraps
    -EEXIST  Address has already been configured
    -EFAULT  Invalid user pointer for kvm_device_attr.addr
    -ENODEV  Unsupported address attribute for GET or SET
    -ENXIO   Unsupported address attribute for HAS
    -EBUSY   Concurrent address configuration has already set the base
    -ENOMEM  Unable to allocate space for the MMIO bus entry
    -ENOSPC  MMIO bus device limit reached
    =======  =========================================================


KVM_DEV_ARM_VGIC_GRP_CTRL
-------------------------

  Attributes:
    KVM_DEV_ARM_VGIC_CTRL_INIT
      Accepted for consistency with other VGIC devices; no additional ITS
      initialization is required.

    KVM_DEV_ARM_ITS_CTRL_RESET
      Reset the emulated ITS registers and discard cached translations. The
      configured MMIO base address is retained. Guest memory containing the
      device and interrupt translation tables is not modified.

  Errors:

    =======  =========================================================
    -EBUSY   A vCPU could not be locked for reset
    -ENXIO   Unsupported control attribute for SET, or any GET
    =======  =========================================================


KVM_DEV_ARM_VGIC_GRP_ITS_REGS
-----------------------------

  Attributes:
    The attr field of kvm_device_attr contains the ITS register offset from
    the control frame base address. kvm_device_attr.addr points to a __u64,
    regardless of whether the register is 32 or 64 bits wide. A 64-bit
    register must be addressed at its base offset; userspace cannot access
    its upper or lower half separately. Guest MMIO may use aligned 32-bit
    accesses to DT_BASER, DIDR, READ_EVENT_DATAR, and GEN_EVENT_DIDR.

    KVM_HAS_DEVICE_ATTR can probe supported offsets before the ITS base
    address is configured. KVM_GET_DEVICE_ATTR and KVM_SET_DEVICE_ATTR require
    the base address to be configured first.
    Writes to read-only registers are ignored, except for IDR0-IDR2 and
    READ_EVENT_DATAR, which can be restored through this interface. IDR0
    requires the non-secure domain, a PA range supported by the host, and no
    unsupported features. IDR1 cannot advertise more than 16 DeviceID bits.
    IDR2 cannot advertise more than 16 EventID bits or cross-domain events.
    Guest MMIO writes to these registers are ignored.

    Writes to DT_CFGR and DT_BASER through this interface update their values
    even when the ITS is enabled; guest MMIO writes to those registers are
    ignored while it is enabled.

    The registers with readable, writable state are CR0, CR1, DT_CFGR,
    DT_BASER, DIDR, EIDR, GEN_EVENT_DIDR, and GEN_EVENT_EIDR.

    Some registers initiate guest-visible operations when written, including
    INV_EVENTR, INV_DEVICER, READ_EVENTR, and GEN_EVENTR.

  Errors:

    =======  =========================================================
    -ENXIO   ITS base address is unset for GET or SET, or offset is unsupported
    -EINVAL  Offset is not aligned to the register width, or an ID register
             contains an unsupported value
    -EFAULT  Invalid user pointer for kvm_device_attr.addr
    -EBUSY   A vCPU could not be locked
    =======  =========================================================
