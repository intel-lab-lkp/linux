/* SPDX-License-Identifier: GPL-2.0 */

#ifndef SPSLR_ENV_H
#define SPSLR_ENV_H

#include <linux/types.h>
#include <linux/stddef.h>
#include <linux/init.h>

#ifndef __packed
#define __packed __attribute__((packed))
#endif

#ifndef __init
#define __init /* only required in kernel */
#endif

#ifndef __printf
#define __printf(fmt_pos, arg_pos) \
	__attribute__((format(printf, fmt_pos, arg_pos)))
#endif

#ifndef NULL
#define NULL ((void *)0)
#endif

typedef uint8_t spslr_u8;
typedef uint16_t spslr_u16;
typedef uint32_t spslr_u32;
typedef uint64_t spslr_u64;
typedef int32_t spslr_s32;
typedef int64_t spslr_s64;
typedef uintptr_t spslr_uintptr;

int spslr_env_push_writable(void *ptr, spslr_u64 n);
int spslr_env_pop_writable(void *ptr, spslr_u64 n);
void *spslr_env_early_malloc(spslr_u64 n);
void spslr_env_early_free(void *ptr, spslr_u64 n);
spslr_u64 spslr_env_random_u64(void);

#endif
