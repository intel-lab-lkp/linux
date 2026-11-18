/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __RISCV_PDIS_H
#define __RISCV_PDIS_H

#ifdef CONFIG_RISCV_PDIS_CSR
void riscv_pdis_cpu_starting(void);
void riscv_pdis_cpu_dying(void);
#else
static inline void riscv_pdis_cpu_starting(void) { }
static inline void riscv_pdis_cpu_dying(void) { }
#endif

#endif /* __RISCV_PDIS_H */
