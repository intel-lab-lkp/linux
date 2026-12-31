.. SPDX-License-Identifier: GPL-2.0

=====================
Syscall User Dispatch
=====================

Background
----------

Compatibility layers like Wine need a way to efficiently emulate system
calls of only a part of their process - the part that has the
incompatible code - while being able to execute native syscalls without
a high performance penalty on the native part of the process.  Seccomp
falls short on this task, since it has limited support to efficiently
filter syscalls based on memory regions, and it doesn't support removing
filters.  Therefore a new mechanism is necessary.

Syscall User Dispatch brings the filtering of the syscall dispatcher
address back to userspace.  The application is in control of a flip
switch, indicating the current personality of the process.  A
multiple-personality application can then flip the switch without
invoking the kernel, when crossing the compatibility layer API
boundaries, to enable/disable the syscall redirection and execute
syscalls directly (disabled) or send them to be emulated in userspace
through a SIGSYS.

The goal of this design is to provide very quick compatibility layer
boundary crosses, which is achieved by not executing a syscall to change
personality every time the compatibility layer executes.  Instead, a
userspace memory region exposed to the kernel indicates the current
personality, and the application simply modifies that variable to
configure the mechanism.

There is a relatively high cost associated with handling signals on most
architectures, like x86, but at least for Wine, syscalls issued by
native Windows code are currently not known to be a performance problem,
since they are quite rare, at least for modern gaming applications.

Since this mechanism is designed to capture syscalls issued by
non-native applications, it must function on syscalls whose invocation
ABI is completely unexpected to Linux.  Syscall User Dispatch, therefore
doesn't rely on any of the syscall ABI to make the filtering.  It uses
only the syscall dispatcher address and the userspace key.

As the ABI of these intercepted syscalls is unknown to Linux, these
syscalls are not instrumentable via ptrace or the syscall tracepoints.

Interface
---------

A thread can setup this mechanism on supported kernels by executing the
following prctl:

  prctl(PR_SET_SYSCALL_USER_DISPATCH, <op>, <offset>, <length>, [selector])

<op> is either PR_SYS_DISPATCH_EXCLUSIVE_ON/PR_SYS_DISPATCH_INCLUSIVE_ON
or PR_SYS_DISPATCH_OFF, to enable and disable the mechanism globally for
that thread.  When PR_SYS_DISPATCH_OFF is used, the other fields must be zero.

For PR_SYS_DISPATCH_EXCLUSIVE_ON [<offset>, <offset>+<length>) delimit
a memory region interval from which syscalls are always executed directly,
regardless of the userspace selector.  This provides a fast path for the
C library, which includes the most common syscall dispatchers in the native
code applications, and also provides a way for the signal handler to return
without triggering a nested SIGSYS on (rt\_)sigreturn.  Users of this
interface should make sure that at least the signal trampoline code is
included in this region. In addition, for syscalls that implement the
trampoline code on the vDSO, that trampoline is never intercepted.

For PR_SYS_DISPATCH_INCLUSIVE_ON [<offset>, <offset>+<length>) delimit
a memory region interval from which syscalls are dispatched based on
the userspace selector. Syscalls from outside of the range are always
executed directly.

[selector] is a pointer to a char-sized region in the process memory
region, that provides a quick way to enable disable syscall redirection
thread-wide, without the need to invoke the kernel directly.  selector
can be set to SYSCALL_DISPATCH_FILTER_ALLOW or SYSCALL_DISPATCH_FILTER_BLOCK.
Any other value should terminate the program with a SIGSYS.

Additionally, a tasks syscall user dispatch configuration can be peeked
and poked via the PTRACE_(GET|SET)_SYSCALL_USER_DISPATCH_CONFIG ptrace
requests. This is useful for checkpoint/restart software.

Zero-SIGSYS Trampoline Dispatch (PR_SYS_DISPATCH_TRAMPOLINE_ON)
---------------------------------------------------------------

On supported architectures (currently x86-64), a thread can opt into
zero-SIGSYS trampoline dispatch by passing ``PR_SYS_DISPATCH_TRAMPOLINE_ON``
(3) as ``<op>`` and a pointer to a per-thread
``struct syscall_user_dispatch_trampoline`` control block as ``[selector]``::

  struct syscall_user_dispatch_trampoline {
      __u64 flags;           /* PR_SYS_DISPATCH_EXCLUSIVE_ON or INCLUSIVE_ON */
      __u64 selector_ptr;    /* Userspace per-thread selector byte */
      __u64 saved_rip;       /* Written by kernel: return PC (syscall + 2) */
      __u64 saved_rflags;    /* Written by kernel: saved RFLAGS */
      __u64 trampoline_rip;  /* Canonical userspace trampoline address */
      __u64 reserved;        /* Must be 0 */
  };

``flags`` selects whether ``[<offset>, <offset>+<length>)`` is evaluated as an
exclusive or inclusive memory region.  ``reserved`` must be zero.  On
architectures without trampoline support, or on x86-64 when Intel CET User
Shadow Stack (SHSTK) is active, registration returns ``-EOPNOTSUPP``.

When a blocked native 64-bit syscall traps on x86-64 with ``TF`` and ``RF``
clear and standard 64-bit user ``CS``/``SS`` segments:

- The kernel rolls back ``orig_ax`` into ``RAX`` and clears ``orig_ax`` to
  ``-1`` so pending asynchronous signals cannot trigger Linux syscall restart
  rewinding on ``trampoline_rip``.
- The kernel writes the exact return ``RIP`` (``syscall + 2``) and ``RFLAGS``
  into ``saved_rip`` and ``saved_rflags``, and sets
  ``*selector_ptr = SYSCALL_DISPATCH_FILTER_ALLOW``.
- The kernel redirects ``RIP`` and ``RCX`` to ``trampoline_rip`` with
  ``R11 = saved_rflags`` and returns directly via hardware ``SYSRETQ`` without
  constructing a ``SIGSYS`` frame or clearing FPU/AVX/AVX-512 register state.

If any hardware ``SYSRETQ`` precondition is not met (for example single-step
``TF``/``RF``, 32-bit compat syscalls, or CET SHSTK enabled after
registration), the kernel transparently falls back to standard ``SIGSYS``
delivery.

Legacy 32-byte ``PTRACE_SET_SYSCALL_USER_DISPATCH_CONFIG`` rejects
``PR_SYS_DISPATCH_TRAMPOLINE_ON`` with ``-EINVAL``, and 32-byte
``PTRACE_GET_SYSCALL_USER_DISPATCH_CONFIG`` returns ``-EOPNOTSUPP`` while
trampoline mode is active on the tracee.  Checkpoint/restore tools such as
CRIU may pass ``sizeof(struct ptrace_sud_config_v2)`` (48 bytes, adding
``trampoline_tls`` and ``trampoline_rip``) to both ptrace requests to inspect
and restore ``PR_SYS_DISPATCH_TRAMPOLINE_ON`` state directly.

Security Notes
--------------

Syscall User Dispatch provides functionality for compatibility layers to
quickly capture system calls issued by a non-native part of the
application, while not impacting the Linux native regions of the
process.  It is not a mechanism for sandboxing system calls, and it
should not be seen as a security mechanism, since it is trivial for a
malicious application to subvert the mechanism by jumping to an allowed
dispatcher region prior to executing the syscall, or to discover the
address and modify the selector value.  If the use case requires any
kind of security sandboxing, Seccomp should be used instead.

Any fork or exec of the existing process resets the mechanism to
PR_SYS_DISPATCH_OFF and clears any registered trampoline control block.
