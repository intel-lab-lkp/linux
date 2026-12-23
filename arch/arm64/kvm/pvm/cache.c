// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (C) 2026 Huawei Technologies Co., Ltd. */

#include <linux/cacheflush.h>
#include <linux/kvm_host.h>
#include <linux/mm.h>

#include <asm/esr.h>
#include <asm/insn.h>
#include <asm/kvm_emulate.h>
#include <asm/kvm_mmu.h>
#include <asm/kvm_pvm.h>

#include "mmu.h"
#include "pvm.h"

static int pvm_inject_dc_abort(struct kvm_vcpu *vcpu, u64 va, u32 fsc)
{
	u64 esr = ((u64)ESR_ELx_EC_DABT_CUR << ESR_ELx_EC_SHIFT) |
		  ESR_ELx_IL | ESR_ELx_CM | ESR_ELx_WNR | (fsc & ESR_ELx_FSC);

	/* Supply the data-abort syndrome and operand VA for an UNKNOWN trap. */
	kvm_inject_sea_dabt(vcpu, va);
	vcpu_write_sys_reg(vcpu, esr, ESR_EL1);
	return 1;
}

int kvm_pvm_emulate_dc_by_va(struct kvm_vcpu *vcpu, u32 insn)
{
	struct kvm_s1_trans trans = {};
	unsigned long kaddr, line;
	struct kvm_memory_slot *slot;
	struct kvm_host_map map = {};
	u64 va;
	gfn_t gfn;
	u32 fsc;
	bool mmu_enabled;
	int idx, ret;

	if (!is_pvm_mode() || !vcpu_mode_priv(vcpu) ||
	    !aarch64_insn_is_dc_ivac(insn))
		return 0;

	va = vcpu_get_reg(vcpu, insn & 0x1f);
	mmu_enabled = kvm_pvm_vcpu_mmu_enabled(vcpu);
	idx = srcu_read_lock(&vcpu->kvm->srcu);
	if (mmu_enabled) {
		ret = kvm_pvm_walk_shadow_s1(vcpu, va, &trans);
		if (ret == -EAGAIN) {
			ret = 1;
			goto out_error;
		}
		if (ret) {
			fsc = trans.esr & ESR_ELx_FSC;
			goto out_fault;
		}
		/* IVAC requires write permission to the target address. */
		if (!trans.pw) {
			fsc = ESR_ELx_FSC_PERM | (trans.level & ESR_ELx_FSC_LEVEL);
			goto out_fault;
		}
	} else {
		trans.output = va;
	}

	if (trans.output >= min_t(u64, kvm_phys_size(&vcpu->kvm->arch.mmu),
				  PVM_SHADOW_S1_KERNEL_BASE)) {
		fsc = ESR_ELx_FSC_EXTABT;
		goto out_fault;
	}

	gfn = gpa_to_gfn(trans.output);
	slot = kvm_vcpu_gfn_to_memslot(vcpu, gfn);
	if (!slot)
		goto out_retire;
	if (slot->flags & KVM_MEMSLOT_INVALID) {
		ret = 1;
		goto out_error;
	}

	/* Direct CMOs need a stable read pin, rather than a shadow-mapping PFN. */
	ret = kvm_vcpu_map_readonly(vcpu, gfn, &map);
	if (ret) {
		/* The pin does its own lookup and may see a new memslot. */
		ret = kvm_vcpu_gfn_to_memslot(vcpu, gfn) != slot ? 1 : -EFAULT;
		goto out_error;
	}
	if (pfn_is_map_memory(map.pfn)) {
		kaddr = (unsigned long)map.hva;
		line = 4UL << FIELD_GET(CTR_EL0_DminLine_MASK,
				       read_sysreg(ctr_el0));
		kaddr += offset_in_page(trans.output);
		kaddr = ALIGN_DOWN(kaddr, line);
		/* IVAC must not discard dirty cache lines belonging to the host. */
		dcache_clean_inval_poc(kaddr, kaddr + line);
	}
	kvm_vcpu_unmap(vcpu, &map);
out_retire:
	/* There is no host cache maintenance to perform for an MMIO hole. */
	srcu_read_unlock(&vcpu->kvm->srcu, idx);
	kvm_incr_pc(vcpu);
	return 1;
out_fault:
	srcu_read_unlock(&vcpu->kvm->srcu, idx);
	return pvm_inject_dc_abort(vcpu, va, fsc);
out_error:
	srcu_read_unlock(&vcpu->kvm->srcu, idx);
	return ret;
}
