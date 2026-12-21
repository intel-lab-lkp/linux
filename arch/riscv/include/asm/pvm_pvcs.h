/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_RISCV_PVM_PVCS_H
#define _ASM_RISCV_PVM_PVCS_H

#ifdef CONFIG_PVM_GUEST
#include <linux/types.h>
#include <linux/compiler.h>
#include <asm/csr.h>
#include <uapi/asm/pvm_para.h>

static inline unsigned long pvm_hypercall0(unsigned long nr)
{
	register unsigned long a7 __asm__("a7") = nr;
	register unsigned long a0 __asm__("a0");
	register unsigned long a1 __asm__("a1");
	__asm__ volatile("ecall" : "=r"(a0), "=r"(a1) : "r"(a7) : "memory");
	return a0;
}

static inline unsigned long pvm_hypercall1(unsigned long nr, unsigned long arg0)
{
	register unsigned long a7 __asm__("a7") = nr;
	register unsigned long a0 __asm__("a0") = arg0;
	register unsigned long a1 __asm__("a1");
	__asm__ volatile("ecall" : "+r"(a0), "=r"(a1) : "r"(a7) : "memory");
	return a0;
}

static inline unsigned long pvm_hypercall2(unsigned long nr, unsigned long arg0,
					   unsigned long arg1)
{
	register unsigned long a7 __asm__("a7") = nr;
	register unsigned long a0 __asm__("a0") = arg0;
	register unsigned long a1 __asm__("a1") = arg1;
	__asm__ volatile("ecall" : "+r"(a0), "+r"(a1) : "r"(a7) : "memory");
	return a0;
}

/*
 * Probe for a PVM host with ecall(PVM_HC_FEATURES). U-mode cannot read
 * sstatus.SPP to detect its privilege level. PVM_HC_FEATURES lies outside
 * the allocated SBI EID ranges, so M-mode firmware returns
 * SBI_ERR_NOT_SUPPORTED, as does a native S-mode kernel.
 */
static inline bool pvm_detect(void)
{
	return pvm_hypercall0(PVM_HC_FEATURES) == PVM_RISCV_MAGIC;
}

extern bool pvm_pvcs_available;
bool pvm_pvcs_cpu_active(void);
struct pvm_riscv_vcpu_struct *pvm_pvcs(void);
int pvm_pvcs_irq_enable(void);
bool pvm_pvcs_irq_disable(void);
int pvm_pvcs_save_flags(unsigned long *flags);
bool pvm_pvcs_irq_save(unsigned long *flags);
int pvm_pvcs_irqs_disabled(void);
extern char pvm_event_entry[];
extern char pvm_syscall_entry[];
void pvm_guest_init(void);
void pvm_cpu_init(unsigned int cpu);

static inline void pvm_pvcs_fence(void)
{
	__asm__ __volatile__ ("fence rw, rw" : : : "memory");
}

static inline void pvm_write_satp(unsigned long satp)
{
	if (READ_ONCE(pvm_pvcs_available) && pvm_pvcs_cpu_active())
		pvm_hypercall2(PVM_HC_LOAD_PGTBL, PVM_LOAD_PGTBL_FLAGS_TLB, satp);
	else
		csr_write(CSR_SATP, satp);
}

static inline void pvm_local_flush_tlb_all(void)
{
	if (READ_ONCE(pvm_pvcs_available) && pvm_pvcs_cpu_active())
		pvm_hypercall0(PVM_HC_TLB_FLUSH);
	else
		__asm__ __volatile__ ("sfence.vma" : : : "memory");
}

static inline void pvm_local_flush_tlb_page(unsigned long addr)
{
	if (READ_ONCE(pvm_pvcs_available) && pvm_pvcs_cpu_active())
		pvm_hypercall1(PVM_HC_TLB_INVLPG, addr);
	else
		__asm__ __volatile__ ("sfence.vma %0" : : "r" (addr) : "memory");
}
#else
#include <asm/csr.h>
static inline bool pvm_detect(void) { return false; }
static inline void pvm_guest_init(void) {}
static inline void pvm_cpu_init(unsigned int cpu) {}
static inline void pvm_write_satp(unsigned long satp)
{
	csr_write(CSR_SATP, satp);
}
#endif

#endif /* _ASM_RISCV_PVM_PVCS_H */
