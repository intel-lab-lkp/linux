/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_ASM_RISCV_PVM_PARA_H
#define _UAPI_ASM_RISCV_PVM_PARA_H

#ifndef __ASSEMBLER__
#include <linux/types.h>
#endif

#define PVM_RISCV_MAGIC                 0x50564d52ULL /* "PVMR" */
#define PVM_RISCV_ABI_VERSION           1

/* Match x86 PVM hypercall number base for cross-arch tooling consistency */
#define PVM_HC_SPECIAL_MAX_NR           256
#define PVM_HC_SPECIAL_BASE             0x17088200UL
#define PVM_HC_SPECIAL_MAX              (PVM_HC_SPECIAL_BASE + PVM_HC_SPECIAL_MAX_NR)

#define PVM_HC_LOAD_PGTBL               (PVM_HC_SPECIAL_BASE + 0)
#define PVM_HC_IRQ_WIN                  (PVM_HC_SPECIAL_BASE + 1)
#define PVM_HC_TLB_FLUSH                (PVM_HC_SPECIAL_BASE + 3)
#define PVM_HC_TLB_INVLPG               (PVM_HC_SPECIAL_BASE + 5)

/* RISC-V PVM specific hypercalls */
#define PVM_HC_SET_PVCS                 (PVM_HC_SPECIAL_BASE + 16)
#define PVM_HC_SET_EVENT_ENTRY          (PVM_HC_SPECIAL_BASE + 17)
#define PVM_HC_SET_SYSCALL_ENTRY        (PVM_HC_SPECIAL_BASE + 18)
#define PVM_HC_ERETU                    (PVM_HC_SPECIAL_BASE + 19)
#define PVM_HC_SRET                     (PVM_HC_SPECIAL_BASE + 21)
#define PVM_HC_FEATURES                 (PVM_HC_SPECIAL_BASE + 127)

/* PVCS event_flags bits (aligned with x86 PVM ABI) */
#define PVM_EVENT_FLAGS_IP_BIT          8
#define PVM_EVENT_FLAGS_IP              (1UL << PVM_EVENT_FLAGS_IP_BIT)
#define PVM_EVENT_FLAGS_IF_BIT          9
#define PVM_EVENT_FLAGS_IF              (1UL << PVM_EVENT_FLAGS_IF_BIT)

/* PVCS event_vector high bits (aligned with x86 PVM ABI) */
#define PVM_PVCS_EVENT_VECTOR_STD_BIT   8
#define PVM_PVCS_EVENT_VECTOR_STD       (1UL << PVM_PVCS_EVENT_VECTOR_STD_BIT)

#define PVM_LOAD_PGTBL_FLAGS_TLB        (1UL << 0)

/* Origin of the most recently delivered event */
#define PVM_EVENT_ORIGIN_USER           0
#define PVM_EVENT_ORIGIN_SUPERVISOR     1

/*
 * Offset between user-mode event entry and supervisor-mode event entry,
 * mirroring x86 PVM's MSR_PVM_EVENT_ENTRY vs MSR_PVM_EVENT_ENTRY + 512.
 */
#define PVM_EVENT_ENTRY_SUP_OFFSET      512

#ifndef __ASSEMBLER__
/*
 * PVM VCPU Struct (PVCS) for RISC-V.
 * Mapped read/write in the PVM supervisor shadow page table, and unmapped
 * in the PVM user shadow page table.
 *
 * User-return fields (sepc..s11) are modified by the hypervisor when
 * delivering an event from PVM user mode, and by the guest before
 * PVM_HC_ERETU. Supervisor-mode events use a pt_regs frame on the
 * interrupted supervisor stack and leave the user-return state intact.
 */
struct pvm_riscv_vcpu_struct {
	__u64 event_flags;   /* IF (bit 9), IP (bit 8) */
	__u64 scause;        /* virtual scause of delivered event */
	__u64 stval;         /* virtual stval (faulting addr / insn) */
	__u64 event_vector;  /* PVM_PVCS_EVENT_VECTOR_* | cause */
	__u64 event_origin;  /* PVM_EVENT_ORIGIN_* */

	__u64 sepc;          /* user PC at trap / resume PC */
	__u64 sstatus;       /* user virtual sstatus */
	__u64 sp;            /* user stack pointer */
	__u64 tp;            /* user thread pointer (TLS) */
	__u64 ra, gp;        /* user return address / global pointer */
	__u64 t0, t1, t2, t3, t4, t5, t6;
	__u64 a0, a1, a2, a3, a4, a5, a6, a7;

	__u64 s0, s1, s2, s3, s4, s5, s6, s7, s8, s9, s10, s11;

	__u64 kernel_sp;     /* supervisor stack top for events from user mode */
	__u64 kernel_tp;     /* supervisor per-hart pointer */
	__u64 reserved[6];
};

#endif /* __ASSEMBLER__ */

#endif /* _UAPI_ASM_RISCV_PVM_PARA_H */
