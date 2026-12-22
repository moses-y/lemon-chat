// this file handles video sessions on the /video WebSocket

#include "util.h"
#include "definitions.h"
#include "clib/clib.h"
#include "../third-party/dave-g-json/cJSON.h"
#include "base.h"
#include "crypto/crypto_metadata.h"
#include "msg/server/server_msg.h"
#include "memory_manager.h"
#include <mbedtls/md.h>
#include <mbedtls/platform_util.h>
#include <string.h>
#include "crypto/crypto_media.h"
#include "video_webrtc.h"
#include "core/video_channel.h"
#include "video_websocket.h"
#include "../third-party/rxi-log/log.h"

// local defines
#define LOCAL_DEFINE__VIDEO_WEBSOCKET_MAX_FRAMES_PER_SECOND 2000

// local structs
typedef struct video_websocket_session
{
    ws_cli_conn_t *socket; // the attached socket; NULL_POINTER until the proof frame arrived
    uint8 auth_key[32]; // the key of this session; the proof frame and the acknowledgement are checked with it
    uint8 ticket[16]; // the one-time ticket of this session
    mbedtls_md_context_t receive_mac; // the HMAC-SHA256 state set up with auth_key
    uint64 expires_at_ms; // proof deadline
    uint64 requested_at_ms; // last session request
    uint64 rate_window_started_ms; // first frame time
    uint64 rate_count; // frames received in that window
} video_websocket_session_t;

// static function declarations
static uint64 _video_websocket_internal__read_u32(const uint8 *bytes);
static boole _video_websocket_internal__authentication_code(mbedtls_md_context_t *context, const uint8 *data, uint64 size, uint8 *out_code);
static boole _video_websocket_internal__is_equal(const uint8 *left, const uint8 *right, uint64 size);
static boole _video_websocket_internal__issue_session(client_t *client);
static uint64 _video_websocket_internal__attach(ws_cli_conn_t *socket, const uint8 *data, uint64 size, uint64 now_ms);
static boole _video_websocket_internal__is_frame_allowed(video_websocket_session_t *session, uint64 now_ms, uint64 limit_per_second);
static boole _video_websocket_internal__is_served(void);

/**
 * @brief queues one video packet for the receiving client's attached WebSocket
 *
 * @param client_t* client -> receiving client
 * @param const uint8* frame -> packet to copy into the socket queue
 * @param uint64 size -> packet length in bytes
 *
 * @attention the caller holds the clients lock. The caller keeps frame and may reuse it after this call
 *
 * @return boole -> TRUE when the packet was queued; FALSE if its size, socket, or queue is invalid
 */
boole video_websocket__send(client_t *client, const uint8 *frame, uint64 size)
{
    // refuse wrong size
    if (size < MEDIA_FRAME_OVERHEAD || size > WS_VIDEO_FRAME_MAX)
    {
        return FALSE;
    }

    // refuse missing session
    if (client->video_websocket == NULL_POINTER)
    {
        return FALSE;
    }

    // refuse missing socket
    if (client->video_websocket->socket == NULL_POINTER)
    {
        return FALSE;
    }

    // queue the packet
    return ws_media_queue_frame(client->video_websocket->socket, frame, size, WS_MEDIA_KIND_VIDEO) == 0;
}

/**
 * @brief checks whether the session stores the supplied video socket
 *
 * @param client_t* client -> client whose session is inspected
 * @param ws_cli_conn_t* socket -> socket pointer to compare with the session
 *
 * @attention the caller holds the clients lock
 *
 * @return boole -> TRUE when the session exists and stores this pointer. Otherwise FALSE
 */
boole video_websocket__owns_socket(client_t *client, ws_cli_conn_t *socket)
{
    boole has_same_socket = FALSE;

    if (client->video_websocket != NULL_POINTER)
    {
        has_same_socket = client->video_websocket->socket == socket;
    }
    return has_same_socket;
}

/**
 * @brief issues video connection details when the server policy and client state allow it
 *
 * @param client_t* client -> authenticated, active client requesting a video WebSocket
 *
 * @attention the caller holds the clients write lock
 *
 * @return void
 */
void video_websocket__request(client_t *client)
{
    boole is_service_disabled = FALSE;
    boole is_unauthenticated = FALSE;
    boole is_exchange_pending = FALSE;
    boole is_music_bot = FALSE;
    boole is_idle = FALSE;

    // check policy and client
    is_service_disabled = _video_websocket_internal__is_served() == FALSE;
    if (is_service_disabled == FALSE)
    {
        is_unauthenticated = client->is_authenticated == FALSE;
        is_exchange_pending = client->is_dh_shared_secret_agreed_upon == FALSE;
        is_music_bot = client->is_music_bot == TRUE;
        is_idle = client->is_idle == TRUE;
    }

    // refuse the request
    if (is_service_disabled == TRUE || is_unauthenticated == TRUE || is_exchange_pending == TRUE || is_music_bot == TRUE || is_idle == TRUE)
    {
        DBG_VIDEO_WEBSOCKET log_info("%s %llu %s", "video session request of client", client->client_id, "refused: websocket video is not served, or the client is not authenticated, a music bot, or idle");
        return;
    }

    // create the session offer
    _video_websocket_internal__issue_session(client);
}

/**
 * @brief closes a newly opened video socket when the server has disabled this connection
 *
 * @param ws_cli_conn_t* socket -> WebSocket opened on /video
 *
 * @return void
 */
void video_websocket__onopen(ws_cli_conn_t *socket)
{
    boole is_served = FALSE;

    // read the server policy
    clib__read_lock(&g_clients_global_rwlock_guard);
    is_served = _video_websocket_internal__is_served();
    clib__unlock(&g_clients_global_rwlock_guard);

    // close when not served
    if (is_served == FALSE)
    {
        DBG_VIDEO_WEBSOCKET log_info("%s", "a /video socket opened while websocket video is not served; closed");
        ws_abort_client(socket);
    }
}

/**
 * @brief a frame arrived on a video socket
 *
 * @param ws_cli_conn_t* socket -> the socket the frame arrived on
 * @param uint8* data -> the frame
 * @param uint64 size -> its length in bytes
 * @param int64 type -> the websocket frame type. Only binary frames are accepted
 *
 * @return void
 */
void video_websocket__onmessage(ws_cli_conn_t *socket, uint8 *data, uint64 size, int64 type)
{
    uint64 id = 0;
    video_websocket_session_t *session = NULL_POINTER;
    client_t *client = NULL_POINTER;
    boole valid = FALSE;
    boole relay = FALSE;
    uint64 now_ms = 0;

    now_ms = util__get_timestamp_ms();
    id = ws_media_client_id(socket);

    // check type and size
    if (type != WS_FR_OP_BIN || size > WS_VIDEO_FRAME_MAX)
    {
        DBG_VIDEO_WEBSOCKET log_info("%s %llu %s", "video frame of", size, "bytes refused: not binary or too large; socket closed");
        ws_abort_client(socket);
        return;
    }

    // attach a new socket
    if (id == UINT64_MAX)
    {
        clib__write_lock(&g_clients_global_rwlock_guard);
        valid = _video_websocket_internal__attach(socket, data, size, now_ms) != UINT64_MAX;
        clib__unlock(&g_clients_global_rwlock_guard);
        if (valid == FALSE)
        {
            ws_abort_client(socket);
        }
        return;
    }

    // lock the clients
    clib__read_lock(&g_clients_global_rwlock_guard);

    // check the client id
    if (id >= g_server_settings.max_client_count)
    {
        goto done;
    }

    // find client and session
    client = &g_clients_array[id];
    session = client->video_websocket;
    if (client->is_existing == FALSE || client->is_authenticated == FALSE || client->is_idle == TRUE || session == NULL_POINTER)
    {
        goto done;
    }

    // check the session socket
    if (session->socket != socket)
    {
        goto done;
    }

    // check the frame limit
    if (_video_websocket_internal__is_frame_allowed(session, now_ms, LOCAL_DEFINE__VIDEO_WEBSOCKET_MAX_FRAMES_PER_SECOND) == FALSE)
    {
        DBG_VIDEO_WEBSOCKET log_info("%s %llu %s", "client", id, "sent more video frames within a second than allowed; socket closed");
        goto done;
    }

    // accept the frame
    valid = TRUE;
    if (size > 0)
    {
        relay = TRUE;
    }
done:
    // unlock the clients
    clib__unlock(&g_clients_global_rwlock_guard);

    // close socket or relay
    if (valid == FALSE)
    {
        ws_abort_client(socket);
    }
    else if (relay == TRUE)
    {
        video_channel__relay_packet(id, socket, 0, data, size);
    }
}

/**
 * @brief a video socket closed
 *
 * @param ws_cli_conn_t* socket -> the socket that closed
 *
 * @return void
 */
void video_websocket__onclose(ws_cli_conn_t *socket)
{
    uint64 id = 0;
    client_t *client = NULL_POINTER;

    id = ws_media_client_id(socket);

    // lock clients, channels and peers
    clib__write_lock(&g_clients_global_rwlock_guard);
    clib__write_lock(&g_channels_global_rwlock_guard);
    clib__read_lock(&g_webrtc_peers_rwlock_guard);

    // end the video session
    if (id < g_server_settings.max_client_count)
    {
        client = &g_clients_array[id];
        if (video_websocket__owns_socket(client, socket) == TRUE)
        {
            DBG_VIDEO_WEBSOCKET log_info("video socket closed for client %llu", id);
            video_websocket__disconnect(client);
            if (video_webrtc__is_connected(id) == FALSE)
            {
                video_channel__process_transport_lost(id);
            }
        }
    }

    // unlock peers, channels and clients
    clib__unlock(&g_webrtc_peers_rwlock_guard);
    clib__unlock(&g_channels_global_rwlock_guard);
    clib__unlock(&g_clients_global_rwlock_guard);
}

/**
 * @brief closes the video session and clears its key
 *
 * @param client_t* client -> client whose video session is removed
 *
 * @attention the caller must hold the clients write lock
 *
 * @return void
 */
void video_websocket__disconnect(client_t *client)
{
    video_websocket_session_t **slot = NULL_POINTER;
    video_websocket_session_t *session = NULL_POINTER;

    slot = &client->video_websocket;
    session = *slot;

    // remove session from client
    *slot = NULL_POINTER;
    client->is_video_websocket_authenticated = FALSE;

    // no session to end
    if (session == NULL_POINTER)
    {
        return;
    }

    // close the socket
    if (session->socket != NULL_POINTER)
    {
        ws_abort_client(session->socket);
    }

    // clear session data
    mbedtls_md_free(&session->receive_mac);
    mbedtls_platform_zeroize(session, sizeof(*session));
    free(session);

    DBG_VIDEO_WEBSOCKET log_info("video session ended for client %llu", client->client_id);
}

/**
 * @brief ends every video WebSocket session when video or WebSocket connections are disabled
 *
 * @attention the caller holds the clients write lock
 *
 * @return void
 */
void video_websocket__disconnect_all(void)
{
    uint64 i = 0;

    DBG_VIDEO_WEBSOCKET log_info("%s", "closing all video sessions");

    for (i = 0; i < g_server_settings.max_client_count; i++)
    {
        if (g_clients_array[i].video_websocket != NULL_POINTER)
        {
            video_websocket__disconnect(&g_clients_array[i]);
        }
    }
}

/**
 * @brief drops queued video packets when a client changes channel
 *
 * @param client_t* client -> client whose attached video socket queue is cleared
 *
 * @attention the caller holds the clients lock
 *
 * @return void
 */
void video_websocket__clear_queue(client_t *client)
{
    boole has_socket = FALSE;

    // check for a socket
    if (client->video_websocket != NULL_POINTER)
    {
        has_socket = client->video_websocket->socket != NULL_POINTER;
    }

    // clear the socket queue
    if (has_socket == TRUE)
    {
        ws_media_clear_queue(client->video_websocket->socket);
    }
}

/**
 * @brief reads a four-byte number with the most significant byte first
 *
 * @param const uint8* bytes -> buffer containing at least four bytes
 *
 * @return uint64 -> number stored in those bytes
 */
static uint64 _video_websocket_internal__read_u32(const uint8 *bytes)
{
    return ((uint64)bytes[0] << 24) | ((uint64)bytes[1] << 16) | ((uint64)bytes[2] << 8) | bytes[3];
}

/**
 * @brief calculates the HMAC-SHA256 check value with the session key already set in the context
 *
 * @param mbedtls_md_context_t* context -> initialized HMAC context, reused for this calculation
 * @param const uint8* data -> bytes to check
 * @param uint64 size -> number of bytes in data
 * @param uint8* out_code -> buffer with room for the 32-byte result
 *
 * @attention do not use the same context concurrently from another thread
 *
 * @return boole -> TRUE when the check value was written; FALSE if an HMAC operation fails
 */
static boole _video_websocket_internal__authentication_code(mbedtls_md_context_t *context, const uint8 *data, uint64 size, uint8 *out_code)
{
    // reset the HMAC state
    if (mbedtls_md_hmac_reset(context) != 0)
    {
        return FALSE;
    }

    // add the data
    if (mbedtls_md_hmac_update(context, data, size) != 0)
    {
        return FALSE;
    }

    // write the check value
    return mbedtls_md_hmac_finish(context, out_code) == 0;
}

/**
 * @brief compares every byte of two buffers without stopping at the first difference
 *
 * @param const uint8* left -> first buffer, readable for size bytes
 * @param const uint8* right -> second buffer, readable for size bytes
 * @param uint64 size -> number of bytes to compare
 *
 * @return boole -> TRUE when all bytes match, including an empty comparison. Otherwise FALSE
 */
static boole _video_websocket_internal__is_equal(const uint8 *left, const uint8 *right, uint64 size)
{
    uint8 difference = 0;
    uint64 i = 0;

    // compare every byte
    for (i = 0; i < size; i++)
    {
        difference |= left[i] ^ right[i];
    }
    return difference == 0;
}

/**
 * @brief issues a video session and sends its connection details
 *
 * @param client_t* client -> client requesting a new video WebSocket session
 *
 * @attention the caller must hold the clients write lock while this function replaces the previous session and copies the offer into the outgoing queue
 *
 * @return boole -> TRUE when the session offer was queued; FALSE when the request is too frequent or the offer could not be prepared or queued
 */
static boole _video_websocket_internal__issue_session(client_t *client)
{
    video_websocket_session_t **slot = NULL_POINTER;
    video_websocket_session_t *session = NULL_POINTER;
    uint64 now_ms = 0;
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;
    char *plaintext = NULL_POINTER;
    char key_hex[65] = { 0 };
    char ticket_hex[33] = { 0 };
    uint64 i = 0;
    boole is_issued = FALSE;
    boole is_request_too_soon = FALSE;
    boole session_ready = FALSE;

    slot = &client->video_websocket;
    session = *slot;
    now_ms = util__get_timestamp_ms();

    // a client that asks again and again gets one session per 3 seconds at most
    if (session != NULL_POINTER)
    {
        is_request_too_soon = now_ms - session->requested_at_ms < 3000;
    }
    if (is_request_too_soon == TRUE)
    {
        DBG_VIDEO_WEBSOCKET log_info("%s %s %llu %s", "video", "session request of client", client->client_id, "ignored: the last one is under 3 s old");
        return FALSE;
    }

    // a new session replaces the old one: the old socket, when there is one, is closed
    video_websocket__disconnect(client);
    session = calloc(1, sizeof(*session));
    if (session == NULL_POINTER)
    {
        return FALSE;
    }

    // store the new session
    *slot = session;
    session->requested_at_ms = now_ms;
    session->expires_at_ms = now_ms + 15000;

    // initialize the session once
    session_ready = util__fill_secure_random_bytes(session->auth_key, sizeof(session->auth_key)) && util__fill_secure_random_bytes(session->ticket, sizeof(session->ticket)) && mbedtls_md_setup(&session->receive_mac, mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 1) == 0 && mbedtls_md_hmac_starts(&session->receive_mac, session->auth_key, 32) == 0;
    if (session_ready == FALSE)
    {
        video_websocket__disconnect(client);
        return FALSE;
    }

    // the client gets both values as hex text inside an encrypted chat message
    for (i = 0; i < sizeof(session->auth_key); i++)
    {
        clib__string_format(key_hex + i * 2, 3, "%02x", session->auth_key[i]);
    }
    for (i = 0; i < sizeof(session->ticket); i++)
    {
        clib__string_format(ticket_hex + i * 2, 3, "%02x", session->ticket[i]);
    }

    // build the JSON message
    root = cJSON_CreateObject();
    message = cJSON_AddObjectToObject(root, "message");
    if (message != NULL_POINTER)
    {
        cJSON_AddStringToObject(message, "type", "video_websocket_session");
        cJSON_AddNumberToObject(message, "client_id", (double)client->client_id);
        cJSON_AddStringToObject(message, "auth_key", key_hex);
        cJSON_AddStringToObject(message, "ticket", ticket_hex);
        plaintext = cJSON_PrintUnformatted(root);
    }

    // queue the message
    if (plaintext != NULL_POINTER)
    {
        is_issued = server_msg__delivery__queue_control(client, plaintext);
        if (is_issued == TRUE)
        {
            DBG_VIDEO_WEBSOCKET log_info("%s %s %llu", "video", "websocket session issued to client", client->client_id);
        }

        // the key was in the plaintext: set to zero before the memory is given back
        mbedtls_platform_zeroize(plaintext, clib__strlen(plaintext));
        cJSON_free(plaintext);
    }

    // free the JSON
    cJSON_Delete(root);

    // clear the key text
    mbedtls_platform_zeroize(key_hex, sizeof(key_hex));
    return is_issued;
}

/**
 * @brief checks the first frame and attaches the socket to the client that owns its ticket
 *
 * @param ws_cli_conn_t* socket -> newly opened video WebSocket
 * @param const uint8* data -> first frame containing the client ID, ticket, and check value
 * @param uint64 size -> number of bytes in the first frame
 * @param uint64 now_ms -> current timestamp in milliseconds, used to check ticket expiry
 *
 * @attention the caller holds the clients write lock. If reply queueing fails after attachment, the caller must close the socket
 *
 * @return uint64 -> attached client ID, or UINT64_MAX if the proof or reply queueing fails
 */
static uint64 _video_websocket_internal__attach(ws_cli_conn_t *socket, const uint8 *data, uint64 size, uint64 now_ms)
{
    uint8 code[32] = { 0 };
    uint8 acknowledgement[49] = { 0 };
    video_websocket_session_t *session = NULL_POINTER;
    client_t *client = NULL_POINTER;
    uint64 id = 0;

    // require the complete proof packet before reading its fields
    if (size != 53)
    {
        return UINT64_MAX;
    }

    // accept the session proof packet type only
    if (data[0] != 1)
    {
        return UINT64_MAX;
    }

    // read the client ID and check it before indexing the clients array
    id = _video_websocket_internal__read_u32(data + 1);
    if (id >= g_server_settings.max_client_count)
    {
        return UINT64_MAX;
    }

    // find client and session
    client = &g_clients_array[id];
    session = client->video_websocket;

    // check the pending session
    if (client->is_existing == FALSE || client->is_authenticated == FALSE || client->is_idle == TRUE || session == NULL_POINTER)
    {
        goto rejected;
    }

    // reject expired tickets and sessions already attached to another socket
    if (session->socket != NULL_POINTER || now_ms > session->expires_at_ms)
    {
        goto rejected;
    }

    // require the ticket issued to this client
    if (_video_websocket_internal__is_equal(session->ticket, data + 5, 16) == FALSE)
    {
        goto rejected;
    }

    // calculate the expected authentication code for the packet
    if (_video_websocket_internal__authentication_code(&session->receive_mac, data, 21, code) == FALSE)
    {
        goto rejected;
    }

    // reject a proof whose authentication code does not match
    if (_video_websocket_internal__is_equal(code, data + 21, 32) == FALSE)
    {
        goto rejected;
    }

    // confirm the session
    acknowledgement[0] = 2;
    clib__memcpy(acknowledgement + 1, session->ticket, 16);
    if (_video_websocket_internal__authentication_code(&session->receive_mac, acknowledgement, 17, acknowledgement + 17) == FALSE)
    {
        return UINT64_MAX;
    }

    // attach the verified socket and queue the acknowledgement
    session->socket = socket;
    ws_media_bind(socket, id);
    client->is_video_websocket_authenticated = TRUE;
    if (ws_media_queue_frame(socket, acknowledgement, sizeof(acknowledgement), WS_MEDIA_KIND_CONTROL) != 0)
    {
        return UINT64_MAX;
    }
    DBG_VIDEO_WEBSOCKET log_info("%s %s %llu", "video", "websocket attached for client", id);
    return id;

rejected:
    // log the refusal
    DBG_VIDEO_WEBSOCKET log_info("%s %s %llu %s", "video", "proof frame for client", id, "refused: no session, wrong ticket or code, expired, idle, or already attached");
    return UINT64_MAX;
}

/**
 * @brief counts the incoming frame and checks the session's one-second limit
 *
 * @param video_websocket_session_t* session -> session whose frame count and time window are updated
 * @param uint64 now_ms -> current timestamp in milliseconds
 * @param uint64 limit_per_second -> maximum frames allowed in one time window
 *
 * @attention only this socket's reader may update the session counters
 *
 * @return boole -> TRUE when this frame is within the limit. Otherwise FALSE
 */
static boole _video_websocket_internal__is_frame_allowed(video_websocket_session_t *session, uint64 now_ms, uint64 limit_per_second)
{
    // a one second window: when the current window is older than a second a new one starts at zero
    if (now_ms - session->rate_window_started_ms >= 1000)
    {
        session->rate_window_started_ms = now_ms;
        session->rate_count = 0;
    }
    return ++session->rate_count <= limit_per_second;
}

/**
 * @brief checks whether WebSocket connections and video streaming are enabled
 *
 * @return boole -> TRUE when the server offers the video WebSocket. Otherwise FALSE
 */
static boole _video_websocket_internal__is_served(void)
{
    return g_server_settings.is_audio_over_websocket_allowed == TRUE && g_server_settings.is_video_streaming_active == TRUE;
}
