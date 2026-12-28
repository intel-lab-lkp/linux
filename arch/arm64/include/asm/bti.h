/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __ASM_BTI_H
#define __ASM_BTI_H

/*
 * When kernel BTI is enabled the compiler emits a 'bti c' landing pad at the
 * entry of every function whose address is taken, making it a valid target
 * for an indirect branch.  __nobti() removes that landing pad, so the
 * annotated function can only be reached by direct branches/calls.
 *
 * Note that PACIASP/PACIBSP are themselves BTI-compatible call landing pads,
 * so return address signing must be disabled as well: there is no way to
 * keep PAC-ret and still reject indirect calls on arm64.
 *
 * The attribute applies to the whole function, including everything the
 * compiler inlines into it, so a __nobti() function must stay a thin
 * trampoline: inlined switch statements jump to case labels without a
 * landing pad and fault under BTI.
 */
#ifdef CONFIG_ARM64_BTI_KERNEL
#define __nobti		__attribute__((target("branch-protection=none")))
#else
#define __nobti
#endif

#endif /* __ASM_BTI_H */
