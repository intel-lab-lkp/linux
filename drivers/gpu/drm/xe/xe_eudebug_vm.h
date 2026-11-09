/* SPDX-License-Identifier: MIT */
/*
 * Copyright © 2023-2025 Intel Corporation
 */

#ifndef _XE_EUDEBUG_VM_H_
#define _XE_EUDEBUG_VM_H_

struct xe_eudebug;

long xe_eudebug_vm_open_ioctl(struct xe_eudebug *d, unsigned long arg);

#endif /* _XE_EUDEBUG_VM_H_ */
