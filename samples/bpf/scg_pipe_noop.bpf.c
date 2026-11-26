// SPDX-License-Identifier: GPL-2.0-only
/*
 * scg_pipe_noop.bpf.c -- the same two hooks as scg_pipe_hint.bpf.c, empty.
 *
 * Prices the fentry trampoline alone, so running both objects under the same
 * workload separates the cost of the hook from the cost of the policy.
 */
#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>

SEC("fentry/anon_pipe_write")
int BPF_PROG(noop_pipe_write, struct kiocb *iocb, struct iov_iter *from)
{
	return 0;
}

SEC("fentry/anon_pipe_read")
int BPF_PROG(noop_pipe_read, struct kiocb *iocb, struct iov_iter *to)
{
	return 0;
}

char LICENSE[] SEC("license") = "GPL";
