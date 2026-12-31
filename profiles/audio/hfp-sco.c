// SPDX-License-Identifier: GPL-2.0-or-later
/*
 *
 *  BlueZ - Bluetooth protocol stack for Linux
 *
 *  Copyright © 2025 Collabora Ltd.
 *
 *
 */

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#define _GNU_SOURCE

#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
#include <string.h>
#include <strings.h>

#include <stdint.h>

#include <glib.h>

#include "bluetooth/bluetooth.h"
#include "bluetooth/uuid.h"

#include "gdbus/gdbus.h"

#include "btio/btio.h"
#include "src/adapter.h"
#include "src/dbus-common.h"
#include "src/device.h"
#include "src/error.h"
#include "src/log.h"
#include "src/service.h"

#include "hfp-sco.h"
#include "media.h"

#define MEDIA_ENDPOINT_INTERFACE "org.bluez.MediaEndpoint1"

/* Seconds to wait for the peer to confirm the codec selection */
#define HFP_SCO_CODEC_TIMEOUT	5

struct hfp_sco_connect {
	struct hfp_sco *sco;
	void (*cb)(int status, void *data);
	void *cb_user_data;
	const void *resume_token;
	GIOChannel *io;
	guint source_id;
	unsigned int ref_count;
	bool completed;
};

/* SCO listener of an adapter, shared by all the HFP roles */
struct hfp_sco_server {
	struct btd_adapter	*adapter;
	GIOChannel		*io;
	GSList			*endpoints;
};

static GSList *servers;
static GSList *roles;

static struct hfp_sco_server *find_server(struct btd_adapter *adapter)
{
	GSList *l;

	for (l = servers; l; l = l->next) {
		struct hfp_sco_server *server = l->data;

		if (server->adapter == adapter)
			return server;
	}

	return NULL;
}

static struct media_endpoint *find_endpoint(struct hfp_sco_server *server,
					const char *uuid, uint8_t codec)
{
	GSList *l;

	if (!server)
		return NULL;

	for (l = server->endpoints; l; l = l->next) {
		struct media_endpoint *ep = l->data;

		if (strcasecmp(media_endpoint_get_uuid(ep), uuid))
			continue;

		if (media_endpoint_get_codec(ep) == codec)
			return ep;
	}

	return NULL;
}

static struct media_endpoint *find_endpoint_path(
					struct hfp_sco_server *server,
					const char *uuid, const char *path)
{
	GSList *l;

	if (!server)
		return NULL;

	for (l = server->endpoints; l; l = l->next) {
		struct media_endpoint *ep = l->data;

		if (strcasecmp(media_endpoint_get_uuid(ep), uuid))
			continue;

		if (!strcmp(media_endpoint_get_path(ep), path))
			return ep;
	}

	return NULL;
}

/* The endpoint chosen by the client if still registered, else the first one
 * for the codec.
 */
static struct media_endpoint *sco_find_endpoint(struct hfp_sco *sco,
					struct hfp_sco_server *server)
{
	struct media_endpoint *ep;

	if (sco->ep_path) {
		ep = find_endpoint_path(server, sco->ops->uuid, sco->ep_path);
		if (ep && media_endpoint_get_codec(ep) == sco->codec)
			return ep;
	}

	return find_endpoint(server, sco->ops->uuid, sco->codec);
}

static struct hfp_sco *find_sco(struct btd_device *device)
{
	struct hfp_sco *found = NULL;
	GSList *l;

	for (l = roles; l; l = l->next) {
		const struct hfp_sco_ops *ops = l->data;
		struct btd_service *service;
		struct hfp_sco *sco;

		service = btd_device_get_service(device, ops->uuid);
		if (!service)
			continue;

		sco = ops->get_sco(service);
		if (!sco)
			continue;

		/* Both roles may exist, prefer the one waiting for SCO */
		if (sco->pending_connect)
			return sco;

		if (!found)
			found = sco;
	}

	return found;
}

static char *make_endpoint_path(struct hfp_sco *sco, uint8_t codec)
{
	char *path;

	if (asprintf(&path, "%s/sep%u", sco->path, codec) < 0) {
		error("Could not allocate path for remote %s",
						device_get_path(sco->device));
		return NULL;
	}

	return path;
}

static struct hfp_sco_connect *connect_ref(struct hfp_sco_connect *conn)
{
	conn->ref_count++;

	return conn;
}

static void connect_unref(gpointer data)
{
	struct hfp_sco_connect *conn = data;

	if (--conn->ref_count)
		return;

	g_free(conn);
}

void hfp_sco_connect_complete(struct hfp_sco_connect *conn, int status)
{
	if (!conn || conn->completed)
		return;

	conn->completed = true;
	conn->sco->requested_codec = 0;

	if (conn->source_id) {
		g_source_remove(conn->source_id);
		conn->source_id = 0;
	}

	if (conn->sco->pending_connect == conn)
		conn->sco->pending_connect = NULL;

	if (conn->io) {
		g_io_channel_unref(conn->io);
		conn->io = NULL;
	}

	if (conn->cb)
		conn->cb(status, conn->cb_user_data);

	connect_unref(conn);
}

static gboolean sco_io_cb(GIOChannel *chan, GIOCondition cond, void *data)
{
	struct hfp_sco *sco = data;

	if (cond & G_IO_NVAL)
		return FALSE;

	DBG("sco connection released");
	sco->watch_id = 0;
	g_io_channel_shutdown(sco->io, TRUE, NULL);
	g_io_channel_unref(sco->io);
	sco->io = NULL;

	/* The remote end hung up the SCO connection instead of us
	 * releasing it locally, e.g. via Suspend/Release on the media
	 * transport. Notify the transport so it can update its state
	 * and release/suspend accordingly.
	 */
	if (sco->closed_cb)
		sco->closed_cb(sco, sco->closed_data);

	return FALSE;
}

static void sco_close(struct hfp_sco *sco)
{
	if (sco->watch_id) {
		g_source_remove(sco->watch_id);
		sco->watch_id = 0;
	}

	if (!sco->io)
		return;

	g_io_channel_shutdown(sco->io, TRUE, NULL);
	g_io_channel_unref(sco->io);
	sco->io = NULL;
}

static void sco_connect_cb(GIOChannel *io, GError *err, gpointer user_data)
{
	struct hfp_sco_connect *conn = user_data;
	struct hfp_sco *sco;
	struct hfp_sco_server *server;
	struct media_endpoint *endpoint;
	bdaddr_t src, dst;
	char addr[18];
	uint16_t handle;
	uint16_t imtu, omtu;
	char *path;

	if (conn->completed) {
		if (io)
			g_io_channel_shutdown(io, TRUE, NULL);
		return;
	}

	sco = conn->sco;

	if (err) {
		error("Connecting failed: %s\n", err->message);
		hfp_sco_connect_complete(conn, -EIO);
		return;
	}

	if (!bt_io_get(io, &err,
			BT_IO_OPT_SOURCE_BDADDR, &src,
			BT_IO_OPT_DEST_BDADDR, &dst,
			BT_IO_OPT_DEST, addr,
			BT_IO_OPT_HANDLE, &handle,
			BT_IO_OPT_IMTU, &imtu,
			BT_IO_OPT_OMTU, &omtu,
			BT_IO_OPT_INVALID)) {
		error("Unable to get destination address: %s\n", err->message);
		g_clear_error(&err);
		hfp_sco_connect_complete(conn, -EIO);
		return;
	}

	DBG("Successfully connected to %s. handle=%u imtu=%u omtu=%u",
						addr, handle, imtu, omtu);

	server = find_server(device_get_adapter(sco->device));
	endpoint = sco_find_endpoint(sco, server);
	if (!endpoint) {
		hfp_sco_connect_complete(conn, -EIO);
		return;
	}

	path = make_endpoint_path(sco, sco->codec);
	if (!path) {
		hfp_sco_connect_complete(conn, -ENOMEM);
		return;
	}

	if (!hfp_sco_set_configuration(endpoint, path, sco)) {
		free(path);
		hfp_sco_connect_complete(conn, -EIO);
		return;
	}
	free(path);

	sco->imtu = imtu;
	sco->omtu = omtu;
	sco->io = g_io_channel_ref(io);
	sco->watch_id = g_io_add_watch(io, G_IO_ERR | G_IO_HUP | G_IO_NVAL,
						(GIOFunc) sco_io_cb, sco);

	hfp_sco_connect_complete(conn, 0);
}

static int sco_voice(struct hfp_sco *sco)
{
	return sco->codec == HFP_CODEC_CVSD ? BT_VOICE_CVSD_16BIT :
							BT_VOICE_TRANSPARENT;
}

static void confirm_cb(GIOChannel *io, gpointer user_data)
{
	bdaddr_t src, dst;
	char address[18];
	struct btd_adapter *adapter;
	struct btd_device *device;
	struct hfp_sco *sco = NULL;
	struct hfp_sco_connect *conn;
	int voice;
	GError *err = NULL;

	if (!bt_io_get(io, &err,
			BT_IO_OPT_SOURCE_BDADDR, &src,
			BT_IO_OPT_DEST_BDADDR, &dst,
			BT_IO_OPT_DEST, address,
			BT_IO_OPT_INVALID)) {
		error("Unable to get destination address: %s", err->message);
		g_clear_error(&err);
		goto drop;
	}

	DBG("Incoming SCO connection from %s", address);

	adapter = adapter_find(&src);
	if (!adapter)
		goto drop;

	device = btd_adapter_find_device(adapter, &dst, BDADDR_BREDR);
	if (!device)
		goto drop;

	sco = find_sco(device);
	if (!sco)
		goto drop;

	conn = sco->pending_connect;
	if (!conn) {
		conn = g_new0(struct hfp_sco_connect, 1);
		conn->sco = sco;
		conn->ref_count = 1;
		sco->pending_connect = conn;
	} else if (conn->source_id) {
		g_source_remove(conn->source_id);
		conn->source_id = 0;
	}

	voice = sco_voice(sco);

	if (!bt_io_set(io, &err, BT_IO_OPT_VOICE, voice, BT_IO_OPT_INVALID)) {
		error("Could not set voice settings on SCO IO: %s",
								err->message);
		g_error_free(err);
		goto drop;
	}

	if (!bt_io_accept(io, sco_connect_cb, connect_ref(conn),
						connect_unref, &err)) {
		connect_unref(conn);
		error("bt_io_accept() failed: %s", err->message);
		g_error_free(err);
		goto drop;
	}

	return;

drop:
	if (sco && sco->pending_connect)
		hfp_sco_connect_complete(sco->pending_connect, -EIO);
	g_io_channel_shutdown(io, TRUE, NULL);
}

void hfp_sco_register(const struct hfp_sco_ops *ops)
{
	roles = g_slist_append(roles, (void *) ops);
}

void hfp_sco_unregister(const struct hfp_sco_ops *ops)
{
	roles = g_slist_remove(roles, ops);
}

void hfp_sco_init(struct hfp_sco *sco, const struct hfp_sco_ops *ops,
				struct btd_device *device, const char *path,
				void *user_data)
{
	sco->ops = ops;
	sco->device = device;
	sco->user_data = user_data;
	sco->path = g_strdup(path);
	/* Use CVSD codec by default */
	sco->codec = HFP_CODEC_CVSD;
}

void hfp_sco_deinit(struct hfp_sco *sco)
{
	g_free(sco->path);
	sco->path = NULL;
	g_free(sco->ep_path);
	sco->ep_path = NULL;
}

bool hfp_sco_listen(struct btd_adapter *adapter, void *endpoint)
{
	struct hfp_sco_server *server;
	GError *err = NULL;

	DBG("path %s, codec %u", adapter_get_path(adapter),
					media_endpoint_get_codec(endpoint));

	server = find_server(adapter);
	if (!server) {
		server = g_new0(struct hfp_sco_server, 1);
		server->adapter = adapter;
		servers = g_slist_append(servers, server);
	}

	server->endpoints = g_slist_append(server->endpoints, endpoint);

	if (server->io)
		return true;

	server->io = bt_io_listen(NULL, confirm_cb, NULL, NULL,
				&err,
				BT_IO_OPT_SOURCE_BDADDR,
				btd_adapter_get_address(adapter),
				BT_IO_OPT_INVALID);
	if (server->io) {
		DBG("SCO server started");
		return true;
	}

	error("%s", err->message);
	g_error_free(err);

	server->endpoints = g_slist_remove(server->endpoints, endpoint);
	if (!server->endpoints) {
		servers = g_slist_remove(servers, server);
		g_free(server);
	}

	return false;
}

void hfp_sco_remove(struct btd_adapter *adapter, void *endpoint)
{
	struct hfp_sco_server *server;

	DBG("path %s, codec %u", adapter_get_path(adapter),
					media_endpoint_get_codec(endpoint));

	server = find_server(adapter);
	if (!server) {
		error("No server for %s codec %u", adapter_get_path(adapter),
					media_endpoint_get_codec(endpoint));
		return;
	}

	server->endpoints = g_slist_remove(server->endpoints, endpoint);
	if (server->endpoints)
		return;

	g_io_channel_shutdown(server->io, TRUE, NULL);
	g_io_channel_unref(server->io);
	DBG("SCO server stopped");

	servers = g_slist_remove(servers, server);
	g_free(server);
}

static gboolean get_uuid(const GDBusPropertyTable *property,
					DBusMessageIter *iter, void *data)
{
	struct hfp_sco *sco = data;

	dbus_message_iter_append_basic(iter, DBUS_TYPE_STRING,
						&sco->ops->endpoint_uuid);

	return TRUE;
}

static gboolean get_device(const GDBusPropertyTable *property,
					DBusMessageIter *iter, void *data)
{
	struct hfp_sco *sco = data;
	const char *path = device_get_path(sco->device);

	dbus_message_iter_append_basic(iter, DBUS_TYPE_OBJECT_PATH, &path);

	return TRUE;
}

static void ep_set_configuration_complete(int status, void *user_data)
{
	DBusMessage *msg = user_data;
	DBusMessage *reply;

	if (status)
		reply = btd_error_failed(msg, strerror(-status));
	else
		reply = dbus_message_new_method_return(msg);

	g_dbus_send_message(btd_get_dbus_connection(), reply);
	dbus_message_unref(msg);
}

static int ep_get_codec(DBusMessage *msg)
{
	const char *p = strrchr(dbus_message_get_path(msg), '/');
	char *end;
	unsigned long codec;

	if (!p || strncmp(p, "/sep", 4))
		return -EINVAL;

	codec = strtoul(p + 4, &end, 10);
	if (*end || !codec || codec > UINT8_MAX)
		return -EINVAL;

	return codec;
}

/* The client configures the remote endpoint, which sets up SCO with the
 * endpoint's codec. The transport is then created as for incoming SCO.
 */
static DBusMessage *ep_set_configuration(DBusConnection *conn,
					DBusMessage *msg, void *user_data)
{
	struct hfp_sco *sco = user_data;
	struct hfp_sco_server *server;
	struct media_endpoint *prev, *ep = NULL;
	DBusMessageIter iter;
	const char *path;
	int codec;

	if (!dbus_message_iter_init(msg, &iter) ||
			dbus_message_iter_get_arg_type(&iter) !=
						DBUS_TYPE_OBJECT_PATH)
		return btd_error_invalid_args(msg);

	dbus_message_iter_get_basic(&iter, &path);

	codec = ep_get_codec(msg);
	if (codec < 0)
		return btd_error_invalid_args(msg);

	server = find_server(device_get_adapter(sco->device));

	/* "/" selects the first local endpoint for the codec */
	if (strcmp(path, "/")) {
		ep = find_endpoint_path(server, sco->ops->uuid, path);
		if (!ep || media_endpoint_get_codec(ep) != codec)
			return btd_error_invalid_args(msg);
	} else {
		ep = find_endpoint(server, sco->ops->uuid, codec);
		if (!ep)
			return btd_error_not_supported(msg);
		path = NULL;
	}

	if (sco->pending_connect)
		return btd_error_in_progress(msg);

	/* The transport of a previously chosen endpoint is no longer valid */
	prev = sco_find_endpoint(sco, server);
	if (prev && prev != ep) {
		if (sco->io)
			sco_close(sco);
		hfp_sco_clear_configuration(prev, sco->device);
	}

	g_free(sco->ep_path);
	sco->ep_path = g_strdup(path);

	/* The existing SCO link uses another codec */
	if (sco->io && sco->codec != codec)
		sco_close(sco);

	if (!hfp_sco_set_codec(sco, codec))
		return btd_error_not_supported(msg);

	sco->requested_codec = codec;

	if (!hfp_sco_start(sco, ep_set_configuration_complete,
						dbus_message_ref(msg), NULL)) {
		dbus_message_unref(msg);
		sco->requested_codec = 0;
		return btd_error_failed(msg, "Unable to set up SCO");
	}

	return NULL;
}

static const GDBusMethodTable ep_methods[] = {
	{ GDBUS_EXPERIMENTAL_ASYNC_METHOD("SetConfiguration",
			GDBUS_ARGS({ "endpoint", "o" },
					{ "properties", "a{sv}" }),
			NULL, ep_set_configuration) },
	{ },
};

static const GDBusPropertyTable ep_properties[] = {
	{ "UUID", "s", get_uuid, NULL, NULL,
					G_DBUS_PROPERTY_FLAG_EXPERIMENTAL },
	{ "Device", "o", get_device, NULL, NULL,
					G_DBUS_PROPERTY_FLAG_EXPERIMENTAL },
	{ }
};

void hfp_sco_register_endpoints(struct hfp_sco *sco)
{
	struct hfp_sco_server *server;
	GSList *l;

	server = find_server(device_get_adapter(sco->device));
	if (!server)
		return;

	for (l = server->endpoints; l; l = l->next) {
		struct media_endpoint *ep = l->data;
		char *path;

		if (strcasecmp(media_endpoint_get_uuid(ep), sco->ops->uuid))
			continue;

		path = make_endpoint_path(sco, media_endpoint_get_codec(ep));
		if (!path)
			continue;

		if (!g_dbus_register_interface(btd_get_dbus_connection(), path,
					MEDIA_ENDPOINT_INTERFACE, ep_methods,
					NULL, ep_properties, sco, NULL)) {
			error("Could not register remote ep %s", path);
			free(path);
			continue;
		}

		sco->ep_paths = g_slist_append(sco->ep_paths, g_strdup(path));
		free(path);
	}
}

/*
 * Local endpoints may be unregistered before the device, so unexport the
 * paths that were actually exported rather than deriving them from the
 * current endpoint list.
 */
static void unregister_endpoints(struct hfp_sco *sco)
{
	GSList *l;

	for (l = sco->ep_paths; l; l = l->next)
		g_dbus_unregister_interface(btd_get_dbus_connection(), l->data,
						MEDIA_ENDPOINT_INTERFACE);

	g_slist_free_full(sco->ep_paths, g_free);
	sco->ep_paths = NULL;
}

void hfp_sco_cleanup(struct hfp_sco *sco)
{
	struct hfp_sco_server *server;
	struct hfp_sco_connect *conn = sco->pending_connect;

	if (conn) {
		if (conn->source_id) {
			g_source_remove(conn->source_id);
			conn->source_id = 0;
		}

		if (conn->io)
			g_io_channel_shutdown(conn->io, TRUE, NULL);

		hfp_sco_connect_complete(conn, -ENOTCONN);
	}

	sco_close(sco);

	server = find_server(device_get_adapter(sco->device));
	if (server) {
		struct media_endpoint *ep;

		/* Destroy the MediaTransport1 created for this device's SCO
		 * audio, if any, so it does not linger after the device is
		 * gone.
		 */
		ep = sco_find_endpoint(sco, server);
		if (ep)
			hfp_sco_clear_configuration(ep, sco->device);
	}

	unregister_endpoints(sco);
}

bool hfp_sco_set_codec(struct hfp_sco *sco, uint8_t codec)
{
	struct hfp_sco_server *server;

	DBG("Selecting codec: %u", codec);

	server = find_server(device_get_adapter(sco->device));
	if (!find_endpoint(server, sco->ops->uuid, codec)) {
		DBG("Unsupported codec: %u", codec);
		return false;
	}

	if (sco->codec != codec) {
		struct media_endpoint *prev;

		/* A device only ever has one SCO connection at a time, so
		 * the previous codec's transport, if any, is no longer
		 * valid.
		 */
		prev = sco_find_endpoint(sco, server);
		if (prev)
			hfp_sco_clear_configuration(prev, sco->device);
	}

	sco->codec = codec;

	return true;
}

uint8_t hfp_sco_get_codecs(struct hfp_sco *sco, uint8_t *codecs,
							uint8_t max_codecs)
{
	struct hfp_sco_server *server;
	GSList *l;
	uint8_t i = 0;

	server = find_server(device_get_adapter(sco->device));
	if (!server)
		return 0;

	for (l = server->endpoints; l && i < max_codecs; l = l->next) {
		struct media_endpoint *ep = l->data;

		if (strcasecmp(media_endpoint_get_uuid(ep), sco->ops->uuid))
			continue;

		codecs[i++] = media_endpoint_get_codec(ep);
	}

	return i;
}

struct btd_device *hfp_sco_get_device(struct hfp_sco *sco)
{
	return sco->device;
}

int hfp_sco_get_fd(struct hfp_sco *sco)
{
	if (!sco->io)
		return -1;

	return g_io_channel_unix_get_fd(sco->io);
}

uint16_t hfp_sco_get_imtu(struct hfp_sco *sco)
{
	return sco->imtu;
}

uint16_t hfp_sco_get_omtu(struct hfp_sco *sco)
{
	return sco->omtu;
}

static gboolean sco_start_cb(gpointer data)
{
	struct hfp_sco_connect *conn = data;

	conn->source_id = 0;
	hfp_sco_connect_complete(conn, 0);

	return FALSE;
}

static gboolean sco_codec_timeout_cb(gpointer data)
{
	struct hfp_sco_connect *conn = data;

	error("Timeout waiting for codec selection");

	conn->source_id = 0;
	hfp_sco_connect_complete(conn, -ETIMEDOUT);

	return FALSE;
}

static bool sco_connect_io(struct hfp_sco_connect *conn)
{
	struct hfp_sco *sco = conn->sco;
	const bdaddr_t *src, *dst;
	GError *err = NULL;
	GIOChannel *io;

	/* The codec is selected, stop waiting for the peer */
	if (conn->source_id) {
		g_source_remove(conn->source_id);
		conn->source_id = 0;
	}

	src = btd_adapter_get_address(device_get_adapter(sco->device));
	dst = device_get_address(sco->device);

	connect_ref(conn);
	io = bt_io_connect(sco_connect_cb, conn, connect_unref, &err,
			BT_IO_OPT_SOURCE_BDADDR, src,
			BT_IO_OPT_DEST_BDADDR, dst,
			BT_IO_OPT_SEC_LEVEL, BT_IO_SEC_MEDIUM,
			BT_IO_OPT_VOICE, sco_voice(sco),
			BT_IO_OPT_INVALID);
	if (!io) {
		error("%s", err->message);
		g_error_free(err);
		connect_unref(conn);
		return false;
	}

	conn->io = io;

	return true;
}

bool hfp_sco_connect_io(struct hfp_sco_connect *conn)
{
	if (sco_connect_io(conn))
		return true;

	hfp_sco_connect_complete(conn, -EIO);

	return false;
}

unsigned int hfp_sco_start(struct hfp_sco *sco, void *cb, void *user_data,
						const void *resume_token)
{
	struct hfp_sco_connect *conn;

	DBG("codec %u", sco->codec);

	if (sco->pending_connect) {
		error("SCO connect already in progress");
		return 0;
	}

	conn = g_new0(struct hfp_sco_connect, 1);
	conn->sco = sco;
	conn->cb = cb;
	conn->cb_user_data = user_data;
	conn->resume_token = resume_token;
	conn->ref_count = 1;
	sco->pending_connect = conn;

	if (!sco->io) {
		/* A transport is bound to its codec, don't let the role pick
		 * another one, which would destroy the transport being resumed.
		 */
		if (resume_token && !sco->requested_codec)
			sco->requested_codec = sco->codec;

		if (sco->ops->request_codec) {
			bool sent;

			/* The request may complete the connect synchronously */
			connect_ref(conn);
			sent = sco->ops->request_codec(sco, conn);
			if (sent && !conn->completed)
				conn->source_id = g_timeout_add_seconds_full(
						G_PRIORITY_DEFAULT,
						HFP_SCO_CODEC_TIMEOUT,
						sco_codec_timeout_cb,
						connect_ref(conn),
						connect_unref);
			connect_unref(conn);

			if (sent)
				goto done;
		}
		/*
		 * Without codec negotiation only CVSD can be used, don't open
		 * SCO with a wide band voice setting the peer didn't agree on.
		 */
		if (sco->requested_codec &&
				sco->requested_codec != HFP_CODEC_CVSD) {
			sco->pending_connect = NULL;
			sco->requested_codec = 0;
			connect_unref(conn);
			return 0;
		}

		if (!sco_connect_io(conn)) {
			sco->pending_connect = NULL;
			sco->requested_codec = 0;
			connect_unref(conn);
			return 0;
		}
	} else {
		conn->source_id = g_idle_add_full(G_PRIORITY_DEFAULT_IDLE,
						sco_start_cb, connect_ref(conn),
						connect_unref);
	}

done:
	return (++sco->resume_id);
}

bool hfp_sco_cancel(struct hfp_sco *sco, unsigned int id,
						const void *resume_token)
{
	if (!sco->pending_connect || sco->resume_id != id)
		return false;

	/*
	 * sco->resume_id is a device-wide counter shared by every codec's
	 * transport, while id may also be an unrelated g_idle_add() source
	 * id from a sibling transport's pending suspend. Require the caller
	 * to also present the same resume_token that was passed to
	 * hfp_sco_start(), so a numeric collision between the two id
	 * spaces can never cause this resume to be mistaken for that
	 * suspend (or vice versa).
	 */
	if (sco->pending_connect->resume_token != resume_token)
		return false;

	/*
	 * The underlying SCO connect/codec negotiation cannot be aborted
	 * cleanly, so just detach the callback: the operation still runs
	 * to completion, but will no longer touch the (about to be freed)
	 * owner once hfp_sco_start() handed out this id.
	 */
	sco->pending_connect->cb = NULL;
	sco->pending_connect->cb_user_data = NULL;
	sco->pending_connect->resume_token = NULL;

	return true;
}

unsigned int hfp_sco_stop(struct hfp_sco *sco)
{
	if (!sco->io)
		return 0;

	DBG("codec %u", sco->codec);

	sco_close(sco);

	return sco->resume_id;
}

void hfp_sco_set_closed_cb(struct hfp_sco *sco, hfp_sco_closed_cb cb,
							void *user_data)
{
	sco->closed_cb = cb;
	sco->closed_data = user_data;
}
