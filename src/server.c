/*
 * Copyright (c) 2019 - 2026 Andri Yngvason
 *
 * Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES WITH
 * REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY
 * AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY SPECIAL, DIRECT,
 * INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM
 * LOSS OF USE, DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE
 * OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
 * PERFORMANCE OF THIS SOFTWARE.
 */

#include "rfb-proto.h"
#include "vec.h"
#include "frame.h"
#include "buffer-pool.h"
#include "desktop-layout.h"
#include "display.h"
#include "neatvnc.h"
#include "pixels.h"
#include "stream/stream.h"
#include "config.h"
#include "usdt.h"
#include "enc/encoder.h"
#include "enc/util.h"
#include "enc/h264-encoder.h"
#include "cursor.h"
#include "logging.h"
#include "auth/auth.h"
#include "bandwidth.h"
#include "compositor.h"
#include "transform-util.h"
#include "type-macros.h"
#include "server.h"
#include "utf8.h"
#include "audio.h"
#include "strlcpy.h"

#include <stdio.h>
#include <stdlib.h>
#include <inttypes.h>
#include <unistd.h>
#include <sys/queue.h>
#include <sys/param.h>
#include <assert.h>
#include <aml.h>
#include <libdrm/drm_fourcc.h>
#include <pixman.h>
#include <pthread.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <zlib.h>
#include <tgmath.h>

#ifdef ENABLE_TLS
#include <gnutls/gnutls.h>
#include "auth/vencrypt.h"
#endif

#ifdef HAVE_CRYPTO
#include "crypto.h"
#include "auth/des-auth.h"
#include "auth/apple-dh.h"
#include "auth/rsa-aes.h"
#endif

#ifndef DRM_FORMAT_INVALID
#define DRM_FORMAT_INVALID 0
#endif

#ifndef DRM_FORMAT_MOD_LINEAR
#define DRM_FORMAT_MOD_LINEAR DRM_FORMAT_MOD_NONE
#endif

#define DEFAULT_NAME "Neat VNC"
#define HANDSHAKE_TIMEOUT 30000000 // µs

#define EXPORT __attribute__((visibility("default")))

static int send_desktop_resize_rect(struct nvnc_client* client,
		const struct nvnc_desktop_layout* layout);
static bool client_supports_resizing(const struct nvnc_client* client);
static bool send_ext_support_frame(struct nvnc_client* client);
static void send_ext_clipboard_caps(struct nvnc_client* client);
static enum rfb_encodings choose_frame_encoding(struct nvnc_client* client,
		const struct nvnc_composite_fb*);
static void on_encode_frame_done(struct encoder*, struct encoded_frame*);
static bool client_has_encoding(const struct nvnc_client* client,
		enum rfb_encodings encoding);
static void process_fb_update_requests(struct nvnc_client* client);
static void sockaddr_to_string(char* dst, size_t sz,
		const struct sockaddr* addr);
static const char* encoding_to_string(enum rfb_encodings encoding);
static bool client_send_led_state(struct nvnc_client* client);
static void process_pending_fence(struct nvnc_client* client);

#if defined(PROJECT_VERSION)
EXPORT const char nvnc_version[] = PROJECT_VERSION;
#else
EXPORT const char nvnc_version[] = "UNKNOWN";
#endif

extern const unsigned short code_map_qnum_to_linux[];
extern const unsigned int code_map_qnum_to_linux_len;

static uint64_t nvnc__htonll(uint64_t x)
{
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	return __builtin_bswap64(x);
#else
	return x;
#endif
}

static uint64_t gettime_us(clockid_t clock)
{
	struct timespec ts = { 0 };
	clock_gettime(clock, &ts);
	return ts.tv_sec * 1000000ULL + ts.tv_nsec / 1000ULL;
}

#ifdef ENABLE_OPEN_H264
static bool have_working_h264_encoder(void)
{
	static int cached_result;

	if (cached_result) {
		return cached_result == 1;
	}

	struct h264_encoder *encoder = h264_encoder_create(1920, 1080,
			DRM_FORMAT_XRGB8888, 5);
	cached_result = encoder ? 1 : -1;
	h264_encoder_destroy(encoder);

	nvnc_log(NVNC_LOG_DEBUG, "H.264 encoding is %s",
			cached_result == 1 ? "available" : "unavailable");

	return cached_result == 1;
}
#endif // ENABLE_OPEN_H264

static void client_drain_encoder(struct nvnc_client* client)
{
	 /* Letting the encoder finish is the simplest way to free its
	  * in-flight resources.
	  */
	int64_t timeout = 1000000; // µs
	int64_t remaining = timeout;
	int64_t start_time = gettime_us(CLOCK_MONOTONIC);

	while (client->is_updating) {
		aml_poll(aml_get_default(), remaining);
		aml_dispatch(aml_get_default());

		int64_t now = gettime_us(CLOCK_MONOTONIC);
		int64_t dt = now - start_time;
		remaining = timeout - dt;
		if (remaining <= 0) {
			nvnc_log(NVNC_LOG_PANIC, "Encoder stalled while closing");
			break;
		}
	}
}

static void client_close(struct nvnc_client* client)
{
	if (client->close_task) {
		struct aml_idle* task = client->close_task;
		client->close_task = NULL;
		aml_stop(aml_get_default(), task);
		aml_unref(task);
	}

	if (client->handshake_timer) {
		aml_stop(aml_get_default(), client->handshake_timer);
		aml_timer_unref(client->handshake_timer);
		client->handshake_timer = NULL;
	}

	weakref_subject_deinit(&client->weakref);

	nvnc_log(NVNC_LOG_INFO, "Closing client connection %p", client);

	stream_close(client->net_stream);

	if (client->server->is_closing)
		client_drain_encoder(client);

	nvnc_cleanup_fn cleanup = client->cleanup_fn;
	if (cleanup)
		cleanup(client->userdata);

	compositor_destroy(client->compositor);
	bwe_destroy(client->bwe);

#ifdef HAVE_CRYPTO
	crypto_key_del(client->apple_dh_secret);
	crypto_rsa_pub_key_del(client->rsa.pub);
#endif

	LIST_REMOVE(client, link);
	stream_destroy(client->net_stream);
	if (client->encoder) {
		client->server->n_damage_clients -=
			!(client->encoder->impl->flags &
					ENCODER_IMPL_FLAG_IGNORES_DAMAGE);
		client->encoder->on_done = NULL;
		client->encoder->userdata = NULL;
	}
	encoder_unref(client->encoder);
	encoder_unref(client->zrle_encoder);
	encoder_unref(client->tight_encoder);
	pixman_region_fini(&client->damage);
	free(client->known_layout);
	free(client->cut_text.buffer);
	free(client);
}

static void do_deferred_client_close(struct aml_idle* idle)
{
	struct nvnc_client* client = aml_get_userdata(idle);
	client->close_task = NULL;
	aml_stop(aml_get_default(), idle);
	aml_unref(idle);

	client_close(client);
}

static void defer_client_close(struct nvnc_client* client)
{
	if (client->close_task)
		return;
	client->close_task = aml_idle_new(do_deferred_client_close, client,
			NULL);
	aml_start(aml_get_default(), client->close_task);
}

static int handle_unsupported_version(struct nvnc_client* client)
{
	char buffer[256];

	struct rfb_error_reason* reason = (struct rfb_error_reason*)(buffer + 1);

	static const char reason_string[] = "Unsupported version\n";

	buffer[0] = 0; /* Number of security types is 0 on error */
	reason->length = htonl(strlen(reason_string));
	strcpy(reason->message, reason_string);

	size_t len = 1 + sizeof(*reason) + strlen(reason_string);
	stream_write(client->net_stream, buffer, len);

	client_close(client);
	return -1;
}

static const char* security_type_to_string(enum rfb_security_type type)
{
	switch (type) {
	case RFB_SECURITY_TYPE_INVALID: return "invalid";
	case RFB_SECURITY_TYPE_NONE: return "none";
	case RFB_SECURITY_TYPE_VNC_AUTH: return "3des";
	case RFB_SECURITY_TYPE_RSA_AES: return "rsa-aes128";
	case RFB_SECURITY_TYPE_TIGHT: return "tight";
	case RFB_SECURITY_TYPE_VENCRYPT: return "vencrypt";
	case RFB_SECURITY_TYPE_APPLE_DH: return "apple-dh";
	case RFB_SECURITY_TYPE_RSA_AES256: return "rsa-aes256";
	}
	return "UNKNOWN";
}

static void security_types_to_string_list(char* dst, size_t len,
		enum rfb_security_type* types, size_t n)
{
	size_t off = 0;

	if (n > 0)
		off += snprintf(dst, len, "%s",
				security_type_to_string(types[0]));

	for (size_t i = 1; i < n && off < len; ++i)
		off += snprintf(dst + off, len - off, ",%s",
				security_type_to_string(types[i]));
}

static void init_security_types(struct nvnc* server)
{
#define ADD_SECURITY_TYPE(type) \
	assert(server->n_security_types < MAX_SECURITY_TYPES); \
	server->security_types[server->n_security_types++] = (type);

	if (server->n_security_types > 0)
		return;

	if (server->auth_flags & NVNC_AUTH_REQUIRE_AUTH) {
		assert(server->auth_fn);

#ifdef HAVE_CRYPTO
		ADD_SECURITY_TYPE(RFB_SECURITY_TYPE_RSA_AES256);
		ADD_SECURITY_TYPE(RFB_SECURITY_TYPE_RSA_AES);
#endif

#ifdef ENABLE_TLS
		if (server->tls_creds) {
			ADD_SECURITY_TYPE(RFB_SECURITY_TYPE_VENCRYPT);
		}
#endif

#ifdef HAVE_CRYPTO
		if (!(server->auth_flags & NVNC_AUTH_REQUIRE_ENCRYPTION)) {
			ADD_SECURITY_TYPE(RFB_SECURITY_TYPE_APPLE_DH);

			if ((server->auth_flags & NVNC_AUTH_ALLOW_BROKEN_CRYPTO) &&
			    !(server->auth_flags & NVNC_AUTH_REQUIRE_USERNAME)) {
				ADD_SECURITY_TYPE(RFB_SECURITY_TYPE_VNC_AUTH);
			}
		}
#endif
	} else {
#ifdef ENABLE_TLS
		if (server->tls_creds) {
			ADD_SECURITY_TYPE(RFB_SECURITY_TYPE_VENCRYPT);
		}
#endif

		if (!(server->auth_flags & NVNC_AUTH_REQUIRE_ENCRYPTION)) {
			ADD_SECURITY_TYPE(RFB_SECURITY_TYPE_NONE);
		}
	}

	if (server->n_security_types == 0) {
		nvnc_log(NVNC_LOG_PANIC, "Failed to satisfy requested security constraints");
	}

	static bool logged_security_types;
	if (!logged_security_types) {
		logged_security_types = true;
		char enabled_types[256];
		security_types_to_string_list(enabled_types, sizeof(enabled_types),
				server->security_types, server->n_security_types);
		nvnc_log(NVNC_LOG_INFO, "Enabled security types: %s",
				enabled_types);
	}

#undef ADD_SECURITY_TYPE
}

static bool is_allowed_security_type(const struct nvnc* server, uint8_t type)
{
	for (int i = 0; i < server->n_security_types; ++i) {
		if ((uint8_t)server->security_types[i] == type) {
			return true;
		}
	}
	return false;
}

void update_min_rtt(struct nvnc_client* client)
{
	int32_t now = gettime_us(CLOCK_MONOTONIC);
	int32_t diff = now - client->last_ping_time;
	client->last_ping_time = now;

	if (diff < client->min_rtt) {
		client->min_rtt = diff;
		bwe_update_rtt_min(client->bwe, diff);
	}
}

static int parse_rfb_version(const char* version_string)
{
	int major = 0, minor = 0;
	if (sscanf(version_string, "RFB %d.%d", &major, &minor) != 2)
		return -1;

	if (major != 3)
		return -1;

	if (minor == 7 || minor == 8)
		return minor;

	return 3;
}

static int on_version_message_rfb33(struct nvnc_client* client)
{
	struct nvnc* server = client->server;

	update_min_rtt(client);

#ifdef HAVE_CRYPTO
	if ((server->auth_flags & NVNC_AUTH_REQUIRE_AUTH) &&
	    is_allowed_security_type(server, RFB_SECURITY_TYPE_VNC_AUTH)) {
		uint32_t sec_type = htonl(RFB_SECURITY_TYPE_VNC_AUTH);
		stream_write(client->net_stream, &sec_type, sizeof(sec_type));
		des_auth_send_challenge(client);
		client->state = VNC_CLIENT_STATE_WAITING_FOR_DES_AUTH_RESPONSE;
		return 12;
	}
#endif

#ifdef ENABLE_TLS
	bool needs_tls = server->auth_flags &
		(NVNC_AUTH_REQUIRE_AUTH | NVNC_AUTH_REQUIRE_ENCRYPTION);
	if (needs_tls &&
			is_allowed_security_type(server,
					RFB_SECURITY_TYPE_VENCRYPT)) {
		uint32_t sec_type = htonl(RFB_SECURITY_TYPE_VENCRYPT);
		stream_write(client->net_stream, &sec_type, sizeof(sec_type));
		vencrypt_send_version(client);
		client->state = VNC_CLIENT_STATE_WAITING_FOR_VENCRYPT_VERSION;
		return 12;
	}
#endif

	if (server->auth_flags & NVNC_AUTH_REQUIRE_AUTH) {
		security_handshake_failed(client,
			"Authentication required, but not supported for RFB 3.3");
		return -1;
	}

	if (server->auth_flags & NVNC_AUTH_REQUIRE_ENCRYPTION) {
		security_handshake_failed(client,
			"Encryption required, but not supported for RFB 3.3");
		return -1;
	}

	uint32_t sec_type = htonl(RFB_SECURITY_TYPE_NONE);
	stream_write(client->net_stream, &sec_type, sizeof(sec_type));
	client->state = VNC_CLIENT_STATE_WAITING_FOR_INIT;
	return 12;
}

static int on_version_message(struct nvnc_client* client)
{
	struct nvnc* server = client->server;

	if (client->buffer_len - client->buffer_index < 12)
		return 0;

	char version_string[13];
	memcpy(version_string, client->msg_buffer + client->buffer_index, 12);
	version_string[12] = '\0';

	int minor = parse_rfb_version(version_string);
	if (minor < 0)
		return handle_unsupported_version(client);

	nvnc_log(NVNC_LOG_DEBUG, "Client RFB version: 3.%d", minor);

	client->rfb_minor_version = minor;

	init_security_types(server);

	if (minor == 3)
		return on_version_message_rfb33(client);

	uint8_t buf[sizeof(struct rfb_security_types_msg) +
		MAX_SECURITY_TYPES] = {};
	struct rfb_security_types_msg* security =
		(struct rfb_security_types_msg*)buf;

	security->n = server->n_security_types;
	for (int i = 0; i < server->n_security_types; ++i) {
		security->types[i] = server->security_types[i];
	}

	update_min_rtt(client);

	stream_write(client->net_stream, security,
			sizeof(*security) + security->n);

	client->state = VNC_CLIENT_STATE_WAITING_FOR_SECURITY;
	return 12;
}

static int on_security_message(struct nvnc_client* client)
{
	if (client->buffer_len - client->buffer_index < 1)
		return 0;

	uint8_t type = client->msg_buffer[client->buffer_index];
	nvnc_log(NVNC_LOG_DEBUG, "Client chose security type: %s (%d)",
			security_type_to_string(type), type);

	if (!is_allowed_security_type(client->server, type)) {
		security_handshake_failed(client, "Illegal security type");
		return -1;
	}

	update_min_rtt(client);

	switch (type) {
	case RFB_SECURITY_TYPE_NONE:
		if (client->rfb_minor_version >= 8)
			security_handshake_ok(client);
		client->state = VNC_CLIENT_STATE_WAITING_FOR_INIT;
		break;
#ifdef ENABLE_TLS
	case RFB_SECURITY_TYPE_VENCRYPT:
		vencrypt_send_version(client);
		client->state = VNC_CLIENT_STATE_WAITING_FOR_VENCRYPT_VERSION;
		break;
#endif
#ifdef HAVE_CRYPTO
	case RFB_SECURITY_TYPE_VNC_AUTH:
		des_auth_send_challenge(client);
		client->state = VNC_CLIENT_STATE_WAITING_FOR_DES_AUTH_RESPONSE;
		break;
	case RFB_SECURITY_TYPE_APPLE_DH:
		apple_dh_send_public_key(client);
		client->state = VNC_CLIENT_STATE_WAITING_FOR_APPLE_DH_RESPONSE;
		break;
	case RFB_SECURITY_TYPE_RSA_AES:
		client->rsa.hash_type = CRYPTO_HASH_SHA1;
		client->rsa.cipher_type = CRYPTO_CIPHER_AES_EAX;
		client->rsa.challenge_len = 16;
		rsa_aes_send_public_key(client);
		client->state = VNC_CLIENT_STATE_WAITING_FOR_RSA_AES_PUBLIC_KEY;
		break;
	case RFB_SECURITY_TYPE_RSA_AES256:
		client->rsa.hash_type = CRYPTO_HASH_SHA256;
		client->rsa.cipher_type = CRYPTO_CIPHER_AES256_EAX;
		client->rsa.challenge_len = 32;
		rsa_aes_send_public_key(client);
		client->state = VNC_CLIENT_STATE_WAITING_FOR_RSA_AES_PUBLIC_KEY;
		break;
#endif
	default:
		security_handshake_failed(client, "Unsupported security type");
		return -1;
	}

	return sizeof(type);
}

static void disconnect_all_other_clients(struct nvnc_client* client)
{
	struct nvnc_client* node;
	struct nvnc_client* tmp;

	LIST_FOREACH_SAFE (node, &client->server->clients, link, tmp)
		if (node != client) {
			nvnc_log(NVNC_LOG_DEBUG, "disconnect other client %p",
					node);
			nvnc_client_close(node);
		}

}

static bool have_display_buffers(const struct nvnc* self)
{
	for (int i = 0; i < self->n_displays; ++i)
		if (!self->displays[i]->buffer)
			return false;
	return self->n_displays > 0;
}

static void calculate_desktop_extents(const struct nvnc* self,
		uint16_t* width_out, uint16_t* height_out)
{
	uint32_t width = 0;
	uint32_t height = 0;

	for (int i = 0; i < self->n_displays; ++i) {
		struct nvnc_display *display = self->displays[i];
		uint32_t lw = display->logical_width;
		uint32_t lh = display->logical_height;
		if (lw == 0 || lh == 0) {
			lw = display->buffer->width;
			lh = display->buffer->height;
			nvnc_transform_dimensions(display->buffer->transform,
					&lw, &lh);
		}
		uint32_t ew = display->x_pos + lw;
		uint32_t eh = display->y_pos + lh;
		if (ew > width)
			width = ew;
		if (eh > height)
			height = eh;
	}

	*width_out = width;
	*height_out = height;
}

static struct nvnc_display* nvnc__find_display_by_id(const struct nvnc* self,
		uint32_t id)
{
	for (int i = 0; i < self->n_displays; ++i)
		if (self->displays[i]->id == id)
			return self->displays[i];
	return NULL;
}

static void client_set_known_layout(struct nvnc_client* client,
		const struct nvnc_desktop_layout* layout)
{
	size_t size = sizeof(*layout) +
			layout->n_display_layouts * sizeof(layout->display_layouts[0]);
	struct nvnc_desktop_layout* new_layout = malloc(size);
	assert(new_layout);
	memcpy(new_layout, layout, size);
	free(client->known_layout);
	client->known_layout = new_layout;
}

static struct nvnc_desktop_layout* build_desktop_layout(
		const struct nvnc* server, uint16_t width, uint16_t height)
{
	struct nvnc_desktop_layout* layout = calloc(1, sizeof(*layout) +
			sizeof(layout->display_layouts[0]) * server->n_displays);
	if (!layout)
		return NULL;

	layout->n_display_layouts = server->n_displays;
	layout->width = width;
	layout->height = height;

	for (int i = 0; i < server->n_displays; ++i) {
		const struct nvnc_display* display = server->displays[i];
		const struct nvnc_frame* frame = display->buffer;
		struct nvnc_display_layout* dl = &layout->display_layouts[i];

		dl->id = display->id;
		nvnc_frame_get_effective_logical_size(frame, &dl->width,
				&dl->height);
		dl->x_pos = display->x_pos;
		dl->y_pos = display->y_pos;
	}

	return layout;
}

static int send_server_init_message(struct nvnc_client* client)
{
	struct nvnc* server = client->server;

	size_t name_len = strlen(server->name);
	size_t size = sizeof(struct rfb_server_init_msg) + name_len;

	if (server->n_displays == 0) {
		nvnc_log(NVNC_LOG_WARNING, "Tried to send init message, but no display has been added");
		goto close;
	}

	if (!have_display_buffers(server)) {
		nvnc_log(NVNC_LOG_WARNING, "Tried to send init message, but framebuffers have not been set for displays");
		goto close;
	}

	uint16_t width, height;
	calculate_desktop_extents(server, &width, &height);

	uint32_t fourcc = nvnc_frame_get_fourcc_format(server->displays[0]->buffer);

	if (nvnc_pixel_format_from_fourcc(&client->pixfmt, fourcc) < 0) {
		nvnc_log(NVNC_LOG_ERROR, "Failed to convert buffer format to RFB pixel format");
		goto close;
	}

	if (server->quirks & NVNC_QUIRK_NO_10BIT_FORMATS &&
			nvnc_pixel_format_depth(&client->pixfmt) > 24) {
		fourcc = DRM_FORMAT_XRGB8888;
		nvnc_pixel_format_from_fourcc(&client->pixfmt, fourcc);
	}

	/* According to rfc6143, bpp must be 8, 16 or 32, but we can handle 24
	 * internally, so we just nudge 24 to 32 before reporting the pixel
	 * format to the client.
	 */
	if (client->pixfmt.bytes_per_pixel == 3)
		client->pixfmt.bytes_per_pixel = 4;

	struct rfb_server_init_msg* msg = calloc(1, size);
	if (!msg)
		goto close;

	msg->width = htons(width);
	msg->height = htons(height);
	msg->name_length = htonl(name_len);
	memcpy(msg->name_string, server->name, name_len);

	nvnc_pixel_format_to_rfb(&msg->pixel_format, &client->pixfmt);

	struct rcbuf* payload = rcbuf_new(msg, size);
	stream_send(client->net_stream, payload);

	struct nvnc_desktop_layout* known_layout =
			build_desktop_layout(server, width, height);
	if (!known_layout)
		goto close;

	free(client->known_layout);
	client->known_layout = known_layout;

	return 0;

close:
	nvnc_client_close(client);
	return -1;
}

static int on_init_message(struct nvnc_client* client)
{
	if (client->buffer_len - client->buffer_index < 1)
		return 0;

	uint8_t shared_flag = client->msg_buffer[client->buffer_index];
	if (!shared_flag)
		disconnect_all_other_clients(client);

	update_min_rtt(client);

	if (send_server_init_message(client) == -1)
		return -1;

	nvnc_client_fn fn = client->server->new_client_fn;
	if (fn)
		fn(client);

	nvnc_log(NVNC_LOG_INFO, "Client %p initialised. MIN-RTT during handshake was %"PRId32" ms",
			client, client->min_rtt / 1000);

	if (client->handshake_timer) {
		aml_stop(aml_get_default(), client->handshake_timer);
		aml_timer_unref(client->handshake_timer);
		client->handshake_timer = NULL;
	}

	client->state = VNC_CLIENT_STATE_READY;
	return sizeof(shared_flag);
}

static int cook_pixel_map(struct nvnc_client* client)
{
	struct nvnc_pixel_format* fmt = &client->pixfmt;

	// We'll just pretend that this is rgb332
	fmt->bytes_per_pixel = 1;
	fmt->red_max = 7;
	fmt->green_max = 7;
	fmt->blue_max = 3;
	fmt->red_size = 3;
	fmt->green_size = 3;
	fmt->blue_size = 2;
	fmt->red_shift = 5;
	fmt->green_shift = 2;
	fmt->blue_shift = 0;

	uint8_t buf[sizeof(struct rfb_set_colour_map_entries_msg)
		+ 256 * sizeof(struct rfb_colour_map_entry)];
	struct rfb_set_colour_map_entries_msg* msg =
		(struct rfb_set_colour_map_entries_msg*)buf;
	make_rgb332_pal8_map(msg);
	return stream_write(client->net_stream, buf, sizeof(buf));
}

static int on_client_set_pixel_format(struct nvnc_client* client)
{
	if (client->buffer_len - client->buffer_index <
	    4 + sizeof(struct rfb_pixel_format))
		return 0;

	struct rfb_pixel_format* fmt =
	        (struct rfb_pixel_format*)(client->msg_buffer +
	                                   client->buffer_index + 4);

	if (fmt->true_colour_flag) {
		nvnc_log(NVNC_LOG_DEBUG, "Using true colour for client %p",
				client);

		uint8_t bpp = fmt->bits_per_pixel;
		if (bpp != 8 && bpp != 16 && bpp != 32) {
			nvnc_log(NVNC_LOG_ERROR, "Client %p requested %"PRIu8" bits per pixel, which is not allowed; closing",
					client, bpp);
			client_close(client);
			return -1;
		}

		nvnc_pixel_format_from_rfb(&client->pixfmt, fmt);
	} else {
		nvnc_log(NVNC_LOG_DEBUG, "Using color palette for client %p",
				client);
		cook_pixel_map(client);
	}

	client->formats_changed = true;

	nvnc_log(NVNC_LOG_DEBUG, "Client %p chose pixel format: %s", client,
			nvnc_pixel_format_to_string(&client->pixfmt));

	return 4 + sizeof(struct rfb_pixel_format);
}

static void encodings_to_string_list(char* dst, size_t len,
		enum rfb_encodings* encodings, size_t n)
{
	size_t off = 0;

	if (n > 0)
		off += snprintf(dst, len, "%s",
				encoding_to_string(encodings[0]));

	for (size_t i = 1; i < n && off < len; ++i)
		off += snprintf(dst + off, len - off, ",%s",
				encoding_to_string(encodings[i]));
}

static void nvnc_send_end_of_continuous_updates(struct nvnc_client* client)
{
	struct rfb_end_of_continuous_updates_msg msg;

	msg.type = RFB_SERVER_TO_CLIENT_END_OF_CONTINUOUS_UPDATES;

	stream_write(client->net_stream, &msg, sizeof(msg));
}

static void send_fence(struct nvnc_client* client, uint32_t flags,
		const void* payload, size_t length)
{
	assert(length <= 64);
	const uint8_t buffer[sizeof(struct rfb_fence_msg) + 64] = {};
	struct rfb_fence_msg *head = (struct rfb_fence_msg*)buffer;

	head->type = RFB_SERVER_TO_CLIENT_FENCE;
	head->flags = htonl(flags);
	head->length = length;
	memcpy(head->payload, payload, length);

	stream_write(client->net_stream, buffer, sizeof(*head) + length);
}

static void send_ping(struct nvnc_client* client, uint32_t prev_frame_size)
{
	if (!client_has_encoding(client, RFB_ENCODING_FENCE))
		return;

	uint32_t now = gettime_us(CLOCK_MONOTONIC);

	uint32_t payload[] = {
		htonl(now),
		htonl(prev_frame_size),
	};

	client->inflight_bytes += prev_frame_size;

	send_fence(client, RFB_FENCE_REQUEST | RFB_FENCE_BLOCK_BEFORE,
			payload, sizeof(payload));
}

static int on_client_set_encodings(struct nvnc_client* client)
{
	struct rfb_client_set_encodings_msg* msg =
	        (struct rfb_client_set_encodings_msg*)(client->msg_buffer +
	                                               client->buffer_index);

	if (client->buffer_len - client->buffer_index < sizeof(*msg))
		return 0;

	size_t n_encodings = ntohs(msg->n_encodings);
	size_t n = 0;

	if (client->buffer_len - client->buffer_index <
	    sizeof(*msg) + n_encodings * 4)
		return 0;

	client->quality = 10;

	for (size_t i = 0; i < n_encodings && n < MAX_ENCODINGS; ++i) {
		enum rfb_encodings encoding = htonl(msg->encodings[i]);

		switch (encoding) {
		case RFB_ENCODING_RAW:
		case RFB_ENCODING_COPYRECT:
		case RFB_ENCODING_RRE:
		case RFB_ENCODING_HEXTILE:
		case RFB_ENCODING_TIGHT:
		case RFB_ENCODING_TRLE:
		case RFB_ENCODING_ZRLE:
		case RFB_ENCODING_OPEN_H264:
		case RFB_ENCODING_CURSOR:
		case RFB_ENCODING_DESKTOPSIZE:
		case RFB_ENCODING_DESKTOPNAME:
		case RFB_ENCODING_EXTENDEDDESKTOPSIZE:
		case RFB_ENCODING_QEMU_EXT_KEY_EVENT:
		case RFB_ENCODING_QEMU_AUDIO:
		case RFB_ENCODING_QEMU_LED_STATE:
		case RFB_ENCODING_VMWARE_LED_STATE:
		case RFB_ENCODING_EXTENDED_CLIPBOARD:
		case RFB_ENCODING_CONTINUOUSUPDATES:
		case RFB_ENCODING_EXT_MOUSE_BUTTONS:
		case RFB_ENCODING_FENCE:
#ifdef ENABLE_EXPERIMENTAL
		case RFB_ENCODING_PTS:
		case RFB_ENCODING_NTP:
#endif
			client->encodings[n++] = encoding;
#ifndef ENABLE_EXPERIMENTAL
		case RFB_ENCODING_PTS:
		case RFB_ENCODING_NTP:
			;
#endif
			break;
		}

		if (RFB_ENCODING_JPEG_LOWQ <= encoding &&
				encoding <= RFB_ENCODING_JPEG_HIGHQ)
			client->quality = encoding - RFB_ENCODING_JPEG_LOWQ;
	}

	char encoding_list[256] = {};
	encodings_to_string_list(encoding_list, sizeof(encoding_list),
			client->encodings, n);
	nvnc_log(NVNC_LOG_DEBUG, "Client %p set encodings: %s", client,
			encoding_list);

	client->n_encodings = n;
	client->formats_changed = true;

	if (!client->is_continuous_updates_notified &&
			client_has_encoding(client, RFB_ENCODING_CONTINUOUSUPDATES)) {
		nvnc_send_end_of_continuous_updates(client);
		client->is_continuous_updates_notified = true;
	}

	if (client_has_encoding(client, RFB_ENCODING_EXTENDED_CLIPBOARD))
		send_ext_clipboard_caps(client);

	if (client_has_encoding(client, RFB_ENCODING_FENCE))
		send_ping(client, 0);

	return sizeof(*msg) + 4 * n_encodings;
}

static void send_cursor_update(struct nvnc_client* client)
{
	struct nvnc* server = client->server;

	struct vec payload;
	vec_init(&payload, 4096);

	struct rfb_server_fb_update_msg head = {
		.type = RFB_SERVER_TO_CLIENT_FRAMEBUFFER_UPDATE,
		.n_rects = htons(1),
	};

	vec_append(&payload, &head, sizeof(head));

	int rc = cursor_encode(&payload, &client->pixfmt, server->cursor.buffer,
			server->cursor.hotspot_x, server->cursor.hotspot_y);
	if (rc < 0) {
		nvnc_log(NVNC_LOG_ERROR, "Failed to send cursor to client");
		vec_destroy(&payload);
		return;
	}

	client->cursor_seq = server->cursor_seq;

	stream_send(client->net_stream, rcbuf_new(payload.data, payload.len));
}

static void send_desktop_name_update(struct nvnc_client* client)
{
	struct nvnc* server = client->server;

	struct rfb_server_fb_update_msg head = {
		.type = RFB_SERVER_TO_CLIENT_FRAMEBUFFER_UPDATE,
		.n_rects = htons(1),
	};

	struct rfb_server_fb_rect rect = {
		.encoding = htonl(RFB_ENCODING_DESKTOPNAME),
	};

	uint32_t name_len = strlen(server->name);
	uint32_t name_nlen = htonl(name_len);

	stream_write(client->net_stream, &head, sizeof(head));
	stream_write(client->net_stream, &rect, sizeof(rect));
	stream_write(client->net_stream, &name_nlen, sizeof(name_nlen));
	stream_write(client->net_stream, server->name, name_len);

	client->needs_desktop_name_update = false;
}

static bool will_send_pts(const struct nvnc_client* client, uint64_t pts)
{
	return pts != NVNC_NO_PTS && client_has_encoding(client, RFB_ENCODING_PTS);
}

static int send_pts_rect(struct nvnc_client* client, uint64_t pts)
{
	if (!will_send_pts(client, pts))
		return 0;

	uint8_t buf[sizeof(struct rfb_server_fb_rect) + 8] = { 0 };
	struct rfb_server_fb_rect* head = (struct rfb_server_fb_rect*)buf;
	head->encoding = htonl(RFB_ENCODING_PTS);
	uint64_t* msg_pts = (uint64_t*)&buf[sizeof(struct rfb_server_fb_rect)];
	*msg_pts = nvnc__htonll(pts);

	return stream_write(client->net_stream, buf, sizeof(buf));
}

static const char* encoding_to_string(enum rfb_encodings encoding)
{
	switch (encoding) {
	case RFB_ENCODING_RAW: return "raw";
	case RFB_ENCODING_COPYRECT: return "copyrect";
	case RFB_ENCODING_RRE: return "rre";
	case RFB_ENCODING_HEXTILE: return "hextile";
	case RFB_ENCODING_TIGHT: return "tight";
	case RFB_ENCODING_TRLE: return "trle";
	case RFB_ENCODING_ZRLE: return "zrle";
	case RFB_ENCODING_OPEN_H264: return "open-h264";
	case RFB_ENCODING_CURSOR: return "cursor";
	case RFB_ENCODING_DESKTOPSIZE: return "desktop-size";
	case RFB_ENCODING_DESKTOPNAME: return "desktop-name";
	case RFB_ENCODING_EXTENDEDDESKTOPSIZE: return "extended-desktop-size";
	case RFB_ENCODING_QEMU_EXT_KEY_EVENT: return "qemu-extended-key-event";
	case RFB_ENCODING_QEMU_AUDIO: return "qemu-audio";
	case RFB_ENCODING_QEMU_LED_STATE: return "qemu-led-state";
	case RFB_ENCODING_VMWARE_LED_STATE: return "vmware-led-state";
	case RFB_ENCODING_EXTENDED_CLIPBOARD: return "extended-clipboard";
	case RFB_ENCODING_PTS: return "pts";
	case RFB_ENCODING_NTP: return "ntp";
	case RFB_ENCODING_CONTINUOUSUPDATES: return "continuous-updates";
	case RFB_ENCODING_FENCE: return "fence";
	case RFB_ENCODING_EXT_MOUSE_BUTTONS: return "extended-mouse-buttons";
	}
	return "UNKNOWN";
}

static bool ensure_encoder(struct nvnc_client* client,
		const struct nvnc_composite_fb *fb)
{
	struct nvnc* server = client->server;

	enum rfb_encodings encoding = choose_frame_encoding(client, fb);
	if (client->encoder && encoding == encoder_get_type(client->encoder))
		return true;

	int width = nvnc_composite_fb_width(fb);
	int height = nvnc_composite_fb_height(fb);
	if (client->encoder) {
		server->n_damage_clients -= !(client->encoder->impl->flags &
				ENCODER_IMPL_FLAG_IGNORES_DAMAGE);
		client->encoder->on_done = NULL;
		client->encoder->userdata = NULL;
	}
	encoder_unref(client->encoder);

	/* Zlib streams need to be saved so we keep encoders around that
	 * use them.
	 */
	switch (encoding) {
	case RFB_ENCODING_ZRLE:
		if (!client->zrle_encoder) {
			client->zrle_encoder =
				encoder_new(encoding, width, height);
		}
		client->encoder = client->zrle_encoder;
		encoder_ref(client->encoder);
		break;
	case RFB_ENCODING_TIGHT:
		if (!client->tight_encoder) {
			client->tight_encoder =
				encoder_new(encoding, width, height);
		}
		client->encoder = client->tight_encoder;
		encoder_ref(client->encoder);
		break;
	default:
		client->encoder = encoder_new(encoding, width, height);
		break;
	}

	if (!client->encoder) {
		nvnc_log(NVNC_LOG_ERROR, "Failed to allocate new encoder");
		return false;
	}

	server->n_damage_clients += !(client->encoder->impl->flags &
			ENCODER_IMPL_FLAG_IGNORES_DAMAGE);

	nvnc_log(NVNC_LOG_INFO, "Choosing %s encoding for client %p",
			encoding_to_string(encoding), client);

	return true;
}

static int decrement_pending_requests(struct nvnc_client* client)
{
	assert(!client->is_updating);
	if (client->continuous_updates_enabled)
		return 1;
	process_pending_fence(client);
	return --client->n_pending_requests;
}

static int client_try_encode_frame(struct nvnc_client* client,
		struct nvnc_composite_fb* cfb,
		struct pixman_region16* frame_damage)
{
	if (!ensure_encoder(client, cfb)) {
		nvnc_log(NVNC_LOG_ERROR, "Failed to set up encoder");
		return -1;
	}

	encoder_set_quality(client->encoder, client->quality);
	encoder_set_output_format(client->encoder, &client->pixfmt);
	client->encoder->on_done = on_encode_frame_done;
	client->encoder->userdata = client;

	return encoder_encode(client->encoder, cfb, frame_damage);
}

static int client_encode_frame(struct nvnc_client* client,
		struct nvnc_composite_fb* cfb,
		struct pixman_region16* frame_damage)
{
	if (client_try_encode_frame(client, cfb, frame_damage) >= 0)
		return 0;

	if (!client->encoder)
		return -1;

	if (encoder_get_type(client->encoder) != RFB_ENCODING_OPEN_H264)
		return -1;

	nvnc_log(NVNC_LOG_WARNING,
			"H.264 encoding failed for client %p, falling back to a different encoding",
			client);
	client->is_h264_broken = true;
	return client_try_encode_frame(client, cfb, frame_damage);
}

static void on_compositing_done(struct nvnc_composite_fb* cfb,
		struct pixman_region16* frame_damage, void* userdata)
{
	struct nvnc_client* client = userdata;

	int rc = client_encode_frame(client, cfb, frame_damage);
	if (rc >= 0) {
		if (client->n_pending_requests > 0)
			--client->n_pending_requests;
	} else {
		nvnc_log(NVNC_LOG_ERROR, "Failed to encode current frame");
		client->is_updating = false;
		client->formats_changed = false;
	}
}

/* TODO: This should be const but older versions of pixman do not use const for
 * regions. This has been fixed, but Ubuntu is slow on the uptake as usual,
 * so this will remain non-const for now.
 */
static bool client_has_damage(struct nvnc_client* client)
{
	if (!pixman_region_not_empty(&client->damage))
		return false;

	/* Skip continuous updates without damage inside specified rectangle */
	if (!client->continuous_updates_enabled)
		return true;

	struct pixman_region16 damage;
	pixman_region_init(&damage);
	pixman_region_intersect_rect(&damage, &client->damage,
			client->continuous_updates.x,
			client->continuous_updates.y,
			client->continuous_updates.width,
			client->continuous_updates.height);
	bool result = pixman_region_not_empty(&damage);
	pixman_region_fini(&damage);

	return result;
}

static void attach_desktop_layout_to_frame(const struct nvnc* server,
		struct nvnc_composite_fb* cfb)
{
	struct nvnc_desktop_layout* layout = build_desktop_layout(server,
			nvnc_composite_fb_width(cfb),
			nvnc_composite_fb_height(cfb));
	assert(layout);

	if (!cfb->metadata)
		cfb->metadata = nvnc_frame_metadata_new();

	assert(cfb->metadata);

	free(cfb->metadata->desktop_layout);
	cfb->metadata->desktop_layout = layout;
}

static void process_fb_update_requests(struct nvnc_client* client)
{
	struct nvnc* server = client->server;

	if (client->net_stream->state == STREAM_STATE_CLOSED)
		return;

	if (!have_display_buffers(server))
		return;

	if (client->is_updating)
		return;

	if (!client->continuous_updates_enabled &&
	    client->n_pending_requests == 0)
		return;

	if (!client->is_ext_notified) {
		client->is_ext_notified = true;

		if (send_ext_support_frame(client)) {
			if (decrement_pending_requests(client) <= 0)
				return;
		}
	}

	if (server->cursor_seq != client->cursor_seq
			&& client_has_encoding(client, RFB_ENCODING_CURSOR)) {
		send_cursor_update(client);

		if (decrement_pending_requests(client) <= 0)
			return;
	}

	if (client->needs_desktop_name_update) {
		send_desktop_name_update(client);

		if (decrement_pending_requests(client) <= 0)
			return;
	}

	if (client_send_led_state(client)) {
		if (decrement_pending_requests(client) <= 0)
			return;
	}

	if (!client_has_damage(client))
		return;

	int bandwidth = bwe_get_estimate(client->bwe);
	if (bandwidth != 0) {
		double max_delay = 33.333e-3;
		int max_inflight = round(bandwidth *
				(max_delay + client->min_rtt * 1e-6));

		// If there is already more data inflight than the link can
		// handle, let's not put more load on it:
		if (client->inflight_bytes > max_inflight) {
			nvnc_log(NVNC_LOG_DEBUG, "Exceeded bandwidth limit. Dropping frame.");
			return;
		}
	}

	struct nvnc_composite_fb cfb = {
		.n_fbs = server->n_displays
	};
	for (int i = 0; i < server->n_displays; ++i) {
		struct nvnc_display* display = server->displays[i];
		struct nvnc_frame* fb = display->buffer;
		cfb.fbs[i] = fb;
	}

	nvnc_composite_fb_validate(&cfb);

	attach_desktop_layout_to_frame(server, &cfb);

	DTRACE_PROBE1(neatvnc, update_fb_start, client);

	/* The client's damage is exchanged for an empty one */
	struct pixman_region16 damage = client->damage;
	pixman_region_init(&client->damage);

	client->is_updating = true;
	client->formats_changed = false;

	DTRACE_PROBE2(neatvnc, process_fb_update_requests__encode,
			client, nvnc_composite_fb_pts(&cfb));

	/* Damage is clamped here in case the client requested an out of bounds
	 * region.
	 */
	pixman_region_intersect_rect(&damage, &damage, 0, 0,
			nvnc_composite_fb_width(&cfb),
			nvnc_composite_fb_height(&cfb));

	compositor_feed(client->compositor, &cfb, &damage, on_compositing_done,
			client);

	nvnc_frame_metadata_unref(cfb.metadata);
	pixman_region_fini(&damage);
}

static int on_client_fb_update_request(struct nvnc_client* client)
{
	struct rfb_client_fb_update_req_msg* msg =
	        (struct rfb_client_fb_update_req_msg*)(client->msg_buffer +
	                                               client->buffer_index);

	if (client->buffer_len - client->buffer_index < sizeof(*msg))
		return 0;

	int incremental = msg->incremental;
	int x = ntohs(msg->x);
	int y = ntohs(msg->y);
	int width = ntohs(msg->width);
	int height = ntohs(msg->height);

	if (incremental && client->continuous_updates_enabled)
		return sizeof(*msg);

	client->n_pending_requests++;

	/* Note: The region sent from the client is ignored for incremental
	 * updates. This avoids superfluous complexity.
	 */
	if (!incremental) {
		pixman_region_union_rect(&client->damage, &client->damage, x, y,
				width, height);

		if (client->encoder)
			encoder_request_key_frame(client->encoder);
	}

	DTRACE_PROBE1(neatvnc, update_fb_request, client);

	if (!incremental &&
	    client_has_encoding(client, RFB_ENCODING_EXTENDEDDESKTOPSIZE)) {
		free(client->known_layout);
		client->known_layout = NULL;
	}

	process_fb_update_requests(client);

	return sizeof(*msg);
}

static int on_client_key_event(struct nvnc_client* client)
{
	struct nvnc* server = client->server;

	struct rfb_client_key_event_msg* msg =
	        (struct rfb_client_key_event_msg*)(client->msg_buffer +
	                                           client->buffer_index);

	if (client->buffer_len - client->buffer_index < sizeof(*msg))
		return 0;

	int down_flag = msg->down_flag;
	uint32_t keysym = ntohl(msg->key);

	nvnc_key_fn fn = server->key_fn;
	if (fn)
		fn(client, keysym, !!down_flag);

	return sizeof(*msg);
}

static int on_client_qemu_key_event(struct nvnc_client* client)
{
	struct nvnc* server = client->server;

	struct rfb_client_qemu_key_event_msg* msg =
	        (struct rfb_client_qemu_key_event_msg*)(client->msg_buffer +
		                                        client->buffer_index);

	if (client->buffer_len - client->buffer_index < sizeof(*msg))
		return 0;

	int down_flag = msg->down_flag;
	uint32_t xt_keycode = ntohl(msg->keycode);
	uint32_t keysym = ntohl(msg->keysym);


	uint32_t evdev_keycode = 0;
	if (xt_keycode < code_map_qnum_to_linux_len) {
		evdev_keycode = code_map_qnum_to_linux[xt_keycode];
	} else {
		nvnc_log(NVNC_LOG_WARNING, "Received too large key code from client: %" PRIu32,
				xt_keycode);
	}
	if (!evdev_keycode)
		evdev_keycode = xt_keycode;

	nvnc_key_fn key_code_fn = server->key_code_fn;
	nvnc_key_fn key_fn = server->key_fn;

	if (key_code_fn)
		key_code_fn(client, evdev_keycode, !!down_flag);
	else if (key_fn)
		key_fn(client, keysym, !!down_flag);

	return sizeof(*msg);
}

// These should be BE according to spec but they are LE in practice.
static enum nvnc_audio_format audio_format_from_qemu(uint8_t format)
{
	switch (format) {
	case RFB_QEMU_AUDIO_FORMAT_U8: return NVNC_AUDIO_FORMAT_U8;
	case RFB_QEMU_AUDIO_FORMAT_S8: return NVNC_AUDIO_FORMAT_S8;
	case RFB_QEMU_AUDIO_FORMAT_U16: return NVNC_AUDIO_FORMAT_U16;
	case RFB_QEMU_AUDIO_FORMAT_S16: return NVNC_AUDIO_FORMAT_S16;
	case RFB_QEMU_AUDIO_FORMAT_U32: return NVNC_AUDIO_FORMAT_U32;
	case RFB_QEMU_AUDIO_FORMAT_S32: return NVNC_AUDIO_FORMAT_S32;
	}
	return NVNC_AUDIO_FORMAT_UNSPEC;
}

static void send_qemu_audio_op(struct nvnc_client* client,
		enum rfb_qemu_audio_server_op op)
{
	struct rfb_qemu_audio_msg msg = {
		.type = RFB_SERVER_TO_CLIENT_QEMU,
		.subtype = RFB_SERVER_TO_CLIENT_QEMU_AUDIO,
		.operation = htons(op),
	};
	stream_write(client->net_stream, &msg, sizeof(msg));
}

static void notify_audio_config(struct nvnc_client* client)
{
	nvnc_audio_config_fn fn = client->server->audio_sink_config_fn;
	if (fn)
		fn(client, &client->audio_config);
}

static void warn_qemu_audio_without_encoding(struct nvnc_client* client)
{
	if (client->is_audio_without_encoding_logged)
		return;

	nvnc_log(NVNC_LOG_WARNING, "Client %p sent audio message without announcing qemu-audio encoding; ignoring",
			client);
	client->is_audio_without_encoding_logged = true;
}

static int on_client_qemu_audio_enable(struct nvnc_client* client)
{
	if (!client_has_encoding(client, RFB_ENCODING_QEMU_AUDIO)) {
		warn_qemu_audio_without_encoding(client);
		return sizeof(struct rfb_qemu_audio_msg);
	}

	if (client->audio_config.is_enabled)
		return sizeof(struct rfb_qemu_audio_msg);

	client->audio_config.is_enabled = true;
	send_qemu_audio_op(client, RFB_QEMU_AUDIO_SERVER_OP_BEGIN);
	notify_audio_config(client);

	return sizeof(struct rfb_qemu_audio_msg);
}

static int on_client_qemu_audio_disable(struct nvnc_client* client)
{
	if (!client_has_encoding(client, RFB_ENCODING_QEMU_AUDIO)) {
		warn_qemu_audio_without_encoding(client);
		return sizeof(struct rfb_qemu_audio_msg);
	}

	if (!client->audio_config.is_enabled)
		return sizeof(struct rfb_qemu_audio_msg);

	client->audio_config.is_enabled = false;
	send_qemu_audio_op(client, RFB_QEMU_AUDIO_SERVER_OP_END);
	notify_audio_config(client);

	return sizeof(struct rfb_qemu_audio_msg);
}

static int on_client_qemu_audio_set_format(struct nvnc_client* client)
{
	struct rfb_client_qemu_audio_format_msg* msg =
		(struct rfb_client_qemu_audio_format_msg*)(client->msg_buffer +
				client->buffer_index);

	if (client->buffer_len - client->buffer_index < sizeof(*msg))
		return 0;

	if (!client_has_encoding(client, RFB_ENCODING_QEMU_AUDIO)) {
		warn_qemu_audio_without_encoding(client);
		return sizeof(*msg);
	}

	enum nvnc_audio_format format =
		audio_format_from_qemu(msg->sample_format);
	if (format == NVNC_AUDIO_FORMAT_UNSPEC) {
		nvnc_log(NVNC_LOG_WARNING, "Client requested invalid audio sample format: %d",
				msg->sample_format);
		nvnc_client_close(client);
		return -1;
	}

	if (msg->n_channels != 1 && msg->n_channels != 2) {
		nvnc_log(NVNC_LOG_WARNING, "Client requested invalid audio channel count: %d",
				msg->n_channels);
		nvnc_client_close(client);
		return -1;
	}

	client->audio_config.format = format;
	client->audio_config.rate = ntohl(msg->frequency);
	audio_config_set_channel_count(&client->audio_config, msg->n_channels);

	if (client->audio_config.is_enabled)
		notify_audio_config(client);

	return sizeof(*msg);
}

static int on_client_qemu_audio(struct nvnc_client* client)
{
	struct rfb_qemu_audio_msg* msg =
		(struct rfb_qemu_audio_msg*)(client->msg_buffer +
				client->buffer_index);

	if (client->buffer_len - client->buffer_index < sizeof(*msg))
		return 0;

	enum rfb_qemu_audio_client_op op = ntohs(msg->operation);

	switch (op) {
	case RFB_QEMU_AUDIO_CLIENT_OP_ENABLE:
		return on_client_qemu_audio_enable(client);
	case RFB_QEMU_AUDIO_CLIENT_OP_DISABLE:
		return on_client_qemu_audio_disable(client);
	case RFB_QEMU_AUDIO_CLIENT_OP_SET_FORMAT:
		return on_client_qemu_audio_set_format(client);
	}

	nvnc_log(NVNC_LOG_WARNING, "Got invalid qemu audio operation from client: %p",
			client);
	nvnc_client_close(client);
	return -1;
}

static int on_client_qemu_event(struct nvnc_client* client)
{
	if (client->buffer_len - client->buffer_index < 2)
		return 0;

	enum rfb_client_to_server_qemu_msg_type subtype =
	        client->msg_buffer[client->buffer_index + 1];

	switch (subtype) {
	case RFB_CLIENT_TO_SERVER_QEMU_KEY_EVENT:
		return on_client_qemu_key_event(client);
	case RFB_CLIENT_TO_SERVER_QEMU_AUDIO:
		return on_client_qemu_audio(client);
	}

	nvnc_log(NVNC_LOG_WARNING, "Got uninterpretable qemu message from client: %p",
			client);
	nvnc_client_close(client);
	return -1;
}

static int on_client_pointer_event(struct nvnc_client* client)
{
	struct nvnc* server = client->server;

	struct rfb_client_pointer_event_msg* msg =
	        (struct rfb_client_pointer_event_msg*)(client->msg_buffer +
	                                               client->buffer_index);

	if (client->buffer_len - client->buffer_index < sizeof(*msg))
		return 0;

	int button_mask = msg->button_mask;
	int message_size = sizeof(*msg);

	if (client->has_ext_mouse_buttons && (button_mask & 0x80)) {
		struct rfb_ext_client_pointer_event_msg* ext_msg =
			(struct rfb_ext_client_pointer_event_msg*)msg;

		if (client->buffer_len - client->buffer_index < sizeof(*ext_msg))
			return 0;

		button_mask &= 0x7f;
		button_mask |= ext_msg->ext_button_mask << 7;
		message_size = sizeof(*ext_msg);
	}

	uint16_t x = ntohs(msg->x);
	uint16_t y = ntohs(msg->y);

	nvnc_pointer_fn fn = server->pointer_fn;
	if (fn)
		fn(client, x, y, button_mask);

	nvnc_normalised_pointer_fn norm_fn = server->normalised_pointer_fn;
	if (norm_fn) {
		uint16_t desktop_width, desktop_height;
		calculate_desktop_extents(server, &desktop_width,
				&desktop_height);
		double x_norm = (double)x / desktop_width;
		double y_norm = (double)y / desktop_height;
		norm_fn(client, x_norm, y_norm, button_mask);
	}

	return message_size;
}

static void send_ext_clipboard_caps(struct nvnc_client* client)
{
	struct rfb_ext_clipboard_msg msg = {};

	msg.type = RFB_SERVER_TO_CLIENT_SERVER_CUT_TEXT;
	msg.length = htonl(-8);
	msg.flags = htonl(RFB_EXT_CLIPBOARD_CAPS |
			RFB_EXT_CLIPBOARD_FORMAT_TEXT |
			RFB_EXT_CLIPBOARD_ACTION_ALL);

	/* discourage unsolicited provide messages, instead force a
	 * client notify -> server request -> solicited client provide */
	uint32_t max_unsolicited_text_size = 0;

	stream_write(client->net_stream, &msg, sizeof(msg));
	stream_write(client->net_stream, &max_unsolicited_text_size,
			sizeof(max_unsolicited_text_size));
}

static void send_ext_clipboard_request(struct nvnc_client* client)
{
	struct rfb_ext_clipboard_msg msg = {};

	msg.type = RFB_SERVER_TO_CLIENT_SERVER_CUT_TEXT;
	msg.length = htonl(-4);
	msg.flags = htonl(RFB_EXT_CLIPBOARD_ACTION_REQUEST |
			RFB_EXT_CLIPBOARD_FORMAT_TEXT);

	stream_write(client->net_stream, &msg, sizeof(msg));
}

static void send_ext_clipboard_notify(struct nvnc_client* client)
{
	struct rfb_ext_clipboard_msg msg = {};

	msg.type = RFB_SERVER_TO_CLIENT_SERVER_CUT_TEXT;
	msg.length = htonl(-4);
	uint32_t flags = RFB_EXT_CLIPBOARD_ACTION_NOTIFY;
	if (client->server->ext_clipboard_provide_msg.buffer)
		flags |= RFB_EXT_CLIPBOARD_FORMAT_TEXT;
	msg.flags = htonl(flags);

	stream_write(client->net_stream, &msg, sizeof(msg));
}

static void send_ext_clipboard_provide(struct nvnc_client* client)
{
	assert(client->server->ext_clipboard_provide_msg.buffer);

	struct rfb_ext_clipboard_msg msg = {};

	msg.type = RFB_SERVER_TO_CLIENT_SERVER_CUT_TEXT;
	msg.length = htonl(-(4 + client->server->ext_clipboard_provide_msg.length));
	msg.flags = htonl(RFB_EXT_CLIPBOARD_ACTION_PROVIDE |
			RFB_EXT_CLIPBOARD_FORMAT_TEXT);

	stream_write(client->net_stream, &msg, sizeof(msg));
	stream_write(client->net_stream,
			client->server->ext_clipboard_provide_msg.buffer,
			client->server->ext_clipboard_provide_msg.length);
}

static char* crlf_to_lf(const char* src, size_t len)
{
	/* caller will read this as a null-terminated string */
	char* lf_buf = malloc(len + 1);
	if (!lf_buf)
		return NULL;

	const char* in = src;
	size_t in_len = len;
	char* out = lf_buf;
	while (in_len > 0) {
		if (*in != '\r') {
			*out++ = *in++;
			in_len--;
			continue;
		}

		if ((in_len == 1) || (*(in + 1) != '\n'))
			*out++ = '\n';

		in++;
		in_len--;
	}
	*out = 0;

	return lf_buf;
}

static void notify_cut_text_utf8(struct nvnc_client* client, const char* text,
		uint32_t len)
{
	struct nvnc* server = client->server;

	if (!server->cut_text_fn)
		return;

	server->cut_text_fn(client, text, len);
}

static void notify_cut_text_latin1(struct nvnc_client* client, const char* text,
		uint32_t len)
{
	struct nvnc* server = client->server;

	if (!server->cut_text_fn)
		return;

	char* utf8 = malloc(LATIN1_TO_UTF8_MAX_SIZE(len));
	if (!utf8) {
		nvnc_log(NVNC_LOG_ERROR, "OOM: %m");
		return;
	}

	size_t utf8_len = latin1_to_utf8(utf8, text, len);

	server->cut_text_fn(client, utf8, utf8_len);
	free(utf8);
}

static void process_client_ext_clipboard_provide(struct nvnc_client* client,
		unsigned char* zlib_data, size_t zlib_len)
{
	int rc;

	z_stream zs;
	zs.zalloc = NULL;
	zs.zfree = NULL;
	zs.opaque = NULL;
	zs.avail_in = 0;
	zs.next_in = NULL;
	if (inflateInit(&zs) != Z_OK)
		return;

	uint32_t inflate_len;

	zs.avail_in = zlib_len;
	zs.next_in = zlib_data;
	zs.avail_out = 4;
	zs.next_out = (unsigned char*)&inflate_len;
	rc = inflate(&zs, Z_SYNC_FLUSH);
	if (rc != Z_OK) {
		nvnc_log(NVNC_LOG_WARNING, "Failed to inflate client's clipboard text: %p",
				client);
		inflateEnd(&zs);
		return;
	}
	inflate_len = ntohl(inflate_len);

	if (inflate_len <= 1) {
		nvnc_log(NVNC_LOG_DEBUG, "Client sent empty clipboard update: %p",
				client);
		inflateEnd(&zs);
		return;
	}

	unsigned char* inflate_buf = malloc(inflate_len);
	if (!inflate_buf) {
		nvnc_log(NVNC_LOG_ERROR, "OOM: %m");
		inflateEnd(&zs);
		return;
	}

	zs.avail_out = inflate_len;
	zs.next_out = inflate_buf;
	rc = inflate(&zs, Z_SYNC_FLUSH);
	inflateEnd(&zs);
	if (rc != Z_OK && rc != Z_STREAM_END) {
		nvnc_log(NVNC_LOG_WARNING, "Failed to inflate client's clipboard text: %p",
				client);
		free(inflate_buf);
		return;
	}

	if (inflate_buf[inflate_len - 1]) {
		nvnc_log(NVNC_LOG_WARNING, "Client sent badly formatted clipboard text: %p",
				client);
		free(inflate_buf);
		return;
	}

	char* converted_buf = crlf_to_lf((const char*)inflate_buf, inflate_len - 1);
	free(inflate_buf);
	if (!converted_buf) {
		nvnc_log(NVNC_LOG_ERROR, "OOM: %m");
		return;
	}
	size_t converted_len = strlen(converted_buf);

	notify_cut_text_utf8(client, converted_buf, converted_len);

	free(converted_buf);
}

static int process_client_ext_clipboard(struct nvnc_client* client)
{
	struct rfb_ext_clipboard_msg* msg =
		(struct rfb_ext_clipboard_msg*)(client->msg_buffer +
					client->buffer_index);

	size_t left_to_process = client->buffer_len - client->buffer_index;

	if (left_to_process < sizeof(*msg))
		return 0;

	int32_t length = -(ntohl(msg->length));
	length = length - 4; /* length starting from after flags */

	uint32_t flags = ntohl(msg->flags);

	/* make sure that there is space to read a correctly-sized caps message
	 * right now
	 */
	if (flags & RFB_EXT_CLIPBOARD_CAPS)
		if (left_to_process < sizeof(*msg) + MIN(16 * 4, length))
			return 0;

	int32_t max_length = MAX_CUT_TEXT_SIZE;

	/* Messages greater than this size are unsupported */
	if (length > max_length) {
		nvnc_log(NVNC_LOG_ERROR, "Extended clipboard payload length (%d) is greater than max supported length (%d)",
				length, max_length);
		nvnc_client_close(client);
		return -1;
	}

	size_t msg_size = sizeof(*msg) + length;

	/* this is expected to be a text provide message. if not, tell
	 * process_big_cut_text to ignore it, to avoid unnecessarily attempting
	 * to inflate garbage
	 */
	if (msg_size > left_to_process) {
		assert(!client->cut_text.buffer);
		client->cut_text.buffer = malloc(length);
		if (!client->cut_text.buffer) {
			nvnc_log(NVNC_LOG_ERROR, "OOM: %m");
			nvnc_client_close(client);
			return -1;
		}

		size_t partial_size = left_to_process - sizeof(*msg);

		memcpy(client->cut_text.buffer, msg->zlib_stream, partial_size);

		client->cut_text.is_zlib = true;
		client->cut_text.length = length;
		client->cut_text.index = partial_size;

		client->cut_text.is_text_provide = (flags & RFB_EXT_CLIPBOARD_ACTION_PROVIDE &&
				flags & RFB_EXT_CLIPBOARD_FORMAT_TEXT &&
				!(flags & RFB_EXT_CLIPBOARD_CAPS));

		return left_to_process;
	}

	if (flags & RFB_EXT_CLIPBOARD_CAPS) {
		client->ext_clipboard_caps = flags;

		/* we only care about text, which will always be listed first */
		if (length >= 4)
			client->ext_clipboard_max_unsolicited_text_size =
				ntohl(msg->max_unsolicited_sizes[0]);
	} else if ((flags & RFB_EXT_CLIPBOARD_ACTION_REQUEST) &&
			(flags & RFB_EXT_CLIPBOARD_FORMAT_TEXT) &&
			(client->ext_clipboard_caps & RFB_EXT_CLIPBOARD_ACTION_PROVIDE) &&
			(client->server->ext_clipboard_provide_msg.buffer)) {
		send_ext_clipboard_provide(client);
	} else if ((flags & RFB_EXT_CLIPBOARD_ACTION_PEEK) &&
			(client->ext_clipboard_caps & RFB_EXT_CLIPBOARD_ACTION_NOTIFY)) {
		send_ext_clipboard_notify(client);
	} else if ((flags & RFB_EXT_CLIPBOARD_ACTION_NOTIFY) &&
			(flags & RFB_EXT_CLIPBOARD_FORMAT_TEXT) &&
			(client->ext_clipboard_caps & RFB_EXT_CLIPBOARD_ACTION_REQUEST)) {
		send_ext_clipboard_request(client);
	} else if ((flags & RFB_EXT_CLIPBOARD_ACTION_PROVIDE) &&
			(flags & RFB_EXT_CLIPBOARD_FORMAT_TEXT)) {
		process_client_ext_clipboard_provide(client, msg->zlib_stream, length);
	}

	return msg_size;
}

static int process_client_cut_text(struct nvnc_client* client)
{
	struct rfb_cut_text_msg* msg =
		(struct rfb_cut_text_msg*)(client->msg_buffer +
					   client->buffer_index);

	size_t left_to_process = client->buffer_len - client->buffer_index;

	uint32_t length = ntohl(msg->length);
	uint32_t max_length = MAX_CUT_TEXT_SIZE;

	/* Messages greater than this size are unsupported */
	if (length > max_length) {
		nvnc_log(NVNC_LOG_ERROR, "Copied text length (%d) is greater than max supported length (%d)",
				length, max_length);
		nvnc_client_close(client);
		return -1;
	}

	size_t msg_size = sizeof(*msg) + length;

	if (msg_size <= left_to_process) {
		notify_cut_text_latin1(client, msg->text, length);

		return msg_size;
	}

	assert(!client->cut_text.buffer);

	client->cut_text.buffer = malloc(length);
	if (!client->cut_text.buffer) {
		nvnc_log(NVNC_LOG_ERROR, "OOM: %m");
		nvnc_client_close(client);
		return -1;
	}

	size_t partial_size = left_to_process - sizeof(*msg);

	memcpy(client->cut_text.buffer, msg->text, partial_size);

	client->cut_text.is_zlib = false;
	client->cut_text.is_text_provide = false;
	client->cut_text.length = length;
	client->cut_text.index = partial_size;

	return left_to_process;
}

static int on_client_cut_text(struct nvnc_client* client)
{
	struct rfb_cut_text_msg* msg =
		(struct rfb_cut_text_msg*)(client->msg_buffer +
					   client->buffer_index);

	size_t left_to_process = client->buffer_len - client->buffer_index;

	if (left_to_process < sizeof(*msg))
		return 0;

	if (client_has_encoding(client, RFB_ENCODING_EXTENDED_CLIPBOARD) &&
			((int32_t)ntohl(msg->length) < 0))
		return process_client_ext_clipboard(client);

	return process_client_cut_text(client);
}

static int on_client_enable_continuous_updates(struct nvnc_client* client)
{
	struct rfb_enable_continuous_updates_msg* msg =
	        (struct rfb_enable_continuous_updates_msg*)
	        (client->msg_buffer + client->buffer_index);

	if (client->buffer_len - client->buffer_index < sizeof(*msg))
		return 0;

	client->continuous_updates_enabled = msg->enable_flag;

	if (msg->enable_flag) {
		client->continuous_updates.x = ntohs(msg->x);
		client->continuous_updates.y = ntohs(msg->y);
		client->continuous_updates.width = ntohs(msg->width);
		client->continuous_updates.height = ntohs(msg->height);

		/* If there are any pending messages left, make sure they are processed */
		process_fb_update_requests(client);
	} else {
		client->continuous_updates.x = 0;
		client->continuous_updates.y = 0;
		client->continuous_updates.width = 0;
		client->continuous_updates.height = 0;

		nvnc_send_end_of_continuous_updates(client);
	}

	return sizeof(*msg);
}

static void process_big_cut_text(struct nvnc_client* client)
{
	assert(client->cut_text.length > client->cut_text.index);

	void* start = client->cut_text.buffer + client->cut_text.index;
	size_t space = client->cut_text.length - client->cut_text.index;

	space = MIN(space, MSG_BUFFER_SIZE);

	ssize_t n_read = stream_read(client->net_stream, start, space);

	if (n_read == 0)
		return;

	if (n_read < 0) {
		if (errno != EAGAIN) {
			nvnc_log(NVNC_LOG_INFO, "Client connection error: %p",
					client);
			nvnc_client_close(client);
		}

		return;
	}

	client->cut_text.index += n_read;

	if (client->cut_text.index != client->cut_text.length)
		return;

	if (client->cut_text.is_zlib) {
		if (client->cut_text.is_text_provide)
			process_client_ext_clipboard_provide(client,
					(unsigned char*)client->cut_text.buffer,
					client->cut_text.length);
	} else {
		notify_cut_text_latin1(client, client->cut_text.buffer,
				client->cut_text.length);
	}

	free(client->cut_text.buffer);
	client->cut_text.buffer = NULL;
}

static void ext_clipboard_save_provide_msg(struct nvnc* server, const char* text,
		uint32_t len)
{
	if (server->ext_clipboard_provide_msg.buffer || !len) {
		free(server->ext_clipboard_provide_msg.buffer);
		server->ext_clipboard_provide_msg.buffer = NULL;
	}

	if (!len)
		return;

	/* requires null terminator */
	size_t provide_msg_len = 4 + len + 1;
	unsigned char* provide_msg_buf = malloc(provide_msg_len);
	if (!provide_msg_buf) {
		nvnc_log(NVNC_LOG_ERROR, "OOM: %m");
		return;
	}

	uint32_t nlen = htonl(len);
	memcpy(provide_msg_buf, &nlen, 4);
	memcpy(provide_msg_buf + 4, text, len);
	provide_msg_buf[provide_msg_len - 1] = 0;

	unsigned long length = compressBound(provide_msg_len);
	server->ext_clipboard_provide_msg.buffer = malloc(length);
	if (!server->ext_clipboard_provide_msg.buffer) {
		nvnc_log(NVNC_LOG_ERROR, "OOM: %m");
		free(provide_msg_buf);
		return;
	}

	int rc;
	rc = compress((unsigned char*)server->ext_clipboard_provide_msg.buffer,
			&length, provide_msg_buf, provide_msg_len);
	server->ext_clipboard_provide_msg.length = length;

	free(provide_msg_buf);

	if (rc != Z_OK) {
		nvnc_log(NVNC_LOG_ERROR, "Failed to compress extended clipboard payload");
		free(server->ext_clipboard_provide_msg.buffer);
		server->ext_clipboard_provide_msg.buffer = NULL;
	}
}

static void send_cut_text_to_client(struct nvnc_client* client,
		const char* text, uint32_t len)
{
       struct rfb_cut_text_msg msg = {};

       msg.type = RFB_SERVER_TO_CLIENT_SERVER_CUT_TEXT;
       msg.length = htonl(len);

       stream_write(client->net_stream, &msg, sizeof(msg));
       stream_write(client->net_stream, text, len);
}

static void send_cut_text_utf8(struct nvnc* server,
		const char* text, uint32_t len)
{
	struct nvnc_client* client;

	ext_clipboard_save_provide_msg(server, text, len);

	LIST_FOREACH (client, &server->clients, link) {
		if (client_has_encoding(client, RFB_ENCODING_EXTENDED_CLIPBOARD)) {
			if (!server->ext_clipboard_provide_msg.buffer)
				continue;

			if (client->ext_clipboard_caps & RFB_EXT_CLIPBOARD_ACTION_PROVIDE &&
					len <= client->ext_clipboard_max_unsolicited_text_size)
				send_ext_clipboard_provide(client);
			else if (client->ext_clipboard_caps & RFB_EXT_CLIPBOARD_ACTION_NOTIFY)
				send_ext_clipboard_notify(client);
		}
	}
}

static void send_cut_text_latin1(struct nvnc* server,
		const char* text, uint32_t len)
{
	struct nvnc_client* client;

	char* latin1_buf = malloc(UTF8_TO_LATIN1_MAX_SIZE(len));
	if (!latin1_buf) {
		nvnc_log(NVNC_LOG_ERROR, "OOM: %m");
		return;
	}

	size_t latin1_len = utf8_to_latin1(latin1_buf, text, len);

	LIST_FOREACH (client, &server->clients, link) {
		if (!client_has_encoding(client, RFB_ENCODING_EXTENDED_CLIPBOARD)) {
			send_cut_text_to_client(client, latin1_buf, latin1_len);
		}
	}

	free(latin1_buf);
}

EXPORT
void nvnc_send_cut_text(struct nvnc* server, const char* text, uint32_t len)
{
	struct nvnc_client* client;

	bool latin1_in_use = false;
	bool utf8_in_use = false;

	LIST_FOREACH (client, &server->clients, link) {
		if (client_has_encoding(client, RFB_ENCODING_EXTENDED_CLIPBOARD)) {
			utf8_in_use = true;
		} else {
			latin1_in_use = true;
		}
	}

	if (utf8_in_use) {
		send_cut_text_utf8(server, text, len);
	} else {
		free(server->ext_clipboard_provide_msg.buffer);
		server->ext_clipboard_provide_msg.buffer = NULL;
	}

	if (latin1_in_use)
		send_cut_text_latin1(server, text, len);
}

static struct nvnc_desktop_layout* unpack_desktop_layout(uint16_t width,
		uint16_t height, uint8_t n_screens, struct rfb_screen* screens)
{
	struct nvnc_desktop_layout* layout = malloc(sizeof(*layout) +
			n_screens * sizeof(*layout->display_layouts));
	if (!layout)
		return NULL;

	layout->width = width;
	layout->height = height;
	layout->n_display_layouts = n_screens;

	for (size_t i = 0; i < n_screens; ++i)
		nvnc_display_layout_init(&layout->display_layouts[i], &screens[i]);

	return layout;
}

static enum rfb_resize_status check_desktop_layout(struct nvnc_client* client,
		struct nvnc_desktop_layout* layout)
{
	struct nvnc* server = client->server;

	for (size_t i = 0; i < layout->n_display_layouts; ++i) {
		struct nvnc_display_layout* d = &layout->display_layouts[i];

		d->display = nvnc__find_display_by_id(server, d->id);
		if (!d->display) {
			nvnc_log(NVNC_LOG_ERROR, "Unknown display id: %"PRIu32,
					d->id);
			return RFB_RESIZE_STATUS_INVALID_LAYOUT;
		}

		if (d->x_pos + d->width > layout->width ||
				d->y_pos + d->height > layout->height) {
			nvnc_log(NVNC_LOG_ERROR, "Inner layout out of bounds");
			return RFB_RESIZE_STATUS_INVALID_LAYOUT;
		}

		for (size_t r = 0; r < i; ++i)
			if (layout->display_layouts[r].id == d->id) {
				nvnc_log(NVNC_LOG_ERROR, "Got repeted display id");
				return RFB_RESIZE_STATUS_INVALID_LAYOUT;
			}
	}

	if (!server->desktop_layout_fn ||
			!server->desktop_layout_fn(client, layout)) {
		nvnc_log(NVNC_LOG_DEBUG, "Display resizing request rejected");
		return RFB_RESIZE_STATUS_PROHIBITED;
	}

	return RFB_RESIZE_STATUS_REQUEST_FORWARDED;
}

static const char* resize_status_string(enum rfb_resize_status status)
{
	switch (status) {
	case RFB_RESIZE_STATUS_SUCCESS: return "success";
	case RFB_RESIZE_STATUS_PROHIBITED: return "prohibited";
	case RFB_RESIZE_STATUS_OUT_OF_RESOURCES: return "out of resources";
	case RFB_RESIZE_STATUS_INVALID_LAYOUT: return "invalid layout";
	case RFB_RESIZE_STATUS_REQUEST_FORWARDED: return "request forwarded";
	}
	return "unknown";
}

static void send_extended_desktop_size_rect(struct nvnc_client* client,
		const struct nvnc_desktop_layout* layout,
		enum rfb_resize_initiator initiator,
		enum rfb_resize_status status)
{
	nvnc_log(NVNC_LOG_DEBUG, "Sending extended desktop resize rect: %"PRIu16"x%"PRIu16": %s",
			layout->width, layout->height,
			resize_status_string(status));

	struct rfb_server_fb_rect rect = {
		.encoding = htonl(RFB_ENCODING_EXTENDEDDESKTOPSIZE),
		.x = htons(initiator),
		.y = htons(status),
		.width = htons(layout->width),
		.height = htons(layout->height),
	};

	uint8_t number_of_screens = layout->n_display_layouts;
	uint8_t buf[4] = { number_of_screens };

	stream_write(client->net_stream, &rect, sizeof(rect));
	stream_write(client->net_stream, &buf, sizeof(buf));

	for (int i = 0; i < layout->n_display_layouts; ++i) {
		const struct nvnc_display_layout* dl = &layout->display_layouts[i];
		struct rfb_screen screen = {
			.id = htonl(dl->id),
			.x = htons(dl->x_pos),
			.y = htons(dl->y_pos),
			.width = htons(dl->width),
			.height = htons(dl->height),
		};
		stream_write(client->net_stream, &screen, sizeof(screen));
	}

	if (status == RFB_RESIZE_STATUS_SUCCESS)
		client_set_known_layout(client, layout);
}

static int on_client_set_desktop_size_event(struct nvnc_client* client)
{
	struct rfb_client_set_desktop_size_event_msg* msg =
		(struct rfb_client_set_desktop_size_event_msg*)
		(client->msg_buffer + client->buffer_index);

	if (client->buffer_len - client->buffer_index < sizeof(*msg))
		return 0;

	uint8_t n_screens = msg->number_of_screens;

	if (client->buffer_len - client->buffer_index < sizeof(*msg) +
			n_screens * sizeof(struct rfb_screen))
		return 0;

	uint16_t width = ntohs(msg->width);
	uint16_t height = ntohs(msg->height);

	struct nvnc_desktop_layout* layout =
		unpack_desktop_layout(width, height, n_screens, msg->screens);
	assert(layout);

	enum rfb_resize_status status = check_desktop_layout(client, layout);

	nvnc_log(NVNC_LOG_DEBUG, "Client requested resize to %"PRIu16"x%"PRIu16", result: %d",
			width, height, status);

	struct rfb_server_fb_update_msg head = {
		.type = RFB_SERVER_TO_CLIENT_FRAMEBUFFER_UPDATE,
		.n_rects = htons(1),
	};
	stream_write(client->net_stream, &head, sizeof(head));

	send_extended_desktop_size_rect(client, layout,
			RFB_RESIZE_INITIATOR_THIS_CLIENT,
			status);

	free(layout);
	return sizeof(*msg) + n_screens * sizeof(struct rfb_screen);
}

static void update_ntp_stats(struct nvnc_client* client,
		const struct rfb_ntp_msg *msg)
{
	uint32_t t0 = ntohl(msg->t0);
	uint32_t t1 = ntohl(msg->t1);
	uint32_t t2 = ntohl(msg->t2);
	uint32_t t3 = ntohl(msg->t3);

	int32_t delta = (int32_t)(t3 - t0) - (int32_t)(t2 - t1);
	int32_t theta = ((int32_t)(t1 - t0) + (int32_t)(t2 - t3)) / 2;

	nvnc_log(NVNC_LOG_DEBUG, "NTP: delta: %.2f ms, theta: %.2f ms",
			delta / 1e3, theta / 1e3);
}

static int on_client_ntp(struct nvnc_client* client)
{
	struct rfb_ntp_msg msg;

	if (client->buffer_len - client->buffer_index < sizeof(msg))
		return 0;

	memcpy(&msg, client->msg_buffer + client->buffer_index, sizeof(msg));

	if (msg.t3 != 0) {
		update_ntp_stats(client, &msg);
		return sizeof(msg);
	}

	msg.t1 = htonl(gettime_us(CLOCK_MONOTONIC));
	msg.t2 = msg.t1;

	stream_write(client->net_stream, &msg, sizeof(msg));

	return sizeof(msg);
}

static bool on_fence_request(struct nvnc_client* client,
		enum rfb_fence_flags flags, const void* payload, size_t length)
{
	flags &= RFB_FENCE_MASK;

	// If a fence is already pending, we can't process this fence request.
	// This is what we'll want to do anyway if BLOCK_AFTER is set.
	// TODO: Queue pending fences?
	if (client->n_pending_requests > 0) {
		client->is_blocked_by_fence = true;
		return false;
	}

	if ((flags & RFB_FENCE_BLOCK_BEFORE) &&
			client->n_pending_requests + client->is_updating > 0) {
		client->pending_fence.n_pending_requests =
			client->n_pending_requests + client->is_updating;
	} else if ((flags & RFB_FENCE_SYNC_NEXT) && client->is_updating) {
		client->pending_fence.n_pending_requests = 1;
		client->must_block_after_next_message =
			!!(flags & RFB_FENCE_BLOCK_AFTER);
	}

	if (client->pending_fence.n_pending_requests == 0) {
		send_fence(client, flags, payload, length);
	} else {
		client->is_blocked_by_fence =
			flags == (RFB_FENCE_BLOCK_BEFORE | RFB_FENCE_BLOCK_AFTER);
		client->pending_fence.flags = flags;
		client->pending_fence.length = length;
		memcpy(client->pending_fence.payload, payload, length);
	}

	return true;
}

static void on_fence_response(struct nvnc_client* client,
		enum rfb_fence_flags flags, const void* payload, size_t length)
{
	// We're only using this for pings

	const uint32_t *payload_u32 = payload;

	uint32_t departure_time_be;
	uint32_t frame_size_be;

	memcpy(&departure_time_be, &payload_u32[0], sizeof(departure_time_be));
	memcpy(&frame_size_be, &payload_u32[1], sizeof(frame_size_be));

	int32_t departure_time = ntohl(departure_time_be);
	uint32_t frame_size = ntohl(frame_size_be);

	if (frame_size == 0)
		return;

	int32_t now = gettime_us(CLOCK_MONOTONIC);
	int32_t rtt = now - departure_time;
	if (rtt < 0) {
		nvnc_log(NVNC_LOG_WARNING, "Got negative RTT on ping response");
		return;
	}

	if (rtt < client->min_rtt) {
		client->min_rtt = rtt;
		bwe_update_rtt_min(client->bwe, rtt);
	}

	struct bwe_sample sample = {
		.bytes = frame_size + sizeof(struct rfb_fence_msg) + length,
		.departure_time = departure_time,
		.arrival_time = now,
	};
	bwe_feed(client->bwe, &sample);

	client->inflight_bytes -= frame_size;

	nvnc_trace("Bandwidth estimate: %.3f Mb/s\n",
			bwe_get_estimate(client->bwe) * 8e-6);

	process_fb_update_requests(client);
}

static int on_client_fence(struct nvnc_client* client)
{
	struct rfb_fence_msg *msg = (struct rfb_fence_msg*)(client->msg_buffer +
			client->buffer_index);

	if (client->buffer_len - client->buffer_index < sizeof(*msg))
		return 0;

	uint8_t length = msg->length;
	if (client->buffer_len - client->buffer_index < sizeof(*msg) + length)
		return 0;

	if (length > 64) {
		nvnc_log(NVNC_LOG_WARNING,
				"Client sent too long fence message. Closing.");
		nvnc_client_close(client);
		return -1;
	}

	enum rfb_fence_flags flags = ntohl(msg->flags);

	if (flags & RFB_FENCE_REQUEST) {
		if (!on_fence_request(client, flags, msg->payload, length))
			return 0;
	} else {
		on_fence_response(client, flags, msg->payload, length);
	}

	return sizeof(*msg) + length;
}

static int on_client_message(struct nvnc_client* client)
{
	if (client->buffer_len - client->buffer_index < 1)
		return 0;

	enum rfb_client_to_server_msg_type type =
	        client->msg_buffer[client->buffer_index];

	switch (type) {
	case RFB_CLIENT_TO_SERVER_SET_PIXEL_FORMAT:
		return on_client_set_pixel_format(client);
	case RFB_CLIENT_TO_SERVER_SET_ENCODINGS:
		return on_client_set_encodings(client);
	case RFB_CLIENT_TO_SERVER_FRAMEBUFFER_UPDATE_REQUEST:
		return on_client_fb_update_request(client);
	case RFB_CLIENT_TO_SERVER_KEY_EVENT:
		return on_client_key_event(client);
	case RFB_CLIENT_TO_SERVER_POINTER_EVENT:
		return on_client_pointer_event(client);
	case RFB_CLIENT_TO_SERVER_CLIENT_CUT_TEXT:
		return on_client_cut_text(client);
	case RFB_CLIENT_TO_SERVER_ENABLE_CONTINUOUS_UPDATES:
		return on_client_enable_continuous_updates(client);
	case RFB_CLIENT_TO_SERVER_QEMU:
		return on_client_qemu_event(client);
	case RFB_CLIENT_TO_SERVER_SET_DESKTOP_SIZE:
		return on_client_set_desktop_size_event(client);
	case RFB_CLIENT_TO_SERVER_NTP:
		return on_client_ntp(client);
	case RFB_CLIENT_TO_SERVER_FENCE:
		return on_client_fence(client);
	}

	nvnc_log(NVNC_LOG_WARNING, "Got uninterpretable message from client: %p",
			client);
	nvnc_client_close(client);
	return -1;
}

static int try_read_client_message(struct nvnc_client* client)
{
	if (client->net_stream->state == STREAM_STATE_CLOSED)
		return -1;

	switch (client->state) {
	case VNC_CLIENT_STATE_WAITING_FOR_VERSION:
		return on_version_message(client);
	case VNC_CLIENT_STATE_WAITING_FOR_SECURITY:
		return on_security_message(client);
	case VNC_CLIENT_STATE_WAITING_FOR_INIT:
		return on_init_message(client);
#ifdef ENABLE_TLS
	case VNC_CLIENT_STATE_WAITING_FOR_VENCRYPT_VERSION:
	case VNC_CLIENT_STATE_WAITING_FOR_VENCRYPT_SUBTYPE:
	case VNC_CLIENT_STATE_WAITING_FOR_VENCRYPT_X509_NONE:
	case VNC_CLIENT_STATE_WAITING_FOR_VENCRYPT_PLAIN_AUTH:
		return vencrypt_handle_message(client);
#endif
#ifdef HAVE_CRYPTO
	case VNC_CLIENT_STATE_WAITING_FOR_DES_AUTH_RESPONSE:
		return des_auth_handle_response(client);
	case VNC_CLIENT_STATE_WAITING_FOR_APPLE_DH_RESPONSE:
		return apple_dh_handle_response(client);
	case VNC_CLIENT_STATE_WAITING_FOR_RSA_AES_PUBLIC_KEY:
	case VNC_CLIENT_STATE_WAITING_FOR_RSA_AES_CHALLENGE:
	case VNC_CLIENT_STATE_WAITING_FOR_RSA_AES_CLIENT_HASH:
	case VNC_CLIENT_STATE_WAITING_FOR_RSA_AES_CREDENTIALS:
		return rsa_aes_handle_message(client);
#endif
	case VNC_CLIENT_STATE_READY:
		return on_client_message(client);
	case VNC_CLIENT_STATE_WAITING_FOR_AUTH:
		// No messages shall be processed while authentication is pending
		return 0;
	}

	nvnc_log(NVNC_LOG_PANIC, "Invalid client state");
	return 0;
}

static void process_client_messages(struct nvnc_client* client)
{
	if (client->is_processing_messages)
		return;
	client->is_processing_messages = true;

	struct weakref_observer client_ref;
	weakref_observer_init(&client_ref, &client->weakref);

	while (!client->is_blocked_by_fence) {
		client->is_blocked_by_fence =
			client->must_block_after_next_message;
		client->must_block_after_next_message = false;

		int rc = try_read_client_message(client);
		if (rc <= 0 || !client_ref.subject)
			break;

		client->buffer_index += rc;
	}

	bool is_client_alive = !!client_ref.subject;
	weakref_observer_deinit(&client_ref);

	if (!is_client_alive)
		return;

	if (client->buffer_index > client->buffer_len)
		nvnc_log(NVNC_LOG_PANIC, "Read-buffer index has grown out of bounds");

	client->buffer_len -= client->buffer_index;
	memmove(client->msg_buffer, client->msg_buffer + client->buffer_index,
			client->buffer_len);
	client->buffer_index = 0;

	client->is_processing_messages = false;
}

static void on_client_event(struct stream* stream, enum stream_event event)
{
	struct nvnc_client* client = stream->userdata;

	assert(client->net_stream && client->net_stream == stream);

#ifdef ENABLE_TLS
	if (event == STREAM_EVENT_TLS_READY) {
		vencrypt_handle_x509_none_tls_ready(client);
		return;
	}
#endif

	if (event == STREAM_EVENT_REMOTE_CLOSED) {
		nvnc_log(NVNC_LOG_INFO, "Client %p hung up", client);
		defer_client_close(client);
		return;
	}

	if (client->cut_text.buffer) {
		process_big_cut_text(client);
		return;
	}

	assert(client->buffer_index == 0);

	void* start = client->msg_buffer + client->buffer_len;
	size_t space = MSG_BUFFER_SIZE - client->buffer_len;
	ssize_t n_read = stream_read(stream, start, space);

	if (n_read == 0)
		return;

	if (n_read < 0) {
		if (errno != EAGAIN) {
			nvnc_log(NVNC_LOG_INFO, "Client connection error: %p",
					client);
			nvnc_client_close(client);
		}

		return;
	}

	client->buffer_len += n_read;

	process_client_messages(client);
}

static void on_handshake_timeout(struct aml_timer* timer)
{
	struct nvnc_client* client = aml_timer_get_userdata(timer);
	assert(timer == client->handshake_timer);
	nvnc_log(NVNC_LOG_ERROR, "Client handshake timed out");
	client_close(client);
}

static void on_connection(struct aml_handler* poll_handle)
{
	struct nvnc__socket* socket = aml_get_userdata(poll_handle);
	struct nvnc* server = socket->parent;

	struct nvnc_client* client = calloc(1, sizeof(*client));
	if (!client)
		return;

	weakref_subject_init(&client->weakref);

	client->server = server;
	client->quality = 10; /* default to lossless */
	client->led_state = -1; /* trigger sending of initial state */
	client->min_rtt = INT32_MAX;
	client->bwe = bwe_create(INT32_MAX);
	client->compositor = compositor_create();

	/* default extended clipboard capabilities */
	client->ext_clipboard_caps =
		RFB_EXT_CLIPBOARD_FORMAT_TEXT |
		RFB_EXT_CLIPBOARD_ACTION_REQUEST |
		RFB_EXT_CLIPBOARD_ACTION_NOTIFY |
		RFB_EXT_CLIPBOARD_ACTION_PROVIDE;
	client->ext_clipboard_max_unsolicited_text_size =
		MAX_CLIENT_UNSOLICITED_TEXT_SIZE;

	int fd = accept4(socket->fd, NULL, 0, SOCK_CLOEXEC);
	if (fd < 0) {
		nvnc_log(NVNC_LOG_WARNING, "Failed to accept a connection");
		goto accept_failure;
	}

	int one = 1;
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

#ifdef ENABLE_WEBSOCKET
	if (socket->type == NVNC_STREAM_WEBSOCKET)
	{
		client->net_stream = stream_ws_new(fd, on_client_event, client);
	}
	else
#endif
	{
		client->net_stream = stream_new(fd, on_client_event, client);
	}
	if (!client->net_stream) {
		nvnc_log(NVNC_LOG_WARNING, "OOM");
		goto stream_failure;
	}

	if (!have_display_buffers(server)) {
		nvnc_log(NVNC_LOG_WARNING, "No display buffer has been set");
		goto buffer_failure;
	}

	pixman_region_init(&client->damage);

	struct rcbuf* payload = rcbuf_from_string(RFB_VERSION_MESSAGE);
	if (!payload) {
		nvnc_log(NVNC_LOG_WARNING, "OOM");
		goto payload_failure;
	}

	client->last_ping_time = gettime_us(CLOCK_MONOTONIC);
	stream_send(client->net_stream, payload);

	LIST_INSERT_HEAD(&server->clients, client, link);

	client->state = VNC_CLIENT_STATE_WAITING_FOR_VERSION;

	char ip_address[256];
	struct sockaddr_storage addr;
	socklen_t addrlen = sizeof(addr);
	nvnc_client_get_address(client, (struct sockaddr*)&addr, &addrlen);
	sockaddr_to_string(ip_address, sizeof(ip_address),
			(struct sockaddr*)&addr);
	nvnc_log(NVNC_LOG_INFO, "New client connection from %s: %p",
			ip_address, client);

	client->handshake_timer = aml_timer_new(HANDSHAKE_TIMEOUT,
			on_handshake_timeout, client, NULL);
	assert(client->handshake_timer);
	aml_start(aml_get_default(), client->handshake_timer);

	return;

payload_failure:
	pixman_region_fini(&client->damage);
buffer_failure:
	stream_destroy(client->net_stream);
stream_failure:
	close(fd);
accept_failure:
	free(client);
}

static void sockaddr_to_string(char* dst, size_t sz, const struct sockaddr* addr)
{
	struct sockaddr_in *sa_in = (struct sockaddr_in*)addr;
	struct sockaddr_in6 *sa_in6 = (struct sockaddr_in6*)addr;

	switch (addr->sa_family) {
	case AF_INET:
		inet_ntop(addr->sa_family, &sa_in->sin_addr, dst, sz);
		break;
	case AF_INET6:
		inet_ntop(addr->sa_family, &sa_in6->sin6_addr, dst, sz);
		break;
	default:
		nvnc_log(NVNC_LOG_DEBUG,
				"Don't know how to convert sa_family %d to string",
				addr->sa_family);
		if (sz > 0)
			*dst = 0;
		break;
	}
}

static int bind_address_tcp(const char* name, int port)
{
	struct addrinfo hints = {
		.ai_socktype = SOCK_STREAM,
		.ai_flags = AI_PASSIVE,
	};

	struct addrinfo* result;

	char service[256];
	snprintf(service, sizeof(service), "%d", port);

	int rc = getaddrinfo(name, service, &hints, &result);
	if (rc != 0) {
		nvnc_log(NVNC_LOG_ERROR, "Failed to get address info: %s",
				gai_strerror(rc));
		return -1;
	}

	int fd = -1;

	for (struct addrinfo* p = result; p != NULL; p = p->ai_next) {
		char ai_str[256] = { 0 };
		sockaddr_to_string(ai_str, sizeof(ai_str), p->ai_addr);
		nvnc_log(NVNC_LOG_DEBUG, "Trying address: %s", ai_str);

		fd = socket(p->ai_family, p->ai_socktype | SOCK_CLOEXEC,
				p->ai_protocol);
		if (fd < 0) {
			nvnc_log(NVNC_LOG_DEBUG, "Failed to create socket: %m");
			continue;
		}

		int one = 1;
		if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(int)) < 0) {
			nvnc_log(NVNC_LOG_DEBUG, "Failed to set SO_REUSEADDR: %m");
			goto failure;
		}

		if (bind(fd, p->ai_addr, p->ai_addrlen) == 0) {
			nvnc_log(NVNC_LOG_DEBUG, "Successfully bound to address");
			break;
		}

		nvnc_log(NVNC_LOG_DEBUG, "Failed to bind to address: %m");
failure:
		close(fd);
		fd = -1;
	}

	freeaddrinfo(result);
	return fd;
}

static int bind_address_unix(const char* name)
{
	struct sockaddr_un addr = {
		.sun_family = AF_UNIX,
	};

	if (strlen(name) >= sizeof(addr.sun_path)) {
		errno = ENAMETOOLONG;
		return -1;
	}
	strcpy(addr.sun_path, name);

	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;

	if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
		close(fd);
		return -1;
	}

	return fd;
}

static struct nvnc__socket* nvnc__listen(struct nvnc* self, int fd,
		enum nvnc_stream_type type)
{
	struct nvnc__socket* socket = calloc(1, sizeof(*socket));
	if (!socket)
		return NULL;

	if (listen(fd, 16) < 0)
		goto failure;

	socket->parent = self;
	socket->type = type;
	socket->fd = fd;
	socket->is_external = true;

	socket->poll_handle = aml_handler_new(fd, on_connection, socket, NULL);
	if (!socket->poll_handle) {
		goto failure;
	}

	aml_start(aml_get_default(), socket->poll_handle);

	LIST_INSERT_HEAD(&self->sockets, socket, link);
	return socket;

failure:
	free(socket);
	return NULL;
}

EXPORT
struct nvnc* nvnc_new(void)
{
	nvnc__log_init();
	aml_require_workers(aml_get_default(), -1);

	struct nvnc* self = calloc(1, sizeof(*self));
	if (!self)
		return NULL;

	strcpy(self->name, DEFAULT_NAME);

	LIST_INIT(&self->sockets);
	LIST_INIT(&self->clients);

	return self;
}

EXPORT
int nvnc_listen(struct nvnc* self, int fd, enum nvnc_stream_type type)
{
	struct nvnc__socket* socket = nvnc__listen(self, fd, type);
	return socket ? 0 : -1;
}

EXPORT
int nvnc_listen_tcp(struct nvnc* self, const char* addr, uint16_t port,
		enum nvnc_stream_type type)
{
	int fd = bind_address_tcp(addr, port);
	if (fd < 0)
		return -1;

	struct nvnc__socket* socket = nvnc__listen(self, fd, type);
	if (!socket) {
		close(fd);
		return -1;
	}

	socket->is_external = false;
	return 0;
}

EXPORT
int nvnc_listen_unix(struct nvnc* self, const char* path,
		enum nvnc_stream_type type)
{
	int fd = bind_address_unix(path);
	if (fd < 0)
		return -1;

	struct nvnc__socket* socket = nvnc__listen(self, fd, type);
	if (!socket)
		goto failure;

	socket->is_external = false;
	return 0;

failure:
	if (type == NVNC_STREAM_WEBSOCKET) {
		unlink(path);
	}
	close(fd);

	return -1;
}

static void unlink_fd_path(int fd)
{
	struct sockaddr_un addr;
	socklen_t addr_len = sizeof(addr);

	if (getsockname(fd, (struct sockaddr*)&addr, &addr_len) == 0) {
		if (addr.sun_family == AF_UNIX) {
			unlink(addr.sun_path);
		}
	}
}

EXPORT
void nvnc_del(struct nvnc* self)
{
	self->is_closing = true;

	nvnc_cleanup_fn cleanup = self->cleanup_fn;
	if (cleanup)
		cleanup(self->userdata);

	for (int i = 0; i < self->n_displays; ++i) {
		struct nvnc_display *display = self->displays[i];
		assert(display);
		nvnc_display_unref(display);
	}

	nvnc_frame_unref(self->cursor.buffer);
	self->cursor.buffer = NULL;

	// The stream is closed first to stop all communication and to make sure
	// that encoding of new frames does not start.
	struct nvnc_client* client;
	LIST_FOREACH(client, &self->clients, link)
		stream_close(client->net_stream);

	while (!LIST_EMPTY(&self->clients))
		client_close(LIST_FIRST(&self->clients));

	while (!LIST_EMPTY(&self->sockets)) {
		struct nvnc__socket* socket = LIST_FIRST(&self->sockets);
		LIST_REMOVE(socket, link);

		aml_stop(aml_get_default(), socket->poll_handle);
		aml_unref(socket->poll_handle);

		if (!socket->is_external) {
			unlink_fd_path(socket->fd);
		}
		close(socket->fd);

		free(socket);
	}

#ifdef HAVE_CRYPTO
	crypto_rsa_priv_key_del(self->rsa_priv);
	crypto_rsa_pub_key_del(self->rsa_pub);
#endif

#ifdef ENABLE_TLS
	if (self->tls_creds) {
		gnutls_certificate_free_credentials(self->tls_creds);
		gnutls_global_deinit();
	}
#endif

	free(self->ext_clipboard_provide_msg.buffer);

	free(self);
}

static void process_pending_fence(struct nvnc_client* client)
{
	if (client->pending_fence.n_pending_requests == 0) {
		assert(!client->is_blocked_by_fence);
		return;
	}

	if (--client->pending_fence.n_pending_requests != 0)
		return;

	send_fence(client, client->pending_fence.flags,
			client->pending_fence.payload,
			client->pending_fence.length);
	memset(&client->pending_fence, 0, sizeof(client->pending_fence));

	client->is_blocked_by_fence = false;
	process_client_messages(client);
}

static enum rfb_encodings choose_frame_encoding(struct nvnc_client* client,
		const struct nvnc_composite_fb* fb)
{
	for (size_t i = 0; i < client->n_encodings; ++i) {
		switch (client->encodings[i]) {
		case RFB_ENCODING_RAW:
		case RFB_ENCODING_TIGHT:
		case RFB_ENCODING_ZRLE:
			return client->encodings[i];
#ifdef ENABLE_OPEN_H264
		case RFB_ENCODING_OPEN_H264:
			// h264 is useless for sw frames
			for (int i = 0; i < fb->n_fbs; ++i)
				if (fb->fbs[i]->buffer->type != NVNC_BUFFER_GBM_BO)
					goto skip;
			if (client->is_h264_broken ||
					!have_working_h264_encoder())
				break;
			return client->encodings[i];
#endif
		default:
			break;
		}
#ifdef ENABLE_OPEN_H264
skip:;
#endif
	}

	return RFB_ENCODING_RAW;
}

static bool client_has_encoding(const struct nvnc_client* client,
		enum rfb_encodings encoding)
{
	for (size_t i = 0; i < client->n_encodings; ++i)
		if (client->encodings[i] == encoding)
			return true;

	return false;
}

static void finish_fb_update(struct nvnc_client* client,
		struct encoded_frame* frame)
{
	if (client->net_stream->state == STREAM_STATE_CLOSED)
		goto complete;

	if (client->formats_changed &&
			!client_has_encoding(client, RFB_ENCODING_FENCE)) {
		/* Client has requested new pixel format or encoding in the
		 * meantime, so it probably won't know what to do with this
		 * frame. Pending requests get incremented because this one is
		 * dropped.
		 */
		nvnc_log(NVNC_LOG_DEBUG, "Client changed pixel format or encoding with in-flight buffer");
		client->n_pending_requests++;
		goto complete;
	}

	DTRACE_PROBE2(neatvnc, send_fb_start, client, pts);
	frame->n_rects += will_send_pts(client, frame->pts) ? 1 : 0;

	bool is_resized =
		!client->known_layout ||
		!nvnc_desktop_layout_eq(client->known_layout,
				frame->metadata->desktop_layout);
	if (is_resized) {
		frame->n_rects += 1;

		if (!client_supports_resizing(client)) {
			nvnc_log(NVNC_LOG_ERROR, "Display has been resized but client does not support resizing.  Closing.");
			client_close(client);
			return;
		}
	}

	struct rfb_server_fb_update_msg update_msg = {
		.type = RFB_SERVER_TO_CLIENT_FRAMEBUFFER_UPDATE,
		.n_rects = htons(frame->n_rects),
	};
	if (stream_write(client->net_stream, &update_msg,
			sizeof(update_msg)) < 0)
		goto complete;

	if (is_resized && send_desktop_resize_rect(client,
				frame->metadata->desktop_layout) < 0)
		goto complete;

	if (send_pts_rect(client, frame->pts) < 0)
		goto complete;

	encoded_frame_ref(frame);
	if (stream_send(client->net_stream, &frame->buf) < 0)
		goto complete;

	send_ping(client, frame->buf.size);

	if (WEAKREF_GUARD(client->weakref, process_pending_fence(client)))
		return; // client's gone

	DTRACE_PROBE2(neatvnc, send_fb_done, client, pts);

complete:
	if (!client->is_updating)
		return;
	client->is_updating = false;
	process_fb_update_requests(client);
	DTRACE_PROBE1(neatvnc, update_fb_done, client);
}

static void on_encode_frame_done(struct encoder* encoder,
		struct encoded_frame* result)
{
	struct nvnc_client* client = encoder->userdata;
	client->encoder->on_done = NULL;
	client->encoder->userdata = NULL;
	finish_fb_update(client, result);
}

static bool client_supports_resizing(const struct nvnc_client* client)
{
	return client_has_encoding(client, RFB_ENCODING_DESKTOPSIZE) ||
		client_has_encoding(client, RFB_ENCODING_EXTENDEDDESKTOPSIZE);
}

static int send_desktop_resize_rect(struct nvnc_client* client,
		const struct nvnc_desktop_layout* layout)
{
	pixman_region_clear(&client->damage);
	pixman_region_union_rect(&client->damage, &client->damage, 0, 0,
			layout->width, layout->height);

	if (client_has_encoding(client, RFB_ENCODING_EXTENDEDDESKTOPSIZE)) {
		send_extended_desktop_size_rect(client, layout,
				RFB_RESIZE_INITIATOR_SERVER,
				RFB_RESIZE_STATUS_SUCCESS);
		return 0;
	}

	client_set_known_layout(client, layout);

	struct rfb_server_fb_rect rect = {
		.encoding = htonl(RFB_ENCODING_DESKTOPSIZE),
		.width = htons(layout->width),
		.height = htons(layout->height),
	};

	stream_write(client->net_stream, &rect, sizeof(rect));
	return 0;
}

static bool send_ext_support_frame(struct nvnc_client* client)
{
	int has_qemu_ext =
		client_has_encoding(client, RFB_ENCODING_QEMU_EXT_KEY_EVENT);
	int has_ntp = client_has_encoding(client, RFB_ENCODING_NTP);
	int has_ext_mouse_buttons =
		client_has_encoding(client, RFB_ENCODING_EXT_MOUSE_BUTTONS);
	int has_qemu_audio = client->server->audio_sink_config_fn &&
		client_has_encoding(client, RFB_ENCODING_QEMU_AUDIO);
	int n_rects = has_qemu_ext + has_ntp + has_ext_mouse_buttons +
		has_qemu_audio;
	if (n_rects == 0)
		return false;

	struct rfb_server_fb_update_msg head = {
		.type = RFB_SERVER_TO_CLIENT_FRAMEBUFFER_UPDATE,
		.n_rects = htons(n_rects),
	};
	stream_write(client->net_stream, &head, sizeof(head));

	if (has_qemu_ext) {
		struct rfb_server_fb_rect rect = {
			.encoding = htonl(RFB_ENCODING_QEMU_EXT_KEY_EVENT),
		};
		stream_write(client->net_stream, &rect, sizeof(rect));
	}

	if (has_ntp) {
		struct rfb_server_fb_rect rect = {
			.encoding = htonl(RFB_ENCODING_NTP),
		};
		stream_write(client->net_stream, &rect, sizeof(rect));
	}

	if (has_ext_mouse_buttons) {
		struct rfb_server_fb_rect rect = {
			.encoding = htonl(RFB_ENCODING_EXT_MOUSE_BUTTONS),
		};
		stream_write(client->net_stream, &rect, sizeof(rect));
		client->has_ext_mouse_buttons = true;
	}

	if (has_qemu_audio) {
		struct rfb_server_fb_rect rect = {
			.encoding = htonl(RFB_ENCODING_QEMU_AUDIO),
		};
		stream_write(client->net_stream, &rect, sizeof(rect));
	}

	return true;
}

void nvnc__damage_region(struct nvnc* self, const struct pixman_region16* damage)
{
	struct nvnc_client* client;

	LIST_FOREACH(client, &self->clients, link)
		if (client->net_stream->state != STREAM_STATE_CLOSED)
			pixman_region_union(&client->damage, &client->damage,
					(struct pixman_region16*)damage);

	LIST_FOREACH(client, &self->clients, link)
		process_fb_update_requests(client);
}

EXPORT
void nvnc_set_userdata(struct nvnc* self, void* userdata,
		nvnc_cleanup_fn cleanup_fn)
{
	self->userdata = userdata;
	self->cleanup_fn = cleanup_fn;
}

EXPORT
void* nvnc_get_userdata(const struct nvnc* self)
{
	return self->userdata;
}

EXPORT
void nvnc_client_set_userdata(struct nvnc_client* self, void* userdata,
		nvnc_cleanup_fn cleanup_fn)
{
	self->userdata = userdata;
	self->cleanup_fn = cleanup_fn;
}

EXPORT
void* nvnc_client_get_userdata(const struct nvnc_client* self)
{
	return self->userdata;
}

EXPORT
void nvnc_frame_set_userdata(struct nvnc_frame* self, void* userdata,
		nvnc_cleanup_fn cleanup_fn)
{
	self->userdata = userdata;
	self->cleanup_fn = cleanup_fn;
}

EXPORT
void* nvnc_frame_get_userdata(const struct nvnc_frame* self)
{
	return self->userdata;
}

EXPORT
void nvnc_buffer_set_userdata(struct nvnc_buffer* self, void* userdata,
		nvnc_cleanup_fn cleanup_fn)
{
	self->userdata = userdata;
	self->cleanup_fn = cleanup_fn;
}

EXPORT
void* nvnc_buffer_get_userdata(const struct nvnc_buffer* self)
{
	return self->userdata;
}

EXPORT
void nvnc_display_set_userdata(struct nvnc_display* self, void* userdata,
		nvnc_cleanup_fn cleanup_fn)
{
	self->userdata = userdata;
	self->cleanup_fn = cleanup_fn;
}

EXPORT
void* nvnc_display_get_userdata(const struct nvnc_display* self)
{
	return self->userdata;
}

EXPORT
void nvnc_buffer_pool_set_userdata(struct nvnc_buffer_pool* self,
		void* userdata, nvnc_cleanup_fn cleanup_fn)
{
	self->userdata = userdata;
	self->cleanup_fn = cleanup_fn;
}

EXPORT
void* nvnc_buffer_pool_get_userdata(const struct nvnc_buffer_pool* self)
{
	return self->userdata;
}

EXPORT
void nvnc_set_key_fn(struct nvnc* self, nvnc_key_fn fn)
{
	self->key_fn = fn;
}

EXPORT
void nvnc_set_key_code_fn(struct nvnc* self, nvnc_key_fn fn)
{
	self->key_code_fn = fn;
}

EXPORT
void nvnc_set_pointer_fn(struct nvnc* self, nvnc_pointer_fn fn)
{
	self->pointer_fn = fn;
}

EXPORT
void nvnc_set_normalised_pointer_fn(struct nvnc* self, nvnc_normalised_pointer_fn fn)
{
	self->normalised_pointer_fn = fn;
}

EXPORT
void nvnc_set_new_client_fn(struct nvnc* self, nvnc_client_fn fn)
{
	self->new_client_fn = fn;
}

EXPORT
void nvnc_set_cut_text_fn(struct nvnc* self, nvnc_cut_text_fn fn)
{
	self->cut_text_fn = fn;
}

EXPORT
void nvnc_set_desktop_layout_fn(struct nvnc* self, nvnc_desktop_layout_fn fn)
{
	self->desktop_layout_fn = fn;
}

EXPORT
void nvnc_set_audio_sink_config_fn(struct nvnc* self, nvnc_audio_config_fn fn)
{
	self->audio_sink_config_fn = fn;
}

EXPORT
void nvnc_add_display(struct nvnc* self, struct nvnc_display* display)
{
	nvnc_assert(self->n_displays < NVNC_FB_COMPOSITE_MAX,
		"Too many displays added. Maximum is %d", NVNC_FB_COMPOSITE_MAX);

	display->server = self;
	display->id = self->next_display_id++;

	self->displays[self->n_displays++] = display;
	nvnc_display_ref(display);
}

static int nvnc__find_display(const struct nvnc* self, struct nvnc_display *display)
{
	for (int i = 0; i < self->n_displays; ++i) {
		if (self->displays[i] == display)
			return i;
	}
	return -1;
}


void nvnc__reset_encoders(struct nvnc* self)
{
	struct nvnc_client* client;
	LIST_FOREACH (client, &self->clients, link)
		if (client->encoder)
			encoder_reset(client->encoder);
}

EXPORT
void nvnc_remove_display(struct nvnc* self, struct nvnc_display* display)
{
	nvnc_display_unref(display);

	int index = nvnc__find_display(self, display);
	if (index == -1) {
		nvnc_log(NVNC_LOG_ERROR, "Tried to remove non-existent display");
		return;
	}

	self->n_displays--;
	self->displays[index] = self->displays[self->n_displays];
	self->displays[self->n_displays] = NULL;

	// Some encoders have a per-display context, and this signals to those
	// to reset all context and start again.
	nvnc__reset_encoders(self);
}

EXPORT
struct nvnc* nvnc_client_get_server(const struct nvnc_client* client)
{
	return client->server;
}

EXPORT
int nvnc_client_get_address(const struct nvnc_client* client,
		struct sockaddr* restrict addr, socklen_t* restrict addrlen) {
	return getpeername(client->net_stream->fd, addr, addrlen);
}

EXPORT
const char* nvnc_client_get_auth_username(const struct nvnc_client* client) {
	if (client->username[0] == '\0')
		return NULL;
	return client->username;
}

EXPORT
struct nvnc_client* nvnc_client_first(struct nvnc* self)
{
	struct nvnc_client* client;
	LIST_FOREACH(client, &self->clients, link)
		if (client->state == VNC_CLIENT_STATE_READY)
			return client;
	return NULL;
}

EXPORT
struct nvnc_client* nvnc_client_next(struct nvnc_client* client)
{
	assert(client);
	for (client = LIST_NEXT(client, link); client;
			client = LIST_NEXT(client, link))
		if (client->state == VNC_CLIENT_STATE_READY)
			return client;
	return NULL;
}

EXPORT
void nvnc_client_close(struct nvnc_client* client)
{
	client_close(client);
}

EXPORT
bool nvnc_client_supports_cursor(const struct nvnc_client* client)
{
	for (size_t i = 0; i < client->n_encodings; ++i) {
		if (client->encodings[i] == RFB_ENCODING_CURSOR)
			return true;
	}
	return false;
}

static bool client_send_led_state(struct nvnc_client* client)
{
	if (client->pending_led_state == client->led_state)
		return false;

	bool have_qemu_led_state =
		client_has_encoding(client, RFB_ENCODING_QEMU_LED_STATE);
	bool have_vmware_led_state =
		client_has_encoding(client, RFB_ENCODING_VMWARE_LED_STATE);

	if (!have_qemu_led_state && !have_vmware_led_state)
		return false;

	nvnc_log(NVNC_LOG_DEBUG, "Keyboard LED state changed: %x -> %x",
			client->led_state, client->pending_led_state);

	struct vec payload;
	vec_init(&payload, 4096);

	struct rfb_server_fb_update_msg head = {
		.type = RFB_SERVER_TO_CLIENT_FRAMEBUFFER_UPDATE,
		.n_rects = htons(1),
	};

	struct rfb_server_fb_rect rect = {
		.encoding = htonl(RFB_ENCODING_QEMU_LED_STATE),
	};

	vec_append(&payload, &head, sizeof(head));
	vec_append(&payload, &rect, sizeof(rect));

	if (have_qemu_led_state) {
		uint8_t data = client->pending_led_state;
		vec_append(&payload, &data, sizeof(data));
	} else if (have_vmware_led_state) {
		uint32_t data = htonl(client->pending_led_state);
		vec_append(&payload, &data, sizeof(data));
	}

	stream_send(client->net_stream, rcbuf_new(payload.data, payload.len));
	client->led_state = client->pending_led_state;

	return true;
}

EXPORT
void nvnc_client_set_led_state(struct nvnc_client* client,
		enum nvnc_keyboard_led_state state)
{
	client->pending_led_state = state;
	process_fb_update_requests(client);
}

EXPORT
void nvnc_client_audio_sink_feed(struct nvnc_client* self, const void* samples,
		int n_frames, uint64_t pts)
{
	if (!self->audio_config.is_enabled || n_frames <= 0)
		return;

	if (self->net_stream->state == STREAM_STATE_CLOSED)
		return;

	const struct nvnc_audio_config* config = &self->audio_config;
	size_t len = (size_t)n_frames * config->channel_count *
		audio_format_sample_size(config->format);
	if (len == 0 || len > UINT32_MAX)
		return;

	struct rfb_server_qemu_audio_data_msg head = {
		.type = RFB_SERVER_TO_CLIENT_QEMU,
		.subtype = RFB_SERVER_TO_CLIENT_QEMU_AUDIO,
		.operation = htons(RFB_QEMU_AUDIO_SERVER_OP_DATA),
		.length = htonl(len),
	};

	struct vec payload;
	if (vec_init(&payload, sizeof(head) + len) < 0)
		return;

	vec_append(&payload, &head, sizeof(head));
	vec_append(&payload, samples, len);

	stream_send(self->net_stream, rcbuf_new(payload.data, payload.len));
}

EXPORT
void nvnc_set_name(struct nvnc* self, const char* name)
{
	strlcpy(self->name, name, sizeof(self->name));

	struct nvnc_client* client;
	LIST_FOREACH(client, &self->clients, link) {
		if (client_has_encoding(client, RFB_ENCODING_DESKTOPNAME)) {
			client->needs_desktop_name_update = true;
			process_fb_update_requests(client);
		}
	}
}

EXPORT
bool nvnc_has_auth(void)
{
#if defined(ENABLE_TLS) || defined(HAVE_CRYPTO)
	return true;
#else
	return false;
#endif
}

EXPORT
int nvnc_set_tls_creds(struct nvnc* self, const char* privkey_path,
		const char* cert_path)
{
#ifdef ENABLE_TLS
	if (self->tls_creds)
		return -1;

	/* Note: This is globally reference counted, so we don't need to worry
	 * about messing with other libraries.
	 */
	int rc = gnutls_global_init();
	if (rc != GNUTLS_E_SUCCESS) {
		nvnc_log(NVNC_LOG_ERROR, "GnuTLS: Failed to initialise: %s",
				gnutls_strerror(rc));
		return -1;
	}

	rc = gnutls_certificate_allocate_credentials(&self->tls_creds);
	if (rc != GNUTLS_E_SUCCESS) {
		nvnc_log(NVNC_LOG_ERROR, "GnuTLS: Failed to allocate credentials: %s",
				gnutls_strerror(rc));
		goto cert_alloc_failure;
	}

	rc = gnutls_certificate_set_x509_key_file(
			self->tls_creds, cert_path, privkey_path, GNUTLS_X509_FMT_PEM);
	if (rc != GNUTLS_E_SUCCESS) {
		nvnc_log(NVNC_LOG_ERROR, "GnuTLS: Failed to load credentials: %s",
				gnutls_strerror(rc));
		goto cert_set_failure;
	}

	return 0;

cert_set_failure:
	gnutls_certificate_free_credentials(self->tls_creds);
	self->tls_creds = NULL;
cert_alloc_failure:
	gnutls_global_deinit();
#endif
	return -1;
}

EXPORT
int nvnc_enable_auth(struct nvnc* self, enum nvnc_auth_flags flags,
		nvnc_auth_fn auth_fn, void* userdata)
{
#if defined(ENABLE_TLS) || defined(HAVE_CRYPTO)
	self->auth_flags = flags;
	self->auth_fn = auth_fn;
	self->auth_ud = userdata;
	return 0;
#endif
	return -1;
}

static bool fbs_are_equal(struct nvnc_frame* a, struct nvnc_frame* b)
{
	if (a == b)
		return true;

	if ((a && !b) || (!a && b))
		return false;

	if (nvnc_frame_get_width(a) != nvnc_frame_get_width(b) ||
			nvnc_frame_get_height(a) != nvnc_frame_get_height(b) ||
			nvnc_frame_get_logical_width(a) != nvnc_frame_get_logical_width(b) ||
			nvnc_frame_get_logical_height(a) != nvnc_frame_get_logical_height(b) ||
			nvnc_frame_get_stride(a) != nvnc_frame_get_stride(b) ||
			nvnc_frame_get_pixel_size(a) != nvnc_frame_get_pixel_size(b) ||
			nvnc_frame_get_fourcc_format(a) != nvnc_frame_get_fourcc_format(b) ||
			nvnc_frame_get_transform(a) != nvnc_frame_get_transform(b))
		return false;

	nvnc_frame_map(a);
	nvnc_frame_map(b);

	const uint8_t* data_a = nvnc_frame_get_addr(a);
	const uint8_t* data_b = nvnc_frame_get_addr(b);

	uint32_t size = nvnc_frame_get_stride(a) * nvnc_frame_get_pixel_size(a) *
		nvnc_frame_get_height(a);
	bool result = true;

	for (uint32_t i = 0; i < size; ++i)
		result &= data_a[i] == data_b[i];

	return result;
}

EXPORT
void nvnc_set_cursor(struct nvnc* self, struct nvnc_frame* fb, uint16_t hotspot_x,
		uint16_t hotspot_y, bool is_damaged)
{
	bool should_send = is_damaged &&
		!fbs_are_equal(self->cursor.buffer, fb);

	nvnc_frame_unref(self->cursor.buffer);

	self->cursor.buffer = fb;
	self->cursor.hotspot_x = hotspot_x;
	self->cursor.hotspot_y = hotspot_y;

	if (fb) {
		nvnc_frame_ref(fb);
	}

	if (!should_send)
		return;

	self->cursor_seq++;

	struct nvnc_client* client;
	LIST_FOREACH(client, &self->clients, link)
		process_fb_update_requests(client);
}

EXPORT
int nvnc_set_rsa_creds(struct nvnc* self, const char* path)
{
#ifdef HAVE_CRYPTO
	crypto_rsa_priv_key_del(self->rsa_priv);
	crypto_rsa_pub_key_del(self->rsa_pub);

	self->rsa_priv = crypto_rsa_priv_key_new();
	self->rsa_pub = crypto_rsa_pub_key_new();

	bool ok = crypto_rsa_priv_key_load(self->rsa_priv, self->rsa_pub, path);
	return ok ? 0 : -1;
#endif
	return -1;
}

static uint32_t find_highest_client_depth(const struct nvnc* self)
{
	int max_depth = 0;

	struct nvnc_client* client;
	LIST_FOREACH(client, &self->clients, link) {
		int depth = nvnc_pixel_format_depth(&client->pixfmt);
		if (depth > max_depth)
			max_depth = depth;
	}

	return max_depth != 0 ? max_depth : 24;
}

// TODO: Give linear a higher rating if we have a v4l2m2m based encoder
// TODO: Disable v4l2m2m based encoders while the format is not linear
// TODO: Notify when rating criteria change

EXPORT
double nvnc_rate_pixel_format(const struct nvnc* self,
		enum nvnc_buffer_type fb_type, uint32_t format, uint64_t modifier)
{
	if (fb_type == NVNC_BUFFER_SIMPLE && modifier) {
		nvnc_log(NVNC_LOG_ERROR, "modifier should be 0 for simple buffers");
		return 0;
	}
	int max_depth = find_highest_client_depth(self);
	return rate_pixel_format(format, modifier, 0, max_depth);
}

EXPORT
double nvnc_rate_cursor_pixel_format(const struct nvnc* self,
		enum nvnc_buffer_type fb_type, uint32_t format, uint64_t modifier)
{
	if (fb_type == NVNC_BUFFER_SIMPLE && modifier) {
		nvnc_log(NVNC_LOG_ERROR, "modifier should be 0 for simple buffers");
		return 0;
	}
	int max_depth = find_highest_client_depth(self);
	return rate_pixel_format(format, modifier, FORMAT_RATING_NEED_ALPHA,
			max_depth);
}

EXPORT
bool nvnc_auth_creds_verify(const struct nvnc_auth_creds* creds,
		const char* password)
{
	if (!password)
		return false;

	switch (creds->type) {
	case NVNC_AUTH_CREDS_PLAIN:
		return strcmp(creds->password, password) == 0;
#ifdef HAVE_CRYPTO
	case NVNC_AUTH_CREDS_DES:
		if (strlen(password) > 8)
			nvnc_log(NVNC_LOG_WARNING, "Password is longer than 8 characters; only the first 8 will be used for DES authentication");
		return des_auth_verify(creds->des.challenge,
				creds->des.response, password);
#else
	case NVNC_AUTH_CREDS_DES:;
#endif
	}
	return false;
}

EXPORT
const char* nvnc_auth_creds_get_username(const struct nvnc_auth_creds* creds)
{
	if (creds->type == NVNC_AUTH_CREDS_PLAIN)
		return creds->username;
	return NULL;
}

EXPORT
const char* nvnc_auth_creds_get_password(const struct nvnc_auth_creds* creds)
{
	if (creds->type == NVNC_AUTH_CREDS_PLAIN)
		return creds->password;
	return NULL;
}

static void nvnc_auth_creds_destroy(struct nvnc_auth_creds* self)
{
	if (!self)
		return;
	weakref_observer_deinit(&self->client);
	free(self);
}

EXPORT
void nvnc_auth_creds_accept(struct nvnc_auth_creds* self)
{
	struct nvnc_client* client = WEAKREF_CAST(self->client,
			struct nvnc_client, weakref);
	if (!client) {
		nvnc_log(NVNC_LOG_DEBUG, "Client closed before it could be authenticated");
		goto out;
	}

	nvnc_assert(client->state == VNC_CLIENT_STATE_WAITING_FOR_AUTH,
			"Unexpected client state during authentication");

	security_handshake_ok(client);
	client->state = VNC_CLIENT_STATE_WAITING_FOR_INIT;
	process_client_messages(client);

out:
	nvnc_auth_creds_destroy(self);
}

EXPORT
void nvnc_auth_creds_reject(struct nvnc_auth_creds* self, const char* reason)
{
	struct nvnc_client* client = WEAKREF_CAST(self->client,
			struct nvnc_client, weakref);
	if (!client) {
		nvnc_log(NVNC_LOG_DEBUG, "Client closed before it could be authenticated");
		goto out;
	}

	nvnc_assert(client->state == VNC_CLIENT_STATE_WAITING_FOR_AUTH,
			"Unexpected client state during authentication");

	security_handshake_failed(client, reason);

out:
	nvnc_auth_creds_destroy(self);
}

EXPORT
void nvnc_set_quirks(struct nvnc* self, enum nvnc_quirks value)
{
	self->quirks = value;
}
