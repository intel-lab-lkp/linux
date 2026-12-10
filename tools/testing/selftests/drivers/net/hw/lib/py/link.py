# SPDX-License-Identifier: GPL-2.0

"""
Link and ethtool helpers for tests that reconfigure the link.
"""

import errno
import json
import os
import time

from net.lib.py import KsftSkipEx
from net.lib.py import cmd, ethtool, wait_file

def onoff(val):
    """ Convert a bool to on/off """
    return "on" if val else "off"

_strerrors = {os.strerror(e): e for e in errno.errorcode}

def ethtool_ret(command, is_get=True, host=None):
    """ Execute an ethtool command, returns the return code and JSON content

    :param command: the ethtool arguments
    :param is_get: Is the command a get or a set. Get commands return the loaded
                   JSON attributes
    :param host: The host on which to run the command on. None means local host.
    """
    json_flag = "--json" if is_get else ""
    cmd_res = cmd(f"ethtool {json_flag} {command}", host=host, fail=False)

    if cmd_res.ret != 0:
        # ethtool returns 1 upon error, not the netlink errcode. Try to get it
        # by parsing the stderr output, which looks like :
        # "netlink error: Operation not supported"
        for line in cmd_res.stderr.splitlines():
            err = _strerrors.get(line.rsplit(": ", 1)[-1].strip())
            if err:
                return err, None
        return cmd_res.ret, None

    # Not a get operation, we don't have any JSON output to parse
    if not is_get:
        return 0, None

    return 0, json.loads(cmd_res.stdout)[0]

def wait_for_link(cfg, timeout=15):
    """ Wait for the link to come up """

    wait_file(f"/sys/class/net/{cfg.ifname}/carrier",
              lambda x: x.strip() == "1", deadline=timeout)

def wait_for_aneg(cfg, link_drop=False, timeout=15):
    """ Wait for a renegotiation to complete

    :param link_drop: Set to true if the link HAS to flap.
    """
    try:
        wait_file(f"/sys/class/net/{cfg.ifname}/carrier",
                  lambda x: x.strip() == "0",
                  deadline=timeout if link_drop else 2)
    except TimeoutError:
        if link_drop:
            raise

    wait_for_link(cfg, timeout)

def peer_carrier_changes(cfg):
    """ Return the number of link state changes seen by the remote """
    return int(cmd(f"cat /sys/class/net/{cfg.remote_ifname}/carrier_changes",
                   host=cfg.remote).stdout)

def wait_for_peer_link_change(cfg, before, timeout=5):
    """ Wait for the remote to see its link change

    :param before: The remote's carrier_changes before the change was triggered
    :returns: True if the remote saw the link change
    """
    link_changed = False
    end = time.monotonic() + timeout
    while not link_changed and time.monotonic() < end:
        time.sleep(0.1)
        link_changed = peer_carrier_changes(cfg) > before

    return link_changed

def controllable_lp(cfg):
    """ Whether the remote interface is the link partner of the local one.

    For low level ethtool tests, we need to have the remote directly connected
    to the local host (i.e. not through a switch).

    This is tested by taking triggering a link renegotiation and checking the
    carrier_changes counter on the partner.

    :returns: True if the remote is our link partner
    """
    controllable = getattr(cfg, "lp_controllable", None)
    if controllable is not None:
        return controllable

    before = peer_carrier_changes(cfg)

    ret, _ = ethtool_ret(f"-r {cfg.ifname}", is_get=False)
    if ret != 0:
        raise KsftSkipEx(f"ethtool -r {cfg.ifname} failed: {errno.errorcode.get(ret, ret)}")

    wait_for_aneg(cfg, link_drop=True)

    cfg.lp_controllable = wait_for_peer_link_change(cfg, before)
    return cfg.lp_controllable

def require_controllable_lp(cfg):
    """ Skip if the remote isn't directly controllable, e.g. accessed through
        a switch
    """
    if not controllable_lp(cfg):
        raise KsftSkipEx(f"{cfg.remote_ifname} is not directly connected to {cfg.ifname}")

def require_link_autoneg(cfg):
    """ Skip if local or remote device don't support link aneg """
    # Does local device support link aneg
    if not ethtool(f"{cfg.ifname}", json=True)[0]["supports-auto-negotiation"]:
        raise KsftSkipEx(f"{cfg.ifname} doesn't support link autoneg")

    # Does remote device support link aneg
    if not ethtool(f"{cfg.remote_ifname}",
                   json=True, host=cfg.remote)[0]["supports-auto-negotiation"]:
        raise KsftSkipEx(f"Remote {cfg.remote_ifname} doesn't support link autoneg")

def forced_link_settings(cfg):
    """ Returns a string to pass to ethtool -s with speed/duplex corresponding
        to the current settings.

        Note that some devices don't return duplex info, so assume full duplex
        in that case.
    """
    link = ethtool(f"{cfg.ifname}", json=True)[0]
    if "speed" not in link:
        return ""

    return f"speed {link['speed']} duplex {link.get('duplex', 'Full').lower()}"
