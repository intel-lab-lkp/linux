.. SPDX-License-Identifier: GPL-2.0

============
waitid_batch
============

waitid_batch() reaps up to 128 children in one call,
one entry back per child, status and rusage each. Its
waitid() done in bulk, say you spawn thousands of
short lived helpers, you would otherwise pay a syscall
entry, a waitqueue round trip, and a scan of the
children list, every single child. Thats the cost this
kills.

::

  #include <linux/wait.h>

  struct wait_batch_entry {
      pid_t pid;
      uid_t uid;
      int status;
      int cause;
      struct rusage ru;
  };

  long waitid_batch(int which, pid_t upid,
                    struct wait_batch_entry *entries,
                    unsigned int max_entries, int options);

which and upid are the same as waitid(), P_ALL is any
child, P_PID is one pid, P_PGID is a process group,
P_PIDFD is the process a pidfd names. entries is your
array, kernel fills it in, no particular order, dont
rely on one. max_entries is 1 to WAIT_BATCH_MAX, 128,
anything else is just wrong.

options is the full waitid() set, WEXITED, WSTOPPED,
WCONTINUED, WNOWAIT, WNOHANG, __WALL, __WCLONE and
__WNOTHREAD, all of it, nothing cut. At least one of
WEXITED, WSTOPPED and WCONTINUED has to be in there,
same as waitid(), or you get EINVAL and thats on you.

Return value
============

You get back how many entries you got, 1 to
max_entries. No WNOHANG, it sleeps till at least one
matching event is there, then drains every event
already there, up to max_entries. It does not wait
till the batch is full, e.g. 3 dead and a cap of 128,
you would sit there forever. WNOHANG and nothing
ready, 0 back at once. A pidfd opened with O_NONBLOCK
and nothing ready, EAGAIN, same as waitid(). No
matching children, ECHILD. Bad which, bad option,
max_entries out of range, EINVAL. Entries array cant
be written, EFAULT, and careful, the events are
already consumed by then, same trap as waitid() and
a bad rusage pointer, or something like that anyway.

WNOWAIT leaves every event where it found it, zombie
stays a zombie, stopped code stays, continued flag
stays, so you can come back and reap for real later.
One entry per child per call under WNOWAIT, even if
a child has stopped and continued both pending, you
get one of them now and the other one next call. Call
again and you get the same events again, thats what
WNOWAIT means, dont act surprised.

Compat is there too, 32 bit userspace gets the same
call with a compat entry, pid, uid, status, cause and
a compat rusage, copied out entry by entry. Same
EFAULT trap, events are consumed before the copy, so
give it a real array, easy? right?

Why not just loop waitid()
============================

Loop waitid(WNOHANG) and you go back into the kernel
once per child, back on the exit waitqueue once per
child, and back to scanning the children list from
the head once per child. waitid_batch() pays all
three once per batch. The work that stays per child,
claiming the zombie, folding its accounting into the
parent, copying status out, thats waitid() work.

Numbers, KVM guest on a Power10 box, one core SMT8,
loop against batch on the same patched kernel, fork
them all first, let them die, time reaping only:

  children   loop       batch      change   calls
  1,000      2.97 ms    2.61 ms    -12%     1000 -> 8
  10,000     31.61 ms   26.93 ms   -15%     10000 -> 79
  100,000    379.05 ms  341.01 ms  -10%     100000 -> 782

128x fewer calls, wall time is about 10% or so, not
2x, wont pretend otherwise. Guest numbers, not bare
metal, host never got rebooted.

What it is not
==============

This is not CLONE_AUTOREAP, an autoreaped child never
even becomes a zombie, there is no status left to
collect. Autoreap is if you dont need status at all.
This is if you need status and rusage of every child,
fast, say an init, a container runtime, a build
system, anything spawning thousands of short lived
helpers. Its not waitfd() either, no file descriptor,
no poll, none of that. One call, it blocks or it
doesnt, like waitid(), and thats it, nothing more.
Simple as that, really.
