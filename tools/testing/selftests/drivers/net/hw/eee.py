#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0

"""
Driver-related behavior tests for Energy Efficient Ethernet (EEE).
"""

import errno

from lib.py import KsftFailEx, KsftNamedVariant, KsftSkipEx
from lib.py import NetDrvEpEnv
from lib.py import cmd, defer, ethtool, ip
from lib.py import ksft_disruptive, ksft_variants, ksft_run
from lib.py import ksft_eq, ksft_exit, ksft_pr
from lib.py import ethtool_ret, forced_link_settings, onoff
from lib.py import peer_carrier_changes, wait_for_peer_link_change
from lib.py import require_controllable_lp, require_link_autoneg
from lib.py import wait_for_aneg, wait_for_link

def _get_eee(ifname, host=None):
    """ get eee : ethtool --show-eee """
    ret, data = ethtool_ret(f"--show-eee {ifname}", host=host)
    if ret != 0:
        return ret, None

    status = data.get("status", "not supported")
    return 0, {
        "supported": set(data.get("supported-eee-link-modes", [])),
        "advertised": set(data.get("advertised-eee-link-modes", [])),
        "enabled": status in ("active", "inactive"),
        "active": status == "active",
        # ethtool only shows the tx timer when tx-lpi is enabled
        "tx_lpi": "tx-lpi" in data,
        "tx_timer": data.get("tx-lpi"),
    }

def _get_eee_lp_advertising(ifname, host=None):
    """ Return the errcode and the EEE lp_advertised linkmodes, if any. """
    ret, link = ethtool_ret(f"{ifname}", host=host)
    if ret != 0:
        raise KsftFailEx(f"ethtool {ifname} failed: {errno.errorcode.get(ret, ret)}")

    if "link-partner-advertised-link-modes" not in link:
        ksft_pr(f"Warning: {ifname} does not report the LP's advertising")
        return errno.EOPNOTSUPP, None

    ret, data = ethtool_ret(f"--show-eee {ifname}", host=host)
    if ret != 0:
        return ret, None

    return 0, set(data.get("link-partner-advertised-eee-link-modes", []))

def get_local_eee_lp_advertising(cfg):
    """ Return the errcode and the local EEE lp_advertised linkmodes, if any. """
    return _get_eee_lp_advertising(cfg.ifname)

def get_peer_eee_lp_advertising(cfg):
    """ Return the errcode and the peer EEE lp_advertised linkmodes, if any. """
    return _get_eee_lp_advertising(cfg.remote_ifname, host=cfg.remote)

def get_local_eee(cfg):
    """ get eee on the local device """
    return _get_eee(cfg.ifname)

def get_peer_eee(cfg):
    """ get eee on peer """
    return _get_eee(cfg.remote_ifname, host=cfg.remote)

def set_local_eee(cfg, eee=None, tx_lpi=None, advertise=None):
    """ set eee : ethtool --set-eee """
    params = ""
    if eee is not None:
        params += f" eee {onoff(eee)}"
    if tx_lpi is not None:
        params += f" tx-lpi {onoff(tx_lpi)}"
    if advertise is not None:
        # The modes we don't want have to be turned off explicitly
        _, cur = get_local_eee(cfg)
        modes = sorted(cur["supported"] | advertise)
        params += " advertise " + " ".join(f"{m} {onoff(m in advertise)}"
                                           for m in modes)

    cfg.lp_carrier_changes = peer_carrier_changes(cfg)
    ret, _ = ethtool_ret(f"--set-eee {cfg.ifname}{params}", is_get=False)
    if ret not in (0, errno.EOPNOTSUPP, errno.EINVAL):
        raise KsftFailEx(f"EEE set on {cfg.ifname} failed: {ret}")

    return ret

def set_peer_eee(cfg, eee):
    """ set eee on peer : ethtool --set-eee """
    cfg.lp_carrier_changes = peer_carrier_changes(cfg)
    ret, _ = ethtool_ret(f"--set-eee {cfg.remote_ifname} eee {onoff(eee)}",
                         is_get=False, host=cfg.remote)
    if ret != 0:
        raise KsftSkipEx(f"Can't set eee {onoff(eee)} on peer: "
                         f"{errno.errorcode.get(ret, ret)}")

def wait_for_eee_aneg(cfg):
    """ Wait for a renegotiation to complete, on both ends """
    wait_for_aneg(cfg)

    # An EEE change doesn't always renegotiate the link, so it's fine if the
    # peer doesn't see a link change.
    wait_for_peer_link_change(cfg, cfg.lp_carrier_changes)
    wait_for_link(cfg)

def eee_modes_in_use(cfg, modes):
    """ Return the modes that match the current speed, on a full-duplex link """
    link = ethtool(f"{cfg.ifname}", json=True)[0]
    if "speed" not in link or link.get("duplex", "Full") != "Full":
        return set()

    return {m for m in modes
            if m.endswith("/Full") and m.startswith(f"{link['speed']}base")}

def require_eee_in_use(cfg, eee, peer):
    """ Skip if both ends can't do EEE at the current link speed """
    if not eee_modes_in_use(cfg, eee["supported"] & peer["supported"]):
        raise KsftSkipEx("No common EEE mode at the current link speed")

def check_local_eee_config(cfg, expected, note):
    """ Check that the local EEE configuration is the passed one """
    _, eee = get_local_eee(cfg)
    for param in ("enabled", "tx_lpi", "tx_timer", "advertised"):
        ksft_eq(eee[param], expected[param], f"{param}, {note}")

def restore_local_eee(cfg, eee):
    """ Restore the local EEE configuration """
    if eee["advertised"]:
        set_local_eee(cfg, eee=True, advertise=eee["advertised"])
    set_local_eee(cfg, eee=eee["enabled"], tx_lpi=eee["tx_lpi"])
    try:
        wait_for_aneg(cfg)
    except TimeoutError:
        pass

def restore_peer_eee(cfg, eee):
    """ Restore the peer's EEE configuration """
    cfg.lp_carrier_changes = peer_carrier_changes(cfg)
    cmd(f"ethtool --set-eee {cfg.remote_ifname} eee {onoff(eee)}",
        host=cfg.remote, fail=False)
    try:
        wait_for_eee_aneg(cfg)
    except TimeoutError:
        pass

def link_setup(cfg):
    """ Local interface admin up, link aneg on, carrier on """
    link = ethtool(f"{cfg.ifname}", json=True)[0]
    if "auto-negotiation" not in link:
        raise KsftSkipEx(f"{cfg.ifname} doesn't report its link modes")

    ip(f"link set {cfg.ifname} up")
    if link["supports-auto-negotiation"] and not link["auto-negotiation"]:
        ethtool(f"-s {cfg.ifname} autoneg on")
        if "speed" in link and "duplex" in link:
            defer(cmd, f"ethtool -s {cfg.ifname} autoneg off speed {link['speed']} "
                       f"duplex {link['duplex'].lower()}")

    wait_for_link(cfg)

def peer_link_setup(cfg):
    """ Remote interface admin up, link aneg on, carrier on """
    link = ethtool(f"{cfg.remote_ifname}", json=True, host=cfg.remote)[0]
    if "auto-negotiation" not in link:
        raise KsftSkipEx(f"{cfg.remote_ifname} doesn't report its link modes")

    ip(f"link set {cfg.remote_ifname} up", host=cfg.remote)
    if link["supports-auto-negotiation"] and not link["auto-negotiation"]:
        ethtool(f"-s {cfg.remote_ifname} autoneg on", host=cfg.remote)
        if "speed" in link and "duplex" in link:
            defer(cmd, f"ethtool -s {cfg.remote_ifname} autoneg off "
                       f"speed {link['speed']} duplex {link['duplex'].lower()}",
                       host=cfg.remote)

    wait_for_link(cfg)

def eee_setup(cfg):
    """ The starting conditions every test counts on, restored on exit:
        - local device supports EEE
        - local port admin up, link autoneg on if supported
        - carrier on

    Returns the local EEE parameters
    """
    ret, eee = get_local_eee(cfg)
    if ret == errno.EOPNOTSUPP:
        raise KsftSkipEx(f"{cfg.ifname} doesn't allow getting EEE")
    if ret != 0:
        raise KsftFailEx(f"EEE get on {cfg.ifname} failed: {ret}")
    if not eee["supported"]:
        raise KsftSkipEx(f"{cfg.ifname} doesn't support EEE")

    defer(restore_local_eee, cfg, eee)
    link_setup(cfg)

    return eee

def eee_peer_setup(cfg):
    """ For the tests that need the link partner, restored on exit:
        - peer is directly connected, link autoneg on both ends
        - peer supports EEE, and has it enabled

    Returns the peer's EEE parameters
    """
    peer_link_setup(cfg)
    require_controllable_lp(cfg)
    require_link_autoneg(cfg)

    ret, peer = get_peer_eee(cfg)
    if ret != 0 or not peer["supported"]:
        raise KsftSkipEx(f"Remote {cfg.remote_ifname} doesn't support EEE")

    defer(restore_peer_eee, cfg, peer["enabled"])
    if not peer["enabled"]:
        set_peer_eee(cfg, True)
        wait_for_eee_aneg(cfg)
        _, peer = get_peer_eee(cfg)

    return peer

def eee_test_supported(cfg):
    """ Validate that the supported EEE modes are consistent.

    The supported EEE modes are a subset of the supported linkmodes.

    Failing this test can happen if the MAC driver fills the supported EEE
    modes on its own, with the wrong linkmodes.
    """

    eee = eee_setup(cfg)
    link = ethtool(f"{cfg.ifname}", json=True)[0]

    ksft_eq(eee["supported"] - set(link.get("supported-link-modes", [])), set(),
            "unsupported linkmodes in supported EEE modes")

def eee_test_advertised(cfg):
    """ Validate that the advertised EEE modes are consistent.

    The local device can only advertise EEE for the modes it supports.

    Failing this test can happen if the MAC driver fills the advertised EEE
    modes on its own, with the wrong linkmodes.
    """

    eee = eee_setup(cfg)

    ksft_eq(eee["advertised"] - eee["supported"], set(),
            "unsupported EEE modes in advertised EEE modes")

def eee_test_active(cfg):
    """ Validate that the EEE status matches what both ends advertise.

    EEE is reported as active only when it's enabled, and when both the local
    device and the peer advertise it for the speed the link runs at.

    Failing this test can happen if the MAC driver reports EEE as active
    without looking at the negotiation result.
    """

    eee = eee_setup(cfg)
    link = ethtool(f"{cfg.ifname}", json=True)[0]

    ret, lp_adv = get_local_eee_lp_advertising(cfg)
    if ret != 0:
        raise KsftSkipEx(f"{cfg.ifname} doesn't report the LP's advertising")

    common = eee["advertised"] & lp_adv
    active = eee["enabled"] and link.get("auto-negotiation") and \
             eee_modes_in_use(cfg, common)
    ksft_eq(eee["active"], bool(active), "EEE active")

@ksft_variants([
    KsftNamedVariant("eee off tx-lpi off", {"eee": False, "tx_lpi": False}),
    KsftNamedVariant("eee off tx-lpi on", {"eee": False, "tx_lpi": True}),
    KsftNamedVariant("eee on tx-lpi off", {"eee": True, "tx_lpi": False}),
    KsftNamedVariant("eee on tx-lpi on", {"eee": True, "tx_lpi": True}),
])
@ksft_disruptive
def eee_test_set_param(cfg, settings):
    """ Validate that the 'eee' and 'tx-lpi' parameters can be configured
        independently.

    'eee' controls whether we advertise EEE to the link partner, while 'tx-lpi'
    controls whether the MAC asserts LPI on its TX path once EEE is negotiated.

    Both are the user intent : we must read back what was configured, even if
    EEE doesn't end up being active on the link.

    phylib and phylink keep track of these parameters. MAC drivers are expected
    to call phy_ethtool_set_eee() or phylink_ethtool_set_eee() in their
    .set_eee() ops, and to only enable LPI when told to, through
    phydev->enable_tx_lpi or phylink's .mac_enable_tx_lpi().

    Failing this test can happen if :
     - The MAC driver keeps its own copy of the EEE configuration
     - The MAC driver reports the negotiated EEE status in .get_eee() instead
       of the configured parameters
     - The MAC driver uses the same control bit for both 'eee' and 'tx-lpi'
    """

    before = eee_setup(cfg)

    # Set 'eee', then 'tx-lpi'
    if set_local_eee(cfg, eee=settings["eee"]) != 0:
        raise KsftSkipEx(f"eee {onoff(settings['eee'])} not supported")
    wait_for_aneg(cfg)

    if set_local_eee(cfg, tx_lpi=settings["tx_lpi"]) != 0:
        raise KsftSkipEx(f"tx-lpi {onoff(settings['tx_lpi'])} not supported")
    wait_for_aneg(cfg)

    # We must read back what we configured
    _, eee = get_local_eee(cfg)
    ksft_eq(eee["enabled"], settings["eee"], "eee")
    ksft_eq(eee["tx_lpi"], settings["tx_lpi"], "tx-lpi")

    # The other parameters must not change
    if eee["tx_lpi"] and before["tx_lpi"]:
        ksft_eq(eee["tx_timer"], before["tx_timer"], "tx-timer")
    if before["advertised"]:
        ksft_eq(eee["advertised"], before["advertised"],
                "advertised EEE modes")

    # EEE can't be active when disabled
    if not settings["eee"]:
        ksft_eq(eee["active"], False, "EEE active")

    # Setting the same parameters again must work, and change nothing
    ksft_eq(set_local_eee(cfg, eee=settings["eee"], tx_lpi=settings["tx_lpi"]), 0)
    check_local_eee_config(cfg, eee, "same params set again")

def check_eee_advertising(cfg):
    """ Check that each end sees the EEE modes the other one advertises """
    _, local = get_local_eee(cfg)
    _, peer = get_peer_eee(cfg)
    adv = local["advertised"]

    # check lp_adv on remote
    ret, lp_adv = get_peer_eee_lp_advertising(cfg)
    if ret == 0:
        ksft_eq(lp_adv - adv, set(),
                "EEE modes seen by the LP, not advertised")
        ksft_eq((adv & peer["supported"]) - lp_adv, set(),
                "EEE modes advertised, not seen by the LP")

    # check lp_adv if available
    if not peer["advertised"]:
        ksft_pr(f"Warning: {cfg.remote_ifname} does not report its EEE advertising")
        return

    ret, lp_adv = get_local_eee_lp_advertising(cfg)
    if ret == 0:
        ksft_eq(lp_adv & local["supported"],
                peer["advertised"] & local["supported"],
                "link partner advertised EEE modes")

@ksft_disruptive
def eee_test_advertise(cfg):
    """ Validate that the peer sees the EEE modes advertised by the local
        device, and vice versa.

    We advertise one EEE mode at a time. The LP must report that mode, and no
    other, in its lp_advertised modes. On our side, lp_advertised must show
    what the LP advertises.

    Failing this test can happen if :
     - The driver ignores the requested modes, and advertises all it supports
     - There's a bug in the PHY driver's configuration of the advertised EEE
       modes.
    """

    eee = eee_setup(cfg)
    eee_peer_setup(cfg)

    for mode in eee["supported"]:
        # Advertise that EEE mode only
        ksft_eq(set_local_eee(cfg, eee=True, advertise={mode}), 0)
        wait_for_eee_aneg(cfg)

        _, cur = get_local_eee(cfg)
        ksft_eq(cur["advertised"], {mode}, "advertised EEE modes")
        check_eee_advertising(cfg)

@ksft_disruptive
def eee_test_advertise_disabled(cfg):
    """ Validate that we don't advertise EEE when it's disabled.

    This runs with 'eee off', or as-is on devices that don't support EEE at
    all. In both cases the LP must not see any EEE mode from us.

    Some PHYs advertise EEE out of reset. phylib clears the advertisement when
    EEE is disabled, which is also the case when the MAC driver never called
    phy_support_eee().

    Failing this test likely means that the PHY keeps advertising EEE on its
    own, either because nothing clears its advertisement, or because the PHY
    driver uses the wrong register for it.
    """

    ret, eee = get_local_eee(cfg)
    has_eee = ret == 0 and bool(eee["supported"])
    if has_eee:
        eee_setup(cfg)
    else:
        link_setup(cfg)
    eee_peer_setup(cfg)

    # Disable EEE, if we have it
    if has_eee:
        ksft_eq(set_local_eee(cfg, eee=False), 0)
        wait_for_eee_aneg(cfg)

    # check lp_adv on remote
    ret, lp_adv = get_peer_eee_lp_advertising(cfg)
    if ret != 0:
        raise KsftSkipEx("Remote device doesn't report the LP's advertising")
    ksft_eq(lp_adv, set(), "EEE modes seen by the LP")

@ksft_disruptive
def eee_test_autoneg_resolution(cfg):
    """ Validate that the EEE status follows what the LP advertises.

    EEE can't work without negociation, so when the peer stops advertising it,
    EEE can't be active on our side anymore, and it must be active again once
    the peer re-enables it.
    In the meantime, the local device must save the user intent and must not
    change.

    phylib re-evaluates the EEE status every time the link comes up, and tells
    the MAC whether to use LPI through phydev->enable_tx_lpi, or through
    phylink's .mac_enable_tx_lpi() and .mac_disable_tx_lpi().

    Failing this test can happen if :
     - The MAC driver only sets EEE up once, e.g. at open time
     - The MAC driver overwrites the user configuration with the negotiation
       result
    """

    eee = eee_setup(cfg)
    peer = eee_peer_setup(cfg)
    require_eee_in_use(cfg, eee, peer)

    # Enable EEE and advertise all the supported EEE modes
    if set_local_eee(cfg, eee=True, tx_lpi=True, advertise=eee["supported"]) != 0:
        raise KsftSkipEx("eee on tx-lpi on not supported")
    wait_for_eee_aneg(cfg)

    _, config = get_local_eee(cfg)
    ksft_eq(config["active"], True, "EEE active")

    # Disable EEE on the LP
    set_peer_eee(cfg, False)
    wait_for_eee_aneg(cfg)

    # EEE isn't active anymore, and our configuration is still the same
    _, cur = get_local_eee(cfg)
    ksft_eq(cur["active"], False, "EEE active, LP eee off")
    ret, lp_adv = get_local_eee_lp_advertising(cfg)
    if ret == 0:
        ksft_eq(lp_adv, set(), "link partner advertised EEE modes")
    check_local_eee_config(cfg, config, "LP eee off")

    # Re-enable EEE on the LP
    set_peer_eee(cfg, True)
    wait_for_eee_aneg(cfg)

    _, cur = get_local_eee(cfg)
    ksft_eq(cur["active"], True, "EEE active, LP eee on")

@ksft_disruptive
def eee_test_forced_link(cfg):
    """ Validate that EEE isn't active when the link isn't negotiated.

    The EEE abilities are exchanged during the link autonegotiation (802.3
    Clause 78.3). With link autoneg off we don't know what the LP supports, so
    EEE can't be active, even if both ends are configured for it. Our
    configuration is the user intent and must not change, and EEE must be
    active again when link autoneg is re-enabled.

    Failing this test can happen if :
     - The EEE status isn't re-evaluated when the link comes up without autoneg
     - The EEE status relies on what the LP advertised before autoneg was
       disabled
    """

    eee = eee_setup(cfg)
    peer = eee_peer_setup(cfg)
    require_eee_in_use(cfg, eee, peer)

    # Enable EEE and advertise all the supported EEE modes
    if set_local_eee(cfg, eee=True, tx_lpi=True, advertise=eee["supported"]) != 0:
        raise KsftSkipEx("eee on tx-lpi on not supported")
    wait_for_eee_aneg(cfg)

    _, config = get_local_eee(cfg)
    ksft_eq(config["active"], True, "EEE active")

    # Disable link autoneg, at the speed and duplex the link runs at
    forced = forced_link_settings(cfg)
    if not forced:
        raise KsftSkipEx("Can't tell what to force the link at")

    ret, _ = ethtool_ret(f"-s {cfg.remote_ifname} autoneg off {forced}",
                         is_get=False, host=cfg.remote)
    if ret != 0:
        raise KsftSkipEx(f"Can't force the peer's link at {forced}")
    remote_restore = defer(cmd, f"ethtool -s {cfg.remote_ifname} autoneg on",
                           host=cfg.remote)

    ret, _ = ethtool_ret(f"-s {cfg.ifname} autoneg off {forced}",
                         is_get=False)
    if ret != 0:
        raise KsftSkipEx(f"Can't force the link at {forced}")
    local_restore = defer(cmd, f"ethtool -s {cfg.ifname} autoneg on")

    try:
        wait_for_aneg(cfg)
    except TimeoutError as e:
        raise KsftSkipEx(f"No link when forced at {forced}") from e

    # EEE isn't active anymore, and our configuration is still the same
    _, cur = get_local_eee(cfg)
    ksft_eq(cur["active"], False, "EEE active, link autoneg off")
    check_local_eee_config(cfg, config, "link autoneg off")

    # Re-enable autoneg
    cfg.lp_carrier_changes = peer_carrier_changes(cfg)
    remote_restore.exec()
    local_restore.exec()
    wait_for_eee_aneg(cfg)

    _, cur = get_local_eee(cfg)
    ksft_eq(cur["active"], True, "EEE active, link autoneg on")

def main():
    """ Entry point """
    with NetDrvEpEnv(__file__, sw_test=False) as cfg:
        ksft_run([eee_test_supported,
                  eee_test_advertised,
                  eee_test_active,
                  eee_test_set_param,
                  eee_test_advertise,
                  eee_test_advertise_disabled,
                  eee_test_autoneg_resolution,
                  eee_test_forced_link,
                  ],
                 args=(cfg, ))
    ksft_exit()

if __name__ == "__main__":
    main()
