/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Arm CLA driver - internal definitions
 *
 * Copyright 2026 Arm Limited.
 */
#ifndef _ARM_CLA_H_
#define _ARM_CLA_H_

#include <linux/device.h>
#include <linux/io.h>

#include "arm-cla-regs.h"

/* Number of accelerators per CLA */
#define CLA_NUM_ACC		8
#define CLA_NUM_DATA_REGS	8
#define CLA_SRSTATE_LEN		8

struct cla_domain;

/**
 * struct cla_dev - CLA device
 *
 * Immutable state:
 * @cpu:		The CPU this CLA is attached to.
 * @regs:		Registers accessed by the kernel.
 * @dev:		The platform device.
 * @pfn:		Page of registers assigned to user.
 * @accelerators:	Available accelerators.
 * @pg_offset:		Mmap offset of this device.
 * @iassizes:		Combined regstate of all accels in bytes.
 * @domain:		The domain this CLA belongs to.
 *
 * Mutable, protected by CPU hotplug locking:
 * @discovered:		Discovered state is cached.
 * @broken:		Hardware failure.
 */
struct cla_dev {
	unsigned int cpu;
	void __iomem *regs;
	struct device *dev;
	unsigned long pfn;
	u8 accelerators;
	unsigned long pg_offset;
	unsigned long iassizes;
	struct cla_domain *domain;

	bool discovered;
	bool broken;
};

/**
 * struct cla_domain - Collection of cla_dev
 *
 * Immutable state:
 * @id:			Consecutive userspace domain identifier.
 * @pg_offset:		Mmap offset of the first device.
 * @nr_devs:		Number of devices in the domain.
 * @devs:		Devices.
 */
struct cla_domain {
	unsigned int id;
	unsigned long pg_offset;
	unsigned int nr_devs;
	struct cla_dev **devs;
};

/**
 * struct cla_regs_pl0 - Saved CLA register state (PL0)
 *
 * @data:		DATA registers.
 * @lresp:		LRESP register.
 * @accel_valid:	Accelerator state has been saved once.
 * @srstate:		Save/restore state for each accelerator.
 * @regstate:		Internal accelerator state.
 */
struct cla_regs_pl0 {
	u64 data[CLA_NUM_DATA_REGS];
	u64 lresp;
	bool accel_valid;
	u64 srstate[CLA_NUM_ACC][CLA_SRSTATE_LEN];
	u64 regstate[];
};

/**
 * struct cla_ctx_key - Unique context identifier
 * @mm: For PL0 contexts, the mm.
 * @file: for PL0 contexts, the file.
 */
struct cla_ctx_key {
	struct mm_struct *mm;
	struct file *file;
};

struct cla_ctx {
	struct cla_ctx_key key;
	void **regs;
	unsigned int asid;
};

extern struct xarray cla_domains;
extern unsigned int cla_nr_domains;
extern struct cla_dev **cla_lut_cpu;
extern struct cla_dev **cla_lut_pg;
extern unsigned int cla_nr_devs;

#define cla_for_each_accid(dev, accid) \
	for ((accid) = 0; (accid) < CLA_NUM_ACC; (accid)++) \
		for_each_if((dev)->accelerators & BIT(accid))

#define cla_dbg(_dev, fmt, ...) \
	dev_dbg((_dev)->dev, "[%u] " fmt, (_dev)->cpu, ##__VA_ARGS__)
#define cla_info(_dev, fmt, ...) \
	dev_info((_dev)->dev, "[%u] " fmt, (_dev)->cpu, ##__VA_ARGS__)
#define cla_err(_dev, fmt, ...) \
	dev_err((_dev)->dev, "[%u] " fmt, (_dev)->cpu, ##__VA_ARGS__)

#define CLA_REG_SIZE	SZ_64K
#define CLA_FRAME_SIZE	(4 * CLA_REG_SIZE)

/* Return the registers corresponding to this privilege level */
#define cla_get_regs(base, pl) \
	((typeof(base))((uintptr_t)(base) + (pl) * CLA_REG_SIZE))

static inline u64 cla_reg_read(struct cla_dev *dev, off_t reg)
{
	/* MMIO reads are all relaxed, since the driver doesn't use DMA. */
	return readq_relaxed(dev->regs + reg);
}

static inline void cla_reg_write(struct cla_dev *dev, off_t reg, u64 val)
{
	/* MMIO writes are all relaxed, since the driver doesn't use DMA. */
	return writeq_relaxed(val, dev->regs + reg);
}

/*
 * If we're at EL2, use PL2. If we're a guest or nVHE host, use PL1.
 */
#define cla_kernel_pl (is_kernel_in_hyp_mode() ? 2 : 1)

struct cla_domain *cla_dev_domain_get(struct cla_dev *dev);
int cla_domains_finalise(void);
void cla_domains_free(void);

int cla_op_wait_lresp(struct cla_dev *dev, u64 *lresp);
int cla_op_reset(struct cla_dev *dev, unsigned int accid);
int cla_op_reset_all(struct cla_dev *dev);
int cla_op_regread(struct cla_dev *dev, unsigned int accid, unsigned int regidx,
		   size_t nregs, u64 *regs);
int cla_op_regwrite(struct cla_dev *dev, unsigned int accid,
		    unsigned int regidx, size_t nregs, u64 *regs);
int cla_op_setctx(struct cla_dev *dev, unsigned int regidx, size_t nregs,
		  u64 *regs);
int cla_op_getctx(struct cla_dev *dev, unsigned int regidx, size_t nregs,
		  u64 *regs);
int cla_op_entersr(struct cla_dev *dev, unsigned int accid, u64 *srstate);
int cla_op_exitsr(struct cla_dev *dev, unsigned int accid, u64 *srstate);

int cla_regs_install(struct cla_dev *dev, struct cla_ctx *ctx,
		     unsigned int ctx_id);
int cla_regs_uninstall(struct cla_dev *dev, struct cla_ctx *ctx,
		       unsigned int ctx_id);
int cla_ctx_alloc_regs(struct cla_domain *domain, struct cla_ctx *ctx);
void cla_ctx_free_regs(struct cla_domain *domain, struct cla_ctx *ctx);

int cla_mtc_setup(struct cla_dev *dev);
int cla_mtc_clear(struct cla_dev *dev);
int cla_mtc_install(struct cla_dev *dev, struct cla_ctx *ctx);
int cla_mtc_uninstall(struct cla_dev *dev, struct cla_ctx *ctx);
int cla_mtc_get_ctx(struct cla_ctx *ctx);
void cla_mtc_put_ctx(struct cla_ctx *ctx);
void cla_mtc_leak_ctx(struct cla_ctx *ctx);

#endif /* _ARM_CLA_H_ */
