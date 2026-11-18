/* SPDX-License-Identifier: GPL-2.0 or MIT */
#ifndef _ASM_X86_VMWARE_H
#define _ASM_X86_VMWARE_H

#include <linux/bits.h>
#include <linux/static_call.h>
#include <linux/types.h>

/*
 * VMware hypercall ABI.
 *
 * Low bandwidth (LB) hypercalls use the I/O-port backdoor, vmcall or vmmcall
 * and have the following register mapping:
 *
 *  +------+---------------------------------------+-----------------+
 *  | Reg  | Input                                 | Output          |
 *  +======+=======================================+=================+
 *  | %eax | VMWARE_HYPERVISOR_MAGIC               | out0            |
 *  +------+---------------------------------------+-----------------+
 *  | %ebx | in1                                   | out1            |
 *  +------+---------------------------------------+-----------------+
 *  | %ecx | cmd                                   | out2            |
 *  +------+---------------------------------------+-----------------+
 *  | %edx | Bits 15:0: port for the backdoor,     | out3            |
 *  |      | flags for vmcall/vmmcall              |                 |
 *  |      | Bits 31:16: in3                       |                 |
 *  +------+---------------------------------------+-----------------+
 *  | %esi | in4                                   | out4            |
 *  +------+---------------------------------------+-----------------+
 *  | %edi | in5                                   | out5            |
 *  +------+---------------------------------------+-----------------+
 *
 * TDX LB hypercalls are x86-64-only and use a different mapping:
 *
 *  +------+---------------------------------------+-----------------+
 *  | Reg  | Input                                 | Output          |
 *  +======+=======================================+=================+
 *  | %r12 | VMWARE_HYPERVISOR_MAGIC               | out0            |
 *  +------+---------------------------------------+-----------------+
 *  | %rbx | in1                                   | out1            |
 *  +------+---------------------------------------+-----------------+
 *  | %r13 | cmd                                   | out2            |
 *  +------+---------------------------------------+-----------------+
 *  | %rdx | Bits 15:0: flags                      | out3            |
 *  |      | Bits 31:16: in3                       |                 |
 *  +------+---------------------------------------+-----------------+
 *  | %rsi | in4                                   | out4            |
 *  +------+---------------------------------------+-----------------+
 *  | %rdi | in5                                   | out5            |
 *  +------+---------------------------------------+-----------------+
 *
 * For vmcall, vmmcall and TDX, a zero low word selects the ordinary
 * low-bandwidth input form. Other low-word flags are passed through.
 *
 * High bandwidth (HB) hypercalls use the I/O-port backdoor only:
 *
 *  +------+---------------------------------------+-----------------+
 *  | Reg  | Input                                 | Output          |
 *  +======+=======================================+=================+
 *  | %eax | VMWARE_HYPERVISOR_MAGIC               | out0            |
 *  +------+---------------------------------------+-----------------+
 *  | %ebx | cmd                                   | out1            |
 *  +------+---------------------------------------+-----------------+
 *  | %ecx | in2                                   | out2            |
 *  +------+---------------------------------------+-----------------+
 *  | %edx | Bits 15:0: port and HB flag           | out3            |
 *  |      | Bits 31:16: in3                       |                 |
 *  +------+---------------------------------------+-----------------+
 *  | %esi | in4                                   | out4            |
 *  +------+---------------------------------------+-----------------+
 *  | %edi | in5                                   | out5            |
 *  +------+---------------------------------------+-----------------+
 *  | %ebp | in6                                   | out6            |
 *  +------+---------------------------------------+-----------------+
 *
 * The low-bandwidth wrappers return non-%rax results through u32 pointers.
 * High-bandwidth buffer addresses in %rsi/%rdi are pointer-sized on x86-64.
 */

#define VMWARE_HYPERVISOR_HB		BIT(0)
#define VMWARE_HYPERVISOR_OUT		BIT(1)

#define VMWARE_HYPERVISOR_PORT		0x5658
#define VMWARE_HYPERVISOR_PORT_HB	(VMWARE_HYPERVISOR_PORT | \
					 VMWARE_HYPERVISOR_HB)

#define VMWARE_HYPERVISOR_MAGIC		0x564d5868U

#define VMWARE_CMD_GETVERSION		10
#define VMWARE_CMD_GETHZ		45
#define VMWARE_CMD_GETVCPU_INFO		68
#define VMWARE_CMD_STEALCLOCK		91
/*
 * Hypercall command mask:
 *   bits [6:0] command, range [0, 127]
 *   bits [19:16] sub-command, range [0, 15]
 */
#define VMWARE_CMD_MASK			0xf007fU

#define CPUID_VMWARE_FEATURES_ECX_VMMCALL	BIT(0)
#define CPUID_VMWARE_FEATURES_ECX_VMCALL	BIT(1)

struct vmware_hypercall_args {
	unsigned long bx;
	unsigned long dx;
	unsigned long si;
	unsigned long di;
};

struct vmware_hypercall_results {
	unsigned long bx;
	unsigned long cx;
	unsigned long dx;
	unsigned long si;
	unsigned long di;
};

unsigned long
vmware_hypercall_func(unsigned long cmd,
		      const struct vmware_hypercall_args *in,
		      struct vmware_hypercall_results *out);

DECLARE_STATIC_CALL(vmware_hypercall, vmware_hypercall_func);

static inline
unsigned long vmware_hypercall1(unsigned long cmd, unsigned long in1)
{
	const struct vmware_hypercall_args in = { .bx = in1 };
	struct vmware_hypercall_results out;

	return static_call_mod(vmware_hypercall)(cmd, &in, &out);
}

static inline
unsigned long vmware_hypercall3(unsigned long cmd, unsigned long in1,
				u32 *out1, u32 *out2)
{
	const struct vmware_hypercall_args in = { .bx = in1 };
	struct vmware_hypercall_results out;
	unsigned long ret;

	ret = static_call_mod(vmware_hypercall)(cmd, &in, &out);
	*out1 = out.bx;
	*out2 = out.cx;
	return ret;
}

static inline
unsigned long vmware_hypercall4(unsigned long cmd, unsigned long in1,
				u32 *out1, u32 *out2, u32 *out3)
{
	const struct vmware_hypercall_args in = { .bx = in1 };
	struct vmware_hypercall_results out;
	unsigned long ret;

	ret = static_call_mod(vmware_hypercall)(cmd, &in, &out);
	*out1 = out.bx;
	*out2 = out.cx;
	*out3 = out.dx;
	return ret;
}

static inline
unsigned long vmware_hypercall5(unsigned long cmd, unsigned long in1,
				unsigned long in3, unsigned long in4,
				unsigned long in5, u32 *out2)
{
	const struct vmware_hypercall_args in = {
		.bx = in1,
		.dx = in3,
		.si = in4,
		.di = in5,
	};
	struct vmware_hypercall_results out;
	unsigned long ret;

	ret = static_call_mod(vmware_hypercall)(cmd, &in, &out);
	*out2 = out.cx;
	return ret;
}

static inline
unsigned long vmware_hypercall6(unsigned long cmd, unsigned long in1,
				unsigned long in3, u32 *out2,
				u32 *out3, u32 *out4, u32 *out5)
{
	const struct vmware_hypercall_args in = {
		.bx = in1,
		.dx = in3,
	};
	struct vmware_hypercall_results out;
	unsigned long ret;

	ret = static_call_mod(vmware_hypercall)(cmd, &in, &out);
	*out2 = out.cx;
	*out3 = out.dx;
	*out4 = out.si;
	*out5 = out.di;
	return ret;
}

static inline
unsigned long vmware_hypercall7(unsigned long cmd, unsigned long in1,
				unsigned long in3, unsigned long in4,
				unsigned long in5, u32 *out1,
				u32 *out2, u32 *out3)
{
	const struct vmware_hypercall_args in = {
		.bx = in1,
		.dx = in3,
		.si = in4,
		.di = in5,
	};
	struct vmware_hypercall_results out;
	unsigned long ret;

	ret = static_call_mod(vmware_hypercall)(cmd, &in, &out);
	*out1 = out.bx;
	*out2 = out.cx;
	*out3 = out.dx;
	return ret;
}

/*
 * High bandwidth calls are not supported on encrypted memory guests.
 * The caller should check cc_platform_has(CC_ATTR_MEM_ENCRYPT) and use
 * low bandwidth hypercalls if memory encryption is set.
 */
unsigned long vmware_hypercall_hb_out(unsigned long cmd, unsigned long in2,
				      unsigned long in3, unsigned long in4,
				      unsigned long in5, unsigned long in6,
				      u32 *out1);
unsigned long vmware_hypercall_hb_in(unsigned long cmd, unsigned long in2,
				     unsigned long in3, unsigned long in4,
				     unsigned long in5, unsigned long in6,
				     u32 *out1);

#endif
