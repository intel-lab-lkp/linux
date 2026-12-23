// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Huawei Technologies Co., Ltd.
 * Author: Kunkun Jiang <jiangkunkun@huawei.com>
 */

#include <linux/kvm_host.h>

#include <asm/virt.h>

#ifdef CONFIG_KVM_PVM
DEFINE_STATIC_KEY_FALSE(kvm_pvm_is_available);
#endif
