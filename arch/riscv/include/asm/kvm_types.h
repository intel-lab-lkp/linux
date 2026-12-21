/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_RISCV_KVM_TYPES_H
#define _ASM_RISCV_KVM_TYPES_H

#if IS_MODULE(CONFIG_KVM_RISCV_H) && IS_MODULE(CONFIG_KVM_PVM)
#define KVM_SUB_MODULES kvm-riscv-h,kvm-pvm
#elif IS_MODULE(CONFIG_KVM_RISCV_H)
#define KVM_SUB_MODULES kvm-riscv-h
#elif IS_MODULE(CONFIG_KVM_PVM)
#define KVM_SUB_MODULES kvm-pvm
#else
#undef KVM_SUB_MODULES
/*
 * Don't export symbols for KVM without backend modules, as kvm.ko is built
 * only if at least one backend module is enabled.
 */
#define EXPORT_SYMBOL_FOR_KVM(symbol)
#endif

#define KVM_ARCH_NR_OBJS_PER_MEMORY_CACHE 32

#endif /* _ASM_RISCV_KVM_TYPES_H */
