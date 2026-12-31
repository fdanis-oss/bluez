/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 *
 *  BlueZ - Bluetooth protocol stack for Linux
 *
 *  Copyright © 2025 Collabora Ltd.
 *
 *
 */

#include <stdbool.h>
#include <stdint.h>

#include <glib.h>

#define HFP_CODEC_CVSD	0x01
#define HFP_CODEC_MSBC	0x02

struct btd_adapter;
struct btd_device;
struct btd_service;
struct media_endpoint;

struct hfp_sco;
struct hfp_sco_connect;

typedef void (*hfp_sco_closed_cb) (struct hfp_sco *sco, void *user_data);

/*
 * Role specific hooks. One instance per HFP role (HF or AG) registered with
 * hfp_sco_register().
 */
struct hfp_sco_ops {
	/* UUID of the profile on the remote device, also used as media
	 * endpoint UUID.
	 */
	const char *uuid;
	/* UUID exposed by the remote endpoint objects. */
	const char *endpoint_uuid;
	/* Returns the SCO state of the device owning @service. */
	struct hfp_sco *(*get_sco)(struct btd_service *service);
	/* Ask the peer to set up the audio connection instead of connecting
	 * SCO locally. Return true when the request was sent, in which case
	 * the role must call hfp_sco_connect_complete() on failure.
	 */
	bool (*request_codec)(struct hfp_sco *sco,
					struct hfp_sco_connect *conn);
};

struct hfp_sco {
	const struct hfp_sco_ops *ops;
	struct btd_device *device;
	void *user_data;
	char *path;
	/* Paths of the remote endpoints exported on D-Bus */
	GSList *ep_paths;
	GIOChannel *io;
	guint watch_id;
	uint16_t imtu;
	uint16_t omtu;
	uint8_t codec;
	/* Local endpoint chosen by the client, NULL for the first one */
	char *ep_path;
	/* Codec asked by the client for the next SCO set up, 0 if none */
	uint8_t requested_codec;
	unsigned int resume_id;
	struct hfp_sco_connect *pending_connect;
	hfp_sco_closed_cb closed_cb;
	void *closed_data;
};

void hfp_sco_register(const struct hfp_sco_ops *ops);
void hfp_sco_unregister(const struct hfp_sco_ops *ops);

/* @path is the object path prefix of the remote endpoints, @user_data is
 * the role's device context, available to the ops as sco->user_data.
 */
void hfp_sco_init(struct hfp_sco *sco, const struct hfp_sco_ops *ops,
				struct btd_device *device, const char *path,
				void *user_data);
/* Cancel pending requests, close SCO, drop transport and endpoints */
void hfp_sco_cleanup(struct hfp_sco *sco);
/* Release what hfp_sco_init() allocated, @sco itself is not freed */
void hfp_sco_deinit(struct hfp_sco *sco);

bool hfp_sco_listen(struct btd_adapter *adapter, void *endpoint);
void hfp_sco_remove(struct btd_adapter *adapter, void *endpoint);

unsigned int hfp_sco_start(struct hfp_sco *sco, void *cb, void *user_data,
						const void *resume_token);
unsigned int hfp_sco_stop(struct hfp_sco *sco);
bool hfp_sco_cancel(struct hfp_sco *sco, unsigned int id,
						const void *resume_token);
void hfp_sco_set_closed_cb(struct hfp_sco *sco, hfp_sco_closed_cb cb,
							void *user_data);

/* Complete the pending connect request, e.g. when the codec request fails */
void hfp_sco_connect_complete(struct hfp_sco_connect *conn, int status);
/* Connect SCO for a request in progress, completes @conn on failure */
bool hfp_sco_connect_io(struct hfp_sco_connect *conn);

/* Select the codec for the next SCO connection; false if unsupported */
bool hfp_sco_set_codec(struct hfp_sco *sco, uint8_t codec);
uint8_t hfp_sco_get_codecs(struct hfp_sco *sco, uint8_t *codecs,
							uint8_t max_codecs);

void hfp_sco_register_endpoints(struct hfp_sco *sco);

struct btd_device *hfp_sco_get_device(struct hfp_sco *sco);
int hfp_sco_get_fd(struct hfp_sco *sco);
uint16_t hfp_sco_get_imtu(struct hfp_sco *sco);
uint16_t hfp_sco_get_omtu(struct hfp_sco *sco);
