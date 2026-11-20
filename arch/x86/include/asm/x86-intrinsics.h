/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Wrapper around the compiler's x86 intrinsics headers, so that kernel code
 * can use e.g. _mm_crc32_u64() and _mm_clmulepi64_si128() from C.
 *
 * Modeled after arch/arm64/include/asm/neon-intrinsics.h.
 *
 * Users of this header should:
 *
 * - Enable the needed ISA extensions per function with
 *   __attribute__((target("..."))), e.g. target("sse4.2,pclmul").
 *   The kernel is built without them (-mno-sse etc.), and this way the
 *   compiler can only use them inside the functions that are meant to
 *   run on CPUs that have them.  The helpers calling intrinsics need the
 *   attribute too.
 *
 * - Build the object with -isystem $(CC -print-file-name=include).
 *   This is to allow including the compiler's intrinsics headers, which
 *   are not reachable by -nostdinc.
 */

#ifndef _ASM_X86_X86_INTRINSICS_H
#define _ASM_X86_X86_INTRINSICS_H

#include <asm-generic/int-ll64.h>

/*
 * The compiler's <xmmintrin.h> pulls in <mm_malloc.h>, which needs <stdlib.h>
 * for posix_memalign() and free().  Neither is wanted in the kernel, so pretend
 * that <mm_malloc.h> was already included.
 *
 * The first is for GCC's header, the second for clang's.
 */
#ifndef _MM_MALLOC_H_INCLUDED
#define _MM_MALLOC_H_INCLUDED
#endif
#ifndef __MM_MALLOC_H
#define __MM_MALLOC_H
#endif

/*
 * The intrinsics headers expand to 30~50K lines, but nothing exported.
 * Hide them from genksyms, like the NEON wrapper does.
 */
#ifndef __GENKSYMS__
#include <immintrin.h>
#endif

#endif /* _ASM_X86_X86_INTRINSICS_H */
