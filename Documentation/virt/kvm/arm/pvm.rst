.. SPDX-License-Identifier: GPL-2.0

==================================
Running an arm64 guest without EL2
==================================

PVM lets KVM run an AArch64 guest when the host kernel runs at EL1
and has no usable EL2. For example, an outer hypervisor can run a Linux
VM without exposing virtual EL2. That VM can then use PVM to run a
second Linux guest. This mode is distinct from protected KVM (pKVM).

Execution model
===============

Both the guest kernel and guest userspace execute at physical EL0.
KVM tracks the guest exception level in software. It handles privileged
instructions and exceptions at EL1 and projects the guest state back
onto EL0 on return. The guest uses a software GICv3 CPU interface and
one timer per vCPU.

KVM walks guest page tables in software and installs 4 KiB stage-1
shadow mappings. The shadow tables combine permissions needed by guest
EL0 and EL1. A guest kernel cannot rely on the usual hardware privilege
boundary between itself and its userspace. Use this mode only with
workloads that can tolerate this limitation.

Host and guest requirements
===========================

Build the host with CONFIG_KVM_PVM, 4 KiB pages and 48-bit virtual
addresses. Boot it with kvm-arm.mode=pvm. If EL2 is available, KVM
uses its ordinary hardware backend instead. The virtual address
reservation described in Documentation/arch/arm64/memory.rst applies
even when the boot parameter is absent.

The host needs 16-bit ASIDs, FEAT_E0PD and hierarchical permissions
for TTBR1. PVM does not support hosts with FEAT_S1PIE or FEAT_S1POE.
Hardware stage-2 translation is not required.

Use a little-endian AArch64 Linux guest with 4 KiB pages, a 39-bit
kernel virtual address space and the EL1h kernel stack. If the host
enables TCR_EL1.TBI1, the guest must enable it when turning on its MMU.
The guest need not use the same kernel configuration as the host.

Userspace considerations
========================

* Create an in-kernel GICv3 before running the vCPUs. Probe the virtual
  timer IRQ attribute and save only the virtual timer state as described
  in Documentation/virt/kvm/devices/vcpu.rst.
* For a 48-bit IPA space, keep memory slots below the reserved upper
  512 GiB. PVM does not support guest_memfd. Pause all
  guest memory writers for dirty bitmap snapshots. See
  Documentation/virt/kvm/api.rst for the address and logging constraints.
* When a data abort lacks a valid syndrome, KVM can recover the transfer
  for single integer LDR and STR instructions with an unsigned immediate
  or an X-register offset. Other forms can require userspace emulation.
  Enable KVM_CAP_ARM_NISV_TO_USER to receive KVM_EXIT_ARM_NISV for these
  accesses. Otherwise KVM_RUN can return -ENOSYS.
