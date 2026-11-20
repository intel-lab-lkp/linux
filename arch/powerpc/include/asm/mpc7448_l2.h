/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * MPC7448 L2 cache error capture and reporting.
 */
#ifndef _ASM_POWERPC_MPC7448_L2_H
#define _ASM_POWERPC_MPC7448_L2_H

#include <linux/types.h>

/* Snapshot of the L2 error detect and capture registers */
struct mpc7448_l2_err {
	u32 det;	/* L2ERRDET */
	u32 attr;	/* L2ERRATTR */
	u32 eaddr;	/* L2ERREADDR */
	u32 addr;	/* L2ERRADDR */
	u32 capt_hi;	/* L2CAPTDATAHI */
	u32 capt_lo;	/* L2CAPTDATALO */
	u32 capt_ecc;	/* L2CAPTECC */
};

/* 36-bit physical address of the double word that took the error */
static inline u64 mpc7448_l2_err_paddr(const struct mpc7448_l2_err *e)
{
	return ((u64)(e->eaddr & 0xf) << 32) | e->addr;
}

void mpc7448_l2_err_capture(struct mpc7448_l2_err *e);
void mpc7448_l2_err_print(const struct mpc7448_l2_err *e);
unsigned int mpc7448_l2_mce_take(void);

#endif /* _ASM_POWERPC_MPC7448_L2_H */
