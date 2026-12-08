/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Helpers used for SEV guests
 *
 */
#ifndef SELFTEST_KVM_SEV_H
#define SELFTEST_KVM_SEV_H

#include <stdint.h>
#include <stdbool.h>

#include "linux/psp-sev.h"

#include "kvm_util.h"
#include "svm_util.h"
#include "processor.h"

enum sev_guest_state {
	SEV_GUEST_STATE_UNINITIALIZED = 0,
	SEV_GUEST_STATE_LAUNCH_UPDATE,
	SEV_GUEST_STATE_LAUNCH_SECRET,
	SEV_GUEST_STATE_RUNNING,
};

#define SEV_POLICY_NO_DBG	(1UL << 0)
#define SEV_POLICY_ES		(1UL << 2)

#define SNP_POLICY_SMT		(1ULL << 16)
#define SNP_POLICY_RSVD_MBO	(1ULL << 17)
#define SNP_POLICY_DBG		(1ULL << 19)

#define GHCB_MSR_TERM_REQ	0x100

#define SNP_ACTIVE_SEV_FEATURE	BIT_ULL(0)
#define VMSA_PMD_SIZE		BIT_ULL(21)
#define VMSA_MIN_GPA		(VMSA_PMD_SIZE + PAGE_SIZE)

struct snp_test_vmsa {
	struct vmcb_seg es, cs, ss, ds, fs, gs;
	struct vmcb_seg gdtr, ldtr, idtr, tr;
	u64 pl0_ssp, pl1_ssp, pl2_ssp, pl3_ssp;
	u64 u_cet;
	u8 reserved_0xc8[2];
	u8 vmpl;
	u8 cpl;
	u8 reserved_0xcc[4];
	u64 efer;
	u8 reserved_0xd8[104];
	u64 xss;
	u64 cr4, cr3, cr0, dr7, dr6, rflags, rip;
	u64 dr0, dr1, dr2, dr3;
	u64 dr0_addr_mask, dr1_addr_mask, dr2_addr_mask, dr3_addr_mask;
	u8 reserved_0x1c0[24];
	u64 rsp, s_cet, ssp, isst_addr, rax;
	u64 star, lstar, cstar, sfmask, kernel_gs_base;
	u64 sysenter_cs, sysenter_esp, sysenter_eip, cr2;
	u8 reserved_0x248[32];
	u64 g_pat, dbgctl, br_from, br_to, last_excp_from, last_excp_to;
	u8 reserved_0x298[80];
	u32 pkru, tsc_aux;
	u64 tsc_scale, tsc_offset;
	u8 reserved_0x300[8];
	u64 rcx, rdx, rbx, reserved_0x320, rbp, rsi, rdi;
	u64 r8, r9, r10, r11, r12, r13, r14, r15;
	u8 reserved_0x380[16];
	u64 guest_exit_info_1, guest_exit_info_2, guest_exit_int_info, guest_nrip;
	u64 sev_features, vintr_ctrl, guest_exit_code, virtual_tom, tlb_id, pcpu_id;
	u64 event_inj, xcr0;
	u8 reserved_0x3f0[16];
	u64 x87_dp;
	u32 mxcsr;
	u16 x87_ftw, x87_fsw, x87_fcw, x87_fop, x87_ds, x87_cs;
	u64 x87_rip;
	u8 fpreg_x87[80];
	u8 fpreg_xmm[256];
	u8 fpreg_ymm[256];
} __packed;

static_assert(offsetof(struct snp_test_vmsa, vmpl) == 0xca, "VMSA VMPL offset");
static_assert(offsetof(struct snp_test_vmsa, rip) == 0x178, "VMSA RIP offset");
static_assert(offsetof(struct snp_test_vmsa, sev_features) == 0x3b0, "VMSA SEV features offset");
static_assert(offsetof(struct snp_test_vmsa, xcr0) == 0x3e8, "VMSA XCR0 offset");

void snp_prepare_vmsa(struct kvm_vcpu *vcpu, struct snp_test_vmsa *vmsa,
		      void *entry);

static inline bool is_sev_snp_vm(struct kvm_vm *vm)
{
	return vm->type == KVM_X86_SNP_VM;
}

static inline bool is_sev_es_vm(struct kvm_vm *vm)
{
	return is_sev_snp_vm(vm) || vm->type == KVM_X86_SEV_ES_VM;
}

static inline bool is_sev_vm(struct kvm_vm *vm)
{
	return is_sev_es_vm(vm) || vm->type == KVM_X86_SEV_VM;
}

void sev_vm_launch(struct kvm_vm *vm, u32 policy);
void sev_vm_launch_measure(struct kvm_vm *vm, u8 *measurement);
void sev_vm_launch_finish(struct kvm_vm *vm);
void snp_vm_launch_start(struct kvm_vm *vm, u64 policy);
void snp_vm_launch_update(struct kvm_vm *vm);
void snp_vm_launch_finish(struct kvm_vm *vm);

struct kvm_vm *vm_sev_create_with_one_vcpu(u32 type, void *guest_code,
					   struct kvm_vcpu **cpu);
void vm_sev_launch(struct kvm_vm *vm, u64 policy, u8 *measurement);

kvm_static_assert(SEV_RET_SUCCESS == 0);

/*
 * A SEV-SNP VM requires the policy reserved bit to always be set.
 * The SMT policy bit is also required to be set based on SMT being
 * available and active on the system.
 */
static inline u64 snp_default_policy(void)
{
	return SNP_POLICY_RSVD_MBO | (is_smt_on() ? SNP_POLICY_SMT : 0);
}

/*
 * The KVM_MEMORY_ENCRYPT_OP uAPI is utter garbage and takes an "unsigned long"
 * instead of a proper struct.  The size of the parameter is embedded in the
 * ioctl number, i.e. is ABI and thus immutable.  Hack around the mess by
 * creating an overlay to pass in an "unsigned long" without a cast (casting
 * will make the compiler unhappy due to dereferencing an aliased pointer).
 */
#define __vm_sev_ioctl(vm, cmd, arg)					\
({									\
	int r;								\
									\
	union {								\
		struct kvm_sev_cmd c;					\
		unsigned long raw;					\
	} sev_cmd = { .c = {						\
		.id = (cmd),						\
		.data = (u64)(arg),				\
		.sev_fd = (vm)->arch.sev_fd,				\
	} };								\
									\
	r = __vm_ioctl(vm, KVM_MEMORY_ENCRYPT_OP, &sev_cmd.raw);	\
	r ?: sev_cmd.c.error;						\
})

#define vm_sev_ioctl(vm, cmd, arg)					\
({									\
	int ret = __vm_sev_ioctl(vm, cmd, arg);				\
									\
	__TEST_ASSERT_VM_VCPU_IOCTL(!ret, #cmd,	ret, vm);		\
})

static inline int __vcpu_sev_ioctl(struct kvm_vcpu *vcpu, u32 cmd, void *arg)
{
	union {
		struct kvm_sev_cmd c;
		unsigned long raw;
	} sev_cmd = { .c = {
		.id = cmd,
		.data = (u64)arg,
		.sev_fd = vcpu->vm->arch.sev_fd,
	} };
	int ret;

	ret = __vcpu_ioctl(vcpu, KVM_MEMORY_ENCRYPT_OP, &sev_cmd.raw);
	return ret ?: sev_cmd.c.error;
}

#define vcpu_sev_ioctl(vcpu, cmd, arg)				\
({								\
	struct kvm_vcpu *__vcpu = (vcpu);				\
	int ret = __vcpu_sev_ioctl(__vcpu, cmd, arg);		\
								\
	__TEST_ASSERT_VM_VCPU_IOCTL(!ret, #cmd, ret, __vcpu->vm);	\
})

void sev_vm_init(struct kvm_vm *vm);
void sev_es_vm_init(struct kvm_vm *vm);
void snp_vm_init(struct kvm_vm *vm);

static inline void vmgexit(void)
{
	__asm__ __volatile__("rep; vmmcall" ::: "memory");
}

static inline void sev_register_encrypted_memory(struct kvm_vm *vm,
						 struct userspace_mem_region *region)
{
	struct kvm_enc_region range = {
		.addr = region->region.userspace_addr,
		.size = region->region.memory_size,
	};

	vm_ioctl(vm, KVM_MEMORY_ENCRYPT_REG_REGION, &range);
}

static inline void sev_launch_update_data(struct kvm_vm *vm, gpa_t gpa,
					  u64 size)
{
	struct kvm_sev_launch_update_data update_data = {
		.uaddr = (unsigned long)addr_gpa2hva(vm, gpa),
		.len = size,
	};

	vm_sev_ioctl(vm, KVM_SEV_LAUNCH_UPDATE_DATA, &update_data);
}

static inline void snp_launch_update_data(struct kvm_vm *vm, gpa_t gpa,
					  u64 hva, u64 size, u8 type)
{
	struct kvm_sev_snp_launch_update update_data = {
		.uaddr = hva,
		.gfn_start = gpa >> PAGE_SHIFT,
		.len = size,
		.type = type,
	};

	vm_sev_ioctl(vm, KVM_SEV_SNP_LAUNCH_UPDATE, &update_data);
}

static inline void snp_launch_update_vmsa(struct kvm_vm *vm, gpa_t gpa,
					  void *vmsa)
{
	vm_mem_set_private(vm, gpa, PAGE_SIZE);
	snp_launch_update_data(vm, gpa, (u64)vmsa, PAGE_SIZE,
			       KVM_SEV_SNP_PAGE_TYPE_VMSA);
}

static inline void snp_get_vcpu_state(struct kvm_vcpu *vcpu,
				      struct kvm_sev_snp_vcpu_state *state)
{
	vcpu_sev_ioctl(vcpu, KVM_SEV_SNP_GET_VCPU_STATE, state);
}

static inline void snp_set_vcpu_state(struct kvm_vcpu *vcpu, gpa_t vmsa_gpa)
{
	struct kvm_sev_snp_vcpu_state state = {
		.vmsa_gpa = vmsa_gpa,
		.valid_fields = KVM_SEV_SNP_VCPU_STATE_VMSA_VALID,
	};

	vcpu_sev_ioctl(vcpu, KVM_SEV_SNP_SET_VCPU_STATE, &state);
}

static inline void sev_dbg_crypt_memory(struct kvm_vm *vm, unsigned int cmd,
					void *dst, void *src, unsigned int len)
{
	struct kvm_sev_dbg dbg = {
		.src_uaddr = (unsigned long)src,
		.dst_uaddr = (unsigned long)dst,
		.len = len,
	};

	vm_sev_ioctl(vm, cmd, &dbg);
}

static inline void sev_decrypt_memory(struct kvm_vm *vm, void *dst, void *src,
				      unsigned int len)
{
	sev_dbg_crypt_memory(vm, KVM_SEV_DBG_DECRYPT, dst, src, len);
}

static inline void sev_encrypt_memory(struct kvm_vm *vm, void *dst, void *src,
				      unsigned int len)
{
	sev_dbg_crypt_memory(vm, KVM_SEV_DBG_ENCRYPT, dst, src, len);
}

#endif /* SELFTEST_KVM_SEV_H */
