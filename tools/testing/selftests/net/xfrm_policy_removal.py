#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0

"""Test that removing an xfrm policy invalidates the routes cached under it."""

import re
import socket

from lib.py import (
    CmdExitFailure,
    KsftNamedVariant,
    KsftSkipEx,
    NetNS,
    NetNSEnter,
    ip,
    ksft_busy_wait,
    ksft_eq,
    ksft_exit,
    ksft_run,
    ksft_variants,
)

KEY = "0x0102030405060708090a0b0c0d0e0f1011121314"
PORT = 5002
COUNT = 10

ADDRS = {
    4: (socket.AF_INET, "10.0.0.1", "10.0.0.2", "24"),
    6: (socket.AF_INET6, "2001:db8::1", "2001:db8::2", "64 nodad"),
}


def setup(ns, family, mode):
    """Set up a dummy device with an ESP state and the policies.

    The allow policy lets UDP to PORT out in plaintext. Everything else
    needs ESP, or for the flush, is blocked by the output default.
    """
    _, src, dst, plen = ADDRS[family]

    ip("link add dummy0 type dummy", ns=ns)
    # Adding link-local routes would advance the route generation
    ip("link set dummy0 addrgenmode none", ns=ns)
    ip("link set dummy0 up", ns=ns)
    ip(f"addr add {src}/{plen} dev dummy0", ns=ns)

    try:
        ip(f"xfrm state add src {src} dst {dst} proto esp spi 0x1000 reqid 1 "
           f"mode transport aead rfc4106(gcm(aes)) {KEY} 128", ns=ns)
    except CmdExitFailure as e:
        raise KsftSkipEx("no ESP support") from e

    if mode == "flush":
        # The flush also removes the ESP policy
        ip("xfrm policy setdefault out block", ns=ns)
    else:
        ip(f"xfrm policy add src {src} dst {dst} dir out priority 100 "
           f"tmpl src {src} dst {dst} proto esp reqid 1 mode transport", ns=ns)

    limit = "limit time-hard 3" if mode == "expire" else ""
    ip(f"xfrm policy add src {src} dst {dst} proto udp dport {PORT} "
       f"dir out priority 10 action allow {limit}", ns=ns)


def esp_packets(ns):
    """Return how many packets the SA has encrypted."""
    out = ip("-s xfrm state", ns=ns).stdout
    return int(re.search(r", (\d+)\(packets\)$", out, re.M).group(1))


def allow_policy_gone(ns):
    """Return whether the allow policy is no longer listed."""
    return f"dport {PORT}" not in ip("xfrm policy list dir out", ns=ns).stdout


def remove_allow_policy(ns, family, mode):
    """Remove the allow policy as mode says and wait until it is gone."""
    _, src, dst, _ = ADDRS[family]

    if mode == "delete":
        ip(f"xfrm policy delete src {src} dst {dst} proto udp dport {PORT} "
           "dir out", ns=ns)
    elif mode == "index":
        out = ip("-s xfrm policy list dir out", ns=ns).stdout
        index = re.search(rf"dport {PORT} .*\n.* index (\d+) ", out).group(1)
        ip(f"xfrm policy delete dir out index {index}", ns=ns)
    elif mode == "flush":
        ip("xfrm policy flush", ns=ns)

    # An expiring policy is removed by its timer
    ksft_busy_wait(lambda: allow_policy_gone(ns), sleep=0.1, deadline=10,
                   comment="the allow policy was not removed")


def try_send(sock):
    """Send a datagram on sock and return whether the send succeeded."""
    try:
        sock.send(b"x")
    except OSError:
        return False
    return True


@ksft_variants([
    KsftNamedVariant(f"ipv{family}_{mode}", family, mode)
    for family in (4, 6)
    for mode in ("delete", "index", "expire", "flush")
])
def test_removal(family, mode):
    """Check that removing the allow policy stops plaintext on a socket."""
    af, _, dst, _ = ADDRS[family]

    with NetNS() as ns:
        setup(ns, family, mode)
        with NetNSEnter(ns), socket.socket(af, socket.SOCK_DGRAM) as sock:
            # Cache the plain route in the socket
            sock.connect((dst, PORT))
            sock.send(b"x")
            ksft_eq(esp_packets(ns), 0, "the allow policy did not apply")

            remove_allow_policy(ns, family, mode)
            if mode == "expire" and family == 6:
                # On expiry, the IPv6 routes are only invalidated once a
                # work item has run, so send until a datagram is encrypted
                ksft_busy_wait(lambda: try_send(sock) and esp_packets(ns),
                               deadline=5,
                               comment="the datagrams were not encrypted")

            esp = esp_packets(ns)
            sent = sum(try_send(sock) for _ in range(COUNT))
            if mode == "flush":
                ksft_eq(sent, 0, "datagrams were not blocked")
            else:
                ksft_eq(sent, COUNT, "sends failed")
                ksft_eq(esp_packets(ns) - esp, COUNT,
                        "datagrams were sent in plaintext")


def main():
    """Run the policy removal tests."""
    ksft_run([test_removal])
    ksft_exit()


if __name__ == "__main__":
    main()
