/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SELFTEST_KVM_TDX_TDX_H
#define SELFTEST_KVM_TDX_TDX_H

#include <linux/types.h>

/* TDX hypercall Leaf IDs */
#define TDVMCALL_IO				30
#define TDVMCALL_RDMSR				31
#define TDVMCALL_WRMSR				32
#define TDVMCALL_MMIO				48
#define TDVMCALL_GET_TD_VM_CALL_INFO		0x10000
#define TDVMCALL_MAP_GPA			0x10001
#define TDVMCALL_GET_QUOTE			0x10002
#define TDVMCALL_REPORT_FATAL_ERROR		0x10003
#define TDVMCALL_SETUP_EVENT_NOTIFY_INTERRUPT	0x10004

/* TDX hypercall Status Codes (returned in R10) */
#define TDVMCALL_STATUS_INVALID_OPERAND		0x8000000000000000ULL

/* TDX hypercall direction arguments */
#define TDVMCALL_IO_READ			0
#define TDVMCALL_IO_WRITE			1
#define TDVMCALL_MMIO_READ			0
#define TDVMCALL_MMIO_WRITE			1

u64 __tdvmcall(u64 fn, u64 r12, u64 r13, u64 r14, u64 r15, u64 *out_r11);

static inline u64 tdx_io_write(u16 port, u32 size, u64 data)
{
	return __tdvmcall(TDVMCALL_IO, size, TDVMCALL_IO_WRITE, port, data,
			  NULL);
}

static inline u64 tdx_io_read(u16 port, u32 size, u64 *data_out)
{
	return __tdvmcall(TDVMCALL_IO, size, TDVMCALL_IO_READ, port, 0,
			  data_out);
}

static inline u64 tdx_msr_write(u32 index, u64 data)
{
	return __tdvmcall(TDVMCALL_WRMSR, index, data, 0, 0, NULL);
}

static inline u64 tdx_msr_read(u32 index, u64 *data_out)
{
	return __tdvmcall(TDVMCALL_RDMSR, index, 0, 0, 0, data_out);
}

static inline u64 tdx_mmio_write(u64 address, u32 size, u64 data_in)
{
	return __tdvmcall(TDVMCALL_MMIO, size, TDVMCALL_MMIO_WRITE, address,
			  data_in, NULL);
}

static inline u64 tdx_mmio_read(u64 address, u32 size, u64 *data_out)
{
	return __tdvmcall(TDVMCALL_MMIO, size, TDVMCALL_MMIO_READ, address, 0,
			  data_out);
}

#endif /* SELFTEST_KVM_TDX_TDX_H */
