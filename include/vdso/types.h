/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _VDSO_TYPES_H
#define _VDSO_TYPES_H

#ifndef __ASSEMBLER__

/*
 * Sanitized subset of the UAPI types for vDSO code.
 *
 * The definitions below mirror the UAPI integer and time types
 * (asm-generic/int-ll64.h, asm-generic/posix_types.h and the clock IDs
 * from linux/time.h) plus the plain u8..u64 aliases and bool from the
 * kernel-internal type headers, but they are provided here without
 * including any of those headers: when building the kernel, those
 * headers resolve to the kernel-internal include/linux and
 * include/asm-generic variants, which vDSO code must not depend on.
 *
 * The time structs (struct __kernel_timespec, struct __kernel_old_timeval
 * and struct timezone) are not mirrored here: the vDSO build still pulls
 * in the UAPI time headers through other kernel headers, so defining them
 * here would conflict. They continue to come from the UAPI headers until
 * those remaining dependencies are isolated.
 *
 * Keep this header self-contained and in sync with the UAPI ABI.
 */

typedef __signed__ char __s8;
typedef unsigned char __u8;

typedef __signed__ short __s16;
typedef unsigned short __u16;

typedef __signed__ int __s32;
typedef unsigned int __u32;

typedef __signed__ long long __s64;
typedef unsigned long long __u64;

typedef __s8 s8;
typedef __u8 u8;
typedef __s16 s16;
typedef __u16 u16;
typedef __s32 s32;
typedef __u32 u32;
typedef __s64 s64;
typedef __u64 u64;

typedef _Bool bool;

/*
 * size_t and ssize_t come from the compiler rather than mirroring
 * __kernel_size_t/__kernel_ssize_t, so they always match the target
 * C ABI, including 32-bit vDSO variants built inside 64-bit kernels.
 */
typedef __SIZE_TYPE__ size_t;
typedef __PTRDIFF_TYPE__ ssize_t;

typedef int __kernel_clockid_t;
typedef __kernel_clockid_t clockid_t;

typedef long long __kernel_time64_t;

/*
 * Mirror the generic UAPI definitions, which derive from
 * __kernel_long_t. That type is architecture overridable in the UAPI,
 * where a macro sentinel guards it so that an architecture can define
 * the type ahead of the generic one, as x86 does for x32. The same
 * guard is kept here, although no vDSO build overrides the type today.
 * __kernel_old_time_t simply follows __kernel_long_t; the UAPI has no
 * separate override for it. __kernel_suseconds_t is deliberately not
 * mirrored: no vDSO code refers to the type name, it only appears
 * inside struct __kernel_old_timeval, which still comes from the UAPI
 * headers (sparc64 overrides it with 'int').
 */
#ifndef __kernel_long_t
typedef long __kernel_long_t;
#endif

typedef __kernel_long_t __kernel_old_time_t;

/*
 * Clock IDs, mirroring include/uapi/linux/time.h.
 */
#define CLOCK_REALTIME			0
#define CLOCK_MONOTONIC			1
#define CLOCK_PROCESS_CPUTIME_ID	2
#define CLOCK_THREAD_CPUTIME_ID		3
#define CLOCK_MONOTONIC_RAW		4
#define CLOCK_REALTIME_COARSE		5
#define CLOCK_MONOTONIC_COARSE		6
#define CLOCK_BOOTTIME			7
#define CLOCK_REALTIME_ALARM		8
#define CLOCK_BOOTTIME_ALARM		9
/*
 * The driver implementing this got removed. The clock ID is kept as a
 * place holder. Do not reuse!
 */
#define CLOCK_SGI_CYCLE			10
#define CLOCK_TAI			11

#define MAX_CLOCKS			16

#define CLOCK_AUX			MAX_CLOCKS
#define MAX_AUX_CLOCKS			8
#define CLOCK_AUX_LAST			(CLOCK_AUX + MAX_AUX_CLOCKS - 1)

#endif /* __ASSEMBLER__ */

#endif /* _VDSO_TYPES_H */
