#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0

"""Test kTLS hardware offload using a C helper binary."""

import errno
import ipaddress
import json
import os
import re
import select
import signal
import socket
import struct
import sys
import tempfile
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
    defer,
    ip,
    ksft_disruptive,
    ksft_eq,
    ksft_exit,
    ksft_ge,
    ksft_in,
    ksft_not_in,
    ksft_pr,
    ksft_run,
    ksft_variants,
    rand_port,
    wait_file,
    wait_port_listen,
)

BOND_IFNAME = "tlsbond0"
MACVLAN_IFNAME = "tlsmv0"

# Each half of the helper's default echo (-n 100, -b 16384): -P pauses
# after the first, and the second is the resumed echo.
PAUSED_ECHO_BYTES = 50 * 16384
RESUMED_ECHO_BYTES = 50 * 16384

# Fragmentation cases (see frag_reroute()).
FRAG_NFT_TABLE = "tlsfrag"
FRAG_NFT_EGRESS_TABLE = "tlsfrag_egress"
FRAG_MARK = 0x544c
FRAG_RT_TABLE = 0x544c
# Rerouted path's MTU, lowered to the connection's MSS (frag_reroute()).
FRAG_MTU = 1000
# The server's recv timeout outlasts the client's lifetime, so the
# client stalls on its own timeout rather than seeing EOF.
FRAG_CLIENT_LIFETIME_S = 15
FRAG_SERVER_IO_TIMEOUT_S = 2 * FRAG_CLIENT_LIFETIME_S
FRAG_SERVER_LIFETIME_S = 2 * FRAG_SERVER_IO_TIMEOUT_S + 15

# -T for -P cases, long enough for a bounced NIC to retrain.
PAUSE_IO_TIMEOUT_S = 45
# bounce_inflight(): outage once the client has sent, and wait for that.
INFLIGHT_OUTAGE_S = 2
INFLIGHT_SEND_WAIT_S = 10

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
                 record_type=None, pause=None):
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
            pending = None
            reap_timeout = INFLIGHT_SEND_WAIT_S + INFLIGHT_OUTAGE_S + 10
            try:
                with bkg(client_cmd, ksft_wait=30, **budget):
                    # pause() may take the socket off the NIC.
                    cfg.wait_hw_stats_settle()
                    nic_paused = read_nic_stats(cfg)
                    pending = pause(cfg, port)
            except BaseException:
                if pending:
                    pending.process(terminate=True, fail=False,
                                    timeout=reap_timeout)
                raise
            if pending:
                pending.process(terminate=False, fail=True,
                                timeout=reap_timeout)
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


def wait_carrier(ifname, deadline=30):
    """Wait for carrier, which can take a NIC well over wait_file()'s
    default 5s after a flap.
    """
    wait_file(f"/sys/class/net/{ifname}/carrier",
              lambda x: x.strip() == "1", deadline=deadline)


def wait_reachable(ifname, peer, deadline=30):
    """Wait until the peer answers through ifname.

    The peer can lag carrier after a flap; fail here rather than with an
    opaque connect() error in the helper.
    """
    family = "-6" if ":" in peer else "-4"
    end = time.monotonic() + deadline
    while cmd(f"ping {family} -c1 -W1 -I {ifname} {peer}",
              fail=False).ret != 0:
        if time.monotonic() > end:
            raise KsftFailEx(f"{peer} unreachable through {ifname}")
        time.sleep(0.5)


def save_nic(ifname):
    """Dump the NIC's global addresses and its routes in all tables.

    Skip the IPv6 local table, which the restored addresses and addrconf
    recreate: require_restorable() refuses NICs with other routes there,
    and restore_nic() checks that they came back.
    """
    saved = tempfile.TemporaryDirectory()
    cmd(f"ip addr save dev {ifname} scope global > {saved.name}/addr",
        shell=True)
    cmd(f"ip -4 route save dev {ifname} table all > {saved.name}/route4",
        shell=True)
    tables = {r.get("table", "main") for r in
              ip(f"-6 route show dev {ifname} table all", json=True)}
    for table in sorted(tables - {"local"}):
        cmd(f"ip -6 route save dev {ifname} table {table} "
            f"> {saved.name}/route6-{table}", shell=True)
    return saved


# Route attributes that change on their own: flags follow the carrier
# (linkdown), and expires counts down.
ROUTE_VOLATILE = ("flags", "expires")


def route_keys(ifname):
    """The NIC's routes as save_nic() dumps them, for comparison."""
    keys = set()
    for family in ("-4", "-6"):
        for r in ip(f"{family} route show dev {ifname} table all",
                    json=True):
            if family == "-6" and r.get("table") == "local":
                continue
            attrs = {k: v for k, v in r.items() if k not in ROUTE_VOLATILE}
            keys.add((family, json.dumps(attrs, sort_keys=True)))
    return keys


def local6_routes(ifname):
    """The NIC's IPv6 local table routes, with the attributes that identify
    them: all but empty flags. Unlike in route_keys(), an expiry or a flag
    counts: addrconf's routes have neither, so such a route would not come
    back as it was. -d, as iproute2 omits "proto boot" otherwise.
    """
    return [{k: v for k, v in r.items() if k != "flags" or v}
            for r in ip(f"-d -6 route show dev {ifname} table local",
                        json=True)]


def local6_keys(ifname):
    """local6_routes() in comparable form."""
    return {json.dumps(r, sort_keys=True) for r in local6_routes(ifname)}


def wait_local6(ifname, local6, deadline=10):
    """Fail unless the IPv6 local routes saved by setup_bond() come back.

    addrconf adds an address's route only once its DAD completes.
    """
    end = time.monotonic() + deadline
    while True:
        missing = local6 - local6_keys(ifname)
        if not missing:
            return
        if time.monotonic() > end:
            raise KsftFailEx(f"{len(missing)} IPv6 local routes of {ifname} "
                             f"missing after restore: "
                             + "; ".join(sorted(missing)))
        time.sleep(0.5)


def check_routes(ifname, routes, when):
    """Fail if any of the routes saved by setup_bond() is missing."""
    missing = routes - route_keys(ifname)
    if missing:
        link = ip(f"link show dev {ifname}", json=True)[0]
        raise KsftFailEx(f"{len(missing)} routes of {ifname} missing "
                         f"{when} (flags {link['flags']}, operstate "
                         f"{link['operstate']}): "
                         + "; ".join(f"{family} {attrs}"
                                     for family, attrs in sorted(missing)))


def count_routes(ifname):
    """Number of IPv4 and IPv6 routes on ifname, in all tables."""
    return sum(len(ip(f"{family} route show dev {ifname} table all",
                      json=True))
               for family in ("-4", "-6"))


def restore_routes(ifname, dumps):
    """Replay route dumps until all of them apply.

    "ip route restore" stops at the first failing route, e.g. one whose
    gateway's route comes later, so replay while each round adds routes.
    """
    routes = count_routes(ifname)
    while True:
        failed = [dump for dump in dumps
                  if cmd(f"ip route restore < {dump}", shell=True,
                         fail=False).ret]
        if not failed:
            return
        prev, routes = routes, count_routes(ifname)
        if routes == prev:
            raise KsftFailEx(f"Could not restore the routes of {ifname} "
                             f"from {failed}")


def restore_nic(cfg, saved, routes, local6):
    """Bring the NIC back up as a standalone link with its configuration.

    Check the routes after the replay and again after carrier, to tell a
    failed replay from routes the kernel removed later, and the IPv6
    local routes, which addrconf recreates, once there is carrier.
    """
    try:
        ip(f"link set dev {cfg.ifname} up")
        cmd(f"ip addr restore < {saved.name}/addr", shell=True)
        restore_routes(cfg.ifname,
                       [f"{saved.name}/{dump}"
                        for dump in sorted(os.listdir(saved.name))
                        if dump.startswith("route")])
    finally:
        saved.cleanup()
    check_routes(cfg.ifname, routes, "after the replay")
    # Best effort: the next case waits for carrier itself.
    try:
        wait_carrier(cfg.ifname, deadline=10)
    except TimeoutError:
        ksft_pr(f"NOTE: {cfg.ifname} still without carrier, "
                f"leaving it to the next case to wait for, and not "
                f"checking its IPv6 local routes, which need DAD")
    else:
        wait_local6(cfg.ifname, local6)
    check_routes(cfg.ifname, routes, "after waiting for carrier")


def eui64_link_local(mac):
    """The link-local address addrconf derives from mac (addr_gen_mode 0)."""
    b = bytes.fromhex(mac.replace(":", ""))
    iid = bytes([b[0] ^ 2]) + b[1:3] + b"\xff\xfe" + b[3:6]
    return ipaddress.IPv6Address(b"\xfe\x80" + bytes(6) + iid)


def normalize_local6(route):
    """route with its destination as an IPv6 network, so that a host
    address printed without /128 compares equal. Anything else, such as
    "default", is left as printed.
    """
    try:
        dst = str(ipaddress.IPv6Network(route["dst"]))
    except ValueError:
        return route
    return {**route, "dst": dst}


def require_ipv6_recreated(ifname):
    """Skip unless the NIC's IPv6 addresses and local routes come back.

    Taking the NIC down removes its IPv6 addresses and its IPv6 local
    table, which save_nic() leaves out. Only the global addresses are
    restored; addrconf adds the EUI-64 link-local address again in
    addr_gen_mode 0, as the MAC is unchanged. Of the local table, allow
    only the routes those recreate, as wait_local6() expects them back,
    compared whole: any other route, or one of those with an attribute
    addrconf does not set (another metric, a metrics entry, ...), would
    be lost, so skip. This includes anycast routes and NICs without IPv6
    addresses, whose local table can still hold routes.
    """
    link = ip(f"addr show dev {ifname}", json=True)[0]
    v6 = [a for a in link["addr_info"] if a["family"] == "inet6"]
    auto_ll = None
    mode = f"/proc/sys/net/ipv6/conf/{ifname}/addr_gen_mode"
    if os.path.exists(mode):
        with open(mode, encoding="ascii") as f:
            if f.read().strip() == "0":
                auto_ll = eui64_link_local(link["address"])
    kept = set()
    for a in v6:
        addr = ipaddress.IPv6Address(a["local"])
        if a.get("scope") != "global" and addr != auto_ll:
            raise KsftSkipEx(f"IPv6 address {addr} on {ifname} would be "
                             f"lost: taking {ifname} down removes it, and "
                             f"only global addresses are restored")
        kept.add(addr)
    # The routes addrconf adds, as local6_routes() shows them.
    common = {"protocol": "kernel", "scope": "global", "pref": "medium"}
    allowed = [{**common, "type": "local", "dst": f"{addr}/128",
                "metric": 0} for addr in kept]
    allowed.append({**common, "type": "multicast", "dst": "ff00::/8",
                    "metric": 256})
    for r in local6_routes(ifname):
        if normalize_local6(r) in allowed:
            continue
        raise KsftSkipEx(f"IPv6 local table route of {ifname} would not "
                         f"come back after taking {ifname} down: "
                         f"{json.dumps(r, sort_keys=True)}")


def require_restorable(ifname, addrs):
    """Skip if moving the NIC into the bond would lose state that
    restore_nic() does not put back.

    Flushing the addresses deletes IPv4 routes, and strips the source of
    IPv6 routes, that prefer one of them as source, also through other
    devices. Taking the NIC down deletes multipath routes through it,
    which save_nic()'s per-device dumps miss, flushes its permanent and
    proxy neighbour entries, and removes its IPv6 addresses (see
    require_ipv6_recreated()).
    """
    locals_ = {a["local"] for a in addrs}
    for family in ("-4", "-6"):
        # Unfiltered: "dev" filtering can leave out multipath routes.
        for r in ip(f"{family} route show table all", json=True):
            hops = [h.get("dev") for h in r.get("nexthops", [])]
            if ifname in hops:
                raise KsftSkipEx(f"Multipath route {r['dst']} has a "
                                 f"nexthop through {ifname}, which taking "
                                 f"it down would delete")
            # A multipath route has no "dev".
            if r.get("prefsrc") in locals_ and r.get("dev") != ifname:
                raise KsftSkipEx(f"Route {r['dst']} via "
                                 f"{r.get('dev', 'multipath')} prefers "
                                 f"{r['prefsrc']} as source, which moving "
                                 f"{ifname}'s addresses would remove")
    require_ipv6_recreated(ifname)
    if ip(f"neigh show dev {ifname} nud permanent", json=True) or \
       ip(f"neigh show proxy dev {ifname}", json=True):
        raise KsftSkipEx(f"{ifname} has permanent or proxy neighbour "
                         f"entries, which taking it down would delete")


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


def setup_bond(cfg):
    """Enslave the DUT NIC to a single-slave bond for the rest of the case.

    kTLS offload over a bond needs layer3+4 hashing (bond_sk_get_lower_dev());
    balance-xor needs no LACP partner. The NIC's global addresses move to
    the bond and cleanup restores them and its routes.
    """
    # Reuse the NIC's MAC so the peer's neighbour entries stay valid.
    link = ip(f"link show dev {cfg.ifname}", json=True)[0]
    if "master" in link:
        raise KsftSkipEx(f"{cfg.ifname} is already enslaved to "
                         f"{link['master']}")
    if ip(f"nexthop show dev {cfg.ifname}", json=True):
        raise KsftSkipEx(f"{cfg.ifname} has nexthop objects, which taking "
                         f"it down would delete")
    mtu, mac = link["mtu"], link["address"]
    addrs = [a for a in
             ip(f"addr show dev {cfg.ifname}", json=True)[0]["addr_info"]
             if a.get("scope") == "global"]
    if not addrs:
        raise KsftSkipEx(f"No global address on {cfg.ifname} to move to "
                         f"{BOND_IFNAME}")
    require_restorable(cfg.ifname, addrs)
    require_connected_peers(cfg, addrs)

    routes = route_keys(cfg.ifname)
    local6 = local6_keys(cfg.ifname)
    saved = save_nic(cfg.ifname)
    ip(f"link add {BOND_IFNAME} address {mac} mtu {mtu} type bond "
       "mode balance-xor xmit_hash_policy layer3+4 miimon 100")
    # defer() runs LIFO: delete the bond (releasing the NIC) first.
    defer(restore_nic, cfg, saved, routes, local6)
    defer(ip, f"link del {BOND_IFNAME}")

    # Deleting a primary IPv4 address can take its secondaries with it.
    ip(f"addr flush dev {cfg.ifname} scope global")
    ip(f"link set dev {cfg.ifname} down")
    ip(f"link set dev {cfg.ifname} master {BOND_IFNAME}")
    ip(f"link set dev {BOND_IFNAME} up")
    for addr in addrs:
        nodad = " nodad" if addr["family"] == "inet6" else ""
        ip(f"addr replace {addr['local']}/{addr['prefixlen']} "
           f"dev {BOND_IFNAME}{nodad}")
    wait_bond_ready(cfg)


def wait_bond_ready(cfg):
    """Wait until the bond carries traffic through its slave again.

    The bond's carrier lags the slave's by a miimon round: check both.
    """
    wait_carrier(cfg.ifname)
    wait_carrier(BOND_IFNAME)

    for peer in filter(None, cfg.remote_addr_v.values()):
        wait_reachable(BOND_IFNAME, peer)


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
import subprocess, sys, time
proc_rem, base, ifname, wait_s, outage_s = sys.argv[1:]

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
    up = subprocess.run(["ip", "link", "set", "dev", ifname, "up"])
if up.returncode:
    sys.exit(up.returncode)
if len(found) != 1 or found[0] <= int(base):
    sys.exit(f"no client retransmission timeout during the outage "
             f"(client sockets' retransmits: {found}, was {base})")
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
                str(INFLIGHT_SEND_WAIT_S), str(INFLIGHT_OUTAGE_S)],
               exit_wait=True)


@ksft_variants([
    KsftNamedVariant("idle", bounce_idle),
    KsftNamedVariant("inflight", bounce_inflight),
])
@ksft_disruptive
def test_tls_offload_bond_bounce(cfg, bounce):
    """Bounce the bond slave under an open offloaded socket.

    NETDEV_DOWN moves the socket to the TX SW fallback, which then runs
    at both bond master and slave and must encrypt only once; encrypting
    twice puts plaintext on the wire and the echo mismatches.
    """
    require_tls_setup(cfg)
    if 'Tx' not in cfg.tls_hw_directions:
        raise KsftSkipEx("Bond bounce requires DUT TLS TX offload")
    cfg.require_ipver("4")
    setup_bond(cfg)
    run_tls_test(cfg, pause=bounce)


def read_tx_bytes(ifname):
    """TX bytes of a local interface."""
    link = ip(f"-s link show dev {ifname}", json=True)[0]
    return link["stats64"]["tx"]["bytes"]


def sysctl_set(name, value):
    """Set a sysctl for the rest of the case, restoring it on cleanup."""
    old = cmd(f"sysctl -n {name}").stdout.strip()
    cmd(f"sysctl -qw {name}={value}")
    defer(cmd, f"sysctl -qw {name}={old}")


def require_onlink_peer(cfg):
    """Skip unless reroute_macvlan()'s direct /32 can take over the
    connection's route without changing its next hop.

    The macvlan is unnumbered and ARPs for the peer itself: a peer behind
    a gateway would need the gateway, which also could not be made to
    forget the macvlan's MAC on cleanup. An existing /32 to the peer would
    clash with the one added, and a route from a table other than main
    would win over it.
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

    The peer may answer on either MAC, so set loose rp_filter on both.
    """
    ip(f"link add {MACVLAN_IFNAME} link {cfg.ifname} type macvlan "
       "mode bridge")
    # Runs after the delete: make the peer drop the macvlan's MAC.
    defer(ip, f"neigh flush to {cfg.addr_v['4']}", host=cfg.remote)
    defer(ip, f"link del {MACVLAN_IFNAME}")
    sysctl_set(f"net.ipv4.conf.{cfg.ifname}.rp_filter", 2)
    sysctl_set(f"net.ipv4.conf.{MACVLAN_IFNAME}.rp_filter", 2)
    ip(f"link set dev {MACVLAN_IFNAME} up")
    wait_carrier(MACVLAN_IFNAME)


def reroute_macvlan(cfg, _port):
    """Move the paused connection's route to the macvlan upper."""
    peer = cfg.remote_addr_v["4"]
    # The macvlan is unnumbered, so pin the source address.
    ip(f"route add {peer}/32 dev {MACVLAN_IFNAME} src {cfg.addr_v['4']}")
    defer(ip, f"route del {peer}/32 dev {MACVLAN_IFNAME}")
    wait_reachable(MACVLAN_IFNAME, peer)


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


def client_mss(peer, port):
    """The MSS the test client's established socket sizes segments by.

    -O prints one line per socket. Not finding exactly one is a test
    failure; ss not reporting the MSS of the one found is a skip.
    """
    out = cmd(f"ss -tinHO state established dst {peer} "
              f"dport = :{port}").stdout
    socks = [line for line in out.splitlines() if line.strip()]
    if len(socks) != 1:
        raise KsftFailEx(f"Expected one client socket to port {port}, "
                         f"found {len(socks)}: {out.strip()!r}")
    # Not advmss: or rcvmss:.
    found = re.search(r"\bmss:(\d+)", socks[0])
    if not found:
        raise KsftSkipEx(f"ss reports no mss: for the client socket: "
                         f"{socks[0].strip()!r}")
    return int(found.group(1))


def frag_reroute(cfg, port, dev):
    """Reroute the connection onto a small-MTU route without TCP noticing.

    TCP keeps sizing segments for the socket's route, but the route chain
    re-runs the lookup (ip_route_me_harder()) after marking the skb, so
    each segment leaves through the policy route and exceeds its MTU. A
    full segment is the MSS plus at least 40 bytes of headers, so an MTU
    of at most the MSS is below it whatever the path the connection
    started on.
    """
    peer = cfg.remote_addr_v["4"]
    mtu = min(FRAG_MTU, client_mss(peer, port))
    if mtu < 68:
        raise KsftSkipEx(f"MSS {mtu} leaves no IPv4 MTU below the segments")
    ip(f"route add {peer}/32 dev {dev} mtu {mtu} table {FRAG_RT_TABLE}")
    defer(ip, f"route del {peer}/32 dev {dev} table {FRAG_RT_TABLE}")
    # "create" fails if the table exists, so never delete one we do not own.
    cmd(f"nft create table ip {FRAG_NFT_TABLE}")
    defer(cmd, f"nft delete table ip {FRAG_NFT_TABLE}")
    cmd(f"nft add chain ip {FRAG_NFT_TABLE} out "
        "{ type route hook output priority mangle ; }")
    cmd(f"nft add rule ip {FRAG_NFT_TABLE} out ip daddr {peer} "
        f"tcp dport {port} meta mark set {FRAG_MARK}")


def frag_count_egress(dev):
    """Count the rerouted flow's IPv4 fragments that reach dev.

    Egress runs before validate_xmit_skb(), so this also counts fragments
    that tls_sw_fallback() or the driver would drop.
    """
    table = f"netdev {FRAG_NFT_EGRESS_TABLE}"
    cmd(f"nft create table {table}")
    defer(cmd, f"nft delete table {table}")
    cmd(f"nft add counter {table} frags")
    cmd(f"nft add chain {table} out "
        f"{{ type filter hook egress device {dev} priority 0 ; }}")
    cmd(f"nft add rule {table} out meta mark {FRAG_MARK} "
        "ip frag-off & 0x3fff != 0 counter name frags")


def read_nft_counter(family, table, name):
    """Packet count of a named nftables counter."""
    out = json.loads(cmd(f"nft --json list counter {family} {table} "
                         f"{name}").stdout)
    return next(obj["counter"]["packets"] for obj in out["nftables"]
                if "counter" in obj)


# @ret: ip_do_fragment() return values for rerouted segments. @frags:
# their fragments handed to ip_finish_output2(). Without the fix, a
# fragment can fail in output() and never reach the egress counter, so
# count both. The skb is not dereferenced on return, where it may be
# freed. frag_off is read bytewise to avoid a byte swap.
FRAG_BPFTRACE = f"""
fentry:ip_do_fragment
/args.skb->mark == {FRAG_MARK}/
{{
    @in[(uint64)args.skb] = 1;
}}
fexit:ip_do_fragment
/@in[(uint64)args.skb]/
{{
    @ret[retval] = count();
    delete(@in[(uint64)args.skb]);
}}
fentry:ip_finish_output2
/args.skb->mark == {FRAG_MARK}/
{{
    $frag_off = args.skb->head + args.skb->network_header + 6;
    if ((*(uint8 *)$frag_off & 0x3f) || *(uint8 *)($frag_off + 1)) {{
        @frags = count();
    }}
}}
"""


def wait_bpftrace_attached(trace, timeout=30):
    """Wait until bpftrace reports its probes attached, on either pipe."""
    fds = [trace.proc.stdout.fileno(), trace.proc.stderr.fileno()]
    deadline = time.monotonic() + timeout
    seen = b""
    while b"attached_probes" not in seen and b"Attaching " not in seen:
        left = deadline - time.monotonic()
        rlist = select.select(fds, [], [], left)[0] if left > 0 else []
        if not rlist:
            raise KsftFailEx(f"bpftrace did not attach: {seen!r}")
        for fd in rlist:
            data = os.read(fd, 4096)
            if not data:
                raise KsftFailEx(f"bpftrace exited: {seen!r}")
            seen += data


def bpftrace_maps(stdout):
    """Maps from bpftrace's JSON output, by name without the "@"."""
    maps = {}
    for line in stdout.splitlines():
        try:
            obj = json.loads(line)
        except ValueError:
            continue
        if obj.get("type") == "map":
            for name, value in obj["data"].items():
                maps[name.lstrip("@")] = value
    return maps


def frag_route_dev(cfg, upper):
    """Return the device for the small-MTU route, setting it up if needed."""
    if not upper:
        return cfg.ifname
    setup_macvlan(cfg)
    return MACVLAN_IFNAME


@ksft_variants([
    KsftNamedVariant("same_dev", False),
    KsftNamedVariant("upper", True),
])
@ksft_disruptive
def test_tls_offload_frag(cfg, upper):
    """IP must not fragment kTLS offload plaintext.

    Every rerouted segment must be refused by ip_do_fragment(), and the
    connection must stall rather than deliver or corrupt data: the server
    must have received nothing beyond the bytes echoed before the pause.
    Segments under the MTU, such as a record's tail, can still leave, but
    out of order behind a refused one. MTU probing is off, as it would
    shrink the MSS and end the stall.
    """
    require_tls_setup(cfg)
    if 'Tx' not in cfg.tls_hw_directions:
        raise KsftSkipEx("Fragmentation test requires DUT TLS TX offload")
    cfg.require_ipver("4")
    cfg.require_cmd("nft")
    cfg.require_cmd("bpftrace")
    cfg.require_cmd("ss")
    if not os.path.exists("/sys/kernel/btf/vmlinux"):
        raise KsftSkipEx("Fragmentation test requires CONFIG_DEBUG_INFO_BTF")

    peer = cfg.remote_addr_v["4"]
    dev = frag_route_dev(cfg, upper)
    sysctl_set("net.ipv4.tcp_mtu_probing", 0)
    # frag_reroute() fills the table; until then, lookups fall through it.
    ip(f"rule add fwmark {FRAG_MARK} lookup {FRAG_RT_TABLE}")
    defer(ip, f"rule del fwmark {FRAG_MARK} lookup {FRAG_RT_TABLE}")
    frag_count_egress(dev)

    port = rand_port()
    server_cmd = (f"{cfg.bin_remote} server -p {port} -c 128 -v 1.2 -4 "
                  f"-T {FRAG_SERVER_IO_TIMEOUT_S}")
    client_cmd = (f"{cfg.bin_local} client -s {peer} -p {port} -c 128 "
                  "-v 1.2 -4 -P -D")

    tls_before = read_tls_stats()
    peer_before = read_tls_stats(host=cfg.remote)
    # Both helpers stall and time out, so check their outcome below.
    with bkg(["bpftrace", "-f", "json", "-e", FRAG_BPFTRACE],
             fail=False) as trace:
        wait_bpftrace_attached(trace)
        with bkg(server_cmd, host=cfg.remote, exit_wait=True, fail=False,
                 timeout=FRAG_SERVER_LIFETIME_S + 15) as server:
            wait_port_listen(port, host=cfg.remote)
            with bkg(client_cmd, ksft_wait=30, fail=False,
                     timeout=FRAG_CLIENT_LIFETIME_S + 15) as client:
                frag_reroute(cfg, port, dev)
    tls_after = read_tls_stats()
    peer_after = read_tls_stats(host=cfg.remote)

    dev_tx = stat_diff(tls_before, tls_after, 'TlsTxDevice')
    ksft_ge(dev_tx, 1,
            comment=f"HW TX offload not engaged (TlsTxDevice={dev_tx})")

    maps = bpftrace_maps(trace.stdout)
    rets = maps.get("ret", {})
    refused = rets.get(str(-errno.EMSGSIZE), 0)
    ksft_ge(refused, 1,
            comment=f"no rerouted segment was refused by ip_do_fragment() "
                    f"(returns: {rets})")
    ksft_eq(sum(rets.values()), refused,
            comment=f"ip_do_fragment() returned other than -EMSGSIZE for "
                    f"rerouted segments (returns: {rets})")
    built = maps.get("frags", 0)
    ksft_eq(built, 0,
            comment=f"ip_do_fragment() passed {built} fragments of rerouted "
                    f"segments to ip_finish_output2()")

    ksft_in("Resumed", client.stdout,
            comment="client never resumed after the reroute")
    ksft_not_in("mismatch", client.stdout,
                comment="client got a corrupted echo")
    stalled = (client.ret == -signal.SIGALRM or
               "Resource temporarily unavailable" in client.stdout)
    ksft_eq(stalled, True,
            comment=f"client did not stall (exit {client.ret}): "
                    f"{client.stdout.strip()}")
    decrypt_err = stat_diff(peer_before, peer_after, 'TlsDecryptError')
    ksft_eq(decrypt_err, 0,
            comment=f"peer failed to decrypt (TlsDecryptError={decrypt_err})")
    # The server reports its total once its recv times out.
    received = re.search(r"Total received: (\d+) bytes", server.stdout)
    ksft_eq(received is not None, True,
            comment=f"server did not report its total: "
                    f"{server.stdout.strip()}")
    ksft_eq(int(received.group(1)) if received else None, PAUSED_ECHO_BYTES,
            comment="server received data sent after the reroute")

    frags = read_nft_counter("netdev", FRAG_NFT_EGRESS_TABLE, "frags")
    ksft_eq(frags, 0,
            comment=f"offload plaintext was fragmented "
                    f"({frags} fragments reached {dev})")


def main() -> None:
    """Set up the DUT/peer environment and run the offload test suites."""
    with NetDrvEpEnv(__file__, nsim_test=False) as cfg:
        cfg.bin_local = cfg.test_dir / "tls_hw_offload"
        cfg.bin_remote = None
        cfg.tls_skip_reason = None

        # Flap the NIC last, so a slow retrain cannot fail later cases.
        ksft_run([test_tls_offload, test_tls_offload_sizes,
                  test_tls_offload_record_type, test_tls_offload_bond,
                  test_tls_offload_upper_reroute,
                  test_tls_offload_frag,
                  test_tls_offload_bond_bounce], args=(cfg, ))
    ksft_exit()


if __name__ == "__main__":
    main()
