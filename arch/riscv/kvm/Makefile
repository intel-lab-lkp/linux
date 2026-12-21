# SPDX-License-Identifier: GPL-2.0
#
# Makefile for RISC-V KVM support
#

ccflags-y += -I $(src)

include $(srctree)/virt/kvm/Makefile.kvm

obj-$(CONFIG_KVM) += kvm.o

kvm-y += aia.o
kvm-y += aia_aplic.o
kvm-y += aia_device.o
kvm-y += aia_imsic.o
kvm-y += backend.o
kvm-y += isa.o
kvm-y += nacl.o

obj-$(CONFIG_KVM_RISCV_H) += kvm-riscv-h.o

kvm-riscv-h-y += gstage.o
kvm-riscv-h-y += h_ops.o
kvm-riscv-h-y += main.o
kvm-riscv-h-y += mmu.o
kvm-riscv-h-y += tlb.o
kvm-riscv-h-y += vcpu.o
kvm-riscv-h-y += vcpu_config.o
kvm-riscv-h-y += vcpu_exit.o
kvm-riscv-h-y += vcpu_fp.o
kvm-riscv-h-y += vcpu_insn.o
kvm-riscv-h-y += vcpu_onereg.o
kvm-riscv-h-$(CONFIG_RISCV_PMU_SBI) += vcpu_pmu.o
kvm-riscv-h-y += vcpu_sbi.o
kvm-riscv-h-y += vcpu_sbi_base.o
kvm-riscv-h-y += vcpu_sbi_forward.o
kvm-riscv-h-y += vcpu_sbi_fwft.o
kvm-riscv-h-y += vcpu_sbi_hsm.o
kvm-riscv-h-$(CONFIG_RISCV_PMU_SBI) += vcpu_sbi_pmu.o
kvm-riscv-h-y += vcpu_sbi_replace.o
kvm-riscv-h-y += vcpu_sbi_sta.o
kvm-riscv-h-y += vcpu_sbi_system.o
kvm-riscv-h-$(CONFIG_RISCV_SBI_V01) += vcpu_sbi_v01.o
kvm-riscv-h-y += vcpu_switch.o
kvm-riscv-h-y += vcpu_timer.o
kvm-riscv-h-y += vcpu_vector.o
kvm-riscv-h-y += vm.o
kvm-riscv-h-y += vmid.o

obj-$(CONFIG_KVM_PVM) += kvm-pvm.o

kvm-pvm-y += pvm/ops.o
kvm-pvm-y += pvm/pvm.o
kvm-pvm-y += pvm/aia_pvm.o
kvm-pvm-y += pvm/pvcs.o
kvm-pvm-y += pvm/host_mmu.o
kvm-pvm-y += pvm/switcher.o

CFLAGS_pvm/asm-offsets.o := -I$(src)/pvm
AFLAGS_pvm/switcher.o := -I$(obj)/pvm

$(obj)/pvm/switcher.o: $(obj)/pvm/pvm_asm_offsets.h

$(obj)/pvm/pvm_asm_offsets.h: $(obj)/pvm/asm-offsets.s FORCE
	$(call filechk,offsets,__PVM_ASM_OFFSETS_H__)

targets += pvm/asm-offsets.s pvm/pvm_asm_offsets.h
