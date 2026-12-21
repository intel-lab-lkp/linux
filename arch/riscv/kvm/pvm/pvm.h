/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __KVM_RISCV_PVM_BACKEND_H
#define __KVM_RISCV_PVM_BACKEND_H

#include <linux/kvm_host.h>
#include <linux/hashtable.h>
#include <kvm/iodev.h>
#include <linux/kvm_types.h>
#include <linux/mm.h>
#include <linux/spinlock.h>
#include <linux/list.h>
#include <linux/hrtimer.h>
#include <linux/kvm_irqfd.h>
#include <asm/kvm_vcpu_fp.h>
#include <asm/csr.h>
#include <asm/ptrace.h>

#define PVM_MODE_SUPERVISOR	0
#define PVM_MODE_USER		1

/* Guest VA windows (Sv39 PGD slots): user 0..255, guest kernel 256..267, host 275..511 */
#define PVM_GUEST_SUP_SLOT_START	256
#define PVM_GUEST_SUP_SLOT_END		268
#define PVM_HOST_SLOT_START		275
#define PVM_HOST_SLOT_END		512

#define SATP_SV39	(8UL << 60)
#define PVM_PTE_V	(1UL << 0)
#define PVM_PTE_R	(1UL << 1)
#define PVM_PTE_W	(1UL << 2)
#define PVM_PTE_X	(1UL << 3)
#define PVM_PTE_U	(1UL << 4)
#define PVM_PTE_G	(1UL << 5)
#define PVM_PTE_A	(1UL << 6)
#define PVM_PTE_D	(1UL << 7)
#define PVM_PTE_LEAF	(PVM_PTE_R | PVM_PTE_W | PVM_PTE_X)

/* Trap frame layout matching switcher.S (288 bytes) */
struct pvm_trap_frame {
	unsigned long ra, gp, tp, t0, t1, t2, s0, s1;
	unsigned long a0, a1, a2, a3, a4, a5, a6, a7;
	unsigned long s2, s3, s4, s5, s6, s7, s8, s9, s10, s11;
	unsigned long t3, t4, t5, t6;
	unsigned long sp, sepc, sstatus, scause, stval;
};

/* Host S-mode context saved while guest runs in U-mode */
struct pvm_hart_ctx {
	unsigned long stack_top;
	unsigned long host_gp;
	unsigned long host_tp;
	unsigned long host_stvec;
	unsigned long loaded_satp;
	unsigned long host_sie;
	unsigned long host_sscratch;
	unsigned long host_sstatus;
	unsigned long host_satp;
	/* Saved host C return context (setjmp-style) */
	unsigned long host_sp;
	unsigned long host_ra;
	unsigned long host_s[12];
};


#define PVM_PT_WP_BITS	10
/* Reverse map (rmap): GFN -> installed shadow L0 PTE slot(s).
 * Each shadow L0 page is an order-1 allocation: the first 4K holds the 512
 * hardware PTEs, and the second 4K holds the 512 corresponding GFNs.
 */
struct pvm_rmap_entry {
	gfn_t gfn;
	kvm_pfn_t pfn;
	unsigned long *ptep;
	struct page *l0_page;
	struct vcpu_pvm *vcpu;
	u32 wp_gen;
	struct hlist_node node;
	struct list_head dead_node;
};

/* Reverse map for an installed 2 MiB shadow PMD (L1) leaf */
struct pvm_huge_entry {
	gfn_t base_gfn;
	kvm_pfn_t base_pfn;
	unsigned long *l1_ptep;
	struct page *l1_page;
	struct vcpu_pvm *vcpu;
	u32 wp_gen;
	struct hlist_node node;
	struct list_head dead_node;
};

/* Deferred reclamation batch: shadow pages and host-page pins are only
 * released after every running vCPU has acked the shootdown (sfence.vma)
 * or left KVM_RUN, since switcher.S flushes U-mode TLB entries on exit.
 */
struct pvm_reap_batch {
	struct list_head list;
	struct list_head dead_rmap;
	struct list_head dead_huge;
	struct list_head dead_pts;
	bool global;
	int seqs[];
};
#define PVM_INVALID_GPA	(~0UL)
#define PVM_INVALID_GFN	((gfn_t)-1)
struct pvm_pt_wp_entry {
	gfn_t gfn;
	struct hlist_node node;
	struct rcu_head rcu;
};

struct vcpu_pvm {
	struct kvm_vcpu vcpu;

	int mode;
	int mp_state;
	bool hsm_starting;

	/* Virtual S-CSRs */
	unsigned long v_sstatus, v_sie, v_sip, v_stvec, v_sscratch;
	unsigned long v_sepc, v_scause, v_stval, v_satp, v_scounteren, v_senvcfg;
	unsigned long v_stimecmp;
	u64 isa;
	u64 timebase_freq;

	/* Saved guest GPRs (pt_regs order: pc, ra, sp, gp, tp, t0..t6) */
	struct user_regs_struct regs;
#ifdef CONFIG_FPU
	struct __riscv_d_ext_state fpu;
	struct __riscv_d_ext_state host_fpu;
#endif

	/* Per-vCPU local INTC sources (level-sensitive for STIP/SEIP, RW for SSIP) */
	raw_spinlock_t sip_lock;
	unsigned long sw_ssip;
	bool timer_pending;
	bool ssaia;
	unsigned long hart_id;
	bool tlb_flush_req;
	bool mmu_sync_req;
	bool fence_i_req;
	/* Deferred shadow PTE installation: kvm->mmu_lock must never be
	 * acquired with IRQs disabled (trap context), because generic KVM
	 * calls kvm_flush_remote_tlbs() (smp_call_function_many(wait=true))
	 * while holding kvm->mmu_lock.
	 */
	bool pending_map;
	bool pm_is_user_page;
	unsigned long pm_scause;
	unsigned long pm_va;
	unsigned long pm_gpa;
	unsigned long pm_hpa;
	unsigned long pm_pte;
	unsigned long pm_mmu_seq;
	int pm_level;
	DECLARE_BITMAP(isa_ext, KVM_RISCV_ISA_EXT_MAX);

	/* PVCS fast event path */
	unsigned long pvcs_va;
	unsigned long pvcs_gpa;
	struct page *pvcs_page;
	unsigned long event_entry;
	unsigned long syscall_entry;
	bool pvcs_enabled;
	bool pvcs_registered;
	int pvcs_dirty;
	unsigned long fault_va;
	unsigned long fault_pte;
	unsigned long *fault_pte_hva;
	bool need_sfence;
	unsigned long need_sfence_addr;

	/* Shadow MMU state (PAs of root pages) */
	raw_spinlock_t mmu_lock;
	atomic_t tlb_flush_seq;
	atomic_t tlb_flush_ack;
	bool rfence_pending;
	bool hsm_stop_req;
	DECLARE_BITMAP(rfence_wait_map, KVM_MAX_VCPUS);
	int rfence_wait_seq[KVM_MAX_VCPUS];
	struct page **huge_gup_pages;
	unsigned int trap_budget;
	unsigned long sup_root_pa;
	unsigned long user_root_pa;
	unsigned long sup_synced_satp;
	bool user_dirty;
	bool kernel_dirty;
	bool bare_dropped;
	bool exit_to_host;
	bool need_gup;
	bool guest_idle;
	gfn_t fault_gfn;
	bool fault_write;
	unsigned long fault_mmu_seq;

	/* Switcher */
	struct pvm_trap_frame tf;
	struct pvm_hart_ctx hctx;
	struct pvm_trap_frame *tf_ptr;
	struct pvm_hart_ctx *hctx_ptr;
	void *switcher_stack;

	/* MMIO read completion state */
	bool mmio_pending;
	int mmio_rd;
	int mmio_len;
	bool mmio_sign_ext;
	unsigned long mmio_pc_next;

	unsigned long traps;
	struct hrtimer timer;
	u64 timer_freq;
	bool timer_armed;
};

static inline struct kvm_pvm_arch *to_kvm_pvm(struct kvm *kvm)
{
	return &kvm->arch.pvm;
}

static inline struct vcpu_pvm *to_pvm(struct kvm_vcpu *vcpu)
{
	return container_of(vcpu, struct vcpu_pvm, vcpu);
}

/* host_mmu.c */
DECLARE_PER_CPU(struct vcpu_pvm *, pvm_active_vcpu);
int pvm_vcpu_init_pvm(struct kvm_vcpu *vcpu);
void pvm_vcpu_uninit_pvm(struct kvm_vcpu *vcpu);
int pvm_mmu_init_vcpu(struct vcpu_pvm *v);
int pvm_map_leaf_seq(struct vcpu_pvm *v, unsigned long root_pa, unsigned long va,
		     unsigned long hpa, unsigned long flags, int level,
		     unsigned long mmu_seq, gfn_t gfn);
bool pvm_unmap_gfn_range(struct kvm *kvm, struct kvm_gfn_range *range);
bool pvm_age_gfn(struct kvm *kvm, struct kvm_gfn_range *range);
bool pvm_guest_va_ok(unsigned long va, bool is_user);
void pvm_mmu_destroy_vcpu(struct vcpu_pvm *v);
void pvm_flush_shadow(struct kvm *kvm);
void pvm_request_tlb_sync(struct kvm *kvm);
void pvm_service_tlb_flush(struct vcpu_pvm *v);
void pvm_sync_host_slots(struct vcpu_pvm *v);
void pvm_sync_kernel_shadow(struct vcpu_pvm *v);
void pvm_sync_user_shadow(struct vcpu_pvm *v);
unsigned long pvm_guest_walk(struct vcpu_pvm *v, unsigned long va,
			     unsigned long *out_pte, int *out_level);
int pvm_gpa_to_hva(struct vcpu_pvm *v, unsigned long gpa, unsigned long *hva, bool write);
int pvm_gfn_to_pfn_atomic(struct vcpu_pvm *v, gfn_t gfn, bool write, kvm_pfn_t *pfn_out);
bool pvm_gfn_is_readonly(struct vcpu_pvm *v, gfn_t gfn);
bool pvm_gfn_needs_dirty_wp(struct vcpu_pvm *v, gfn_t gfn);
void pvm_pt_wp_mark(struct kvm *kvm, gfn_t gfn);
bool pvm_pt_wp_check(struct kvm *kvm, gfn_t gfn);
void pvm_pt_wp_unmark(struct kvm *kvm, gfn_t gfn);
void pvm_pt_wp_free_all(struct kvm *kvm);
void pvm_shadow_wp_range(struct kvm *kvm, struct kvm_memory_slot *slot,
			 unsigned long gfn_offset, unsigned long mask);
unsigned long pvm_active_satp(struct vcpu_pvm *v);

/* switcher.S */
void pvm_switcher_enter(struct vcpu_pvm *v, unsigned long satp);
unsigned long pvm_vcpu_trap_handler(struct vcpu_pvm *v, struct pvm_trap_frame *tf);

/* pvm.c */
int pvm_vcpu_run(struct kvm_vcpu *vcpu);
int pvm_vcpu_get_reg(struct kvm_vcpu *vcpu, const struct kvm_one_reg *reg);
int pvm_vcpu_set_reg(struct kvm_vcpu *vcpu, const struct kvm_one_reg *reg);

/* Virtual interrupt, timer, and AIA state */
void pvm_vcpu_refresh_sip(struct vcpu_pvm *v);
bool pvm_aia_is_csr(int csr);
bool pvm_aia_vcsr_rmw(struct vcpu_pvm *v, int csr, unsigned long *old,
		      unsigned long new_val, unsigned long wr_mask);

/* Whitelist of ISA extensions actually virtualized by PVM */
static const unsigned short pvm_isa_ext_whitelist[] = {
	KVM_RISCV_ISA_EXT_A,
	KVM_RISCV_ISA_EXT_C,
	KVM_RISCV_ISA_EXT_D,
	KVM_RISCV_ISA_EXT_F,
	KVM_RISCV_ISA_EXT_I,
	KVM_RISCV_ISA_EXT_M,
	KVM_RISCV_ISA_EXT_SSTC,
	KVM_RISCV_ISA_EXT_SSAIA,
	KVM_RISCV_ISA_EXT_ZIHINTPAUSE,
	KVM_RISCV_ISA_EXT_ZICNTR,
	KVM_RISCV_ISA_EXT_ZICSR,
	KVM_RISCV_ISA_EXT_ZIFENCEI,
	KVM_RISCV_ISA_EXT_ZCA,
	KVM_RISCV_ISA_EXT_ZCD,
};

bool kvm_pvm_aia_initialized(struct kvm *kvm);
int kvm_pvm_aia_rmw_imsic(struct kvm_vcpu *vcpu, unsigned long isel,
			  unsigned long *val, unsigned long new_val,
			  unsigned long wr_mask);
void kvm_pvm_aia_vcpu_init(struct kvm_vcpu *vcpu);
void kvm_pvm_aia_vcpu_deinit(struct kvm_vcpu *vcpu);
int kvm_pvm_aia_get_csr(struct kvm_vcpu *vcpu, unsigned long reg_num, unsigned long *val);
int kvm_pvm_aia_set_csr(struct kvm_vcpu *vcpu, unsigned long reg_num, unsigned long val);
#ifdef CONFIG_FPU
void pvm_fpu_save(struct __riscv_d_ext_state *s);
void pvm_fpu_restore(struct __riscv_d_ext_state *s);
#endif

extern const struct kvm_riscv_ops kvm_riscv_pvm_ops;

void kvm_pvm_vcpu_block(struct kvm_vcpu *vcpu);
int kvm_pvm_io_bus_read(struct kvm_vcpu *vcpu, gpa_t addr, int len, void *val);
void pvm_tf_to_regs(struct vcpu_pvm *v);
int kvm_pvm_io_bus_write(struct kvm_vcpu *vcpu, gpa_t addr, int len, const void *val);

/* PVCS fast event path */
void pvm_pvcs_sync_if(struct vcpu_pvm *v);
void pvm_pvcs_set_if(struct vcpu_pvm *v, bool enable);
void pvm_pvcs_mark_dirty(struct vcpu_pvm *v);
void pvm_pvcs_update_ip(struct vcpu_pvm *v, bool pending_enabled);
int pvm_pvcs_deliver_event(struct vcpu_pvm *v, unsigned long cause, unsigned long tval);
int pvm_pvcs_hypercall(struct vcpu_pvm *v);
int pvm_try_map_huge_roots(struct vcpu_pvm *v, unsigned long va, unsigned long gpa,
			   unsigned long pte_flags, bool is_user_page,
			   unsigned long mmu_seq);
bool pvm_huge_range_needs_wp(struct vcpu_pvm *v, gfn_t gfn0);
void pvm_reap_init(struct kvm *kvm);
void pvm_reap_destroy(struct kvm *kvm);
void pvm_reap_try(struct kvm *kvm);

void pvm_shadow_invlpg_root(struct vcpu_pvm *v, unsigned long root_pa, unsigned long va);
void pvm_shadow_clear_guest_range(struct vcpu_pvm *v, unsigned long root_pa, int end_slot);

#endif /* __KVM_RISCV_PVM_BACKEND_H */
