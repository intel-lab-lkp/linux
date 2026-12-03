# SPDX-License-Identifier: GPL-2.0
# pylint: disable=invalid-name,too-many-arguments
"""Shared helpers for devmem TCP selftests."""

import base64
import ctypes
import errno
import fcntl
import os
import re
import socket
import struct
import termios

from lib.py import (bkg, cmd, defer, ethtool, rand_port, wait_port_listen,
                    ksft_busy_wait, ksft_eq, ksft_ge, ksft_raises, KsftSkipEx,
                    CmdExitFailure, NetNSEnter, EthtoolFamily,
                    NetdevFamily)


RX_PAGE_SIZE_DEFAULT = 0
RX_PAGE_SIZE_16K = 16384

PROBE_RX_PAGE_SIZES = (RX_PAGE_SIZE_DEFAULT, RX_PAGE_SIZE_16K)

NR_HUGEPAGES_FILE = "/proc/sys/vm/nr_hugepages"


def _is_aligned(value, alignment):
    """Equivalent of the kernel IS_ALIGNED(value, alignment).

    alignment must be a power of two.
    """
    return (value & (alignment - 1)) == 0


def _restore_nr_hugepages(nr_hugepages):
    with open(NR_HUGEPAGES_FILE, 'w', encoding='utf-8') as f:
        f.write(str(nr_hugepages))


def _reserve_hugepages(want=64):
    """Raise nr_hugepages to @want and arrange for it to be restored."""
    with open(NR_HUGEPAGES_FILE, 'r+', encoding='utf-8') as f:
        nr_hugepages = int(f.read().strip())
        if nr_hugepages >= want:
            return
        f.seek(0)
        f.write(str(want))
    defer(_restore_nr_hugepages, nr_hugepages)


def _probe_devmem(cfg, rx_page_size):
    """Return True if ncdevmem can bind cfg.ifname at @rx_page_size."""
    probe_command = f"{cfg.bin_local} -f {cfg.ifname}"
    if rx_page_size != RX_PAGE_SIZE_DEFAULT:
        probe_command += f" -b {rx_page_size}"
    return cmd(probe_command, fail=False, shell=True).ret == 0


def require_devmem(cfg, rx_page_size=RX_PAGE_SIZE_DEFAULT):
    """Probe ncdevmem on cfg.ifname and SKIP the test if devmem isn't supported."""
    if rx_page_size not in PROBE_RX_PAGE_SIZES:
        raise RuntimeError(
            f"rx-page-size={rx_page_size} is missing from "
            f"PROBE_RX_PAGE_SIZES, so it was never probed.")

    if not hasattr(cfg, "devmem_supported"):
        _reserve_hugepages()
        # Probe every size upfront: in nk tests a leased queue may land in
        # ncdevmem's queue range and cause the probe to fail.
        cfg.devmem_supported = {size: _probe_devmem(cfg, size)
                                for size in PROBE_RX_PAGE_SIZES}

    if not cfg.devmem_supported[RX_PAGE_SIZE_DEFAULT]:
        raise KsftSkipEx("Test requires devmem support")

    if rx_page_size != RX_PAGE_SIZE_DEFAULT:
        page_size = os.sysconf("SC_PAGE_SIZE")
        if not _is_aligned(rx_page_size, page_size):
            raise KsftSkipEx(
                f"rx-page-size={rx_page_size} is invalid for this platform "
                f"(must be a multiple of PAGE_SIZE={page_size})")

        if not cfg.devmem_supported[rx_page_size]:
            raise KsftSkipEx(
                f"Test requires devmem rx-page-size={rx_page_size} support")


def configure_nic(cfg):
    """Channels, rings, RSS, queue lease for netkit devmem."""
    if not hasattr(cfg, "devmem_supported"):
        raise RuntimeError(
            "require_devmem() must be called before configure_nic(), which "
            "may lease a queue away and make later probes fail.")

    if not hasattr(cfg, 'netns'):
        return

    cfg.require_ipver('6')
    ethnl = EthtoolFamily()

    channels = ethnl.channels_get({'header': {'dev-index': cfg.ifindex}})
    channels = channels['combined-count']
    if channels < 2:
        raise KsftSkipEx(
            'Test requires NETIF with at least 2 combined channels'
        )

    rings = ethnl.rings_get({'header': {'dev-index': cfg.ifindex}})
    orig_rx_rings = rings['rx']
    orig_hds_thresh = rings.get('hds-thresh', 0)

    ethnl.rings_set({'header': {'dev-index': cfg.ifindex},
                     'tcp-data-split': 'enabled',
                     'hds-thresh': 0,
                     'rx': min(64, orig_rx_rings)})
    defer(ethnl.rings_set, {'header': {'dev-index': cfg.ifindex},
                            'tcp-data-split': 'unknown',
                            'hds-thresh': orig_hds_thresh,
                            'rx': orig_rx_rings})

    cfg.src_queue = channels - 1
    ethtool(f"-X {cfg.ifname} equal {cfg.src_queue}")
    defer(ethtool, f"-X {cfg.ifname} default")

    if not hasattr(cfg, 'nk_queue'):
        with NetNSEnter(str(cfg.netns)):
            netdevnl = NetdevFamily()
            lease_result = netdevnl.queue_create({
                "ifindex": cfg.nk_guest_ifindex,
                "type": "rx",
                "lease": {
                    "ifindex": cfg.ifindex,
                    "queue": {"id": cfg.src_queue, "type": "rx"},
                    "netns-id": 0,
                },
            })
            cfg.nk_queue = lease_result['id']


def set_flow_rule(cfg, port):
    """Install a flow rule steering to src_queue and return the flow rule ID."""
    output = ethtool(
        f"-N {cfg.ifname} flow-type tcp6 dst-port {port}"
        f" action {cfg.src_queue}"
    ).stdout
    return int(re.search(r'ID (\d+)', output).group(1))


def ncdevmem_rx(cfg, port, verify=True, fail_on_linear=False, flow_steer=False,
                rx_page_size=RX_PAGE_SIZE_DEFAULT):
    """Build the ncdevmem RX listener command."""
    if hasattr(cfg, 'netns'):
        flow_rule_id = set_flow_rule(cfg, port)
        defer(ethtool, f"-N {cfg.ifname} delete {flow_rule_id}")

        ifname = cfg.nk_guest_ifname
        addr = cfg.nk_guest_ipv6
        extras = [f"-t {cfg.nk_queue}", "-q 1", "-n"]
    else:
        ifname = cfg.ifname
        addr = cfg.addr
        extras = []
        if flow_steer:
            extras.append(f"-c {cfg.remote_addr}")

    if verify:
        extras.append("-v 7")
    if fail_on_linear:
        extras.append("-L")
    if rx_page_size != RX_PAGE_SIZE_DEFAULT:
        extras.append(f"-b {rx_page_size}")

    parts = [cfg.bin_local, "-l", f"-f {ifname}", f"-s {addr}",
             f"-p {port}", *extras]
    return " ".join(parts)


def ncdevmem_tx(cfg, port, chunk_size=0):
    """Build the ncdevmem TX send command."""
    if hasattr(cfg, 'netns'):
        ifname = cfg.nk_guest_ifname
        addr = cfg.remote_addr_v['6']
        extras = ["-t 0", "-q 1", "-n"]
    else:
        ifname = cfg.ifname
        addr = cfg.remote_addr
        extras = []

    if chunk_size:
        extras.append(f"-z {chunk_size}")

    parts = [cfg.bin_local, f"-f {ifname}", f"-s {addr}",
             f"-p {port}", *extras]
    return " ".join(parts)


def socat_send(cfg, port, buf_size=0):
    """Socat command for sending to the devmem listener.

    When buf_size > 0, force one TCP segment per write of exactly that size by
    setting socat's buffer (-b) and disabling Nagle (TCP_NODELAY).
    """
    proto = f"TCP{cfg.addr_ipver}"

    if hasattr(cfg, 'netns'):
        addr = f"[{cfg.nk_guest_ipv6}]"
    else:
        addr = cfg.baddr

    suffix = f",bind={cfg.remote_baddr}:{port},reuseaddr"

    buf = ""
    if buf_size:
        buf = f"-b {buf_size}"
        suffix += ",nodelay"

    return f"socat {buf} -u - {proto}:{addr}:{port}{suffix}"


def socat_listen(cfg, port):
    """Socat listen command for TX tests."""
    return f"socat -U - TCP{cfg.addr_ipver}-LISTEN:{port},reuseaddr"


def setup_test(cfg, bin_local):
    """Stash the local ncdevmem path on cfg and deploy it to the remote."""
    cfg.bin_local = bin_local
    cfg.bin_remote = cfg.remote.deploy(cfg.bin_local)


def run_rx(cfg):
    """Run the devmem RX test."""
    require_devmem(cfg)
    configure_nic(cfg)
    port = rand_port()
    socat = socat_send(cfg, port)
    data_pipe = (f"yes $(echo -e \x01\x02\x03\x04\x05\x06) | head -c 1K"
                 f" | {socat}")
    netns = getattr(cfg, "netns", None)

    listen_cmd = ncdevmem_rx(cfg, port, flow_steer=not hasattr(cfg, 'netns'))
    with bkg(listen_cmd, exit_wait=True, ns=netns) as ncdevmem:
        wait_port_listen(port, proto="tcp", ns=netns)
        cmd(data_pipe, host=cfg.remote, shell=True)
    ksft_eq(ncdevmem.ret, 0)


def run_tx(cfg):
    """Run the devmem TX test."""
    require_devmem(cfg)
    configure_nic(cfg)
    netns = getattr(cfg, "netns", None)
    port = rand_port()
    tx_cmd = ncdevmem_tx(cfg, port)
    listen_cmd = socat_listen(cfg, port)

    with bkg(listen_cmd, host=cfg.remote, exit_wait=True) as socat:
        wait_port_listen(port, host=cfg.remote)
        cmd(f"bash -c 'echo -e \"hello\\nworld\" | {tx_cmd}'", ns=netns, shell=True)
    ksft_eq(socat.stdout.strip(), "hello\nworld")


def run_tx_chunks(cfg):
    """Run the devmem TX chunking test."""
    require_devmem(cfg)
    configure_nic(cfg)
    netns = getattr(cfg, "netns", None)
    port = rand_port()
    tx_cmd = ncdevmem_tx(cfg, port, chunk_size=3)
    listen_cmd = socat_listen(cfg, port)

    with bkg(listen_cmd, host=cfg.remote, exit_wait=True) as socat:
        wait_port_listen(port, host=cfg.remote)
        cmd(f"bash -c 'echo -e \"hello\\nworld\" | {tx_cmd}'", ns=netns, shell=True)
    ksft_eq(socat.stdout.strip(), "hello\nworld")


def run_rx_large_niov(cfg):
    """Run the devmem RX test with a large niov (rx-page-size > PAGE_SIZE).

    Sweep payload sizes that straddle the niov boundary: below, equal to,
    and above rx_page_size, to exercise sub-niov, exact-niov, and multi-niov
    RX paths.
    """
    require_devmem(cfg, rx_page_size=RX_PAGE_SIZE_16K)
    _reserve_hugepages()
    configure_nic(cfg)
    netns = getattr(cfg, "netns", None)

    for size in [1024, 4096, 8192, 16384, 32768, 65536]:
        port = rand_port()
        socat = socat_send(cfg, port)
        listen_cmd = ncdevmem_rx(cfg, port,
                                 flow_steer=not netns,
                                 rx_page_size=RX_PAGE_SIZE_16K)
        data_pipe = (f"yes $(echo -e \x01\x02\x03\x04\x05\x06) | "
                     f"head -c {size} | {socat}")
        with bkg(listen_cmd, exit_wait=True, ns=netns) as ncdevmem:
            wait_port_listen(port, proto="tcp", ns=netns)
            cmd(data_pipe, host=cfg.remote, shell=True)
        ksft_eq(ncdevmem.ret, 0,
                f"large-niov failed for payload size {size}")


def run_rx_hds(cfg):
    """Run the HDS test by running devmem RX across a segment size sweep."""
    require_devmem(cfg)
    configure_nic(cfg)
    netns = getattr(cfg, "netns", None)

    for size in [1, 8, 16, 32, 64, 128, 256, 512, 1024, 2048, 4096, 8192]:
        port = rand_port()

        listen_cmd = ncdevmem_rx(cfg, port, verify=False,
                                 fail_on_linear=True)
        socat = socat_send(cfg, port, buf_size=size)

        with bkg(listen_cmd, exit_wait=True, ns=netns) as ncdevmem:
            wait_port_listen(port, proto="tcp", ns=netns)
            cmd(f"dd if=/dev/zero bs={size} count=1 2>/dev/null | "
                f"{socat}", host=cfg.remote, shell=True)
        ksft_eq(ncdevmem.ret, 0, f"HDS failed for payload size {size}")


MSG_ZEROCOPY = 0x4000000
SO_ZEROCOPY = 60
SCM_DEVMEM_DMABUF = 79
SOL_TLS = 282
TLS_RX = 2
TLS_1_2_VERSION = 0x0303
TLS_CIPHER_AES_GCM_128 = 51
TCP_REPAIR = 19
TCP_REPAIR_ON = 1
TCP_REPAIR_OFF_NO_WP = -1
TCP_ULP = 31
TCP_MD5SIG_EXT = 32
TCP_AO_ADD_KEY = 38
UDMABUF_FLAGS_CLOEXEC = 0x01
UDMABUF_CREATE = 0x40187542
NUM_DEVMEM_PAGES = 16000


class _Udmabuf:
    """Small udmabuf wrapper for Python socket protocol tests."""

    def __init__(self, size=None):
        if size is None:
            size = os.sysconf("SC_PAGE_SIZE") * NUM_DEVMEM_PAGES
        self.size = size
        self.dmabuf_fd = -1
        self.devfd = -1
        self.memfd = -1
        try:
            self.memfd = os.memfd_create("devmem-test", os.MFD_ALLOW_SEALING)
            os.ftruncate(self.memfd, size)
            fcntl.fcntl(self.memfd, fcntl.F_ADD_SEALS, fcntl.F_SEAL_SHRINK)
            try:
                self.devfd = os.open("/dev/udmabuf", os.O_RDONLY)
            except OSError as e:
                if e.errno in (errno.ENOENT, errno.ENODEV, errno.EACCES):
                    raise KsftSkipEx(f"/dev/udmabuf unavailable: {e}") from e
                raise
            req = bytearray(struct.pack("IIQQ", self.memfd,
                                        UDMABUF_FLAGS_CLOEXEC, 0, size))
            self.dmabuf_fd = fcntl.ioctl(self.devfd, UDMABUF_CREATE, req)
        except BaseException:
            self.close()
            raise

    def close(self):
        """Close file descriptors."""
        for attr in ("dmabuf_fd", "devfd", "memfd"):
            fd = getattr(self, attr, -1)
            if fd >= 0:
                os.close(fd)
                setattr(self, attr, -1)


def _restore_hds(ethnl, ifindex, orig_split, has_thresh, orig_thresh):
    req = {'header': {'dev-index': ifindex}, 'tcp-data-split': 'unknown'}
    if has_thresh:
        req['hds-thresh'] = orig_thresh
    ethnl.rings_set(req)
    cur = ethnl.rings_get({'header': {'dev-index': ifindex}})
    if cur.get('tcp-data-split') != orig_split:
        ethnl.rings_set({'header': {'dev-index': ifindex},
                         'tcp-data-split': orig_split})


def _setup_devmem_rx_queue(cfg):
    """Isolate and bind one devmem RX queue; return its queue ID."""
    require_devmem(cfg)
    ethnl = EthtoolFamily()
    channels = ethnl.channels_get({'header': {'dev-index': cfg.ifindex}})
    qcnt = channels.get('rx-count', 0) + channels.get('combined-count', 0)
    if qcnt < 2:
        raise KsftSkipEx("Test requires at least 2 RX queues")

    rxq = qcnt - 1
    ubuf = _Udmabuf()
    defer(ubuf.close)

    rings = ethnl.rings_get({'header': {'dev-index': cfg.ifindex}})
    orig_split = rings.get('tcp-data-split', 'unknown')
    has_thresh = 'hds-thresh' in rings
    orig_thresh = rings.get('hds-thresh', 0)
    req = {'header': {'dev-index': cfg.ifindex}, 'tcp-data-split': 'enabled'}
    if has_thresh:
        req['hds-thresh'] = 0
    ethnl.rings_set(req)
    defer(_restore_hds, ethnl, cfg.ifindex, orig_split, has_thresh,
          orig_thresh)

    ethtool(f"-X {cfg.ifname} equal {rxq}")
    defer(ethtool, f"-X {cfg.ifname} default")

    netdevnl = NetdevFamily()
    netdevnl.bind_rx({
        "ifindex": cfg.ifindex,
        "fd": ubuf.dmabuf_fd,
        "queues": [{"type": "rx", "id": rxq}],
    })
    defer(netdevnl.close)
    return rxq


def _steer_tcp_flow(cfg, port, rxq, src_port):
    proto = f"tcp{cfg.addr_ipver}"
    spec5 = (f"flow-type {proto} src-ip {cfg.remote_addr} dst-ip {cfg.addr} "
             f"src-port {src_port} dst-port {port} queue {rxq}")
    spec3 = (f"flow-type {proto} dst-ip {cfg.addr} dst-port {port} "
             f"queue {rxq}")
    try:
        out = ethtool(f"-N {cfg.ifname} {spec5}").stdout
    except CmdExitFailure:
        out = ethtool(f"-N {cfg.ifname} {spec3}").stdout
    rule_id = int(re.search(r"ID (\d+)", out).group(1))
    defer(ethtool, f"-N {cfg.ifname} delete {rule_id}")
    return rule_id


def _remote_py(cfg, script, bg=False, fail=True):
    cfg.require_cmd("python3", local=False, remote=True)
    b64 = base64.b64encode(script.encode("utf-8")).decode("ascii")
    py_cmd = f"python3 -c 'import base64; exec(base64.b64decode(\"{b64}\"))'"
    if bg:
        return bkg(py_cmd, host=cfg.remote, exit_wait=True)
    return cmd(py_cmd, host=cfg.remote, fail=fail)


def _listen_tcp(cfg, port):
    af = socket.AF_INET6 if cfg.addr_ipver == "6" else socket.AF_INET
    srv = socket.socket(af, socket.SOCK_STREAM)
    defer(srv.close)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.settimeout(5.0)
    srv.bind((cfg.addr, port))
    srv.listen(1)
    return srv, af


def _tcp_inq(sock):
    buf = fcntl.ioctl(sock.fileno(), termios.FIONREAD, b"\x00\x00\x00\x00")
    return struct.unpack("i", buf)[0]


def run_rx_tls(cfg):
    """Verify kTLS RX rejects queued unreadable devmem skbs with EFAULT."""
    rxq = _setup_devmem_rx_queue(cfg)
    port = rand_port()
    srv, af = _listen_tcp(cfg, port)

    sender_script = f"""
import socket
s = socket.socket({int(af)}, socket.SOCK_STREAM)
s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
s.bind(("{cfg.remote_addr}", 0))
s.connect(("{cfg.addr}", {port}))
s.sendall(b"\\x17\\x03\\x03\\x00\\x20" + (b"\\x05" * 8))
s.recv(1)
s.sendall(b"\\x11" * 24)
try:
    s.recv(1)
except OSError:
    pass
s.close()
"""
    with _remote_py(cfg, sender_script, bg=True):
        conn, peer = srv.accept()
        defer(conn.close)
        conn.settimeout(5.0)

        ksft_busy_wait(lambda: _tcp_inq(conn) >= 13, deadline=5,
                       comment="Timed out waiting for TLS header")
        ksft_eq(len(conn.recv(13, socket.MSG_PEEK)), 13)

        _steer_tcp_flow(cfg, port, rxq, peer[1])
        conn.sendall(b"G")

        ksft_busy_wait(lambda: _tcp_inq(conn) >= 37, deadline=5,
                       comment="Timed out waiting for devmem TLS payload")
        ksft_eq(_tcp_inq(conn), 37)

        try:
            conn.setsockopt(socket.IPPROTO_TCP, TCP_ULP, b"tls\x00")
        except OSError as e:
            if e.errno in (errno.ENOENT, errno.EOPNOTSUPP):
                raise KsftSkipEx("TLS ULP is not available") from e
            raise

        crypto_info = struct.pack("=HH8s16s4s8s",
                                  TLS_1_2_VERSION,
                                  TLS_CIPHER_AES_GCM_128,
                                  b"\x01" * 8,
                                  b"\x02" * 16,
                                  b"\x03" * 4,
                                  b"\x04" * 8)
        try:
            conn.setsockopt(SOL_TLS, TLS_RX, crypto_info)
        except OSError as e:
            if e.errno in (errno.ENOENT, errno.EOPNOTSUPP):
                raise KsftSkipEx("TLS_CIPHER_AES_GCM_128 unavailable") from e
            raise

        with ksft_raises(OSError) as cm:
            conn.recv(64)
        ksft_eq(cm.exception.errno, errno.EFAULT)
        ksft_eq(conn.getsockopt(socket.SOL_SOCKET, socket.SO_ERROR), 0)
        conn.close()


def _read_netstat_tcpext(field):
    with open("/proc/net/netstat", encoding="utf-8") as f:
        lines = f.read().splitlines()
    for i in range(0, len(lines) - 1, 2):
        if (lines[i].startswith("TcpExt:") and
                lines[i + 1].startswith("TcpExt:")):
            keys = lines[i].split()[1:]
            vals = [int(x) for x in lines[i + 1].split()[1:]]
            return dict(zip(keys, vals)).get(field, 0)
    return 0


def _pack_sockaddr_storage(af, ip_str):
    if af == socket.AF_INET6:
        raw = struct.pack("=HHI16sI", socket.AF_INET6, 0, 0,
                          socket.inet_pton(socket.AF_INET6, ip_str), 0)
    else:
        raw = struct.pack("=HH4s", socket.AF_INET, 0,
                          socket.inet_pton(socket.AF_INET, ip_str))
    return raw.ljust(128, b"\x00")


def _pack_md5sig(af, peer_ip, key):
    ss = _pack_sockaddr_storage(af, peer_ip)
    return struct.pack("=128sBBHi80s", ss, 0, 0, len(key), 0,
                       key.ljust(80, b"\x00"))


class _TcpAoAdd(ctypes.Structure):
    _fields_ = [
        ("addr", ctypes.c_ubyte * 128),
        ("alg_name", ctypes.c_char * 64),
        ("ifindex", ctypes.c_int32),
        ("set_current", ctypes.c_uint32, 1),
        ("set_rnext", ctypes.c_uint32, 1),
        ("reserved", ctypes.c_uint32, 30),
        ("reserved2", ctypes.c_uint16),
        ("prefix", ctypes.c_uint8),
        ("sndid", ctypes.c_uint8),
        ("rcvid", ctypes.c_uint8),
        ("maclen", ctypes.c_uint8),
        ("keyflags", ctypes.c_uint8),
        ("keylen", ctypes.c_uint8),
        ("key", ctypes.c_ubyte * 80),
    ]


def _pack_tcp_ao_add(af, peer_ip, key, sndid=100, rcvid=100):
    ss = _pack_sockaddr_storage(af, peer_ip)
    ao = _TcpAoAdd()
    ctypes.memmove(ao.addr, ss, 128)
    ao.alg_name = b"hmac(sha1)"
    ao.set_current = 1
    ao.set_rnext = 1
    ao.prefix = 128 if af == socket.AF_INET6 else 32
    ao.sndid = sndid
    ao.rcvid = rcvid
    ao.maclen = 12
    ao.keylen = len(key)
    ctypes.memmove(ao.key, key, len(key))
    return bytes(ao)


class _Iovec(ctypes.Structure):
    _fields_ = [("iov_base", ctypes.c_void_p), ("iov_len", ctypes.c_size_t)]


class _Msghdr(ctypes.Structure):
    _fields_ = [
        ("msg_name", ctypes.c_void_p),
        ("msg_namelen", ctypes.c_uint32),
        ("msg_iov", ctypes.POINTER(_Iovec)),
        ("msg_iovlen", ctypes.c_size_t),
        ("msg_control", ctypes.c_void_p),
        ("msg_controllen", ctypes.c_size_t),
        ("msg_flags", ctypes.c_int),
    ]


def _sendmsg_devmem_tx(sock, tx_dmabuf_id, length):
    libc = ctypes.CDLL(None, use_errno=True)
    libc.sendmsg.argtypes = [ctypes.c_int, ctypes.POINTER(_Msghdr),
                             ctypes.c_int]
    libc.sendmsg.restype = ctypes.c_ssize_t

    iov = _Iovec(0, length)
    cmsg_len = ctypes.sizeof(ctypes.c_size_t) + 8 + 4
    cmsg_space = (cmsg_len + 7) & ~7
    ctrl = (ctypes.c_char * cmsg_space)()
    struct.pack_into("NiiI", ctrl, 0, cmsg_len, socket.SOL_SOCKET,
                     SCM_DEVMEM_DMABUF, tx_dmabuf_id)

    msg = _Msghdr()
    msg.msg_iov = ctypes.pointer(iov)
    msg.msg_iovlen = 1
    msg.msg_control = ctypes.cast(ctrl, ctypes.c_void_p)
    msg.msg_controllen = cmsg_space

    ret = libc.sendmsg(sock.fileno(), ctypes.byref(msg), MSG_ZEROCOPY)
    if ret < 0:
        err = ctypes.get_errno()
        raise OSError(err, os.strerror(err))
    return ret


def run_tcp_auth(cfg, mode):
    """Verify TCP-MD5 or TCP-AO rejects unreadable devmem RX and TX skbs."""
    require_devmem(cfg)
    af = socket.AF_INET6 if cfg.addr_ipver == "6" else socket.AF_INET
    key = b"devmem-auth-secret"

    srv = socket.socket(af, socket.SOCK_STREAM)
    defer(srv.close)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    try:
        if mode == "md5":
            opt = _pack_md5sig(af, cfg.remote_addr, key)
            remote_opt = _pack_md5sig(af, cfg.addr, key)
            opt_num = TCP_MD5SIG_EXT
        else:
            opt = _pack_tcp_ao_add(af, cfg.remote_addr, key)
            remote_opt = _pack_tcp_ao_add(af, cfg.addr, key)
            opt_num = TCP_AO_ADD_KEY
        srv.setsockopt(socket.IPPROTO_TCP, opt_num, opt)
    except OSError as e:
        if e.errno in (errno.ENOPROTOOPT, errno.EOPNOTSUPP, errno.ENOENT):
            raise KsftSkipEx(f"{mode} unsupported on local kernel") from e
        raise

    opt_hex = remote_opt.hex()
    probe_script = (
        f"import socket\n"
        f"with socket.socket({int(af)}, socket.SOCK_STREAM) as s:\n"
        f"    s.setsockopt(socket.IPPROTO_TCP, {opt_num}, "
        f"bytes.fromhex('{opt_hex}'))\n"
    )
    if _remote_py(cfg, probe_script, fail=False).ret != 0:
        raise KsftSkipEx(f"{mode} unsupported on remote kernel")

    rxq = _setup_devmem_rx_queue(cfg)
    tx_ubuf = _Udmabuf(64 * 1024)
    defer(tx_ubuf.close)
    tx_nl = NetdevFamily()
    defer(tx_nl.close)
    tx_rsp = tx_nl.bind_tx({"ifindex": cfg.ifindex, "fd": tx_ubuf.dmabuf_fd})
    tx_dmabuf_id = tx_rsp["id"]

    port = rand_port()
    srv.settimeout(5.0)
    srv.bind((cfg.addr, port))
    srv.listen(1)

    stat_name = "TCPMD5Failure" if mode == "md5" else "TCPAOBad"
    bad_before = _read_netstat_tcpext(stat_name)
    ao_good_before = _read_netstat_tcpext("TCPAOGood")
    sender_script = f"""
import socket, struct, time
s = socket.socket({int(af)}, socket.SOCK_STREAM)
s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
s.setsockopt(socket.IPPROTO_TCP, {opt_num}, bytes.fromhex("{opt_hex}"))
s.bind(("{cfg.remote_addr}", 0))
s.connect(("{cfg.addr}", {port}))
s.recv(1)
s.sendall(b"authenticated-payload")
time.sleep(0.15)
s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
s.close()
"""
    with _remote_py(cfg, sender_script, bg=True):
        conn, peer = srv.accept()
        defer(conn.close)
        _steer_tcp_flow(cfg, port, rxq, peer[1])
        conn.setsockopt(socket.SOL_SOCKET, SO_ZEROCOPY, 1)

        with ksft_raises(OSError) as cm:
            _sendmsg_devmem_tx(conn, tx_dmabuf_id, 64)
        ksft_eq(cm.exception.errno, errno.EOPNOTSUPP)

        conn.sendall(b"G")
        ksft_busy_wait(
            lambda: _read_netstat_tcpext(stat_name) > bad_before,
            deadline=5,
            comment=f"Timed out waiting for {stat_name}")
        if mode == "ao":
            ksft_ge(_read_netstat_tcpext("TCPAOGood") - ao_good_before, 1)

        conn.setblocking(False)
        with ksft_raises(BlockingIOError):
            conn.recv(64)

        conn.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER,
                        struct.pack("ii", 1, 0))
        conn.close()

    cork_port = rand_port()
    with bkg(socat_listen(cfg, cork_port), host=cfg.remote):
        wait_port_listen(cork_port, host=cfg.remote)
        conn = socket.socket(af, socket.SOCK_STREAM)
        defer(conn.close)
        conn.settimeout(5.0)
        conn.bind((cfg.addr, 0))
        conn.connect((cfg.remote_addr, cork_port))
        conn.setsockopt(socket.SOL_SOCKET, SO_ZEROCOPY, 1)
        conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_CORK, 1)
        ksft_eq(_sendmsg_devmem_tx(conn, tx_dmabuf_id, 64), 64)
        if opt_num == TCP_AO_ADD_KEY:
            with ksft_raises(OSError) as cm:
                conn.setsockopt(socket.IPPROTO_TCP, opt_num, opt)
            ksft_eq(cm.exception.errno, errno.EISCONN)
            conn.setsockopt(socket.IPPROTO_TCP, TCP_REPAIR, TCP_REPAIR_ON)
            try:
                with ksft_raises(OSError) as cm:
                    conn.setsockopt(socket.IPPROTO_TCP, opt_num, opt)
                ksft_eq(cm.exception.errno, errno.EOPNOTSUPP)
            finally:
                conn.setsockopt(socket.IPPROTO_TCP, TCP_REPAIR,
                                TCP_REPAIR_OFF_NO_WP)
        else:
            with ksft_raises(OSError) as cm:
                conn.setsockopt(socket.IPPROTO_TCP, opt_num, opt)
            ksft_eq(cm.exception.errno, errno.EOPNOTSUPP)
        conn.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER,
                        struct.pack("ii", 1, 0))
        conn.close()
