#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0

r"""
AF_XDP tests over veth.

Topology:

      -----------   control    -----------
      | TX proc | ------------ | RX proc |
      -----------  (TCP, lo)   -----------
           |                        |
      -----------              -----------
      |  xskX   |              |  xskY   |
      -----------              -----------
           |                        |
      -----------              ----------
      |  vethX  | ------------ |  vethY |
      -----------     peer     ----------

Each case runs a TX and an RX xskxceiver process on a veth pair that the case
creates in the current network namespace and deletes when it ends. The TX
process listens (--listen) on a TCP control port on 127.0.0.1, and the RX
process connects to it once TX says on stderr that it listens.

test_xsk runs every case that "xskxceiver -l" lists but EXCLUDED_CASES in SKB
and DRV mode, and test_xsk_busy_poll runs them again with busy polling.
UNALIGNED cases are left out without huge pages. Use -t or -T to select
cases, e.g. -t 'test_xsk.drv_*'. See lib/xsk/xskxceiver.c for what each case
tests.
"""

import random
import re
import sys
from pathlib import Path

from lib.py import (KsftFailEx, KsftNamedVariant, KsftSkipEx, cmd, defer, ip,
                    ksft_exit, ksft_in, ksft_run, ksft_variants, rand_port,
                    xsk_release_hugepages, xsk_reserve_hugepages,
                    xsk_setup_busy_poll, xsk_wait_endpoint_exit,
                    xsk_wait_listen)

XSK_BIN = Path(__file__).parent / "lib/xskxceiver"
CASE_TIMEOUT = 20
# xskxceiver waits as long for its peer to connect.
LISTEN_TIMEOUT = 30
SKIP_CODE = 4
EXCLUDED_CASES = {
    # bpf_xdp_adjust_tail() frees a frag that it trims off as the memory type
    # of the XDP RX queue, which veth and generic XDP leave at
    # MEM_TYPE_PAGE_SHARED for frames they copy into page_pool pages, so the
    # page leaks from its pool.
    "XDP_ADJUST_TAIL_SHRINK_MULTI_BUFF",
    # The case skips in SKB mode. In DRV mode, veth copies each frame into a
    # page_pool fragment that leaves no room to grow the 128-byte frames of
    # the case unless it is the last one of its page, so the XDP program
    # drops most frames.
    "XDP_ADJUST_TAIL_GROW",
}


def _get_cases(hugepages):
    """
    each test case from xskxceiver -l comes out in a form below:
    0: SEND_RECEIVE
    """
    ret = []
    out = cmd([str(XSK_BIN), "-l"]).stdout
    cases = re.findall(r"^(\d+): (\w+)$", out, re.MULTILINE)
    for mode in ("skb", "drv"):
        for test_id, name in cases:
            if name in EXCLUDED_CASES:
                continue
            if "UNALIGNED" in name and not hugepages:
                continue
            ret.append(KsftNamedVariant(f"{mode}_{name}", mode, int(test_id)))
    return ret


def _veth_pair(busy_poll):
    pfx = f"xsk{random.randrange(1 << 20):05x}"
    veths = (pfx + "a", pfx + "b")
    ip(f"link add {veths[0]} numtxqueues 4 numrxqueues 4 type veth "
       f"peer name {veths[1]} numtxqueues 4 numrxqueues 4")
    defer(ip, f"link del {veths[0]}")
    for dev in veths:
        # The XDP program redirects all traffic, keep IPv6 off the link.
        ipv6 = Path("/proc/sys/net/ipv6/conf", dev, "disable_ipv6")
        if ipv6.exists():
            ipv6.write_text("1", encoding="utf-8")
        if busy_poll:
            xsk_setup_busy_poll(dev)
    for dev in veths:
        ip(f"link set {dev} up")
    return veths


def _start(args):
    return cmd([str(XSK_BIN), *args], background=True, fail=False)


def _test(mode, test_id, busy_poll):
    tx_if, rx_if = _veth_pair(busy_poll)
    port = rand_port()
    args = ["-m", mode,
            "-t", str(test_id),
            "-p", "127.0.0.1",
            "-P", str(port),
            *(["-b"] if busy_poll else [])]
    tx = _start(["-i", tx_if, "-e", "tx", "--listen", *args])
    head = ""
    try:
        head, listening = xsk_wait_listen(tx, port, LISTEN_TIMEOUT)
        if not listening:
            tx.proc.kill()
            raise KsftFailEx(f"TX endpoint did not listen on port {port}")
        rx = _start(["-i", rx_if, "-e", "rx", *args])
        rx_ret = xsk_wait_endpoint_exit(rx, "rx", CASE_TIMEOUT)
    finally:
        tx_ret = xsk_wait_endpoint_exit(tx, "tx", CASE_TIMEOUT, head)
    rets = {tx_ret, rx_ret}
    if SKIP_CODE in rets and rets <= {0, SKIP_CODE}:
        raise KsftSkipEx("xskxceiver skipped the case")
    ksft_in(tx_ret, (0, SKIP_CODE), "TX endpoint exit code")
    ksft_in(rx_ret, (0, SKIP_CODE), "RX endpoint exit code")


def test_xsk(mode, test_id):
    _test(mode, test_id, busy_poll=False)


def test_xsk_busy_poll(mode, test_id):
    _test(mode, test_id, busy_poll=True)


def main():
    if not XSK_BIN.exists():
        print(f"1..0 # SKIP {XSK_BIN} was not built")
        sys.exit(SKIP_CODE)
    saved_hugepages = []
    try:
        hugepages = xsk_reserve_hugepages(saved_hugepages)
        cases = _get_cases(hugepages)
        ksft_run([ksft_variants(cases)(test_xsk),
                  ksft_variants(cases)(test_xsk_busy_poll)])
    finally:
        xsk_release_hugepages(saved_hugepages)
    ksft_exit()


if __name__ == "__main__":
    main()
