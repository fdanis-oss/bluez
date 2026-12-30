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

Calls and audio connection (SCO) are not covered yet.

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
