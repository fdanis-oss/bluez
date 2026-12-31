==============
functional-hfp
==============

DESCRIPTION
===========

Hands-Free Profile (HFP) functional tests, `test/functional/test_hfp.py`,
using the BlueZ HFP Hands-Free (HF) implementation
(`profiles/audio/hfp-hf.c`) driven through the **telephony** submenu of
**bluetoothctl(1)**, see **bluetoothctl-telephony(1)**, and the BlueZ HFP
Audio Gateway (AG) implementation (`profiles/audio/hfp-ag.c`). See
**functional-testing(7)** for the conventions used here, and
**test-functional(1)** for how to run the suite.

STATUS
======

HF role (host0)
	The ``hfp`` plugin (`profiles/audio/hfp-hf.c`, experimental,
	enabled with ``Experimental = true``) connects to the AG found in
	the SDP records of the peer and sets up the Service Level
	Connection (SLC) over RFCOMM using `src/shared/hfp.c`. It exposes
	an **org.bluez.Telephony1** object per connected AG, with the
	indicators reported by the AG (``Service``, ``Signal``,
	``Roaming``, ``BattChg``) and ``OperatorName``.

AG role (host1)
	The ``hfpag`` plugin (`profiles/audio/hfp-ag.c`, experimental,
	enabled with ``Experimental = true``, built unless
	``--disable-hfp-ag`` is given) publishes the AG SDP record and
	listens for RFCOMM connections from the HF, answering the SLC
	setup with `src/shared/hfp.c`. It reports a fixed state: service
	available, signal strength 5, not roaming, no call, and ``BlueZ``
	as operator name.

bluetoothctl (host0)
	The **telephony** submenu lists and shows the audio gateways.

Audio connection (SCO), HF and AG roles
	The applications register media endpoints with
	**org.bluez.Media(5)** ``RegisterEndpoint``, one per codec: the
	HF registers endpoints with the AG UUID
	(``0000111f-...``), the AG with the HF UUID (``0000111e-...``), as
	done by `bluetoothctl` with ``endpoint.register``, and codec 1 for
	CVSD or 2 for mSBC. Once the SLC is up, BlueZ exposes a remote
	**org.bluez.MediaEndpoint1** object per registered codec, whose
	``SetConfiguration`` sets up the SCO link with that codec. The
	**org.bluez.MediaTransport1** object is created when the link is up,
	on both hosts, and acquired to get the SCO socket. mSBC needs codec
	negotiation (``AT+BAC``, ``+BCS``, ``AT+BCS``, ``AT+BCC``) on both
	sides, in `src/shared/hfp.c`. Without a registered mSBC endpoint on
	the AG, it selects CVSD.

Calls and the audio data are not covered yet.

SETUP
=====

Two hosts, connected over BR/EDR:

.. code-block::

	+------------------------+                 +------------------------+
	| host0                  |     BR/EDR      | host1                  |
	| HF                     | --------------> | AG                     |
	| bluetoothd (hfp)       |   RFCOMM (AT)   | bluetoothd (hfpag)     |
	| bluetoothctl           |                 | bluetoothctl           |
	+------------------------+                 +------------------------+

	--> connection is initiated by

host0, the Hands-Free unit
	Runs **bluetoothd(8)** with ``Experimental = true`` and without
	the ``hfpag`` plugin (``--noplugin=hfpag``), and `bluetoothctl`
	to pair, connect and use the **telephony** submenu.

host1, the Audio Gateway
	Runs **bluetoothd(8)** with ``Experimental = true`` and without
	the ``hfp`` plugin (``--noplugin=hfp``), and `bluetoothctl` to
	pair and check the connection state.

Each host only loads the plugin of its role, as both plugins publish an
SDP record and connect to the matching record of the peer, so with both
loaded the hosts would also connect the AG role of one to the HF role of
the other.

The hosts are paired over BR/EDR with the pairing confirmed on both
sides, and trust each other, so that no service authorization is
requested. The AG only accepts the connection of a device whose HF SDP
record it knows, so the tests wait for host1 to report the HF UUID
(``0000111e-...``) of host0 after pairing. The HF connects the SLC itself,
as the ``hfp`` plugin does not listen for incoming connections.

The audio test cases register the endpoints of the codecs under test on
each host with `bluetoothctl`, before pairing, answering ``yes`` to
``Auto Accept`` and ``a`` (auto) to ``Max Transports``. A host that
configures a remote endpoint with ``endpoint.config <remote endpoint>
<local endpoint>`` initiates the audio connection, the configuration
typed at the prompt is ignored.

TEST CASES
==========

test_hfp_connect
----------------

:Setup: As above, the hosts paired and trusting each other.

:Steps:
	1. host0: ``connect <host1 bdaddr>``.
	2. host1: ``info <host0 bdaddr>``.
	3. host0: ``telephony.list``.
	4. host0: ``telephony.show <telephony path>``.

:Expected:
	1. ``Connection successful`` and
	   ``[NEW] Telephony /org/bluez/hci0/dev_XX/telephony0``.
	2. ``Connected: yes``.
	3. The telephony object is listed.
	4. ``Audio gateway /org/bluez/hci0/dev_XX/telephony0`` with
	   ``UUID: Handsfree Audio Gateway (0000111f-...)``,
	   ``State: connected``, ``Service: yes``, ``Signal: 0x05 (5)``,
	   ``Roaming: no`` and ``OperatorName: BlueZ``.

test_hfp_disconnect
-------------------

:Setup: As test_hfp_connect, with the SLC connected.

:Steps: host0: ``disconnect <host1 bdaddr>``.

:Expected:
	1. ``[DEL] Telephony /org/bluez/hci0/dev_XX/telephony0`` on host0.
	2. ``Disconnection successful`` on host0.
	3. ``Device <host0 bdaddr> Connected: no`` on host1.

test_hfp_endpoints
------------------

:Setup: As test_hfp_connect, with the HF registering CVSD and mSBC
	endpoints and the AG a CVSD endpoint.

:Steps:
	1. host0: ``connect <host1 bdaddr>``.
	2. host0, host1: wait for the remote endpoint of the CVSD codec,
	   ``endpoint.show <endpoint>``.

:Expected:
	1. ``Connection successful``.
	2. ``[NEW] Endpoint /org/bluez/hci0/dev_XX/.../sep1`` on both hosts.
	   On host0, ``UUID: Handsfree (0000111e-...)`` and the ``Device``
	   of host1. On host1, ``UUID: Handsfree Audio Gateway
	   (0000111f-...)`` and the ``Device`` of host0.

test_hfp_sco[hf-cvsd], test_hfp_sco[ag-cvsd]
--------------------------------------------

:Setup: As test_hfp_connect, with a CVSD endpoint on each host.

:Steps:
	1. The initiator (host0 for the HF, host1 for the AG) waits for its
	   remote endpoint ``sep1`` and runs ``endpoint.config <sep1>
	   <local endpoint>``.
	2. Both hosts: ``transport.show``, then ``transport.acquire``.
	3. The initiator: ``transport.release``.

:Expected:
	1. A ``[NEW] Transport .../sep1/fd0`` on both hosts, then
	   ``Endpoint <sep1> configured`` on the initiator.
	2. ``Codec: 0x01``, the UUID of the endpoint of the host
	   (``Handsfree Audio Gateway`` on host0, ``Handsfree`` on host1),
	   the ``Device`` of the peer, then ``Acquire successful: fd N MTU
	   a:b`` and ``State: active``.
	3. ``Release successful``.

:Notes: The HF requests the audio connection with ``AT+BCC``, and the
	AG selects CVSD with ``+BCS: 1``, confirmed by ``AT+BCS=1``, and
	connects SCO. When the AG initiates, it sends ``+BCS: 1`` itself.

test_hfp_sco[hf-msbc], test_hfp_sco[ag-msbc]
--------------------------------------------

:Setup: As test_hfp_sco[hf-cvsd], with CVSD and mSBC endpoints on
	each host.

:Steps: As test_hfp_sco[hf-cvsd], with the ``sep2`` remote endpoint.

:Expected: As test_hfp_sco[hf-cvsd], with a transport
	``.../sep2/fd0`` and ``Codec: 0x02`` (mSBC).

:Notes: The SCO link uses the transparent voice setting. When the AG
	initiates, the AG selects the codec of the configured endpoint if
	the HF listed it in ``AT+BAC``.

test_hfp_sco_msbc_to_cvsd
-------------------------

:Setup: As test_hfp_connect, with CVSD and mSBC endpoints on the HF and
	only a CVSD endpoint on the AG.

:Steps: host0: ``endpoint.config`` of the remote mSBC endpoint ``sep2``,
	then ``transport.show`` and ``transport.acquire`` on both hosts.

:Expected: A transport ``Codec: 0x01`` (CVSD) on both hosts, as the AG
	does not support mSBC.

:Notes: The HF follows the codec selected by the AG, whatever the
	endpoint configured.
