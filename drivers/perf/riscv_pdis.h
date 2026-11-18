/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __RISCV_PDIS_H
#define __RISCV_PDIS_H

#include <linux/types.h>

struct device;

#ifdef CONFIG_RISCV_PDIS_CSR
void riscv_pdis_cpu_starting(void);
void riscv_pdis_cpu_dying(void);
bool riscv_pdis_irq_prepare(void);
void riscv_pdis_irq_finish(void);
int riscv_pdis_register(struct device *parent);
#else
static inline void riscv_pdis_cpu_starting(void) { }
static inline void riscv_pdis_cpu_dying(void) { }
static inline bool riscv_pdis_irq_prepare(void) { return false; }
static inline void riscv_pdis_irq_finish(void) { }
static inline int riscv_pdis_register(struct device *parent) { return 0; }
#endif

#endif /* __RISCV_PDIS_H */
