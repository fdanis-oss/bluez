# -*- coding: utf-8; mode: python; eval: (blacken-mode); -*-
# SPDX-License-Identifier: GPL-2.0-or-later
"""
Tests for HFP using bluetoothctl in VM instances: the HF role is the
hfp plugin on host0, the AG role is the hfp-ag plugin on host1
"""

import pytest

from pytest_bluezenv import (
    Bluetoothd,
    Pexpect,
    find_exe,
    host_config,
)

from .test_a2dp import dev_addr, pair

pytestmark = [pytest.mark.vm]

HFP_HF_UUID = "0000111e-0000-1000-8000-00805f9b34fb"
HFP_AG_UUID = "0000111f-0000-1000-8000-00805f9b34fb"

TELEPHONY_RE = r"Telephony (/org/bluez/\S+/telephony\d+)"

# The hfp and hfpag plugins are experimental. Each host only loads the
# plugin of its role, otherwise both hosts would also try to connect the
# AG role of the other one to their HF.
HFP_CONF = "[General]\nExperimental = true\n"

hfp_host_config = host_config(
    [Bluetoothd(conf=HFP_CONF, args=("--noplugin=hfpag",)), Pexpect()],
    [Bluetoothd(conf=HFP_CONF, args=("--noplugin=hfp",)), Pexpect()],
)


def start_bluetoothctl(host):
    exe = find_exe("client", "bluetoothctl")
    ctl = host.pexpect.spawn([exe])
    ctl.send("power on\n")
    ctl.expect("Changing power on succeeded")
    return ctl


@pytest.fixture
def hfp_hosts(hosts):
    """
    Two paired hosts, host0 being the HF and host1 the AG. The HF
    connects the SLC, as the AG only listens for incoming connections
    from the HF.
    """
    host0, host1 = hosts

    hf = start_bluetoothctl(host0)
    ag = start_bluetoothctl(host1)

    pair(host0, hf, host1, ag)

    # The AG only accepts the connection of a device whose HF SDP record
    # it knows, which it gets some time after pairing
    ag.expect(rf"Device {host0.bdaddr.upper()} UUIDs: {HFP_HF_UUID}")

    yield host0, host1, hf, ag


def connect(host0, host1, hf, ag):
    hf.send(f"connect {host1.bdaddr}\n")
    hf.expect("Connection successful")

    _, m = hf.expect(TELEPHONY_RE)
    telephony = m[0].decode("utf-8")

    ag.send(f"info {host0.bdaddr}\n")
    ag.expect("Connected: yes")

    return telephony


@hfp_host_config
def test_hfp_connect(hfp_hosts):
    host0, host1, hf, ag = hfp_hosts

    telephony = connect(host0, host1, hf, ag)

    hf.send("telephony.list\n")
    hf.expect(f"Telephony {telephony}")

    hf.send(f"telephony.show {telephony}\n")
    hf.expect(f"Audio gateway {telephony}")
    hf.expect(rf"UUID: Handsfree Audio Gateway\s+\({HFP_AG_UUID}\)")
    hf.expect("State: connected")
    hf.expect("Service: yes")
    hf.expect(r"Signal: 0x05 \(5\)")
    hf.expect("Roaming: no")
    hf.expect("OperatorName: BlueZ")

    assert f"/org/bluez/hci0/dev_{dev_addr(host1)}/telephony" in telephony


@hfp_host_config
def test_hfp_disconnect(hfp_hosts):
    host0, host1, hf, ag = hfp_hosts

    telephony = connect(host0, host1, hf, ag)

    hf.send(f"disconnect {host1.bdaddr}\n")
    hf.expect(f"Telephony {telephony}")
    hf.expect("Disconnection successful")

    ag.expect(f"Device {host0.bdaddr.upper()} Connected: no")
