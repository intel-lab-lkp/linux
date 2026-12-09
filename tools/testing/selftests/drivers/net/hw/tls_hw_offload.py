#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0

"""Test kTLS hardware offload using a C helper binary."""

import ipaddress
import json
import os
import re
import signal
import socket
import struct
import subprocess
import sys
import time
from collections import defaultdict

from lib.py import (
    CmdExitFailure,
    KsftFailEx,
    KsftNamedVariant,
    KsftSkipEx,
    NetDrvEpEnv,
    bkg,
    cmd,
    ctl_file_write,
    defer,
    ethtool,
    ip,
    ksft_disruptive,
    ksft_eq,
    ksft_exit,
    ksft_ge,
    ksft_pr,
    ksft_run,
    ksft_variants,
    rand_port,
    wait_file,
    wait_port_listen,
)

BOND_IFNAME = "tlsbond0"
MACVLAN_IFNAME = "tlsmv0"

# Second half of the helper's default echo (-n 100, -b 16384).
RESUMED_ECHO_BYTES = 50 * 16384

# Budget for a bounced NIC to carry traffic again: wait_bond_ready() and
# bounce_inflight()'s carrier wait.
BOND_READY_DEADLINE_S = 30
# bounce_inflight(): outage once the client has sent, and wait for that.
INFLIGHT_OUTAGE_S = 2
INFLIGHT_SEND_WAIT_S = 10
# The helper's PAUSE_RTO_MAX_MS: with -R, the client retransmits at least
# this often.
PAUSE_RTO_MAX_S = 5
# From include/uapi/linux/tcp.h: Python has no name for it.
TCP_RTO_MAX_MS = 44
# -T for -P cases. The server waits in recv() through the whole pause,
# so this must outlast the longest one, bounce_inflight()'s: up to the
# first retransmission timeout, the outage, carrier, then the next
# retransmission. bounce_idle()'s, up to BOND_READY_DEADLINE_S, is
# shorter. The rest covers the commands and wait_hw_stats_settle().
PAUSE_IO_TIMEOUT_S = (INFLIGHT_SEND_WAIT_S + INFLIGHT_OUTAGE_S +
                      BOND_READY_DEADLINE_S + PAUSE_RTO_MAX_S + 15)

# `ethtool -S` counters on the DUT NIC, from the minimum set every TLS
# offload driver should report (Documentation/networking/tls-offload.rst,
# "Statistics"). Drivers expose varying subsets: mlx5 has all four, nfp
# both *_packets but no *_tls_ctx, cxgb4 and funeth only the two tx_
# counters. Each counter is checked only when present.
# TlsTxDevice/TlsRxDevice in /proc/net/tls_stat only prove tls_dev_add()
# accepted the offload:
#  - tx_tls_encrypted_packets counts TX packets passed to the device for
#    encryption. Drivers bump it while building the descriptor, not on
#    completion, so it shows the driver used the offload path, not that
#    the NIC encrypted anything; a broken HW encrypt shows up instead as a
#    peer TlsDecryptError or an echo mismatch.
#  - rx_tls_decrypted_packets counts RX packets the NIC successfully
#    decrypted.
#  - Both *_packets count packets (mlx5 counts gso_segs), not records.
#  - *_ctx increment once per tls_dev_add().
# Missing NIC crypto counters remain optional.
HW_NIC_COUNTERS = {
    'Tx': {'crypto': 'tx_tls_encrypted_packets', 'ctx': 'tx_tls_ctx'},
    'Rx': {'crypto': 'rx_tls_decrypted_packets', 'ctx': 'rx_tls_ctx'},
}


def check_tls_support(cfg):
    """Require kTLS on both hosts and at least one DUT HW direction."""
    # The tls module is autoloaded lazily on the first TCP_ULP="tls"
    # setsockopt, so /proc/net/tls_stat (created from the module's pernet
    # init) may not exist yet on a freshly booted host. Load the module
    # explicitly before probing for it. Best effort only: with CONFIG_TLS=y
    # (what the config fragment asks for) there is nothing to load, and
    # modprobe may fail for reasons unrelated to kTLS (no modules.dep for a
    # locally built kernel, no modprobe on a minimal rootfs). The
    # /proc/net/tls_stat probe below is the authoritative check. Locally,
    # cmd() runs without a shell, so a missing modprobe raises
    # FileNotFoundError rather than returning a failed exit status.
    try:
        cmd("modprobe tls", fail=False)
    except FileNotFoundError:
        pass
    cmd("modprobe tls", host=cfg.remote, fail=False)
    try:
        cmd("test -f /proc/net/tls_stat")
        cmd("test -f /proc/net/tls_stat", host=cfg.remote)
    except CmdExitFailure as e:
        raise KsftSkipEx(f"kTLS not supported: {e}") from e

    try:
        features = cmd(f"ethtool -k {cfg.ifname}").stdout
    except CmdExitFailure as e:
        raise KsftSkipEx(f"Cannot determine TLS HW offload support: {e}") from e
    cfg.tls_hw_directions = {
        direction for direction in ('Tx', 'Rx')
        if f'tls-hw-{direction.lower()}-offload: on' in features
    }
    if not cfg.tls_hw_directions:
        raise KsftSkipEx("Device has no enabled TLS HW offload direction")


def require_tls_setup(cfg):
    """Deploy the helper and probe kTLS support once, on first use.

    This runs from within the test cases rather than main(): ksft_run()
    turns KsftSkipEx into a SKIP result only for an exception raised by a
    case, so a skip raised from main() would be reported as a failure.
    The outcome is cached so later cases skip with the same reason.
    """
    if cfg.tls_skip_reason:
        raise KsftSkipEx(cfg.tls_skip_reason)
    if cfg.bin_remote:
        return
    try:
        check_tls_support(cfg)
    except KsftSkipEx as e:
        cfg.tls_skip_reason = str(e)
        raise
    cfg.bin_remote = cfg.remote.deploy(cfg.bin_local)


def read_tls_stats(host=None):
    """Snapshot the per-netns TLS MIB from /proc/net/tls_stat as a dict."""
    # /proc/net/tls_stat exposes the per-netns TLS MIB (TLS_INC_STATS on
    # sock_net(sk)). The test runs on a real NIC in the host namespace, so
    # these counters are shared with anything else doing kTLS there. The
    # strict before/after delta checks (zero error counters) assume no other
    # kTLS activity in this namespace during a
    # variant's window; concurrent kTLS users would perturb the deltas and
    # cause spurious failures. Don't run other kTLS workloads alongside this
    # test.
    stats = defaultdict(int)
    output = cmd("cat /proc/net/tls_stat", host=host)
    for line in output.stdout.strip().split('\n'):
        parts = line.split()
        if len(parts) == 2:
            stats[parts[0]] = int(parts[1])
    return stats


def read_nic_stats(cfg):
    """Snapshot the DUT NIC's `ethtool -S` counters as a dict."""
    # Driver per-record TLS counters from `ethtool -S` on the DUT NIC. Same
    # before/after-delta caveat as read_tls_stats(): these are device-wide,
    # so concurrent kTLS traffic on this NIC would perturb the deltas.
    stats = defaultdict(int)
    output = cmd(f"ethtool -S {cfg.ifname}").stdout
    for line in output.strip().split('\n'):
        key, sep, val = line.partition(':')
        if sep and val.strip().isdigit():
            stats[key.strip()] = int(val.strip())
    return stats


def stat_diff(before, after, key):
    """Return the delta of counter `key` between two stat snapshots."""
    return after[key] - before[key]


def check_hw_crypto(cfg, nic_before, nic_after, hw_directions):
    """Check DUT NIC offload-path packet counts and initial key installs."""
    for direction in hw_directions:
        names = HW_NIC_COUNTERS[direction]

        key = names['crypto']
        if key in nic_after:
            got = stat_diff(nic_before, nic_after, key)
            ksft_ge(got, 1,
                    comment=f"DUT {direction}: NIC reported no TLS "
                            f"offload packets ({key}={got})")
        else:
            ksft_pr(f"NOTE: DUT {direction}: '{key}' not exposed by "
                    f"{cfg.ifname}, skipping NIC packet count check")

        key = names['ctx']
        if key not in nic_after:
            ksft_pr(f"NOTE: DUT {direction}: '{key}' not exposed by "
                    f"{cfg.ifname}, skipping NIC context count check")
            continue
        ctx = stat_diff(nic_before, nic_after, key)
        ksft_ge(ctx, 1,
                comment=f"DUT {direction}: no HW context installed "
                        f"({key}={ctx})")


def check_path(before, after, direction, role, require_hw):
    """Require HW for enabled DUT directions; otherwise HW or SW is fine."""
    dev = stat_diff(before, after, f'Tls{direction}Device')
    sw = stat_diff(before, after, f'Tls{direction}Sw')
    if require_hw:
        ksft_ge(dev, 1,
                comment=f"{role} {direction}: HW offload not engaged "
                        f"(Device={dev}, Sw={sw})")
    else:
        ksft_ge(dev + sw, 1,
                comment=f"{role} {direction}: no TLS activity "
                        f"(Device={dev}, Sw={sw})")


def verify_tls_counters(stats_before, stats_after, is_dut, hw_directions=()):
    """Verify TLS counters on one side of the connection.

    is_dut: True for the local DUT.
    hw_directions: DUT directions with enabled HW offload; other directions
           may use SW kTLS but still undergo activity and error checks.
    """
    role = 'DUT' if is_dut else 'Peer'

    # Echo mode drives both directions on both sides.
    for direction in ('Tx', 'Rx'):
        check_path(stats_before, stats_after, direction, role,
                   require_hw=is_dut and direction in hw_directions)

    ksft_eq(stat_diff(stats_before, stats_after, 'TlsDecryptError'), 0,
            comment=f"{role}: TlsDecryptError expected 0")


def run_tls_test(cfg, cipher="128", tls_version="1.2",
                 buffer_size=None, random_max=None, ipver="4",
                 record_type=None, pause=None, cap_rto=False):
    """Run the TLS offload test.

    The DUT runs the TLS client and the remote runs the echo server.

    ipver: '4' or '6' - IP version to run over. The C helper is forced to the
           matching family with -4/-6 and connects to the peer's v4/v6 address.
           Variants requesting '6' skip cleanly when the environment lacks IPv6
           connectivity (require_ipver()).

    The DUT (local) is the kernel under test; the remote is just a traffic
    source/sink and may run any kernel without HW offload. Both sides run
    kTLS because TLS is pairwise, but verify_tls_counters() requires HW
    offload only in enabled DUT directions. The peer and the DUT's other
    direction may use SW kTLS.

    pause: if set, the client stops halfway, pause(cfg, port) runs, and
           the client resumes once it returns. pause() may return a bkg()
           handle for work that outlives it, reaped after the echo.
    cap_rto: with pause, cap the client's RTO (helper's -R), for a pause
             that takes the link down with data in flight. Callers check
             support with require_rto_cap() first.
    """
    require_tls_setup(cfg)

    cfg.require_ipver(ipver)

    # Echo exercises both directions, allowing SW in a direction without
    # HW support.
    hw_directions = tuple(d for d in ('Tx', 'Rx') if d in cfg.tls_hw_directions)

    if record_type and 'Tx' not in hw_directions:
        raise KsftSkipEx("Record-type regression requires DUT TLS TX offload")

    port = rand_port()
    send_size = random_max or buffer_size

    io_opt = f"-T {PAUSE_IO_TIMEOUT_S}"
    budget = {"timeout": 2 * PAUSE_IO_TIMEOUT_S + 30} if pause else {}

    server_parts = [f"{cfg.bin_remote} server -p {port} -c {cipher}",
                    f"-v {tls_version}", f"-{ipver}"]
    if pause:
        server_parts.append(io_opt)
    if send_size:
        server_parts.append(f"-b {send_size}")
    if record_type:
        server_parts.append(f"-t {record_type}")
    server_cmd = " ".join(server_parts)

    client_parts = [f"{cfg.bin_local} client -s {cfg.remote_addr_v[ipver]}",
                    f"-p {port} -c {cipher} -v {tls_version} -{ipver}"]
    if random_max:
        client_parts.append(f"-r {random_max}")
    elif buffer_size:
        client_parts.append(f"-b {buffer_size}")
    if record_type:
        client_parts.append(f"-t {record_type}")
    if pause:
        client_parts += ["-P", io_opt]
    if cap_rto:
        client_parts.append("-R")
    client_cmd = " ".join(client_parts)

    stats_before_local = read_tls_stats()
    stats_before_remote = read_tls_stats(host=cfg.remote)
    nic_before = read_nic_stats(cfg)
    nic_paused = None

    # The remote server runs under bkg(), whose stdout pipe is only drained
    # once it exits, so the helper keeps its per-connection output small
    # (see the note on verbose in tls_hw_offload.c); do not pass -V.
    #
    # Both helpers exit on their own within their SIGALRM lifetime (see
    # tls_hw_offload.c), so nothing outlives the variant even on failure.
    with bkg(server_cmd, host=cfg.remote, exit_wait=True, **budget):
        wait_port_listen(port, host=cfg.remote)
        if pause:
            # bkg() returns once the client pauses; leaving resumes it.
            # exit_wait: if the pause fails, stop the client rather
            # than resume it into a link that may still be down.
            pending = None
            try:
                with bkg(client_cmd, ksft_wait=30, exit_wait=True,
                         **budget):
                    # pause() may take the socket off the NIC.
                    cfg.wait_hw_stats_settle()
                    nic_paused = read_nic_stats(cfg)
                    pending = pause(cfg, port)
            except BaseException:
                if pending:
                    try:
                        reap_pending(pending, terminate=True)
                    except Exception as e:  # pylint: disable=broad-except
                        ksft_pr("NOTE: reaping the paused work failed: "
                                f"{e}")
                raise
            if pending:
                reap_pending(pending, terminate=False)
        else:
            cmd(client_cmd)

    cfg.wait_hw_stats_settle()
    stats_after_local = read_tls_stats()
    stats_after_remote = read_tls_stats(host=cfg.remote)
    nic_after = nic_paused if pause else read_nic_stats(cfg)

    verify_tls_counters(stats_before_local, stats_after_local, is_dut=True,
                        hw_directions=hw_directions)
    check_hw_crypto(cfg, nic_before, nic_after, hw_directions)
    verify_tls_counters(stats_before_remote, stats_after_remote, is_dut=False)


# The cipher/version matrix runs over IPv4; the socket setup is the only
# IP-version-specific code path, so a single representative variant over
# IPv6 is enough to cover it (it skips cleanly without v6 connectivity).
# The suites below likewise stay on IPv4 to bound runtime.
@ksft_variants([
    KsftNamedVariant("tls12_aes128", "128", "1.2", "4"),
    KsftNamedVariant("tls12_aes256", "256", "1.2", "4"),
    KsftNamedVariant("tls12_aes128_ip6", "128", "1.2", "6"),
])
def test_tls_offload(cfg, cipher, tls_version, ipver):
    """Cipher/version matrix over the HW offload data path."""
    run_tls_test(cfg, cipher=cipher, tls_version=tls_version, ipver=ipver)


@ksft_variants([
    KsftNamedVariant("small_buf", 512),
    KsftNamedVariant("large_buf", 2097152),
    KsftNamedVariant("random_buf", None, 8192),
])
def test_tls_offload_sizes(cfg, buffer_size=None, random_max=None):
    """Echo-mode TLS 1.2 across a range of buffer sizes."""
    run_tls_test(cfg, cipher="128", tls_version="1.2",
                 buffer_size=buffer_size, random_max=random_max)


@ksft_variants([
    KsftNamedVariant("handshake", 22),
    KsftNamedVariant("alert", 21),
])
def test_tls_offload_record_type(cfg, record_type):
    """RX setup must preserve the HW TX hook which flushes an open record."""
    run_tls_test(cfg, record_type=record_type)


# How long kill_pending() waits for what it killed to be gone.
PENDING_KILL_WAIT_S = 5


def kill_pending(pending):
    """SIGKILL and reap the bkg() handle pause() returned, with the
    process group it leads, and wait until all of the group is gone.

    SIGKILL only while the handle is unreaped: until then its PID holds
    the group's ID, so it cannot stand for another group. Once reaped,
    the ID stays the group's only while some of it lives, so just wait:
    what it ran synchronously, such as INFLIGHT_LINK_UP's ip command,
    can outlive it if it was killed. Return whether all of it is gone.
    """
    pgid = pending.proc.pid
    if pending.proc.returncode is None:
        try:
            os.killpg(pgid, signal.SIGKILL)
        except ProcessLookupError:
            # Not leading its group yet, so it has started nothing.
            pass
        pending.proc.kill()
        pending.proc.wait()
        pending.proc.stdout.close()
        pending.proc.stderr.close()
    # What it started is init's to reap now: wait for that.
    end = time.monotonic() + PENDING_KILL_WAIT_S
    while True:
        try:
            os.killpg(pgid, 0)
        except ProcessLookupError:
            return True
        if time.monotonic() > end:
            return False
        time.sleep(0.1)


def reap_pending(pending, terminate):
    """Reap the bkg() handle pause() returned, killing it if it hangs.

    It is not a context manager, so nothing else would stop it from
    changing the link later. Nor what it runs, such as INFLIGHT_LINK_UP's
    ip command: it leads a process group of its own for that, which
    Ctrl-C and the runner's SIGTERM do not reach. So on a timeout, and on
    anything else that interrupts the wait, kill_pending() it before
    going on.
    """
    timeout = (INFLIGHT_SEND_WAIT_S + INFLIGHT_OUTAGE_S +
               BOND_READY_DEADLINE_S + 10)
    try:
        pending.process(terminate=terminate, fail=not terminate,
                        timeout=timeout)
    except subprocess.TimeoutExpired as e:
        gone = kill_pending(pending)
        raise KsftFailEx(f"Paused work still running after {timeout}s, "
                         f"killed with what it started"
                         + ("" if gone else
                            f", which is still running "
                            f"{PENDING_KILL_WAIT_S}s after SIGKILL")
                         + f": {pending.comm}") from e
    except BaseException:
        if not kill_pending(pending):
            ksft_pr(f"NOTE: what the paused work started is still "
                    f"running {PENDING_KILL_WAIT_S}s after SIGKILL: "
                    f"{pending.comm}")
        raise


def wait_carrier(ifname, deadline=30):
    """Wait for carrier, which can take a NIC well over wait_file()'s
    default 5s after a flap.
    """
    wait_file(f"/sys/class/net/{ifname}/carrier",
              lambda x: x.strip() == "1", deadline=deadline)


def wait_reachable(ifname, peer, deadline=30, src=None):
    """Wait until the peer answers through ifname.

    The peer can lag carrier after a flap; fail here rather than with an
    opaque connect() error in the helper.

    With src, ping from that address instead: ping binds either to an
    address or to a device, not both, and a ping bound only to the device
    can succeed from another address, such as a link-local one. So first
    check that src is on ifname, and that the route to the peer from it
    leaves through ifname. "ip route get ... from" only selects the
    route by src, it does not check that src is ifname's.
    """
    family = "-6" if ":" in peer else "-4"
    via = ifname
    if src:
        owned = {a["local"] for a in
                 ip(f"addr show dev {ifname}", json=True)[0]["addr_info"]}
        if src not in owned:
            raise KsftFailEx(f"{src} is not on {ifname}")
        route = ip(f"route get {peer} from {src}", json=True)[0]
        if route.get("dev") != ifname:
            raise KsftFailEx(f"{peer} is not routed through {ifname} "
                             f"from {src}: {json.dumps(route)}")
        via = f"{ifname} from {src}"
    end = time.monotonic() + deadline
    while cmd(f"ping {family} -c1 -W1 -I {src or ifname} {peer}",
              fail=False).ret != 0:
        if time.monotonic() > end:
            raise KsftFailEx(f"{peer} unreachable through {via}")
        time.sleep(0.5)


# INFINITY_LIFE_TIME from include/net/addrconf.h: an address that does
# not expire.
INFINITY_LIFE_TIME = 0xFFFFFFFF

# Address attributes that a plain "ip addr add" gives, and restore_port()
# puts back. Anything else, such as a peer, a label, a metric or a flag
# like noprefixroute, it would lose.
SIMPLE_ADDR_KEYS = {"family", "local", "prefixlen", "broadcast", "scope",
                    "label", "valid_life_time", "preferred_life_time",
                    "nodad"}


def declared_addrs(cfg):
    """The address records of LOCAL_V4 and LOCAL_V6 on NETIF.

    Skip unless they are NETIF's only global addresses, and plain and
    permanent, so that restore_port() can put them back as they were.
    """
    declared = {ipaddress.ip_address(a)
                for a in cfg.addr_v.values() if a}
    addrs = []
    for a in ip(f"addr show dev {cfg.ifname}", json=True)[0]["addr_info"]:
        if a.get("scope") != "global":
            continue
        addr = ipaddress.ip_address(a["local"])
        if addr not in declared:
            raise KsftSkipEx(f"{cfg.ifname} has global address {addr}, "
                             f"which is neither LOCAL_V4 nor LOCAL_V6")
        extra = sorted(a.keys() - SIMPLE_ADDR_KEYS)
        if (extra or a.get("label", cfg.ifname) != cfg.ifname or
                a["valid_life_time"] != INFINITY_LIFE_TIME or
                a["preferred_life_time"] != INFINITY_LIFE_TIME):
            raise KsftSkipEx(f"{addr} on {cfg.ifname} is not a plain "
                             f"permanent address: {json.dumps(a)}")
        addrs.append(a)
    missing = declared - {ipaddress.ip_address(a["local"]) for a in addrs}
    if missing:
        raise KsftSkipEx(f"{', '.join(sorted(map(str, missing)))} not on "
                         f"{cfg.ifname} as a global address")
    return addrs


def eui64_link_local(mac):
    """The link-local address addrconf derives from mac (addr_gen_mode 0)."""
    b = bytes.fromhex(mac.replace(":", ""))
    iid = bytes([b[0] ^ 2]) + b[1:3] + b"\xff\xfe" + b[3:6]
    return ipaddress.IPv6Address(b"\xfe\x80" + bytes(6) + iid)


def require_generated_link_local(ifname):
    """Skip if ifname has an IPv6 address that is neither global nor the
    link-local addrconf generates: taking ifname down removes it, and
    only LOCAL_V6 goes back. addrconf generates it again, the same, from
    the current addr_gen_mode (addrconf_addr_gen()): EUI-64 in mode 0;
    in modes 2 and 3 one marked stable-privacy, from the interface's
    secret, which outlives the link going down. Mode 1 generates none.
    """
    try:
        with open(f"/proc/sys/net/ipv6/conf/{ifname}/addr_gen_mode",
                  encoding="ascii") as f:
            mode = f.read().strip()
    except FileNotFoundError:
        return
    link = ip(f"addr show dev {ifname}", json=True)[0]
    auto = eui64_link_local(link["address"]) if mode == "0" else None
    for a in link["addr_info"]:
        if a["family"] != "inet6" or a.get("scope") == "global":
            continue
        addr = ipaddress.IPv6Address(a["local"])
        stable = bool(a.get("stable-privacy"))
        if a.get("scope") == "link" and (
                (mode in ("2", "3") and stable) or
                (mode == "0" and not stable and addr == auto)):
            continue
        raise KsftSkipEx(f"IPv6 address {addr} on {ifname} is not the "
                         f"link-local addrconf generates in "
                         f"addr_gen_mode {mode}, and would not be put "
                         f"back")


def require_dedicated_port(cfg, addrs):
    """Skip unless NETIF is a dedicated test port, as the README's
    "Dedicated NETIF" describes, as far as can be seen from here.

    restore_port() puts back only LOCAL_V4 and LOCAL_V6. So skip if
    anything else would be lost: a route using NETIF other than the
    connected routes the kernel adds for its addresses, which re-adding
    them brings back, such as a default route on a single-interface
    system, even one marked proto kernel; a route through another
    device preferring one of them as source, which deleting it removes;
    devices stacked on NETIF, which taking it down closes; its permanent
    and proxy neighbour entries and nexthop objects, which that flushes
    (nh_netdev_event()); or its offloaded IPsec state.
    """
    ifname = cfg.ifname
    link = ip(f"link show dev {ifname}", json=True)[0]
    if "master" in link:
        raise KsftSkipEx(f"{ifname} is already enslaved to "
                         f"{link['master']}")
    uppers = sorted(e.name[len("upper_"):]
                    for e in os.scandir(f"/sys/class/net/{ifname}")
                    if e.name.startswith("upper_"))
    if uppers:
        raise KsftSkipEx(f"{ifname} has upper devices "
                         f"({', '.join(uppers)}), which taking it down "
                         f"would close")
    locals_ = {a["local"] for a in addrs}
    for family in ("-4", "-6"):
        # Unfiltered: "dev" filtering can leave out multipath routes.
        for r in ip(f"{family} route show table all", json=True):
            devs = {r.get("dev")} | {h.get("dev")
                                     for h in r.get("nexthops", [])}
            # The kernel adds no default or gatewayed route for an
            # address, whatever proto a route claims.
            connected = (r.get("protocol") == "kernel" and
                         r.get("dst") != "default" and
                         not r.keys() & {"gateway", "via", "nexthops",
                                         "nhid"})
            if ifname in devs and not connected:
                raise KsftSkipEx(f"Route {r['dst']} uses {ifname} and is "
                                 f"not a connected route the kernel adds: "
                                 f"the test does not restore routes")
            if r.get("prefsrc") in locals_ and ifname not in devs:
                raise KsftSkipEx(f"Route {r['dst']} via "
                                 f"{r.get('dev', 'multipath')} prefers "
                                 f"{r['prefsrc']} as source, which moving "
                                 f"{ifname}'s addresses would remove")
    if ip(f"neigh show dev {ifname} nud permanent", json=True) or \
       ip(f"neigh show proxy dev {ifname}", json=True):
        raise KsftSkipEx(f"{ifname} has permanent or proxy neighbour "
                         f"entries, which taking it down would delete")
    if ip(f"nexthop show dev {ifname}", json=True):
        raise KsftSkipEx(f"{ifname} has nexthop objects, which taking "
                         f"it down would delete")
    require_no_esp_offload(ifname)
    require_generated_link_local(ifname)


def addr_spec(a):
    """The "ip addr" arguments for address record a, without the device."""
    spec = f"{a['local']}/{a['prefixlen']}"
    if "broadcast" in a:
        spec += f" broadcast {a['broadcast']}"
    return spec


def wait_usable(ifname, addrs, deadline=30):
    """Wait until duplicate address detection is done on addrs, and fail
    if it found a duplicate or an address is missing. The kernel does not
    use a tentative or dadfailed address as source.
    """
    want = {a["local"] for a in addrs}
    end = time.monotonic() + deadline
    while True:
        busy = []
        info = ip(f"addr show dev {ifname}", json=True)[0]["addr_info"]
        missing = want - {a["local"] for a in info}
        if missing:
            raise KsftFailEx(f"{', '.join(sorted(missing))} not on "
                             f"{ifname}")
        for a in info:
            if a["local"] not in want:
                continue
            if a.get("dadfailed"):
                raise KsftFailEx(f"{a['local']} on {ifname} failed "
                                 f"duplicate address detection")
            if a.get("tentative"):
                busy.append(a["local"])
        if not busy:
            return
        if time.monotonic() > end:
            raise KsftFailEx(f"{', '.join(busy)} on {ifname} still "
                             f"tentative after {deadline}s")
        time.sleep(0.2)


def restore_port(cfg, addrs):
    """Put LOCAL_V4 and LOCAL_V6 back on NETIF, once the bond has released
    it, and check what the README promises: the addresses are there and
    usable, and the peer answers each of them through NETIF. Nothing else
    is restored.

    Each goes back with nodad only if it had it. On failure, say how to
    put the addresses back by hand.
    """
    cmds = [f"ip addr replace {addr_spec(a)} dev {cfg.ifname}" +
            (" nodad" if a.get("nodad") else "") for a in addrs]
    try:
        ip(f"link set dev {cfg.ifname} up")
        for c in cmds:
            cmd(c)
        now = {(a["local"], a["prefixlen"]) for a in
               ip(f"addr show dev {cfg.ifname}", json=True)[0]["addr_info"]}
        lost = [a for a in addrs if (a["local"], a["prefixlen"]) not in now]
        if lost:
            raise KsftFailEx(f"Addresses not back on {cfg.ifname}: "
                             + ", ".join(addr_spec(a) for a in lost))
        wait_carrier(cfg.ifname)
        wait_usable(cfg.ifname, addrs)
        for a in addrs:
            peer = cfg.remote_addr_v["6" if a["family"] == "inet6" else "4"]
            if peer:
                wait_reachable(cfg.ifname, peer, src=a["local"])
    except BaseException:
        ksft_pr(f"NOTE: {cfg.ifname} may lack its test addresses; to put "
                f"them back: " + "; ".join(cmds))
        raise


def require_connected_peers(cfg, addrs):
    """Skip unless every peer is on-link through a prefix of addrs.

    Only the addresses move to the bond, bringing their prefix routes
    with them: a peer reached through a gateway, or through any route
    other than those, would be unreachable through the bond.
    """
    nets = [ipaddress.ip_network(f"{a['local']}/{a['prefixlen']}",
                                 strict=False) for a in addrs]
    for peer in filter(None, cfg.remote_addr_v.values()):
        family = "-6" if ":" in peer else "-4"
        route = ip(f"{family} route get {peer}", json=True)[0]
        if (route.get("dev") != cfg.ifname or "gateway" in route or
                not any(ipaddress.ip_address(peer) in net for net in nets)):
            raise KsftSkipEx(f"{peer} is not on-link through a prefix of "
                             f"{cfg.ifname}'s global addresses, so it would "
                             f"be unreachable through {BOND_IFNAME}")



def require_no_esp_offload(ifname):
    """Skip if taking ifname down would delete IPsec state of others.

    With esp-hw-offload on, xfrm_dev_down() flushes the XFRM states and
    policies offloaded to the NIC, and nothing would restore them.
    """
    feat = ethtool(f"-k {ifname}", json=True)[0]
    if not feat.get("esp-hw-offload", {}).get("active"):
        return
    # ip xfrm has no JSON output.
    offloaded = re.compile(r"crypto offload parameters: dev "
                           rf"{re.escape(ifname)}(\s|$)", re.MULTILINE)
    for kind in ("state", "policy"):
        try:
            out = ip(f"xfrm {kind}").stdout
        except CmdExitFailure as e:
            raise KsftSkipEx(f"Cannot list XFRM {kind} entries, which "
                             f"taking {ifname} down could delete: {e}") from e
        if offloaded.search(out):
            raise KsftSkipEx(f"{ifname} has offloaded XFRM {kind} entries, "
                             f"which taking it down would delete")




def setup_bond(cfg):
    """Enslave the DUT NIC to a single-slave bond for the rest of the case.

    kTLS offload over a bond needs layer3+4 hashing (bond_sk_get_lower_dev());
    balance-xor needs no LACP partner. LOCAL_V4 and LOCAL_V6 move to the
    bond, and restore_port() puts them back on the NIC.
    """
    addrs = declared_addrs(cfg)
    require_dedicated_port(cfg, addrs)
    require_connected_peers(cfg, addrs)
    # A directly connected peer loses carrier while the NIC is down, and
    # nexthop objects go with it (nh_netdev_event()), on its NIC and on
    # anything stacked on that. Its devices are not ours to inspect, so
    # skip if it has any.
    if ip("nexthop show", json=True, host=cfg.remote):
        raise KsftSkipEx("The peer has nexthop objects, which it deletes "
                         f"on losing carrier while {cfg.ifname} is down")
    # Reuse the NIC's MAC so the peer's neighbour entries stay valid.
    link = ip(f"link show dev {cfg.ifname}", json=True)[0]
    mtu, mac = link["mtu"], link["address"]

    # Nothing on the NIC has changed if this fails, so restore nothing.
    ip(f"link add {BOND_IFNAME} address {mac} mtu {mtu} type bond "
       "mode balance-xor xmit_hash_policy layer3+4 miimon 100")
    # defer() runs LIFO: delete the bond (releasing the NIC) first.
    defer(restore_port, cfg, addrs)
    defer(ip, f"link del {BOND_IFNAME}")

    for a in addrs:
        ip(f"addr del {a['local']}/{a['prefixlen']} dev {cfg.ifname}")
    ip(f"link set dev {cfg.ifname} down")
    ip(f"link set dev {cfg.ifname} master {BOND_IFNAME}")
    ip(f"link set dev {BOND_IFNAME} up")
    for a in addrs:
        nodad = " nodad" if a["family"] == "inet6" else ""
        ip(f"addr replace {addr_spec(a)} dev {BOND_IFNAME}{nodad}")
    wait_bond_ready(cfg)


def wait_bond_ready(cfg):
    """Wait until the bond carries traffic through its slave again.

    The bond's carrier lags the slave's by a miimon round: check both.
    All of it within BOND_READY_DEADLINE_S, which PAUSE_IO_TIMEOUT_S
    allows for.
    """
    end = time.monotonic() + BOND_READY_DEADLINE_S

    def left():
        return max(end - time.monotonic(), 0)

    wait_carrier(cfg.ifname, deadline=left())
    wait_carrier(BOND_IFNAME, deadline=left())

    for peer in filter(None, cfg.remote_addr_v.values()):
        wait_reachable(BOND_IFNAME, peer, deadline=left())


@ksft_disruptive
def test_tls_offload_bond(cfg):
    """kTLS offload to the slave NIC through a bond, with no bounce."""
    require_tls_setup(cfg)
    cfg.require_ipver("4")
    setup_bond(cfg)
    run_tls_test(cfg)


def bounce_idle(cfg, _port):
    """Bounce the slave while the socket is idle, then resume the echo."""
    ip(f"link set dev {cfg.ifname} down")
    ip(f"link set dev {cfg.ifname} up")
    wait_bond_ready(cfg)


# Background link-up for bounce_inflight(). Reads icsk_retransmits from
# /proc/net/tcp, as ss needs CONFIG_INET_DIAG for it.
INFLIGHT_LINK_UP = """
import os, signal, subprocess, sys, time
proc_rem, base, ifname, wait_s, outage_s, carrier_s = sys.argv[1:]

# Lead a process group, so that kill_pending() can kill the ip command
# with us. Out of the test's, Ctrl-C and the runner's SIGTERM no longer
# reach us, but we bring the link up and exit on our own within wait_s,
# outage_s and carrier_s.
os.setsid()

def on_term(*_):
    # Unwind, so that the finally clause below runs; only once.
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
    sys.exit("terminated")

signal.signal(signal.SIGTERM, on_term)

def client_retransmits():
    with open("/proc/net/tcp") as f:
        return [int(c[6], 16) for c in (l.split() for l in f.readlines()[1:])
                if c[2] == proc_rem and c[3] == "01"]

found = []
# Bring the slave back however polling ends.
try:
    end = time.monotonic() + float(wait_s)
    while time.monotonic() < end:
        found = client_retransmits()
        if len(found) == 1 and found[0] > int(base):
            time.sleep(float(outage_s))
            break
        time.sleep(0.1)
finally:
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
    up = subprocess.run(["ip", "link", "set", "dev", ifname, "up"])
signal.signal(signal.SIGTERM, signal.SIG_DFL)
if up.returncode:
    sys.exit(up.returncode)
if len(found) != 1 or found[0] <= int(base):
    sys.exit(f"no client retransmission timeout during the outage "
             f"(client sockets' retransmits: {found}, was {base})")
# The client's next retransmission, at most PAUSE_RTO_MAX_S after
# carrier, must find it within PAUSE_IO_TIMEOUT_S.
end = time.monotonic() + float(carrier_s)
while True:
    with open(f"/sys/class/net/{ifname}/carrier") as f:
        try:
            if f.read().strip() == "1":
                break
        except OSError:
            pass
    if time.monotonic() > end:
        sys.exit(f"{ifname} without carrier {carrier_s}s after link up")
    time.sleep(0.1)
"""


def client_proc_rem(cfg, port):
    """The test client's remote address as /proc/net/tcp prints it."""
    addr = struct.unpack("=I", socket.inet_aton(cfg.remote_addr_v["4"]))[0]
    return f"{addr:08X}:{port:04X}"


def client_retransmits(cfg, port):
    """The test client's icsk_retransmits."""
    rem = client_proc_rem(cfg, port)
    with open("/proc/net/tcp", encoding="ascii") as f:
        found = [int(c[6], 16) for c in (l.split() for l in f.readlines()[1:])
                 if c[2] == rem and c[3] == "01"]
    if len(found) != 1:
        raise KsftFailEx(f"Expected one client socket to port {port}, "
                         f"found {len(found)}")
    return found[0]


def require_rto_cap():
    """Skip unless the DUT, which runs the client, has TCP_RTO_MAX_MS
    (v6.15+), which the helper's -R sets.
    """
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        try:
            s.setsockopt(socket.IPPROTO_TCP, TCP_RTO_MAX_MS,
                         PAUSE_RTO_MAX_S * 1000)
        except OSError as e:
            raise KsftSkipEx(f"Capping the RTO (TCP_RTO_MAX_MS) is not "
                             f"supported: {e}") from e


def bounce_inflight(cfg, port):
    """Send the resumed echo into a bond that has no usable slave.

    The client resumes only after this returns, so the link-up runs in the
    background, once the client's socket has had a retransmission timeout.
    Returns it for run_tls_test() to reap; it fails if there was none.
    """
    base = client_retransmits(cfg, port)
    ip(f"link set dev {cfg.ifname} down")
    return bkg([sys.executable, "-c", INFLIGHT_LINK_UP,
                client_proc_rem(cfg, port), str(base), cfg.ifname,
                str(INFLIGHT_SEND_WAIT_S), str(INFLIGHT_OUTAGE_S),
                str(BOND_READY_DEADLINE_S)],
               exit_wait=True)


@ksft_variants([
    KsftNamedVariant("idle", bounce_idle, False),
    KsftNamedVariant("inflight", bounce_inflight, True),
])
@ksft_disruptive
def test_tls_offload_bond_bounce(cfg, bounce, cap_rto):
    """Bounce the bond slave under an open offloaded socket.

    NETDEV_DOWN moves the socket to the TX SW fallback, which then runs
    at both bond master and slave and must encrypt only once; encrypting
    twice puts plaintext on the wire and the echo mismatches.

    Only the in-flight bounce backs off retransmissions during the outage,
    so only it caps the RTO; the idle one has nothing in flight.
    """
    require_tls_setup(cfg)
    if 'Tx' not in cfg.tls_hw_directions:
        raise KsftSkipEx("Bond bounce requires DUT TLS TX offload")
    cfg.require_ipver("4")
    if cap_rto:
        require_rto_cap()
    setup_bond(cfg)
    run_tls_test(cfg, pause=bounce, cap_rto=cap_rto)


def read_tx_bytes(ifname):
    """TX bytes of a local interface."""
    link = ip(f"-s link show dev {ifname}", json=True)[0]
    return link["stats64"]["tx"]["bytes"]


def require_onlink_peer(cfg):
    """Skip unless reroute_macvlan()'s direct /32 can take over the
    connection's route without changing its next hop.

    setup_macvlan() resolves the peer statically to its own MAC: a peer
    behind a gateway would need the gateway's. An existing /32 to the
    peer would clash with the one added, and a route from a table other
    than main would win over it.
    """
    peer, local = cfg.remote_addr_v["4"], cfg.addr_v["4"]
    route = ip(f"-d route get {peer} from {local}", json=True)[0]
    if route.get("dev") != cfg.ifname or "gateway" in route:
        raise KsftSkipEx(f"{peer} is not on-link through {cfg.ifname}")
    if route.get("table", "main") != "main":
        raise KsftSkipEx(f"{peer} is routed by table {route['table']}, "
                         f"not main")
    if ip(f"route show table main exact {peer}/32", json=True):
        raise KsftSkipEx(f"A host route to {peer} already exists")


def setup_macvlan(cfg):
    """Add a macvlan upper on the DUT NIC for the rest of the case.

    The macvlan must never send or answer ARP: either would tie the DUT's
    address to the macvlan's MAC on the peer, and on any host on the
    segment, past the macvlan's deletion. So resolve the peer statically
    and set arp_ignore. The peer keeps answering to the NIC's MAC while
    the route points at the macvlan, so set loose rp_filter on the NIC.
    """
    ip(f"link add {MACVLAN_IFNAME} link {cfg.ifname} type macvlan "
       "mode bridge")
    defer(ip, f"link del {MACVLAN_IFNAME}")
    # Goes away with the macvlan, so nothing to restore.
    with open(f"/proc/sys/net/ipv4/conf/{MACVLAN_IFNAME}/arp_ignore", "w",
              encoding="utf-8") as fp:
        fp.write("1")
    ctl_file_write(f"/proc/sys/net/ipv4/conf/{cfg.ifname}/rp_filter", 2)
    ip(f"link set dev {MACVLAN_IFNAME} up")
    wait_carrier(MACVLAN_IFNAME)
    ip(f"neigh add {cfg.remote_addr_v['4']} "
       f"lladdr {cfg.remote_dev['address']} dev {MACVLAN_IFNAME} "
       "nud permanent")


def reroute_macvlan(cfg, _port):
    """Move the paused connection's route to the macvlan upper."""
    peer = cfg.remote_addr_v["4"]
    # The macvlan is unnumbered, so pin the source address.
    ip(f"route add {peer}/32 dev {MACVLAN_IFNAME} src {cfg.addr_v['4']}")
    defer(ip, f"route del {peer}/32 dev {MACVLAN_IFNAME}")
    # Replies come back on the NIC, so a ping bound to the macvlan would
    # not see them; the neighbour is static, so there is nothing to wait
    # for either. Check the route instead.
    route = ip(f"route get {peer} from {cfg.addr_v['4']}", json=True)[0]
    if route.get("dev") != MACVLAN_IFNAME:
        raise KsftFailEx(f"{peer} still routed through {route.get('dev')}")


@ksft_disruptive
def test_tls_offload_upper_reroute(cfg):
    """Move an offloaded socket's route to an upper device of its NIC.

    The NIC must not encrypt the SW fallback's output again.
    """
    require_tls_setup(cfg)
    if 'Tx' not in cfg.tls_hw_directions:
        raise KsftSkipEx("Upper device reroute requires DUT TLS TX offload")
    cfg.require_ipver("4")
    require_onlink_peer(cfg)
    setup_macvlan(cfg)
    before = read_tx_bytes(MACVLAN_IFNAME)
    run_tls_test(cfg, pause=reroute_macvlan)
    sent = read_tx_bytes(MACVLAN_IFNAME) - before
    ksft_ge(sent, RESUMED_ECHO_BYTES,
            comment=f"resumed echo did not go through {MACVLAN_IFNAME} "
                    f"({sent} bytes)")


def main() -> None:
    """Set up the DUT/peer environment and run the offload test suites."""
    with NetDrvEpEnv(__file__, nsim_test=False) as cfg:
        cfg.bin_local = cfg.test_dir / "tls_hw_offload"
        cfg.bin_remote = None
        cfg.tls_skip_reason = None

        # Flap the NIC last, so a slow retrain cannot fail later cases.
        ksft_run([test_tls_offload, test_tls_offload_sizes,
                  test_tls_offload_record_type,
                  test_tls_offload_upper_reroute, test_tls_offload_bond,
                  test_tls_offload_bond_bounce], args=(cfg, ))
    ksft_exit()


if __name__ == "__main__":
    main()
