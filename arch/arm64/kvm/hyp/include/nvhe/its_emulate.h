/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Google LLC
 * Author: Sebastian Ene <sebastianene@google.com>
 */
#ifndef __ARM64_KVM_NVHE_ITS_EMULATE_H__
#define __ARM64_KVM_NVHE_ITS_EMULATE_H__

#include <asm/kvm_pkvm.h>

int pkvm_its_emulate_setup(phys_addr_t its_base, phys_addr_t desc_pa,
			   size_t desc_size);
bool pkvm_its_emulate_handler(struct pkvm_protected_reg *region, u64 offset,
			      bool write, u64 *val, u8 size);

#endif /* __ARM64_KVM_NVHE_ITS_EMULATE_H__ */
