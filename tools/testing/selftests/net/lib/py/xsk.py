# SPDX-License-Identifier: GPL-2.0

"""
Helpers to run xskxceiver, the AF_XDP test program in net/lib/xsk.
"""

import subprocess

from .ksft import ksft_pr
from .utils import cmd, ctl_file_write

NR_HUGEPAGES = 32
# xskxceiver maps the UMEMs of the UNALIGNED cases with MAP_HUGE_2MB.
HUGEPAGES = "/sys/kernel/mm/hugepages/hugepages-2048kB/nr_hugepages"


def xsk_reserve_hugepages(saved, host=None):
    """Raise the count of 2 MiB huge pages on host to what the UNALIGNED
    cases need, and return whether it has that many. Add the count to
    restore to saved, a list for xsk_release_hugepages(), or restore it
    right away if the host falls short. A host without the pool or the
    rights to resize it has no huge pages for the cases."""
    have = cmd(f"cat {HUGEPAGES}", fail=False, host=host)
    if have.ret:
        return False
    have = int(have.stdout)
    if have >= NR_HUGEPAGES:
        return True
    saved.append((host, have))
    cmd(f"echo {NR_HUGEPAGES} > {HUGEPAGES}", shell=True, fail=False,
        host=host)
    if int(cmd(f"cat {HUGEPAGES}", host=host).stdout) >= NR_HUGEPAGES:
        return True
    xsk_release_hugepages([saved.pop()])
    return False


def xsk_release_hugepages(saved):
    """Restore the counts that xsk_reserve_hugepages() added to saved, the
    last one first, as two hosts can share the pool."""
    for host, have in reversed(saved):
        cmd(f"echo {have} > {HUGEPAGES}", shell=True, fail=False, host=host)


def xsk_setup_busy_poll(ifname):
    """Set napi_defer_hard_irqs and gro_flush_timeout of ifname until the
    case ends, so that SO_PREFER_BUSY_POLL of xskxceiver -b keeps the IRQs
    masked."""
    sysfs = f"/sys/class/net/{ifname}"
    ctl_file_write(f"{sysfs}/napi_defer_hard_irqs", 2)
    ctl_file_write(f"{sysfs}/gro_flush_timeout", 200000)


def xsk_wait_endpoint_exit(endpoint, label, timeout):
    """Wait up to timeout seconds for xskxceiver to exit, kill it if it does
    not or if the wait is interrupted, and return its exit code. Log its
    output, a KTAP stream of its own, prefixed with label, only if it did
    not pass."""
    try:
        endpoint.process(terminate=False, fail=False, timeout=timeout)
    except subprocess.TimeoutExpired:
        endpoint.proc.kill()
        endpoint.process(terminate=False, fail=False)
        ksft_pr(f"killed after {timeout}s", line_pfx=f"{label}|")
    except BaseException:
        endpoint.proc.kill()
        endpoint.proc.wait()
        raise
    if endpoint.ret:
        for out in (endpoint.stdout, endpoint.stderr):
            if out:
                ksft_pr(out.rstrip(), line_pfx=f"{label}|")
    return endpoint.ret
