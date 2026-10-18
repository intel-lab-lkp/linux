/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef LINUX_KALLSYMS_INTERNAL_H_
#define LINUX_KALLSYMS_INTERNAL_H_

#include <linux/types.h>

extern const int kallsyms_offsets[];
extern const u8 kallsyms_names[];

extern const unsigned int kallsyms_num_syms;

extern const char kallsyms_token_table[];
extern const u16 kallsyms_token_index[];

extern const unsigned int kallsyms_marker_shift;
extern const unsigned int kallsyms_markers[];

extern const unsigned int kallsyms_off_size;
extern struct { unsigned int v:24 __packed; } __packed kallsyms_off_24_of_names[] __weak;
extern u32 kallsyms_off_32_of_names[] __weak;

#endif // LINUX_KALLSYMS_INTERNAL_H_
