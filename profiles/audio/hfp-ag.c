/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 *
 *  BlueZ - Bluetooth protocol stack for Linux
 *
 *  Copyright (C) 2014  Intel Corporation. All rights reserved.
 *  Copyright © 2025 Collabora Ltd.
 *
 *
 */

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <stdint.h>

#include <glib.h>

#include "bluetooth/bluetooth.h"
#include "bluetooth/sdp.h"
#include "bluetooth/sdp_lib.h"
#include "bluetooth/uuid.h"

#include "btio/btio.h"
#include "src/adapter.h"
#include "src/btd.h"
#include "src/device.h"
#include "src/log.h"
#include "src/plugin.h"
#include "src/profile.h"
#include "src/service.h"
#include "src/shared/hfp.h"

#include "hfp-sco.h"

#define HFP_AG_VERSION		0x0109
#define HFP_AG_DEFAULT_CHANNEL	13

#define HFP_AG_SDP_3WAY					0x0001
#define HFP_AG_SDP_ECNR					0x0002
#define HFP_AG_SDP_VOICE_RECOGNITION			0x0004
#define HFP_AG_SDP_IN_BAND_RING_TONE			0x0008
#define HFP_AG_SDP_ATTACH_VOICE_TAG			0x0010
#define HFP_AG_SDP_WIDE_BAND_SPEECH			0x0020
#define HFP_AG_SDP_ENHANCED_VOICE_RECOGNITION_STATUS	0x0040
#define HFP_AG_SDP_VOICE_RECOGNITION_TEXT		0x0080
#define HFP_AG_SDP_SUPER_WIDE_BAND_SPEECH		0x0100

#define HFP_AG_SDP_FEATURES ( \
	HFP_AG_SDP_ECNR | \
	HFP_AG_SDP_IN_BAND_RING_TONE | \
	HFP_AG_SDP_WIDE_BAND_SPEECH \
)

#define HFP_AG_FEATURES	( \
	HFP_AG_FEAT_ECNR | \
	HFP_AG_FEAT_IN_BAND_RING_TONE | \
	HFP_AG_FEAT_ENHANCED_CALL_STATUS | \
	HFP_AG_FEAT_CODEC_NEGOTIATION | \
	HFP_AG_FEAT_ESCO_S4_T2 \
)

struct hfp_ag_device {
	struct btd_service	*service;
	uint16_t		version;
	GIOChannel		*io;
	struct hfp_gw		*gw;
	struct hfp_sco		sco;
	unsigned int		ref_count;
};

struct hfp_ag_server {
	struct btd_adapter	*adapter;
	GIOChannel		*io;
	uint32_t		record_id;
};

static GSList *servers;

static void hfp_gw_debug(const char *str, void *user_data)
{
	DBG_IDX(0xffff, "%s", str);
}

static struct hfp_ag_server *find_server(GSList *list, struct btd_adapter *a)
{
	for (; list; list = list->next) {
		struct hfp_ag_server *server = list->data;

		if (server->adapter == a)
			return server;
	}

	return NULL;
}

static void device_unref(struct hfp_ag_device *dev)
{
	if (--dev->ref_count)
		return;

	g_free(dev);
}

static void device_destroy(struct hfp_ag_device *dev)
{
	DBG("%s", device_get_path(btd_service_get_device(dev->service)));

	hfp_sco_cleanup(&dev->sco);

	if (dev->gw) {
		hfp_gw_unref(dev->gw);
		dev->gw = NULL;
	} else if (dev->io) {
		/*
		 * No gw yet: force-close the pending connection so a
		 * queued BTIO watch fails instead of completing a stale
		 * attempt once dev->io is cleared below (see
		 * connect_watch_cb()).
		 */
		g_io_channel_shutdown(dev->io, TRUE, NULL);
	}

	if (dev->io) {
		g_io_channel_unref(dev->io);
		dev->io = NULL;
	}
}

static uint32_t hfp_ag_get_features(void *user_data)
{
	return HFP_AG_FEATURES;
}

static void hfp_ag_session_ready_cb(enum hfp_result res, enum hfp_error cme_err,
							void *user_data)
{
	struct hfp_ag_device *dev = user_data;

	if (res != HFP_RESULT_OK) {
		error("Session setup error: %d, dropping connection", res);
		hfp_gw_disconnect(dev->gw);
		return;
	}

	DBG("%s: Session setup complete",
		device_get_path(btd_service_get_device(dev->service)));

	hfp_sco_register_endpoints(&dev->sco);
}

static void hfp_ag_get_indicators_cb(bool *service, bool *call,
				uint8_t *callsetup, uint8_t *callheld,
				uint8_t *signal, bool *roam, void *user_data)
{
	*service = true;
	*call = false;
	*callsetup = 0;
	*callheld = 0;
	*signal = 5;
	*roam = false;
}

static const char *hfp_ag_get_operator_name(void *user_data)
{
	return "BlueZ";
}

static uint8_t hfp_ag_get_calls_status(void *user_data,
						struct hfp_gw_call ***calls)
{
	return 0;
}

static void hfp_ag_codec_selected(uint8_t codec, void *user_data)
{
	struct hfp_ag_device *dev = user_data;

	DBG("codec %u", codec);

	if (dev->sco.pending_connect)
		hfp_sco_connect_io(dev->sco.pending_connect);
}

static void hfp_ag_codec_connection_requested(void *user_data)
{
	struct hfp_ag_device *dev = user_data;

	DBG("");

	if (dev->sco.pending_connect)
		return;

	hfp_sco_start(&dev->sco, NULL, NULL, NULL);
}

static struct hfp_gw_callbacks gw_session_callbacks = {
	.get_features = hfp_ag_get_features,
	.session_ready = hfp_ag_session_ready_cb,
	.get_indicators = hfp_ag_get_indicators_cb,
	.get_operator_name = hfp_ag_get_operator_name,
	.get_calls_status = hfp_ag_get_calls_status,
	.codec_selected = hfp_ag_codec_selected,
	.codec_connection_requested = hfp_ag_codec_connection_requested,
};

static bool hfp_ag_request_codec(struct hfp_sco *sco,
					struct hfp_sco_connect *conn)
{
	struct hfp_ag_device *dev = sco->user_data;
	uint16_t codecs[UINT8_MAX];
	uint8_t i, n;
	uint8_t codec = HFP_CODEC_CVSD;

	if (!dev->gw)
		return false;

	n = hfp_gw_get_hf_codecs(dev->gw, codecs, UINT8_MAX);
	if (!n)
		return false;

	if (sco->requested_codec) {
		/* The client asked for a codec the HF did not report */
		for (i = 0; i < n; i++)
			if (codecs[i] == sco->requested_codec)
				break;

		if (i == n)
			return false;

		codec = sco->requested_codec;
	} else {
		for (i = 0; i < n; i++) {
			if (codecs[i] != HFP_CODEC_MSBC)
				continue;

			if (hfp_sco_set_codec(sco, HFP_CODEC_MSBC)) {
				codec = HFP_CODEC_MSBC;
				break;
			}
		}

		if (codec == HFP_CODEC_CVSD &&
				!hfp_sco_set_codec(sco, codec))
			return false;
	}

	return hfp_gw_send_bcs(dev->gw, codec);
}

static struct hfp_sco *hfp_ag_get_sco(struct btd_service *service)
{
	struct hfp_ag_device *dev = btd_service_get_user_data(service);

	return dev->gw ? &dev->sco : NULL;
}

static const struct hfp_sco_ops hfp_ag_sco_ops = {
	.uuid		= HFP_HS_UUID,
	.endpoint_uuid	= HFP_AG_UUID,
	.get_sco	= hfp_ag_get_sco,
	.request_codec	= hfp_ag_request_codec,
};

static void hfp_disconnect_watch(void *user_data)
{
	struct hfp_ag_device *dev = user_data;

	DBG("");

	device_destroy(dev);
	btd_service_disconnecting_complete(dev->service, 0);
}

static void connect_cb(GIOChannel *chan, GError *err, gpointer user_data)
{
	struct hfp_ag_device *dev = user_data;

	DBG("");

	if (err) {
		error("%s", err->message);
		goto failed;
	}

	dev->gw = hfp_gw_new(g_io_channel_unix_get_fd(chan));
	if (!dev->gw) {
		error("Could not create hfp gw io");
		/* device_destroy() shuts down the outgoing channel */
		if (chan != dev->io)
			g_io_channel_shutdown(chan, TRUE, NULL);
		goto failed;
	}

	hfp_gw_set_debug(dev->gw, hfp_gw_debug, NULL, NULL);
	g_io_channel_set_close_on_unref(chan, FALSE);

	hfp_gw_set_close_on_unref(dev->gw, true);
	hfp_gw_set_disconnect_handler(dev->gw, hfp_disconnect_watch,
					dev, NULL);
	if (!hfp_gw_session_register(dev->gw, &gw_session_callbacks, dev))
		goto failed;

	btd_service_connecting_complete(dev->service, 0);

	return;

failed:
	device_destroy(dev);
	btd_service_connecting_complete(dev->service, -EIO);
}

/*
 * BTIO may still dispatch a watch for an outgoing connection already
 * cancelled via device_destroy(), e.g. if its fd got reused by an
 * unrelated connection before the stale watch fired. Ignore dispatches
 * for a channel that no longer matches the one being waited on.
 */
static void connect_watch_cb(GIOChannel *chan, GError *err, gpointer user_data)
{
	struct hfp_ag_device *dev = user_data;

	if (chan != dev->io)
		return;

	connect_cb(chan, err, dev);
}

/*
 * Destroy notify for bt_io_connect(), invoked by BTIO exactly once
 * when the connect watch is torn down (success, failure, or
 * cancellation), always after any last dispatch to connect_watch_cb().
 * Releases the reference taken for the watch, which keeps using dev as
 * its callback data until then.
 */
static void connect_destroy_cb(gpointer user_data)
{
	device_unref(user_data);
}

static int hfp_ag_connect(struct btd_service *service)
{
	struct hfp_ag_device *dev;
	struct btd_device *device = btd_service_get_device(service);
	struct btd_profile *p;
	const sdp_record_t *rec;
	sdp_list_t *list = NULL, *protos = NULL;
	sdp_profile_desc_t *desc;
	int channel;
	const bdaddr_t *src, *dst;
	GError *err = NULL;

	DBG("");

	dev = btd_service_get_user_data(service);

	p = btd_service_get_profile(service);
	rec = btd_device_get_record(device, p->remote_uuid);
	if (!rec)
		return -EIO;

	if (sdp_get_profile_descs(rec, &list) == 0) {
		desc = list->data;
		dev->version = desc->version;
	}
	sdp_list_free(list, free);

	if (sdp_get_access_protos(rec, &protos) < 0) {
		error("unable to get access protocols from record");
		return -EIO;
	}

	channel = sdp_get_proto_port(protos, RFCOMM_UUID);
	sdp_list_foreach(protos, (sdp_list_func_t) sdp_list_free, NULL);
	sdp_list_free(protos, NULL);
	if (channel <= 0) {
		error("unable to get RFCOMM channel from record");
		return -EIO;
	}

	src = btd_adapter_get_address(device_get_adapter(device));
	dst = device_get_address(device);
	dev->ref_count++;
	dev->io = bt_io_connect(connect_watch_cb, dev,
		connect_destroy_cb, &err,
		BT_IO_OPT_SOURCE_BDADDR, src,
		BT_IO_OPT_DEST_BDADDR, dst,
		BT_IO_OPT_SEC_LEVEL, BT_IO_SEC_MEDIUM,
		BT_IO_OPT_CHANNEL, channel,
		BT_IO_OPT_INVALID);
	if (dev->io == NULL) {
		error("unable to start connection");
		g_error_free(err);
		dev->ref_count--;
		return -EIO;
	}

	return 0;
}

static int hfp_ag_disconnect(struct btd_service *service)
{
	struct hfp_ag_device *dev;

	DBG("");

	dev = btd_service_get_user_data(service);

	if (dev->gw)
		hfp_gw_disconnect(dev->gw);

	device_destroy(dev);
	btd_service_disconnecting_complete(service, 0);

	return 0;
}

static int hfp_ag_probe(struct btd_service *service)
{
	struct btd_device *device = btd_service_get_device(service);
	const char *path = device_get_path(device);
	struct hfp_ag_device *dev;

	DBG("%s", path);

	dev = g_new0(struct hfp_ag_device, 1);
	if (!dev)
		return -EINVAL;

	dev->ref_count = 1;
	dev->service = btd_service_ref(service);
	hfp_sco_init(&dev->sco, &hfp_ag_sco_ops, device, path, dev);
	btd_service_set_user_data(service, dev);

	return 0;
}

static void hfp_ag_remove(struct btd_service *service)
{
	struct btd_device *device = btd_service_get_device(service);
	const char *path = device_get_path(device);
	struct hfp_ag_device *dev;

	DBG("%s", path);

	dev = btd_service_get_user_data(service);

	device_destroy(dev);
	hfp_sco_deinit(&dev->sco);
	btd_service_unref(service);

	/* A pending connect watch may still hold a reference to dev */
	device_unref(dev);
}

static sdp_record_t *hfp_ag_record(void)
{
	sdp_record_t *record;
	uuid_t root_uuid, hfphf, genericaudio, l2cap, rfcomm;
	sdp_list_t *root, *svclass_id, *aproto, *proto[2], *apseq, *pfseq;
	sdp_data_t *channel, *features;
	uint8_t hf_channel = HFP_AG_DEFAULT_CHANNEL;
	sdp_profile_desc_t profile;
	uint16_t feat = HFP_AG_SDP_FEATURES;

	record = sdp_record_alloc();
	if (!record) {
		error("Unable to allocate new service record");
		return NULL;
	}

	sdp_uuid16_create(&root_uuid, PUBLIC_BROWSE_GROUP);
	root = sdp_list_append(NULL, &root_uuid);
	sdp_set_browse_groups(record, root);

	/* Service Class ID List */
	sdp_uuid16_create(&hfphf, HANDSFREE_AGW_SVCLASS_ID);
	svclass_id = sdp_list_append(NULL, &hfphf);
	sdp_uuid16_create(&genericaudio, GENERIC_AUDIO_SVCLASS_ID);
	svclass_id = sdp_list_append(svclass_id, &genericaudio);
	sdp_set_service_classes(record, svclass_id);

	/* Protocol Descriptor List */
	sdp_uuid16_create(&l2cap, L2CAP_UUID);
	proto[0] = sdp_list_append(NULL, &l2cap);
	apseq = sdp_list_append(NULL, proto[0]);

	sdp_uuid16_create(&rfcomm, RFCOMM_UUID);
	proto[1] = sdp_list_append(NULL, &rfcomm);
	channel = sdp_data_alloc(SDP_UINT8, &hf_channel);
	proto[1] = sdp_list_append(proto[1], channel);
	apseq = sdp_list_append(apseq, proto[1]);

	aproto = sdp_list_append(NULL, apseq);
	sdp_set_access_protos(record, aproto);

	/* Bluetooth Profile Descriptor List */
	sdp_uuid16_create(&profile.uuid, HANDSFREE_PROFILE_ID);
	profile.version = HFP_AG_VERSION;
	pfseq = sdp_list_append(NULL, &profile);
	sdp_set_profile_descs(record, pfseq);

	sdp_set_info_attr(record, "Hands-Free Voice gateway", NULL, NULL);

	features = sdp_data_alloc(SDP_UINT16, &feat);
	sdp_attr_add(record, SDP_ATTR_SUPPORTED_FEATURES, features);

	free(channel);
	sdp_list_free(proto[0], NULL);
	sdp_list_free(proto[1], NULL);
	sdp_list_free(pfseq, NULL);
	sdp_list_free(aproto, NULL);
	sdp_list_free(apseq, NULL);
	sdp_list_free(svclass_id, NULL);
	sdp_list_free(root, NULL);

	return record;
}

static void server_connect_cb(GIOChannel *chan, GError *err, gpointer data)
{
	uint8_t channel;
	bdaddr_t src, dst;
	char address[18];
	GError *gerr = NULL;
	struct btd_adapter *adapter;
	struct btd_device *device;
	struct btd_service *service;
	struct hfp_ag_device *dev;
	const sdp_record_t *rec;
	sdp_list_t *list = NULL;
	sdp_profile_desc_t *desc;

	if (err) {
		error("%s", err->message);
		return;
	}

	bt_io_get(chan, &gerr,
			BT_IO_OPT_SOURCE_BDADDR, &src,
			BT_IO_OPT_DEST_BDADDR, &dst,
			BT_IO_OPT_CHANNEL, &channel,
			BT_IO_OPT_INVALID);
	if (gerr) {
		error("%s", gerr->message);
		g_error_free(gerr);
		goto failed;
	}

	ba2str(&dst, address);
	DBG("Incoming connection from %s on Channel %d", address, channel);

	adapter = adapter_find(&src);
	if (!adapter)
		goto failed;

	device = btd_adapter_find_device(adapter, &dst, BDADDR_BREDR);
	if (!device)
		goto failed;

	service = btd_device_get_service(device, HFP_HS_UUID);
	if (!service)
		goto failed;

	dev = btd_service_get_user_data(service);
	if (dev->gw || dev->io) {
		error("Device %s already has a connection", address);
		goto failed;
	}

	rec = btd_device_get_record(device, HFP_HS_UUID);
	if (!rec)
		goto failed;

	if (sdp_get_profile_descs(rec, &list) == 0) {
		desc = list->data;
		dev->version = desc->version;
	}
	sdp_list_free(list, free);

	connect_cb(chan, err, dev);

	return;

failed:
	g_io_channel_shutdown(chan, TRUE, NULL);
}

static GIOChannel *server_socket(struct btd_adapter *adapter)
{
	GIOChannel *io;
	GError *err = NULL;

	io = bt_io_listen(server_connect_cb, NULL, NULL, NULL, &err,
		BT_IO_OPT_SOURCE_BDADDR,
		btd_adapter_get_address(adapter),
		BT_IO_OPT_CHANNEL, HFP_AG_DEFAULT_CHANNEL,
		BT_IO_OPT_SEC_LEVEL, BT_IO_SEC_MEDIUM,
		BT_IO_OPT_INVALID);
	if (!io) {
		error("%s", err->message);
		g_error_free(err);
	}

	return io;
}

static int hfp_ag_adapter_probe(struct btd_profile *p,
				struct btd_adapter *adapter)
{
	struct hfp_ag_server *server;
	sdp_record_t *record;

	DBG("path %s", adapter_get_path(adapter));

	server = find_server(servers, adapter);
	if (server != NULL)
		return 0;

	server = g_new0(struct hfp_ag_server, 1);

	server->io = server_socket(adapter);
	if (!server->io) {
		g_free(server);
		return -1;
	}

	record = hfp_ag_record();
	if (!record) {
		error("Unable to allocate new service record");
		g_io_channel_shutdown(server->io, TRUE, NULL);
		g_io_channel_unref(server->io);
		g_free(server);
		return -1;
	}

	if (adapter_service_add(adapter, record) < 0) {
		error("Unable to register HFP AG service record");
		sdp_record_free(record);
		g_io_channel_shutdown(server->io, TRUE, NULL);
		g_io_channel_unref(server->io);
		g_free(server);
		return -1;
	}
	server->record_id = record->handle;

	server->adapter = btd_adapter_ref(adapter);

	servers = g_slist_append(servers, server);

	return 0;
}

static void hfp_ag_adapter_remove(struct btd_profile *p,
				struct btd_adapter *adapter)
{
	struct hfp_ag_server *server;

	DBG("path %s", adapter_get_path(adapter));

	server = find_server(servers, adapter);
	if (!server)
		return;

	if (server->io) {
		g_io_channel_shutdown(server->io, TRUE, NULL);
		g_io_channel_unref(server->io);
	}

	if (server->record_id != 0) {
		adapter_service_remove(adapter, server->record_id);
		server->record_id = 0;
	}

	servers = g_slist_remove(servers, server);

	btd_adapter_unref(server->adapter);
	g_free(server);
}

static struct btd_profile hfp_ag_profile = {
	.name		= "hfp-ag",
	.priority	= BTD_PROFILE_PRIORITY_MEDIUM,

	.remote_uuid	= HFP_HS_UUID,
	.device_probe	= hfp_ag_probe,
	.device_remove	= hfp_ag_remove,

	.auto_connect	= true,

	.connect	= hfp_ag_connect,
	.disconnect	= hfp_ag_disconnect,

	.adapter_probe  = hfp_ag_adapter_probe,
	.adapter_remove = hfp_ag_adapter_remove,

	.experimental	= true,
};

static int hfp_ag_init(void)
{
	hfp_sco_register(&hfp_ag_sco_ops);

	return btd_profile_register(&hfp_ag_profile);
}

static void hfp_ag_exit(void)
{
	btd_profile_unregister(&hfp_ag_profile);
	hfp_sco_unregister(&hfp_ag_sco_ops);
}

BLUETOOTH_PLUGIN_DEFINE(hfpag, VERSION, BLUETOOTH_PLUGIN_PRIORITY_DEFAULT,
		hfp_ag_init, hfp_ag_exit)
