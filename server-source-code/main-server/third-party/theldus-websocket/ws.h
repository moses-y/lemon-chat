// this file declares the WebSocket server interface and shared frame types

/*
 * Copyright (C) 2016-2022  Davidson Francis <davidsondfgl@gmail.com>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>
 */

#ifndef WS_H
#define WS_H

// shared frame codes
#define WS_FR_OP_TXT 1
#define WS_FR_OP_BIN 2
#define WS_STATE_OPEN 1

// forwarded address sources
#define WS_FORWARDED_IP_NONE 0
#define WS_FORWARDED_IP_STUNNEL 1
#define WS_FORWARDED_IP_FUNNEL 2

// media frame limits
#define WS_AUDIO_FRAME_MAX 4132
#define WS_VIDEO_FRAME_MAX 16384

// media socket types
#define WS_MEDIA_PURPOSE_AUDIO 1
#define WS_MEDIA_PURPOSE_VIDEO 2

// media queue entries
#define WS_MEDIA_KIND_CONTROL 0
#define WS_MEDIA_KIND_VOICE 1
#define WS_MEDIA_KIND_MUSIC 2
#define WS_MEDIA_KIND_VIDEO 3

#define LEMON_INTEGER_TYPES_ONLY
#include "../../main/definitions.h"
#undef LEMON_INTEGER_TYPES_ONLY
#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#include <inttypes.h>

#ifdef __cplusplus
extern "C" {
#endif

uint64 ws_get_received_bytes(void);
uint64 ws_get_sent_bytes(void);

// opaque client connection
typedef struct ws_connection ws_cli_conn_t;
void ws_set_incoming_limit(ws_cli_conn_t *client, uint64 limit);

// server event callbacks
struct ws_events
{
    // called on connection
    void (*onopen)(ws_cli_conn_t *client);

    // called on disconnect
    void (*onclose)(ws_cli_conn_t *client);

    // called for complete text or binary messages
    void (*onmessage)(ws_cli_conn_t *client, uint8 *msg, uint64 msg_size, int64 type);
};

// release handshake buffers with memorymanager__free
int64 get_handshake_accept(char *wsKey, uint8 **dest);
int64 get_handshake_response(char *hsrequest, char **hsresponse);
int64 get_forwarded_ip_address(const char *request, uint64 request_length, const char *header_name, char *address, uint64 address_size);

void ws_set_forwarded_ip_mode(int64 mode);
char *ws_getaddress(ws_cli_conn_t *client);
int64 ws_sendframe(ws_cli_conn_t *cli, const char *msg, uint64 size, int64 type);
int64 ws_sendframe_txt(ws_cli_conn_t *cli, const char *msg);
enum ws_chat_order
{
    WS_CHAT_ORDERED,
    WS_CHAT_PAYLOAD,
    WS_CHAT_KEY,
    WS_CHAT_CONTROL
};

void ws_set_chat_queue_budget(uint64 bytes);
typedef void (*ws_request_fn)(ws_cli_conn_t *client, uint64 id, uint64 received_ms, char *text);
bool ws_chat_begin_request(ws_cli_conn_t *client, uint64 id, uint64 received_ms, char *text, bool broadcast, ws_request_fn dispatch);
void ws_chat_end_broadcast(void);
int64 ws_queue_ordered_text(ws_cli_conn_t *client, void *context, uint64 charged_bytes, char *(*encode)(void *context, uint64 *encoded_size), void (*release_context)(void *context), void (*release_encoded)(char *encoded), bool bulk, enum ws_chat_order order);
int64 ws_queue_text(ws_cli_conn_t *client, void *context, uint64 charged_bytes, char *(*encode)(void *context, uint64 *encoded_size), void (*release_context)(void *context), void (*release_encoded)(char *encoded));
int64 ws_queue_keepalive(ws_cli_conn_t *client, void *context, uint64 charged_bytes, char *(*encode)(void *context, uint64 *encoded_size), void (*release_context)(void *context), void (*release_encoded)(char *encoded));
int64 ws_try_queue_text(ws_cli_conn_t *client, void *context, uint64 charged_bytes, char *(*encode)(void *context, uint64 *encoded_size), void (*release_context)(void *context), void (*release_encoded)(char *encoded));
int64 ws_sendframe_bin(ws_cli_conn_t *cli, const char *msg, uint64 size);
int64 ws_get_state(ws_cli_conn_t *cli);
int64 ws_close_client(ws_cli_conn_t *cli);
int64 ws_close_client_with_code(ws_cli_conn_t *client, uint16 code);
const char *ws_get_close_reason(ws_cli_conn_t *client);
int64 ws_socket(struct ws_events *evs, uint16 port, int64 thread_loop, uint32 timeout_ms);
// set capacity before ws_socket starts accepting clients
int64 ws_init_client_slots(uint64 capacity);
uint64 ws_client_slot_size(void);

int64 ws_media_purpose(ws_cli_conn_t *client);
void ws_abort_client(ws_cli_conn_t *client);
uint64 ws_media_client_id(ws_cli_conn_t *client);
void ws_media_bind(ws_cli_conn_t *client, uint64 id);

int64 ws_media_queue_frame(ws_cli_conn_t *client, const uint8 *data, uint64 size, int64 kind);
void ws_media_clear_queue(ws_cli_conn_t *client);

// ping routines
void ws_ping(ws_cli_conn_t *cli, int64 threshold);

#ifdef AFL_FUZZ
int64 ws_file(struct ws_events *evs, const char *file);
#endif

#ifdef __cplusplus
}
#endif

#endif /* WS_H */
