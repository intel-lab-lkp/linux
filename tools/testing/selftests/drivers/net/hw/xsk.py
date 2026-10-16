#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0

"""
AF_XDP zero-copy tests against an SKB-mode peer.

Each case runs a zero-copy xskxceiver endpoint on NETIF and an SKB-mode one
on the remote interface. The endpoints send UDP over IPv6 if LOCAL_V6 and
REMOTE_V6 are set, else over IPv4, each to the MAC address of its next hop
to the other. The remote endpoint listens on a TCP control port on the
remote address, and the DUT endpoint connects to it once the remote says on
stderr that it listens. The control connection shares the tested link, and
the XDP programs of both endpoints pass it to the stack.

The DUT endpoint binds to the last queue and the remote endpoint to queue
0. Before the cases run, main() takes the DUT queue out of RSS and adds an
ntuple filter on each host that steers the test UDP flow to the queue of
the receiving endpoint, and it undoes that however the run ends.

test_xsk runs each case that "xskxceiver -L" lists, in each DUT direction
listed with it, with the DUT endpoint driven by interrupts, and
test_xsk_busy_poll runs them again with the DUT endpoint busy polling. The
variant name starts with the direction of the DUT endpoint. UNALIGNED cases
are left out without huge pages on both hosts, and TOO_MANY_FRAGS without
multi-buffer zero-copy on the DUT.

HW_SW_MIN_RING_SIZE and HW_SW_MAX_RING_SIZE expect the TX ring of the
sending interface, and the latter also the RX ring of the receiving one, at
given sizes. These cases set them with ethtool -G before the endpoints
start, and restore them once the endpoints exit or get killed.
"""

import re
import shlex
import sys
import time
from contextlib import ExitStack

from lib.py import (CmdExitFailure, EthtoolFamily, KsftFailEx,
                    KsftNamedVariant, KsftSkipEx, NetdevFamily, NetDrvEpEnv,
                    NlError, cmd, defer, ethtool, ip, ksft_eq, ksft_exit,
                    ksft_run, ksft_variants, rand_port, xsk_release_hugepages,
                    xsk_reserve_hugepages, xsk_setup_busy_poll,
                    xsk_wait_endpoint_exit, xsk_wait_listen)

CASE_TIMEOUT = 120
# xskxceiver waits as long for its peer to connect.
LISTEN_TIMEOUT = 30
# Killing ssh leaves the remote endpoint running, so timeout(1) bounds it.
REMOTE_TIMEOUT = LISTEN_TIMEOUT + CASE_TIMEOUT
SKIP_CODE = 4
# Traffic and link timeout of the endpoints, as a NIC can take seconds to
# bring its link back after an MTU or XDP change.
XSK_TIMEOUT = 20
# The TX ring of the sender and the RX ring of the receiver that a case
# needs at a given size, 64 being the default batch size of xskxceiver.
RING_SIZES = {
    "HW_SW_MIN_RING_SIZE": {"tx": 64},
    "HW_SW_MAX_RING_SIZE": {"tx": "max", "rx": "max"},
}
RING_BUSY_TIMEOUT = 5


def _get_cases(cfg):
    """
    each test case from xskxceiver -L comes out in a form below:
    0: SEND_RECEIVE rx
    0: SEND_RECEIVE tx
    """
    ret = []
    out = cmd([str(cfg.bin_local), "-L"]).stdout
    cases = re.findall(r"^(\d+): (\w+) (rx|tx)$", out, re.MULTILINE)
    for test_id, name, direction in cases:
        if "UNALIGNED" in name and not cfg.hugepages:
            continue
        if "TOO_MANY_FRAGS" in name and cfg.max_frags <= 1:
            continue
        ret.append(KsftNamedVariant(f"{direction}_{name}", direction,
                                    int(test_id), name))
    return ret


def _restore_rss(cfg, indir):
    """Restore the RSS indirection table of the DUT. Reset it to the default
    first, which leaves it to the driver again, and write indir back only if
    it was not the default."""
    ethtool(f"-X {cfg.ifname} default")
    req = {"header": {"dev-index": cfg.ifindex}}
    if cfg.ethnl.rss_get(req).get("indir") != indir:
        cfg.ethnl.rss_set({**req, "indir": indir})


def _reserve_queue(cfg, undo):
    """Take the last queue with both an RX and a TX ring out of RSS until
    undo, return None if the DUT cannot. A TX endpoint fills no RX buffers,
    so in zero-copy mode its queue drops what it receives, the control
    connection included."""
    req = {"header": {"dev-index": cfg.ifindex}}
    try:
        ch = cfg.ethnl.channels_get(req)
        rss = cfg.ethnl.rss_get(req)
    except NlError:
        print(f"1..0 # SKIP cannot get the channels or RSS of {cfg.ifname}")
        return None
    count = ch.get("combined-count", 0) + min(ch.get("rx-count", 0),
                                              ch.get("tx-count", 0))
    if count < 2:
        print("1..0 # SKIP Test requires NETIF with at least 2 channels")
        return None
    queue = count - 1
    if cmd(f"ethtool -X {cfg.ifname} equal {queue}", fail=False).ret:
        print(f"1..0 # SKIP {cfg.ifname} cannot take queue {queue} out of RSS")
        return None
    undo.callback(_restore_rss, cfg, rss.get("indir"))
    return queue


def _steer_udp(cfg, undo, ifname, queue, host=None):
    """Steer the test flow to queue until undo, return False if ifname
    cannot."""
    ntuple = ethtool(f"-k {ifname}", json=True, host=host)[0]["ntuple-filters"]
    if not ntuple["active"]:
        if ntuple["fixed"]:
            print(f"1..0 # SKIP {ifname} does not support ntuple-filters")
            return False

        ethtool(f"-K {ifname} ntuple-filters on", host=host)
        undo.callback(ethtool, f"-K {ifname} ntuple-filters off", host=host)

    res = cmd(f"ethtool -N {ifname} flow-type udp{cfg.addr_ipver} "
              f"dst-port {cfg.udp_port} action {queue}", host=host, fail=False)
    if res.ret:
        print(f"1..0 # SKIP {ifname} rejects the ntuple rule")
        return False
    rule = re.search(r"ID (\d+)", res.stdout).group(1)
    undo.callback(ethtool, f"-N {ifname} delete {rule}", host=host)
    return True


def _next_hop_mac(cfg, addr, peer_mac, ifname, host=None):
    """Return the MAC address that host sends packets for addr to: peer_mac
    if addr is on link, else the MAC address of the gateway."""
    route = ip(f"-{cfg.addr_ipver} route get {addr}", json=True,
               host=host)[0]
    gw = route.get("gateway")
    if not gw:
        return peer_mac

    # Resolve the gateway, from ifname as an IPv6 one is likely link-local.
    # The ping only triggers ARP or ND, so the gateway may ignore it.
    cmd(f"ping -c1 -W1 -I{ifname} {gw}", host=host, fail=False)
    # Unlike "neigh get", "neigh show" has JSON output in older iproute2.
    neigh = ip(f"neigh show {gw} dev {ifname}", json=True, host=host)
    if not neigh or "lladdr" not in neigh[0]:
        raise KsftFailEx(f"cannot resolve the MAC address of gateway {gw}")
    return neigh[0]["lladdr"]


def _set_ring(ifname, ring, size, host=None):
    """Set a ring of ifname with ethtool -G. A driver can refuse that while
    an XSK socket that just closed still holds a queue, as ice does until a
    work item releases the buffer pool of the socket, so retry for a while."""
    deadline = time.monotonic() + RING_BUSY_TIMEOUT
    while True:
        res = cmd(f"ethtool -G {ifname} {ring} {size}", host=host, fail=False)
        if res.ret == 0:
            return
        if "Device or resource busy" not in res.stderr or \
           time.monotonic() > deadline:
            raise CmdExitFailure("Command failed", res)
        time.sleep(0.1)


def _size_rings(cfg, name, direction):
    """Set the rings that case name needs, and restore them after it."""
    for ring, size in RING_SIZES[name].items():
        # The DUT endpoint sends for tx, and receives for rx.
        if ring == direction:
            host, ifname = None, cfg.ifname
        else:
            host, ifname = cfg.remote, cfg.remote_ifname
        try:
            cur = ethtool(f"-g {ifname}", json=True, host=host)[0]
        except CmdExitFailure:
            cur = {}
        if ring not in cur:
            raise KsftSkipEx(f"cannot read the {ring} ring size of {ifname}")
        if size == "max":
            size = cur[f"{ring}-max"]
        if cur[ring] == size:
            continue
        _set_ring(ifname, ring, size, host)
        defer(_set_ring, ifname, ring, cur[ring], host)


def _setup(cfg, name, direction, busy_poll):
    for link in (cfg.dev, cfg.remote_dev):
        if "xdp" in link:
            raise KsftSkipEx(f"{link['ifname']} already has an XDP program")
    if busy_poll:
        xsk_setup_busy_poll(cfg.ifname)
    if "RING_SIZE" in name:
        _size_rings(cfg, name, direction)

    # Defers run in reverse, so the XDP programs, which can cap the MTU, go
    # first.
    fallbacks = [
        defer(ip, f"link set dev {cfg.ifname} mtu {cfg.dev['mtu']}"),
        defer(ip, f"link set dev {cfg.remote_ifname} "
                  f"mtu {cfg.remote_dev['mtu']}", host=cfg.remote),
        defer(ip, f"link set dev {cfg.ifname} xdpdrv off"),
        defer(ip, f"link set dev {cfg.remote_ifname} xdpgeneric off",
              host=cfg.remote),
    ]
    return fallbacks


def _check_opt(opt, val, low, high):
    """xskxceiver takes its numeric options as given, so check that val, the
    value of opt, is in low-high before it is passed on."""
    if not low <= val <= high:
        raise ValueError(f"xskxceiver {opt} {val} is not in {low}-{high}")


def _fixup_args(cfg, test_id, ctrl_port):
    cfg.args[cfg.args.index("-t") + 1] = str(test_id)
    cfg.args[cfg.args.index("-P") + 1] = str(ctrl_port)


def _run(cfg, local_args, remote_args, ctrl_port):
    """Start the remote endpoint, and the DUT one once the remote listens.
    Return their exit codes, None for a DUT endpoint that did not start."""
    remote = cmd(shlex.join(remote_args), host=cfg.remote, background=True,
                 fail=False)
    head = ""
    dut_ret = None
    try:
        head, listening = xsk_wait_listen(remote, ctrl_port, LISTEN_TIMEOUT)
        if listening:
            local = cmd(local_args, background=True, fail=False)
            dut_ret = xsk_wait_endpoint_exit(local, "dut", CASE_TIMEOUT)
    finally:
        # Even if the DUT endpoint did not run, so that the remote one is
        # gone before the next case starts.
        remote_ret = xsk_wait_endpoint_exit(remote, "remote", REMOTE_TIMEOUT,
                                            head)
    return dut_ret, remote_ret


def _test(cfg, direction, test_id, name, busy_poll):
    ctrl_port = rand_port()
    _check_opt("-P", ctrl_port, 1, 0xffff)

    fallbacks = _setup(cfg, name, direction, busy_poll)
    _fixup_args(cfg, test_id, ctrl_port)

    remote = [*cfg.remote_args,
              "-e", "tx" if direction == "rx" else "rx",
              *cfg.args]
    local = [*cfg.local_args,
             "-e", direction,
             *(["-b"] if busy_poll else []),
             *cfg.args]

    dut_ret, remote_ret = _run(cfg, local, remote, ctrl_port)
    if dut_ret is None:
        raise KsftFailEx(f"remote endpoint did not listen on port {ctrl_port}")
    rets = {dut_ret, remote_ret}
    if rets <= {0, SKIP_CODE}:
        # Both endpoints detached their XDP programs and restored the MTU.
        for fallback in fallbacks:
            fallback.cancel()
    # An endpoint that skips the case tells its peer, which skips it too.
    if SKIP_CODE in rets and rets <= {0, SKIP_CODE}:
        raise KsftSkipEx("xskxceiver skipped the case")
    ksft_eq(dut_ret, 0, "DUT endpoint exit code")
    ksft_eq(remote_ret, 0, "remote endpoint exit code")


def test_xsk(cfg, direction, test_id, name):
    _test(cfg, direction, test_id, name, busy_poll=False)


def test_xsk_busy_poll(cfg, direction, test_id, name):
    _test(cfg, direction, test_id, name, busy_poll=True)


def main():
    # defer() works only within a case, so undo restores what main() sets up
    # for all of them, however the run ends.
    with NetDrvEpEnv(__file__, nsim_test=False) as cfg, ExitStack() as undo:
        cfg.bin_local = cfg.net_lib_dir / "xskxceiver"
        if not cfg.bin_local.exists():
            print(f"1..0 # SKIP {cfg.bin_local} was not built")
            sys.exit(SKIP_CODE)

        cfg.ethnl = EthtoolFamily()
        cfg.netnl = NetdevFamily()

        dev = cfg.netnl.dev_get({"ifindex": cfg.ifindex})
        if "xsk-zerocopy" not in dev["xdp-features"]:
            print("1..0 # SKIP NIC does not advertise AF_XDP zero-copy")
            sys.exit(SKIP_CODE)

        cfg.max_frags = dev.get("xdp-zc-max-segs", 1)
        cfg.bin_remote = cfg.remote.deploy(cfg.bin_local)

        local_dmac = _next_hop_mac(cfg, cfg.remote_addr,
                                   cfg.remote_dev["address"], cfg.ifname)
        remote_dmac = _next_hop_mac(cfg, cfg.addr, cfg.dev["address"],
                                    cfg.remote_ifname, cfg.remote)

        cfg.queue = _reserve_queue(cfg, undo)
        if cfg.queue is None:
            sys.exit(SKIP_CODE)

        cfg.udp_port = rand_port()
        steered = (_steer_udp(cfg, undo, cfg.ifname, cfg.queue) and
                   _steer_udp(cfg, undo, cfg.remote_ifname, 0, cfg.remote))
        if not steered:
            sys.exit(SKIP_CODE)

        saved_hugepages = []
        undo.callback(xsk_release_hugepages, saved_hugepages)
        cfg.hugepages = (xsk_reserve_hugepages(saved_hugepages) and
                         xsk_reserve_hugepages(saved_hugepages, cfg.remote))
        if not cfg.hugepages:
            xsk_release_hugepages(saved_hugepages)
            saved_hugepages.clear()

        cases = _get_cases(cfg)

        _check_opt("--max-frags", cfg.max_frags, 1, 0xffff)
        _check_opt("--udp-port", cfg.udp_port, 1, 0xffff)
        _check_opt("--timeout", XSK_TIMEOUT, 1, 0xffff)
        _check_opt("--queue", cfg.queue, 0, 0xffffffff)

        # _fixup_args() sets the options that differ between the cases.
        cfg.args = ["-p", cfg.remote_addr,
                    "--max-frags", str(cfg.max_frags),
                    "--udp-port", str(cfg.udp_port),
                    "--timeout", str(XSK_TIMEOUT),
                    "-t", "0",
                    "-P", "0"]
        cfg.remote_args = ["timeout", str(REMOTE_TIMEOUT),
                           str(cfg.bin_remote),
                           "-i", cfg.remote_ifname,
                           "-m", "skb",
                           "--listen",
                           "--queue", "0",
                           "--src-ip", cfg.remote_addr,
                           "--dst-ip", cfg.addr,
                           "--dst-mac", remote_dmac]
        cfg.local_args = [str(cfg.bin_local),
                          "-i", cfg.ifname,
                          "-m", "zc",
                          "--queue", str(cfg.queue),
                          "--src-ip", cfg.addr,
                          "--dst-ip", cfg.remote_addr,
                          "--dst-mac", local_dmac]

        ksft_run([ksft_variants(cases)(test_xsk),
                  ksft_variants(cases)(test_xsk_busy_poll)], args=(cfg,))
    ksft_exit()


if __name__ == "__main__":
    main()
