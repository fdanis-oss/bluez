# -*- coding: utf-8; mode: python; eval: (blacken-mode); -*-
# SPDX-License-Identifier: GPL-2.0-or-later
"""
Tests for HFP using bluetoothctl in VM instances: the HF role is the
hfp plugin on host0, the AG role is the hfp-ag plugin on host1
"""

import time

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
TRANSPORT_RE = r"Transport (/org/bluez/\S+/fd\d+)"

HFP_CODEC_CVSD = 1
HFP_CODEC_MSBC = 2

# The hfp and hfpag plugins are experimental. Each host only loads the
# plugin of its role, otherwise both hosts would also try to connect the
# AG role of the other one to their HF.
HFP_CONF = "[General]\nExperimental = true\n"

hfp_host_config = host_config(
    [Bluetoothd(conf=HFP_CONF, args=("--noplugin=hfpag",)), Pexpect()],
    [Bluetoothd(conf=HFP_CONF, args=("--noplugin=hfp",)), Pexpect()],
)


def register_endpoint(ctl, uuid, codec, index):
    ctl.send(f"endpoint.register {uuid} {codec}\n")
    ctl.expect(r"Auto Accept \(yes/no\):")
    ctl.send("yes\n")
    ctl.expect(r"Max Transports \(auto/value\):")
    ctl.send("a\n")
    ctl.expect(f"Endpoint /local/endpoint/ep{index} registered")


def start_bluetoothctl(host, uuid=None, codecs=()):
    """
    Start bluetoothctl, registering an endpoint with the given UUID for
    each codec. They are registered in the given order, as ep0, ep1...
    """
    exe = find_exe("client", "bluetoothctl")
    ctl = host.pexpect.spawn([exe])
    ctl.send("power on\n")
    ctl.expect("Changing power on succeeded")

    for index, codec in enumerate(codecs):
        register_endpoint(ctl, uuid, codec, index)

    return ctl


def setup_hosts(hosts, hf_codecs=(), ag_codecs=()):
    """
    Two paired hosts, host0 being the HF and host1 the AG, with the
    endpoints for the given codecs registered on each of them. The HF
    connects the SLC, as the AG only listens for incoming connections
    from the HF.
    """
    host0, host1 = hosts

    hf = start_bluetoothctl(host0, HFP_AG_UUID, hf_codecs)
    ag = start_bluetoothctl(host1, HFP_HF_UUID, ag_codecs)

    pair(host0, hf, host1, ag)

    # The AG only accepts the connection of a device whose HF SDP record
    # it knows, which it gets some time after pairing
    ag.expect(rf"Device {host0.bdaddr.upper()} UUIDs: {HFP_HF_UUID}")

    return host0, host1, hf, ag


@pytest.fixture
def hfp_hosts(hosts):
    return setup_hosts(hosts)


def connect(host0, host1, hf, ag, wait_ag=True):
    hf.send(f"connect {host1.bdaddr}\n")
    hf.expect("Connection successful")

    _, m = hf.expect(TELEPHONY_RE)
    telephony = m[0].decode("utf-8")

    # The state is only reported once the SLC is up, poll until then
    for _ in range(20):
        hf.send(f"telephony.show {telephony}\n")
        _, m = hf.expect(r"State: (\w+)")
        if m[0] == b"connected":
            break
        time.sleep(0.5)
    else:
        pytest.fail("Telephony not connected")

    # Waiting for the AG consumes its output, including the endpoints
    # it may already have reported
    if wait_ag:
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


def remote_endpoint(ctl, host0, host1, role, codec):
    """
    Wait for the remote endpoint of the codec of the host with the given
    role, returning its path. The endpoints are created once the SLC is
    up, so the host is polled, as it may have reported them before.
    """
    if role == "hf":
        path = f"/org/bluez/hci0/dev_{dev_addr(host1)}/telephony0/sep{codec}"
    else:
        path = f"/org/bluez/hci0/dev_{dev_addr(host0)}/sep{codec}"

    for _ in range(20):
        ctl.send(f"endpoint.show {path}\n")
        _, m = ctl.expect(rf"Endpoint {path}( not found)?")
        if m[0] is None:
            return path
        time.sleep(0.5)

    pytest.fail(f"Endpoint {path} not found")


@hfp_host_config
def test_hfp_endpoints(hosts):
    host0, host1, hf, ag = setup_hosts(
        hosts,
        [HFP_CODEC_CVSD, HFP_CODEC_MSBC],
        [HFP_CODEC_CVSD],
    )

    connect(host0, host1, hf, ag, wait_ag=False)

    # The endpoints are those registered by the application of the host
    hf_cvsd = remote_endpoint(hf, host0, host1, "hf", HFP_CODEC_CVSD)
    ag_cvsd = remote_endpoint(ag, host0, host1, "ag", HFP_CODEC_CVSD)

    hf.expect(rf"UUID: Handsfree\s+\({HFP_HF_UUID}\)")
    hf.expect(f"Device: /org/bluez/hci0/dev_{dev_addr(host1)}")

    ag.expect(rf"UUID: Handsfree Audio Gateway\s+\({HFP_AG_UUID}\)")
    ag.expect(f"Device: /org/bluez/hci0/dev_{dev_addr(host0)}")


# Codecs of the endpoints registered by the HF and the AG, in registration
# order, and the codec to configure
SCO_CASES = {
    "cvsd": ([HFP_CODEC_CVSD], [HFP_CODEC_CVSD], HFP_CODEC_CVSD),
    "msbc": (
        [HFP_CODEC_CVSD, HFP_CODEC_MSBC],
        [HFP_CODEC_CVSD, HFP_CODEC_MSBC],
        HFP_CODEC_MSBC,
    ),
}


def check_transport(ctl, transport, uuid, name, codec, device):
    ctl.send(f"transport.show {transport}\n")
    ctl.expect(f"Transport {transport}")
    ctl.expect(rf"UUID: {name}\s+\({uuid}\)")
    ctl.expect(f"Codec: 0x{codec:02x}")
    ctl.expect(f"Device: /org/bluez/hci0/dev_{dev_addr(device)}")

    ctl.send(f"transport.acquire {transport}\n")
    ctl.expect(r"Acquire successful: fd \d+ MTU \d+:\d+")
    ctl.expect(f"Transport {transport} State: active")


def configure_endpoint(ctl, remote, local):
    """
    Configure the endpoint of the host, which sets up the audio
    connection and creates a transport on both hosts. Returns the
    transport of ctl.
    """
    ctl.send(f"endpoint.config {remote} {local}\n")
    ctl.expect("Enter configuration:")
    ctl.send("00\n")

    _, m = ctl.expect(TRANSPORT_RE)
    transport = m[0].decode("utf-8")
    ctl.expect(f"Endpoint {local} configured")

    return transport


def check_sco(hf, ag, host0, host1, hf_transport, ag_transport, codec):
    check_transport(
        hf,
        hf_transport,
        HFP_AG_UUID,
        "Handsfree Audio Gateway",
        codec,
        host1,
    )
    check_transport(
        ag,
        ag_transport,
        HFP_HF_UUID,
        "Handsfree",
        codec,
        host0,
    )


@pytest.mark.parametrize("case", SCO_CASES)
@pytest.mark.parametrize("initiator", ["hf", "ag"])
@hfp_host_config
def test_hfp_sco(hosts, initiator, case):
    hf_codecs, ag_codecs, codec = SCO_CASES[case]

    host0, host1, hf, ag = setup_hosts(hosts, hf_codecs, ag_codecs)

    connect(host0, host1, hf, ag, wait_ag=False)

    ctl, peer = (hf, ag) if initiator == "hf" else (ag, hf)
    local_codecs = hf_codecs if initiator == "hf" else ag_codecs

    remote = remote_endpoint(ctl, host0, host1, initiator, codec)
    local = f"/local/endpoint/ep{local_codecs.index(codec)}"

    transport = configure_endpoint(ctl, remote, local)

    _, m = peer.expect(TRANSPORT_RE)
    peer_transport = m[0].decode("utf-8")

    if initiator == "hf":
        check_sco(hf, ag, host0, host1, transport, peer_transport, codec)
    else:
        check_sco(hf, ag, host0, host1, peer_transport, transport, codec)

    ctl.send(f"transport.release {transport}\n")
    ctl.expect("Release successful")


@hfp_host_config
def test_hfp_sco_msbc_to_cvsd(hosts):
    # The AG has no mSBC endpoint, so it selects CVSD from the codecs of
    # the HF, whatever the endpoint configured by the HF
    host0, host1, hf, ag = setup_hosts(
        hosts,
        [HFP_CODEC_CVSD, HFP_CODEC_MSBC],
        [HFP_CODEC_CVSD],
    )

    connect(host0, host1, hf, ag, wait_ag=False)

    remote = remote_endpoint(hf, host0, host1, "hf", HFP_CODEC_MSBC)

    hf_transport = configure_endpoint(hf, remote, "/local/endpoint/ep1")

    _, m = ag.expect(TRANSPORT_RE)
    ag_transport = m[0].decode("utf-8")

    check_sco(hf, ag, host0, host1, hf_transport, ag_transport, HFP_CODEC_CVSD)
