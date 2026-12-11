/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2015 Linaro Ltd.
 * Author: Shannon Zhao <shannon.zhao@linaro.org>
 */

#ifndef __ASM_ARM_KVM_PMU_H
#define __ASM_ARM_KVM_PMU_H

#include <linux/atomic.h>
#include <linux/kvm_types.h>
#include <linux/perf_event.h>
#include <linux/perf/arm_pmuv3.h>
#include <linux/perf/arm_pmu.h>

#define KVM_ARMV8_PMU_MAX_COUNTERS	32

/* PPI #23 - architecturally specified for GICv5 */
#define KVM_ARMV8_PMU_GICV5_IRQ		0x20000017

#define kvm_pmu_counter_deferred(attr)			\
	({						\
		!has_vhe() && (attr)->exclude_host;	\
	})

struct kvm;
struct kvm_device_attr;
struct kvm_vcpu;

#if IS_ENABLED(CONFIG_HW_PERF_EVENTS) && IS_ENABLED(CONFIG_KVM)

struct kvm_pmc {
	u8 idx;	/* index into the pmu->pmc array */
	struct perf_event *perf_event;
};

struct kvm_pmu_events {
	u64 events_host;
	u64 events_guest;
};

struct kvm_pmu {
	struct irq_work overflow_work;
	struct kvm_pmu_events events;
	struct kvm_pmc pmc[KVM_ARMV8_PMU_MAX_COUNTERS];
	atomic64_t pmovs_pending;
	u64 ovf32_offset[ARMV8_PMU_MAX_GENERAL_COUNTERS];
	u64 ovf32_mask;
	int irq_num;
	bool created;
	bool loaded_on_cpu;
	bool multiplex_enables;
	enum vcpu_pmu_register_access access;
};

struct arm_pmu_entry {
	struct list_head entry;
	struct arm_pmu *arm_pmu;
};

bool kvm_supports_guest_pmuv3(void);
#define kvm_arm_pmu_irq_initialized(v)	((v)->arch.pmu.irq_num != 0)
u64 kvm_pmu_get_counter_value(struct kvm_vcpu *vcpu, u64 select_idx);
void kvm_pmu_set_counter_value(struct kvm_vcpu *vcpu, u64 select_idx, u64 val);
void kvm_pmu_set_counter_value_user(struct kvm_vcpu *vcpu, u64 select_idx, u64 val);
u64 kvm_pmu_implemented_counter_mask(struct kvm_vcpu *vcpu);
u64 kvm_pmu_hyp_counter_mask(struct kvm_vcpu *vcpu);
u64 kvm_pmu_accessible_counter_mask(struct kvm_vcpu *vcpu);
u32 kvm_pmu_event_mask(struct kvm *kvm);
u64 kvm_pmu_get_pmceid(struct kvm_vcpu *vcpu, bool pmceid1);
void kvm_pmu_vcpu_init(struct kvm_vcpu *vcpu);
void kvm_pmu_vcpu_destroy(struct kvm_vcpu *vcpu);
void kvm_pmu_reprogram_counter_mask(struct kvm_vcpu *vcpu, u64 val);
void kvm_pmu_flush_hwstate(struct kvm_vcpu *vcpu);
void kvm_pmu_sync_hwstate(struct kvm_vcpu *vcpu);
bool kvm_pmu_overflow_status(struct kvm_vcpu *vcpu);
bool kvm_pmu_should_notify_user(struct kvm_vcpu *vcpu);
bool kvm_pmu_update_run(struct kvm_vcpu *vcpu);
void kvm_pmu_software_increment(struct kvm_vcpu *vcpu, u64 val);
void kvm_pmu_handle_pmcr(struct kvm_vcpu *vcpu, u64 val);
void kvm_pmu_set_counter_event_type(struct kvm_vcpu *vcpu, u64 data,
				    u64 select_idx);
void kvm_vcpu_reload_pmu(struct kvm_vcpu *vcpu);
int kvm_arm_pmu_v3_set_attr(struct kvm_vcpu *vcpu,
			    struct kvm_device_attr *attr);
int kvm_arm_pmu_v3_get_attr(struct kvm_vcpu *vcpu,
			    struct kvm_device_attr *attr);
int kvm_arm_pmu_v3_has_attr(struct kvm_vcpu *vcpu,
			    struct kvm_device_attr *attr);
int kvm_arm_pmu_v3_enable(struct kvm_vcpu *vcpu);

struct kvm_pmu_events *kvm_get_pmu_events(void);
void kvm_set_pmu_events(u64 set, struct perf_event_attr *attr);
void kvm_clr_pmu_events(u64 clr);
bool kvm_set_pmuserenr(u64 val);
void kvm_vcpu_pmu_restore_guest(struct kvm_vcpu *vcpu);
void kvm_vcpu_pmu_restore_host(struct kvm_vcpu *vcpu);
void kvm_vcpu_pmu_resync_el0(void);
bool kvm_pmu_emul_overflow_status(struct kvm_vcpu *vcpu);
bool kvm_pmu_part_overflow_status(struct kvm_vcpu *vcpu);

#define kvm_vcpu_has_pmu(vcpu)					\
	(vcpu_has_feature(vcpu, KVM_ARM_VCPU_PMU_V3))

#define kvm_vcpu_has_pmuv3_strict(vcpu)				\
	(vcpu_has_feature(vcpu, KVM_ARM_VCPU_PMU_V3_STRICT))

bool has_kvm_pmu_partition_support(void);
void kvm_pmu_partition_enable(struct kvm *kvm, bool enable);
bool kvm_pmu_is_partitioned(struct kvm *kvm);
u64 kvm_pmu_direct_reg_read(struct kvm_vcpu *vcpu, unsigned int reg);
void kvm_pmu_direct_reg_write(struct kvm_vcpu *vcpu, unsigned int reg,
			      u64 val, bool set);
u64 kvm_pmu_part_ovf32_mask(struct kvm_vcpu *vcpu);
void kvm_pmu_direct_swinc(struct kvm_vcpu *vcpu, u64 val);
void kvm_pmu_reload_part(struct kvm_vcpu *vcpu);
u64 kvm_pmu_guest_counter_mask(void);
void kvm_pmu_load(struct kvm_vcpu *vcpu);
void kvm_pmu_put(struct kvm_vcpu *vcpu);
void kvm_pmu_handle_guest_irq(u64 pmovsr);
bool kvm_pmu_host_start(void);
bool kvm_pmu_host_stop(void);

#define kvm_pmu_get_access(vcpu)	((vcpu)->arch.pmu.access)
#define kvm_pmu_reset_access(vcpu)					\
	do {								\
		struct kvm_vcpu *__vcpu = (vcpu);			\
		__vcpu->arch.pmu.access = VCPU_PMU_ACCESS_FREE;		\
		atomic64_set(&__vcpu->arch.pmu.pmovs_pending, 0);	\
	} while (0)

/*
 * Updates the vcpu's view of the pmu events for this cpu.
 * Must be called before every vcpu run after disabling interrupts, to ensure
 * that an interrupt cannot fire and update the structure.
 */
#define kvm_pmu_update_vcpu_events(vcpu)				\
	do {								\
		if (!has_vhe() && system_supports_pmuv3())		\
			vcpu->arch.pmu.events = *kvm_get_pmu_events();	\
	} while (0)

u8 kvm_arm_pmu_get_pmuver_limit(void);
u64 kvm_pmu_evtyper_mask(struct kvm *kvm);
int kvm_arm_set_default_pmu(struct kvm *kvm);
u8 kvm_arm_pmu_get_max_counters(struct kvm *kvm);
unsigned int kvm_arm_pmu_part_hpmn(unsigned int n);
bool kvm_arm_pmu_part_nr_valid(struct kvm *kvm, unsigned int n);

u64 kvm_vcpu_read_pmcr(struct kvm_vcpu *vcpu);
bool kvm_pmu_counter_is_hyp(struct kvm_vcpu *vcpu, unsigned int idx);
struct kvm_vcpu *kvm_pmc_to_vcpu(const struct kvm_pmc *pmc);
struct kvm_pmc *kvm_vcpu_idx_to_pmc(struct kvm_vcpu *vcpu, int cnt_idx);
u64 kvm_pmc_read_evtreg(const struct kvm_pmc *pmc);
bool kvm_pmc_counts_at_el0(struct kvm_pmc *pmc);
bool kvm_pmc_counts_at_el1(struct kvm_pmc *pmc);
bool kvm_pmc_counts_at_el2(struct kvm_pmc *pmc);
void kvm_pmu_nested_transition(struct kvm_vcpu *vcpu);
#else
struct kvm_pmu {
	bool loaded_on_cpu;
};

static inline bool kvm_supports_guest_pmuv3(void)
{
	return false;
}

#define kvm_arm_pmu_irq_initialized(v)	(false)
static inline u64 kvm_pmu_get_counter_value(struct kvm_vcpu *vcpu,
					    u64 select_idx)
{
	return 0;
}
static inline bool kvm_pmu_is_partitioned(struct kvm *kvm)
{
	return false;
}

static inline enum vcpu_pmu_register_access kvm_pmu_get_access(struct kvm_vcpu *vcpu)
{
	return VCPU_PMU_ACCESS_FREE;
}

static inline void kvm_pmu_reset_access(struct kvm_vcpu *vcpu) {}
static inline u64 kvm_pmu_direct_reg_read(struct kvm_vcpu *vcpu,
					  unsigned int reg)
{
	return 0;
}
static inline void kvm_pmu_direct_reg_write(struct kvm_vcpu *vcpu,
					    unsigned int reg, u64 val,
					    bool set) {}

static inline u64 kvm_pmu_part_ovf32_mask(struct kvm_vcpu *vcpu)
{
	return 0;
}

static inline void kvm_pmu_direct_swinc(struct kvm_vcpu *vcpu, u64 val) {}
static inline void kvm_pmu_reload_part(struct kvm_vcpu *vcpu) {}
static inline void kvm_pmu_load(struct kvm_vcpu *vcpu) {}
static inline void kvm_pmu_put(struct kvm_vcpu *vcpu) {}
static inline void kvm_pmu_set_counter_value(struct kvm_vcpu *vcpu,
					     u64 select_idx, u64 val) {}
static inline void kvm_pmu_set_counter_value_user(struct kvm_vcpu *vcpu,
						  u64 select_idx, u64 val) {}
static inline u64 kvm_pmu_implemented_counter_mask(struct kvm_vcpu *vcpu)
{
	return 0;
}

static inline u64 kvm_pmu_hyp_counter_mask(struct kvm_vcpu *vcpu)
{
	return 0;
}

static inline u64 kvm_pmu_accessible_counter_mask(struct kvm_vcpu *vcpu)
{
	return 0;
}
static inline u32 kvm_pmu_event_mask(struct kvm *kvm)
{
	return 0;
}
static inline void kvm_pmu_vcpu_init(struct kvm_vcpu *vcpu) {}
static inline void kvm_pmu_vcpu_destroy(struct kvm_vcpu *vcpu) {}
static inline void kvm_pmu_reprogram_counter_mask(struct kvm_vcpu *vcpu, u64 val) {}
static inline void kvm_pmu_flush_hwstate(struct kvm_vcpu *vcpu) {}
static inline void kvm_pmu_sync_hwstate(struct kvm_vcpu *vcpu) {}
static inline bool kvm_pmu_should_notify_user(struct kvm_vcpu *vcpu)
{
	return false;
}
static inline bool kvm_pmu_update_run(struct kvm_vcpu *vcpu) { return false; }
static inline void kvm_pmu_software_increment(struct kvm_vcpu *vcpu, u64 val) {}
static inline void kvm_pmu_handle_pmcr(struct kvm_vcpu *vcpu, u64 val) {}
static inline void kvm_pmu_set_counter_event_type(struct kvm_vcpu *vcpu,
						  u64 data, u64 select_idx) {}
static inline int kvm_arm_pmu_v3_set_attr(struct kvm_vcpu *vcpu,
					  struct kvm_device_attr *attr)
{
	return -ENXIO;
}
static inline int kvm_arm_pmu_v3_get_attr(struct kvm_vcpu *vcpu,
					  struct kvm_device_attr *attr)
{
	return -ENXIO;
}
static inline int kvm_arm_pmu_v3_has_attr(struct kvm_vcpu *vcpu,
					  struct kvm_device_attr *attr)
{
	return -ENXIO;
}
static inline int kvm_arm_pmu_v3_enable(struct kvm_vcpu *vcpu)
{
	return 0;
}
static inline u64 kvm_pmu_get_pmceid(struct kvm_vcpu *vcpu, bool pmceid1)
{
	return 0;
}

#define kvm_vcpu_has_pmu(vcpu)		({ false; })
#define kvm_vcpu_has_pmuv3_strict(vcpu)	({ false; })
static inline void kvm_pmu_update_vcpu_events(struct kvm_vcpu *vcpu) {}
static inline void kvm_set_pmu_events(u64 set, struct perf_event_attr *attr) {}
static inline void kvm_clr_pmu_events(u64 clr) {}
static inline bool kvm_set_pmuserenr(u64 val)
{
	return false;
}
static inline void kvm_vcpu_pmu_restore_guest(struct kvm_vcpu *vcpu) {}
static inline void kvm_vcpu_pmu_restore_host(struct kvm_vcpu *vcpu) {}
static inline void kvm_vcpu_reload_pmu(struct kvm_vcpu *vcpu) {}
static inline u8 kvm_arm_pmu_get_pmuver_limit(void)
{
	return 0;
}
static inline u64 kvm_pmu_evtyper_mask(struct kvm *kvm)
{
	return 0;
}
static inline void kvm_vcpu_pmu_resync_el0(void) {}

static inline int kvm_arm_set_default_pmu(struct kvm *kvm)
{
	return -ENODEV;
}

static inline u8 kvm_arm_pmu_get_max_counters(struct kvm *kvm)
{
	return 0;
}

static inline unsigned int kvm_arm_pmu_part_hpmn(unsigned int n)
{
	return n;
}

static inline bool kvm_arm_pmu_part_nr_valid(struct kvm *kvm, unsigned int n)
{
	return false;
}

static inline u64 kvm_vcpu_read_pmcr(struct kvm_vcpu *vcpu)
{
	return 0;
}

static inline bool kvm_pmu_counter_is_hyp(struct kvm_vcpu *vcpu, unsigned int idx)
{
	return false;
}

static inline void kvm_pmu_nested_transition(struct kvm_vcpu *vcpu) {}

static inline u64 kvm_pmu_guest_counter_mask(void)
{
	return 0;
}

static inline void kvm_pmu_handle_guest_irq(u64 pmovsr) {}
static inline bool kvm_pmu_host_start(void) { return false; }
static inline bool kvm_pmu_host_stop(void) { return false; }

static inline bool has_kvm_pmu_partition_support(void)
{
	return false;
}

static inline void kvm_pmu_partition_enable(struct kvm *kvm, bool enable) {}

#endif

#endif
