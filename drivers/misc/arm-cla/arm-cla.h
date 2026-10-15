/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Arm CLA driver - internal definitions
 *
 * Copyright 2026 Arm Limited.
 */
#ifndef _ARM_CLA_H_
#define _ARM_CLA_H_

#include <linux/atomic.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/io.h>
#include <linux/kref.h>
#include <linux/kthread.h>
#include <linux/list.h>
#include <linux/mdev.h>
#include <linux/mm.h>
#include <linux/mm_types.h>
#include <linux/mutex.h>
#include <linux/rhashtable-types.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include "arm-cla-regs.h"

/* Number of accelerators per CLA */
#define CLA_NUM_ACC		8
#define CLA_NUM_DATA_REGS	8
#define CLA_SRSTATE_LEN		8

/* Quantum of CLA assignment */
#define CLA_SLICE_MS		100

struct kvm;
struct kvm_arch_guest_mmu;

struct cla_domain;

struct cla_call_on_cpu {
	int ret;
	struct {
		struct cla_ctx *prev_ctx;
		struct cla_ctx *next_ctx;
	} sched;
	struct kthread_work switch_ctx;
};

struct cla_accel_desc {
	u64 iidr;
	u64 devarch;
	u64 revidr;
};

enum cla_mdev_type {
	CLA_MDEV_TYPE_PL1,
	CLA_MDEV_NUM_TYPES,
};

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
 * @aidr:		CLA Architecture ID.
 * @accel_descs:	Accelerator ID registers.
 *
 * Mutable, protected by CPU hotplug locking:
 * @discovered:		Discovered state is cached.
 * @broken:		Hardware failure.
 * @worker:		CPU-bound worker to communicate with CLA.
 * @call:		Scheduling work.
 *
 * Other mutable state:
 * @mdev_parent:	Mdev structure for the VFIO interface.
 * @mdev_types:		Mdev types that can be created from this device.
 * @mdev_types_ptr:	Pointers to @mdev_type.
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
	u64 aidr;
	struct cla_accel_desc accel_descs[CLA_NUM_ACC];

	bool discovered;
	bool broken;
	struct kthread_worker *worker;
	struct cla_call_on_cpu call;

#if IS_ENABLED(CONFIG_ARM_CLA_MDEV)
	struct mdev_parent mdev_parent;
	struct mdev_type mdev_types[CLA_MDEV_NUM_TYPES];
	struct mdev_type *mdev_types_ptr[CLA_MDEV_NUM_TYPES];
#endif
};

/**
 * struct cla_domain - Collection of cla_dev
 *
 * The whole domain is assigned to a single cla_ctx at a time.
 *
 * Immutable state:
 * @id:			Consecutive userspace domain identifier.
 * @pg_offset:		Mmap offset of the first device.
 * @nr_devs:		Number of devices in the domain.
 * @devs:		Devices.
 * @iommu_group:	Handle for VFIO group.
 *
 * Mutable, only accessed under @lock:
 * @lock:		Protects the following members.
 * @ctxs:		All live contexts, keyed on cla_ctx_key.
 * @queued_ctxs:	Queue of contexts waiting for assignment.
 * @nr_ctxs:		Context count. Negative value for exclusive assignment.
 * @worker:		Kthread worker to coordinate reassignment.
 * @reassign:		Delayed work that switches contexts with time slicing.
 *
 * Mutable, some reads outside the lock:
 * @broken:		Hardware failure in any device in the domain.
 * @assigned_ctx:	Context to which domain is currently assigned.
 */
struct cla_domain {
	unsigned int id;
	unsigned long pg_offset;
	unsigned int nr_devs;
	struct cla_dev **devs;

	struct mutex lock;
	bool broken;
	long nr_ctxs;
	struct rhashtable ctxs;
	struct list_head queued_ctxs;
	struct cla_ctx *assigned_ctx;
	struct kthread_worker *worker;
	struct kthread_delayed_work reassign;

#if IS_ENABLED(CONFIG_ARM_CLA_MDEV)
	struct iommu_group *iommu_group;
#endif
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
 * struct cla_regs_pl1 - Saved CLA register state (PL1)
 * @pl0ctrl: Host PL0 control register
 *
 * Most registers are simply reset when transitionning to and from VMs, since we
 * don't support shared assignment.
 */
struct cla_regs_pl1 {
	u64 pl0ctrl;
};

enum cla_ctx_type {
	CLA_CTX_PL0,
	CLA_CTX_PL1,
};

/**
 * struct cla_ctx_key - Unique context identifier
 * @type: Context type, PL0 or PL1
 * @mm: For PL0 contexts, the mm.
 * @file: for PL0 contexts, the file.
 * @kvm: For PL1 contexts, the virtual machine.
 */
struct cla_ctx_key {
	enum cla_ctx_type type;
	union {
		struct {
			struct mm_struct *mm;
			struct file *file;
		};
		struct kvm *kvm;
	};
};

#define CLA_CTX_KEY_PL0(_mm, _file)		\
	{					\
		.type = CLA_CTX_PL0,		\
		.mm = (_mm),			\
		.file = (_file),		\
	}

#define CLA_CTX_KEY_PL1(_kvm)			\
	{					\
		.type = CLA_CTX_PL1,		\
		.kvm = (_kvm),			\
	}

/**
 * struct cla_ctx - Domain context
 *
 * Immutable state:
 * @domain:		The domain of this context.
 * @key:		Key in cla_domain::ctxs hashtable.
 * @node:		Node in cla_domain::ctxs hashtable.
 *
 * Mutable, reference counted:
 * @refcnt:		All references to this context. Context is freed
 *			when this drops to zero.
 *
 * Mutable, protected by domain::lock:
 * @queue_node:		Node in cla_domain::queued_ctxs.
 * @waitq:		Faulting threads sleep until assignment.
 *
 * Mutable, protected by domain::lock, some reads outside the lock:
 * @users:		Users accessing this context. Context is killed when
 *			this drops to zero.
 *
 * Mutable, written by domain reassignment, device work, and CPU hotplug:
 * @regs:		State for each device in domain.
 * @asid:		Pinned ASID of live context.
 * @guest_mmu:		Stage 2 translation configuration.
 */
struct cla_ctx {
	struct kref refcnt;
	struct rhash_head node;

	struct cla_domain *domain;
	struct cla_ctx_key key;

	refcount_t users;
	struct list_head queue_node;
	void **regs;
	union {
		unsigned int asid;
		struct kvm_arch_guest_mmu *guest_mmu;
	};
	wait_queue_head_t waitq;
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
void cla_domains_sched_exit(void);
void cla_domains_free(void);
int cla_domain_sched_init(struct cla_domain *domain);
void cla_domain_sched_exit(struct cla_domain *domain);
void cla_domain_set_broken(struct cla_domain *domain);
struct cla_ctx *cla_domain_lookup_ctx(struct cla_domain *domain,
				      struct cla_ctx_key *key);
int cla_domain_insert_ctx(struct cla_domain *domain, struct cla_ctx *ctx);
void cla_domain_remove_ctx(struct cla_domain *domain, struct cla_ctx *ctx);
void cla_domain_schedule_reassignment(struct cla_domain *domain);
struct cla_ctx *cla_ctx_create(struct cla_domain *domain,
			       struct cla_ctx_key *key);
void cla_ctx_destroy(struct cla_domain *domain, struct cla_ctx_key *key);
void cla_ctx_free(struct kref *ref);

static inline void cla_ctx_get(struct cla_ctx *ctx)
{
	kref_get(&ctx->refcnt);
}

static inline void cla_ctx_put(struct cla_ctx *ctx)
{
	kref_put(&ctx->refcnt, cla_ctx_free);
}

static inline bool cla_ctx_is_dying(struct cla_ctx *ctx)
{
	return refcount_read(&ctx->users) == 0;
}

#define cla_ctx_is_pl0(ctx) ((ctx)->key.type == CLA_CTX_PL0)
#define cla_ctx_is_pl1(ctx) ((ctx)->key.type == CLA_CTX_PL1)

void cla_dev_switch_ctx_work(struct kthread_work *work);
int cla_dev_switch_ctx(struct cla_dev *dev, struct cla_ctx *prev_ctx,
		       struct cla_ctx *next_ctx);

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

int cla_user_init(void);
void cla_user_exit(void);
u8 cla_user_accels(struct cla_dev *dev, struct file *file);

#if IS_ENABLED(CONFIG_ARM_CLA_MDEV)
int cla_mdev_init(void);
void cla_mdev_exit(void);
void cla_mdev_enable(void);
int cla_domain_mdev_init(struct cla_domain *domain);
void cla_domain_mdev_exit(struct cla_domain *domain);
#else
static inline int cla_mdev_init(void)
{
	return 0;
}
static inline void cla_mdev_exit(void) {}
static inline void cla_mdev_enable(void) {}
static inline int cla_domain_mdev_init(struct cla_domain *domain)
{
	return 0;
}
static inline void cla_domain_mdev_exit(struct cla_domain *domain) {}
#endif

#endif /* _ARM_CLA_H_ */
