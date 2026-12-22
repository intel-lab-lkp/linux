#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Host-wide TCP socket dumps: SOCK_DIAG_BY_FAMILY_ALL_NETNS."""

import contextlib
import ctypes
import errno
import os
import platform
import resource
import socket
import struct
import time
import traceback

from lib.py import ksft_run, ksft_exit, ksft_eq, ksft_true, ksft_pr
from lib.py import ksft_variants, KsftNamedVariant, KsftSkipEx
from lib.py import NetNSEnter, ctl_file_write, defer, ip

NETLINK_SOCK_DIAG = 4
LOCAL, GLOBAL = 20, 22          # SOCK_DIAG_BY_FAMILY{,_ALL_NETNS}
A_INFO, A_MD5, A_ULP, A_COOKIE = 2, 18, 19, 23
REQ_BYTECODE, REQ_PROTOCOL = 1, 3
NLMSG_ERROR, NLMSG_DONE = 2, 3
NLM_F_DUMP_INTR = 0x10
DUMP = 0x301                    # NLM_F_REQUEST | NLM_F_DUMP
TCP_MD5SIG = 14
ESTABLISHED, SYN_RECV, TIME_WAIT, LISTEN = 1, 3, 6, 10
CLONE_NEWUSER = 0x10000000
CLONE_NEWNET = 0x40000000

SYSCTL = "/proc/sys/net/core/sock_diag_all_netns"
CHILD_EHASH = "/proc/sys/net/ipv4/tcp_child_ehash_entries"
STRESS = bool(os.environ.get("INET_DIAG_ALL_NETNS_STRESS"))
RDS_TCP_PORT = 16385            # rds_tcp listens here in every netns
LIBC = ctypes.CDLL(None, use_errno=True)
V4, V6 = socket.AF_INET, socket.AF_INET6

# Two numbers that are not the same on every architecture.
MACHINE = platform.machine()
SO_NETNS_COOKIE = next((v for k, v in (("parisc", 0x4045), ("sparc", 0x50))
                        if MACHINE.startswith(k)), 71)
SYS_LISTNS = next((v for k, v in (("alpha", 580), ("mips", None))
                   if MACHINE.startswith(k)), 470)


class Dump:
    """One dump request, read one datagram at a time."""

    seq = 0

    def __init__(self, sk, command=GLOBAL, family=V4, protocol=6, flags=DUMP,
                 attrs=b"", states=0xffffffff, port=0):
        Dump.seq += 1
        self.sk, self.command, self.seq = sk, command, Dump.seq
        self.rows, self.datagrams, self.done = [], 0, False
        req = struct.pack("=BBBBI", family, protocol, 1 << (A_INFO - 1), 0,
                          states)
        req += struct.pack("!HH", port, 0) + bytes(36) + b"\xff" * 8
        sk.send(struct.pack("=IHHII", 16 + len(req) + len(attrs), command,
                            flags, self.seq, 0) + req + attrs)

    def step(self):
        """Read one datagram. Returns True once NLMSG_DONE was seen."""
        data, _, flags, _ = self.sk.recvmsg(1 << 20)
        if flags & socket.MSG_TRUNC:
            raise RuntimeError("truncated datagram")
        self.datagrams += 1
        pos = 0
        while pos < len(data):
            size, kind, nlflags, seq, _ = struct.unpack_from("=IHHII", data,
                                                             pos)
            body = data[pos + 16:pos + size]
            pos += (size + 3) & ~3
            if seq != self.seq:
                raise RuntimeError("wrong sequence number")
            if nlflags & NLM_F_DUMP_INTR:
                raise RuntimeError("dump interrupted")
            if kind == NLMSG_ERROR:
                err = struct.unpack_from("=i", body)[0]
                if err:
                    raise OSError(-err, os.strerror(-err))
            elif kind == NLMSG_DONE:
                err = struct.unpack_from("=i", body)[0]
                if err < 0:
                    raise OSError(-err, os.strerror(-err))
                self.done = True
            else:
                self.rows.append(self.decode_row(self.command, kind, body))
        return self.done

    @staticmethod
    def decode_row(command, kind, body):
        if kind != command:
            raise RuntimeError(f"unexpected message type {kind}")
        attrs, pos = {}, 72
        if len(body) < pos:
            raise ValueError("short record")
        while pos < len(body):
            if len(body) - pos < 4:
                raise ValueError("short attribute")
            size, attr = struct.unpack_from("=HH", body, pos)
            attr &= 0x3fff
            if size < 4 or pos + size > len(body):
                raise ValueError("invalid attribute length")
            if attr == A_COOKIE and attr in attrs:
                raise ValueError("duplicate cookie")
            attrs[attr] = body[pos + 4:pos + size]
            pos += (size + 3) & ~3
        cookie = attrs.get(A_COOKIE)
        if (cookie is not None) != (command == GLOBAL):
            raise ValueError("netns cookie present in the wrong mode")
        if cookie is not None:
            if len(cookie) != 8:
                raise ValueError("invalid cookie length")
            cookie = struct.unpack("=Q", cookie)[0]
        return cookie, body, attrs

    def finish(self):
        end = time.monotonic() + 30
        while not self.step():
            if time.monotonic() > end:
                raise RuntimeError("dump did not complete in 30 seconds")
        return self.rows


def diag_socket():
    sk = socket.socket(socket.AF_NETLINK, socket.SOCK_RAW, NETLINK_SOCK_DIAG)
    sk.settimeout(10)
    sk.bind((0, 0))
    return sk


def dump(**kwargs):
    with diag_socket() as sk:
        return Dump(sk, **kwargs).finish()


def dump_errno(sk=None, **kwargs):
    try:
        if sk:
            Dump(sk, **kwargs).finish()
        else:
            dump(**kwargs)
    except OSError as e:
        return e.errno
    return 0


def identity(row):
    """Family, state and socket ID; TCP_INFO and timers are racy."""
    return row[1][:2] + row[1][4:52]


def by_cookie(rows):
    out = {}
    for row in rows:
        out.setdefault(row[0], []).append(identity(row))
    return out


def stalled_dump(sk, **kwargs):
    """Start a dump the reader does not drain; it must still be unfinished."""
    sk.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
    req = Dump(sk, **kwargs)
    data = sk.recv(1 << 20, socket.MSG_PEEK)
    pos = 0
    while pos < len(data):
        size, kind = struct.unpack_from("=IH", data, pos)
        if kind in (NLMSG_ERROR, NLMSG_DONE):
            raise RuntimeError("dump finished before it could stall")
        pos += (size + 3) & ~3
    return req


class Namespace:
    """A netns with TCP sockets and a veth peer that shows when it is gone."""

    count = 0

    def __init__(self, private=False, conns=3, families=(V4, V6)):
        Namespace.count += 1
        self.name = f"idan-{os.getpid()}-{Namespace.count}"
        self.link = f"idan{Namespace.count}"
        self.socks, self.alive = [], False
        with open(CHILD_EHASH, encoding="ascii") as f:
            saved = f.read()
        try:
            with open(CHILD_EHASH, "w", encoding="ascii") as f:
                f.write("4096" if private else "0")
            ip(f"netns add {self.name}")
        finally:
            with open(CHILD_EHASH, "w", encoding="ascii") as f:
                f.write(saved)
        self.alive = True
        defer(self.delete)
        ip(f"link add {self.link} type veth peer name peer netns {self.name}")
        ip("link set lo up", ns=self.name)
        with NetNSEnter(self.name):
            with open("/proc/sys/net/ipv4/tcp_ehash_entries",
                      encoding="ascii") as f:
                if (int(f.read()) > 0) != private:
                    raise KsftSkipEx("could not select the ehash mode")
            for family in families:
                listener = self.listen(family)
                for _ in range(conns):
                    self.connect(listener)
                bound = socket.socket(family, socket.SOCK_STREAM)
                bound.bind(("127.0.0.1" if family == V4 else "::1", 0))
                self.socks.append(bound)
            self.cookie = struct.unpack("=Q", self.socks[0].getsockopt(
                socket.SOL_SOCKET, SO_NETNS_COOKIE, 8))[0]

    def listen(self, family, address=None):
        listener = socket.socket(family, socket.SOCK_STREAM)
        if family == V6:
            listener.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_V6ONLY, 1)
        listener.bind((address or ("127.0.0.1" if family == V4 else "::1"), 0))
        listener.listen(128)
        self.socks.append(listener)
        return listener

    def connect(self, listener):
        client = socket.socket(listener.family, socket.SOCK_STREAM)
        client.connect(listener.getsockname())
        server, _ = listener.accept()
        self.socks += [client, server]
        return client, server

    def local(self, family):
        """What a dump from inside the namespace reports."""
        with NetNSEnter(self.name):
            return {identity(r) for r in dump(command=LOCAL, family=family)}

    def close_sockets(self):
        # Reset rather than FIN, so no TIME_WAIT socket is left behind.
        for sk in self.socks:
            sk.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER,
                          struct.pack("=ii", 1, 0))
            sk.close()
        self.socks = []

    def unlink(self):
        """Drop the name; sockets held by this process keep the netns alive."""
        if self.alive:
            ip(f"netns del {self.name}")
            self.alive = False

    def delete(self):
        self.close_sockets()
        self.unlink()

    def gone(self):
        return not os.path.exists(f"/sys/class/net/{self.link}")

    def wait_gone(self, comment):
        end = time.monotonic() + 10
        while not self.gone() and time.monotonic() < end:
            time.sleep(0.01)
        ksft_true(self.gone(), comment)


def enable():
    if os.path.exists(SYSCTL):
        ctl_file_write(SYSCTL, "1")


def in_child(func):
    """Run func() in a forked child and return its integer result."""
    rfd, wfd = os.pipe()
    pid = os.fork()
    if pid == 0:
        try:
            os.write(wfd, struct.pack("=i", func()))
        except BaseException:
            traceback.print_exc()
        finally:
            os._exit(0)
    os.close(wfd)
    data = os.read(rfd, 4)
    os.close(rfd)
    os.waitpid(pid, 0)
    if len(data) != 4:
        raise RuntimeError("child failed")
    return struct.unpack("=i", data)[0]


def drop_privileges():
    os.setgroups([])
    os.setgid(65534)
    os.setuid(65534)


def enter_userns():
    uid, gid = os.getuid(), os.getgid()
    if LIBC.unshare(CLONE_NEWUSER):
        raise OSError(ctypes.get_errno(), "unshare")
    for path, text in (("setgroups", "deny"), ("uid_map", f"0 {uid} 1"),
                       ("gid_map", f"0 {gid} 1")):
        with open(f"/proc/self/{path}", "w", encoding="ascii") as f:
            f.write(text)


def test_sysctl():
    """Exercise admission with and without the optional host switch."""
    if not os.path.exists(SYSCTL):
        ksft_eq(dump_errno(states=0), 0, "capability-only admission without sysctl")
        return
    with open(SYSCTL, encoding="ascii") as f:
        ksft_eq(f.read().strip(), "0", "default")
    ksft_eq(dump_errno(), errno.EACCES, "disabled")
    enable()
    try:
        with open(SYSCTL, "w", encoding="ascii") as f:
            f.write("2")
    except OSError as e:
        ksft_eq(e.errno, errno.EINVAL, "out of range")
    else:
        ksft_true(False, "out-of-range value accepted")
    ksft_eq(dump(states=0), [], "no states requested")

    ns = Namespace(conns=150, families=(V4,))
    with diag_socket() as sk:
        req = stalled_dump(sk)
        with open(SYSCTL, "w", encoding="ascii") as f:
            f.write("0")
        ksft_eq(dump_errno(), errno.EACCES, "new dump after disable")

        def reader():
            drop_privileges()
            req.finish()
            return len(req.rows)
        ksft_true(in_child(reader) >= len(ns.local(V4)),
                  "admitted dump completes after disable and setuid")
    with open(SYSCTL, "w", encoding="ascii") as f:
        f.write("1")


def cookie_attr(payload):
    return struct.pack("=HH", 4 + len(payload), A_COOKIE) + payload + bytes(-len(payload) % 4)


wide_cookie = 0x123456789abcdef0
valid_attr = cookie_attr(struct.pack("=Q", wide_cookie))


@ksft_variants([
    KsftNamedVariant("positive-wide", "upper cookie bits survive", valid_attr, wide_cookie),
    KsftNamedVariant("negative-missing", "global cookie required", b"", ValueError),
    KsftNamedVariant("corner-duplicate", "cookie must be unique", valid_attr * 2, ValueError),
    KsftNamedVariant("boundary-short", "seven cookie bytes", cookie_attr(bytes(7)), ValueError),
    KsftNamedVariant("boundary-long", "nine cookie bytes", cookie_attr(bytes(9)), ValueError),
])
def test_decoder(description, attrs, expected):
    try:
        got = Dump.decode_row(GLOBAL, GLOBAL, bytes(72) + attrs)[0]
    except ValueError:
        got = ValueError
    ksft_eq(got, expected, description)


def request_cases():
    """Malformed and unsupported requests are refused."""
    dev_cond = struct.pack("=HHBBHI", 12, REQ_BYTECODE, 9, 8, 12, 1)
    cases = [
        {"description": "IPv6 TCP dump", "expected": 0, "request": {"family": V6}},
        {"description": "plain TCP dump", "expected": 0, "request": {}},
        {"description": "not a dump", "expected": errno.EOPNOTSUPP,
         "request": {"flags": 1}},
        {"description": "AF_UNIX", "expected": errno.EAFNOSUPPORT,
         "request": {"family": socket.AF_UNIX}},
        {"description": "UDP", "expected": errno.EPROTONOSUPPORT,
         "request": {"protocol": 17}},
        {"description": "UDP by protocol attribute",
         "expected": errno.EPROTONOSUPPORT,
         "request": {"attrs": struct.pack("=HHI", 8, REQ_PROTOCOL, 17)}},
        {"description": "malformed bytecode", "expected": errno.EINVAL,
         "request": {"attrs": struct.pack("=HHI", 8, REQ_BYTECODE,
                                          0xffffffff)}},
        {"description": "device condition", "expected": errno.EINVAL,
         "request": {"attrs": dev_cond}},
        {"description": "device condition, local dump", "expected": 0,
         "request": {"attrs": dev_cond, "command": LOCAL}},
    ]
    return [KsftNamedVariant(c["description"].lower().replace(" ", "_"), c) for c in cases]


@ksft_variants([
    KsftNamedVariant("protocol", {"protocol": 17}, errno.EPROTONOSUPPORT,
                     "Host-wide dumps require TCP"),
    KsftNamedVariant("device", {"attrs": struct.pack("=HHBBHI", 12, REQ_BYTECODE,
                                                     9, 8, 12, 1)},
                     errno.EINVAL, "Device filters are namespace-local"),
])
def test_extack(request, expected, message):
    """Check the extended ACK delivered to the requesting socket."""
    enable()
    sol_netlink, cap_ack, ext_ack = 270, 10, 11
    with diag_socket() as sk:
        sk.setsockopt(sol_netlink, cap_ack, 1)
        sk.setsockopt(sol_netlink, ext_ack, 1)
        req = Dump(sk, **request)
        data = sk.recv(4096)
    length, kind, flags, seq, _, error = struct.unpack_from("=IHHIIi", data)
    ksft_eq((kind, seq, error), (NLMSG_ERROR, req.seq, -expected), message)
    # Capped ACKs have a struct nlmsgerr followed immediately by TLVs.
    ksft_eq(flags & 0x300, 0x300, "NLM_F_CAPPED and NLM_F_ACK_TLVS")
    attrs = {}
    pos = 36
    while pos < length:
        size, attr = struct.unpack_from("=HH", data, pos)
        if size < 4 or pos + size > length:
            raise ValueError("invalid extended ACK attribute")
        attrs[attr] = data[pos + 4:pos + size]
        pos += (size + 3) & ~3
    ksft_eq(attrs.get(1), message.encode() + bytes(1), "NLMSGERR_ATTR_MSG")


@ksft_variants(request_cases())
def test_requests(case):
    enable()
    ksft_eq(dump_errno(**case["request"]), case["expected"], case["description"])


@ksft_variants([
    KsftNamedVariant("dump_errno", "host root, init_net",
                     "dump_errno", 0),
    KsftNamedVariant("negative-netns", "host admin with a child-netns socket",
                     "other_netns", errno.EPERM),
    KsftNamedVariant("negative-userns", "root of a child user namespace",
                     "userns_root", errno.EPERM),
    KsftNamedVariant("corner-opener", "unprivileged opener, privileged sender",
                     "borrowed_socket", errno.EPERM),
    KsftNamedVariant("unprivileged", "unprivileged user",
                     "unprivileged", errno.EPERM),
    KsftNamedVariant("unprivileged_bad_request", "credentials checked before family and flags",
                     "unprivileged_bad_request", errno.EPERM),
    KsftNamedVariant("unprivileged_local", "unprivileged user, local dump",
                     "unprivileged_local", 0),
    KsftNamedVariant("dropped_sender", "privileged opener, unprivileged sender",
                     "dropped_sender", errno.EPERM),
    KsftNamedVariant("sysctl_visible", "host sysctl hidden in child netns",
                     "sysctl_visible", 0),
])
def test_authorization(description, action, expected):
    """Only host CAP_NET_ADMIN on an init_net socket is admitted."""
    ns = Namespace(conns=0)

    def sysctl_visible():
        with NetNSEnter(ns.name):
            return int(os.path.exists(SYSCTL))

    def other_netns():
        with NetNSEnter(ns.name):
            return dump_errno()

    def unprivileged():
        drop_privileges()
        return dump_errno()

    def unprivileged_bad_request():
        drop_privileges()
        return dump_errno(family=socket.AF_UNIX, flags=1)

    def unprivileged_local():
        drop_privileges()
        return dump_errno(command=LOCAL)

    def userns_root():
        enter_userns()
        return dump_errno()

    def borrowed_socket():
        # Opened without privilege, used by root: the opener's creds count.
        ours, theirs = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
        pid = os.fork()
        if pid == 0:
            try:
                drop_privileges()
                with diag_socket() as sk:
                    socket.send_fds(theirs, [b"fd"], [sk.fileno()])
            finally:
                os._exit(0)
        _, fds, _, _ = socket.recv_fds(ours, 8, 1)
        os.waitpid(pid, 0)
        with socket.socket(fileno=fds[0]) as sk:
            sk.settimeout(10)
            return dump_errno(sk)

    def dropped_sender():
        with diag_socket() as sk:
            drop_privileges()
            return dump_errno(sk)

    actions = {
        "other_netns": other_netns,
        "userns_root": userns_root,
        "borrowed_socket": borrowed_socket,
        "dump_errno": dump_errno,
        "unprivileged": unprivileged,
        "unprivileged_local": unprivileged_local,
        "unprivileged_bad_request": unprivileged_bad_request,
        "dropped_sender": dropped_sender,
        "sysctl_visible": sysctl_visible,
    }
    enable()
    ksft_eq(in_child(actions[action]), expected, description)


def test_parity():
    """A global dump equals the union of per-namespace dumps."""
    enable()
    spaces = [Namespace() for _ in range(8)]
    spaces.append(Namespace(conns=150))
    spaces += [Namespace(private=True, conns=40) for _ in range(2)]
    kept = Namespace(private=True)

    with NetNSEnter(spaces[0].name):
        md5 = spaces[0].listen(V4)
        addr = struct.pack("=H", V4) + bytes(2)
        addr += socket.inet_aton("127.0.0.2") + bytes(120)
        key = b"inet-diag-selftest"
        md5.setsockopt(socket.IPPROTO_TCP, TCP_MD5SIG, addr +
                       struct.pack("=BBHi", 0, 0, len(key), 0) +
                       key.ljust(80, b"\0"))
        local = dump(command=LOCAL)
        ksft_true(any(A_MD5 in row[2] for row in local), "MD5 fixture")

    expected = {(f, ns.cookie): ns.local(f)
                for ns in spaces + [kept] for f in (V4, V6)}
    # Only the sockets this process holds keep this namespace alive.
    kept.unlink()

    with diag_socket() as sk:
        for family in (V4, V6):
            req = Dump(sk, family=family)
            got = by_cookie(req.finish())
            ksft_true(req.datagrams > 2, "multipart dump")
            for row in req.rows:
                ksft_eq(row[1][0], family, "family filter")
                ksft_true(A_MD5 not in row[2] and A_ULP not in row[2],
                          "no MD5 keys or ULP data")
                if row[1][1] == ESTABLISHED:
                    ksft_true(A_INFO in row[2], "TCP_INFO")
            for (fam, cookie), want in expected.items():
                if fam != family:
                    continue
                have = got.get(cookie, [])
                ksft_eq(len(have), len(set(have)), "no duplicates")
                ksft_eq(set(have), want, f"netns {cookie} family {family}")

    for _ in range(3):
        rows = dump(states=1 << LISTEN)
        ksft_true(rows and all(r[1][1] == LISTEN for r in rows),
                  "state filter")


def listns_net():
    """IDs of the network namespaces listns() reports to host root."""
    if SYS_LISTNS is None:
        raise KsftSkipEx(f"listns() number not known on {MACHINE}")
    ids, last = [], 0
    while True:
        req = struct.pack("=IIQIIQ", 32, 0, last, CLONE_NEWNET, 0, 0)
        buf = (ctypes.c_uint64 * 256)()
        got = LIBC.syscall(ctypes.c_long(SYS_LISTNS), ctypes.c_char_p(req),
                           buf, ctypes.c_size_t(256), ctypes.c_uint(0))
        if got < 0:
            # ENOENT: nothing after the last ID of a full batch.
            if last and ctypes.get_errno() == errno.ENOENT:
                return ids
            raise OSError(ctypes.get_errno(), "listns")
        ids += list(buf[:got])
        if got < len(buf):
            return ids
        last = ids[-1]


def test_socket_only_netns():
    """listns() skips a netns that only a socket keeps alive; the dump
    reports its sockets."""
    enable()
    ns = Namespace(conns=1)
    try:
        listed = ns.cookie in listns_net()
    except OSError as e:
        if e.errno == errno.ENOSYS:
            raise KsftSkipEx("no listns()") from e
        raise
    ksft_true(listed, "named netns is listed by listns()")
    want = ns.local(V4)
    ns.unlink()
    ksft_true(ns.cookie not in listns_net(),
              "socket-only netns is not listed by listns()")
    got = by_cookie(dump())
    ksft_eq(set(got.get(ns.cookie, [])), want, "socket-only netns is dumped")


def test_kernel_socket():
    """A kernel listener holds no netns reference and is still reported."""
    enable()
    ns = Namespace(conns=0)
    query = {"family": V6, "states": 1 << LISTEN, "port": RDS_TCP_PORT}
    with NetNSEnter(ns.name):
        want = {identity(row) for row in dump(command=LOCAL, **query)}
    if not want:
        raise KsftSkipEx("no kernel TCP listener, needs CONFIG_RDS_TCP")
    got = by_cookie(dump(**query))
    ksft_eq(set(got.get(ns.cookie, [])), want, "kernel listener")
    # Its namespace can go away while a dump is in flight.
    for _ in range(50 if STRESS else 5):
        victim = Namespace(conns=0)
        with diag_socket() as sk:
            req = Dump(sk, **query)
            victim.delete()
            req.finish()


def poll_for(cookie, state, port):
    """Dump until a socket in @state on @port shows up with @cookie."""
    end = time.monotonic() + 5
    while time.monotonic() < end:
        rows = dump(states=1 << state, port=port)
        if any(r[0] == cookie and r[1][1] == state for r in rows):
            return True
        time.sleep(0.01)
    return False


def make_timewait(ns):
    """Leave a TIME_WAIT socket in @ns and return its local port."""
    with NetNSEnter(ns.name):
        listener = socket.socket(V4, socket.SOCK_STREAM)
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        client = socket.socket(V4, socket.SOCK_STREAM)
        client.connect(listener.getsockname())
        server, _ = listener.accept()
        port = client.getsockname()[1]
        client.shutdown(socket.SHUT_WR)
        server.recv(1)
        server.close()
        client.recv(1)
        client.close()
        listener.close()
    return port


def make_request(ns):
    """Leave a request socket in @ns: a SYN from a peer that never answers."""
    ip("link add reqdev type dummy", ns=ns.name)
    ip("addr add 10.23.0.1/24 dev reqdev", ns=ns.name)
    ip("link set reqdev up", ns=ns.name)
    with NetNSEnter(ns.name):
        listener = ns.listen(V4, "10.23.0.1")
        port = listener.getsockname()[1]
        src, dst = socket.inet_aton("10.23.0.2"), socket.inet_aton("10.23.0.1")
        tcp = struct.pack("!HHIIBBHHH", 40000, port, 123, 0, 80, 2, 4096, 0, 0)
        pseudo = src + dst + struct.pack("!BBH", 0, 6, len(tcp)) + tcp
        total = sum(struct.unpack("!16H", pseudo))
        while total >> 16:
            total = (total & 0xffff) + (total >> 16)
        tcp = tcp[:16] + struct.pack("!H", ~total & 0xffff) + tcp[18:]
        hdr = struct.pack("!BBHHHBBH", 0x45, 0, 40, 1, 0, 64, 6, 0) + src + dst
        with socket.socket(V4, socket.SOCK_RAW, socket.IPPROTO_RAW) as raw:
            raw.sendto(hdr + tcp, ("10.23.0.1", 0))
    return port


@ksft_variants([KsftNamedVariant("shared", False),
                KsftNamedVariant("private", True)])
def test_minisocks(private):
    """TIME_WAIT and request sockets carry their namespace's cookie."""
    enable()
    ns = Namespace(private=private)
    ksft_true(poll_for(ns.cookie, TIME_WAIT, make_timewait(ns)), "TIME_WAIT")
    ksft_true(poll_for(ns.cookie, SYN_RECV, make_request(ns)), "SYN_RECV")


@ksft_variants([KsftNamedVariant("shared", False),
                KsftNamedVariant("private", True)])
def test_stalled_reader(private):
    """A reader that stops reading does not delay namespace teardown."""
    enable()
    bulk = Namespace(conns=150, families=(V4,))
    victim = Namespace(private=private)
    with diag_socket() as sk:
        req = stalled_dump(sk)
        victim.delete()
        victim.wait_gone("teardown while a dump is stalled")
        got = by_cookie(req.finish())
        ksft_true(req.datagrams > 2, "dump was multipart")
        ksft_eq(set(got[bulk.cookie]), bulk.local(V4), "rest of the dump")

    # Closing an unfinished dump has nothing to release either.
    for _ in range(8):
        other = Namespace(private=private)
        with diag_socket() as sk:
            stalled_dump(sk)
            other.delete()
        other.wait_gone("teardown after a dump was abandoned")


def test_private_netns_dies_mid_walk():
    """The walk moves on, from bucket zero, when its namespace goes away."""
    enable()
    first = Namespace(private=True, conns=150, families=(V4,))
    second = Namespace(private=True, conns=60, families=(V4,))
    total = sum(1 for i in first.local(V4) if i[1] == ESTABLISHED)
    want = second.local(V4)
    with diag_socket() as sk:
        req = stalled_dump(sk, states=1 << ESTABLISHED)
        req.step()
        seen = len(by_cookie(req.rows).get(first.cookie, []))
        if not 0 < seen < total:
            raise KsftSkipEx(f"dump did not stop inside the table: {seen}")
        first.delete()
        first.wait_gone("teardown of the namespace being walked")
        got = by_cookie(req.finish())
    ksft_true(len(got[first.cookie]) < total, "dead namespace is partial")
    have = got.get(second.cookie, [])
    ksft_eq(len(have), len(set(have)), "no duplicates")
    ksft_eq(set(have), {i for i in want if i[1] == ESTABLISHED},
            "next namespace walked in full")


def test_netns_created_mid_dump():
    """Allocate a private ID above the admitted limit while a reader is paused."""
    enable()
    Namespace(conns=150, families=(V4,))
    with diag_socket() as sk:
        req = stalled_dump(sk)
        shared = Namespace(conns=20, families=(V4,))
        private = Namespace(private=True, conns=20, families=(V4,))
        got = by_cookie(req.finish())
    for ns in (shared, private):
        have = got.get(ns.cookie, [])
        ksft_eq(len(have), len(set(have)), "no duplicates")
        ksft_true(set(have) <= ns.local(V4), "only its own sockets")
    ksft_true(all(i[1] != ESTABLISHED for i in got.get(private.cookie, [])),
              "new private table excluded from admitted dump")
    fresh = by_cookie(dump(states=1 << ESTABLISHED))
    ksft_eq(set(fresh[private.cookie]),
            {i for i in private.local(V4) if i[1] == ESTABLISHED},
            "new private table included in next dump")


def test_concurrent_dumps():
    """Two dumps on separate sockets do not disturb each other."""
    enable()
    spaces = [Namespace(conns=60, families=(V4,)),
              Namespace(private=True, conns=60, families=(V4,))]
    with diag_socket() as sk1, diag_socket() as sk2:
        reqs = [Dump(sk1), Dump(sk2)]
        while not all(r.done for r in reqs):
            for req in reqs:
                if not req.done:
                    req.step()
        for req in reqs:
            got = by_cookie(req.rows)
            for ns in spaces:
                have = got.get(ns.cookie, [])
                ksft_eq(len(have), len(set(have)), "no duplicates")
                ksft_eq(set(have), ns.local(V4), f"netns {ns.cookie}")


def test_many_namespaces():
    """Enumerating many namespaces without private tables stays cheap."""
    enable()
    count = 2000 if STRESS else 200
    spaces = [Namespace(conns=0, families=(V4,)) for _ in range(count)]
    began = time.monotonic()
    got = by_cookie(dump(states=1 << LISTEN))
    elapsed = time.monotonic() - began
    ksft_pr(f"{count} namespaces dumped in {elapsed:.3f}s")
    ksft_true(elapsed < 30, "dump deadline")
    ksft_eq(sum(1 for ns in spaces if len(got.get(ns.cookie, [])) == 1),
            count, "one listener per namespace")


def churn_worker(rounds):
    """Create and destroy namespaces that hold TIME_WAIT and request sockets."""
    Namespace.count += 10000   # names the parent will not reuse
    for i in range(rounds):
        ns = Namespace(private=bool(i % 2), conns=4, families=(V4,))
        make_timewait(ns)
        make_request(ns)
        # FIN, not reset: leave more TIME_WAIT sockets for netns exit to purge.
        for sk in ns.socks:
            sk.close()
        ns.socks = []
        ns.unlink()
    return 0


def test_churn():
    """Dumps stay safe and complete while namespaces come and go."""
    enable()
    Namespace(conns=150, families=(V4,))
    rounds = 128 if STRESS else 24
    rfd, wfd = os.pipe()
    pid = os.fork()
    if pid == 0:
        status = 1
        try:
            status = churn_worker(rounds)
        finally:
            os.write(wfd, b"x")
            os._exit(status)
    os.close(wfd)
    os.set_blocking(rfd, False)
    dumps = 0
    while True:
        for family, states in ((V4, 0xffffffff), (V6, 0xffffffff),
                               (V4, (1 << TIME_WAIT) | (1 << SYN_RECV))):
            rows = dump(family=family, states=states)
            ksft_true(all(row[0] for row in rows), "every record is tagged")
            dumps += 1
        with contextlib.suppress(BlockingIOError):
            os.read(rfd, 1)
            break
    os.close(rfd)
    _, status = os.waitpid(pid, 0)
    ksft_eq(os.waitstatus_to_exitcode(status), 0, "churn worker")
    ksft_pr(f"{dumps} dumps across {rounds} namespace generations")


def main():
    if os.geteuid() != 0:
        raise SystemExit("this test must run as root")
    _, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    resource.setrlimit(resource.RLIMIT_NOFILE, (hard, hard))
    cases = [
        test_decoder,
        test_sysctl,
        test_requests,
        test_extack,
        test_authorization,
        test_parity,
        test_socket_only_netns,
        test_minisocks,
        test_kernel_socket,
        test_stalled_reader,
        test_private_netns_dies_mid_walk,
        test_netns_created_mid_dump,
        test_concurrent_dumps,
        test_many_namespaces,
        test_churn,
    ]
    if not os.path.exists(SYSCTL) and dump_errno(states=0):
        def test_unsupported():
            raise KsftSkipEx("kernel lacks SOCK_DIAG_BY_FAMILY_ALL_NETNS")
        cases = [test_unsupported]
    ksft_run(cases)
    ksft_exit()


if __name__ == "__main__":
    main()
