// this file handles audio sessions on the /audio WebSocket

#include "util.h"
#include "definitions.h"
#include "clib/clib.h"
#include "../third-party/dave-g-json/cJSON.h"
#include "base.h"
#include "core/audio_channel.h"
#include "audio_webrtc.h"
#include "audio_websocket.h"
#include "crypto/crypto_metadata.h"
#include "msg/server/server_msg.h"
#include "memory_manager.h"
#include <mbedtls/md.h>
#include <mbedtls/platform_util.h>
#include <string.h>
#include "crypto/crypto_media.h"
#include "../third-party/rxi-log/log.h"

// local defines
#define LOCAL_DEFINE__AUDIO_WEBSOCKET_MAX_FRAMES_PER_SECOND 250

// local structs
typedef struct audio_websocket_session
{
    ws_cli_conn_t *socket; // the attached socket; NULL_POINTER until the proof frame arrived
    uint8 auth_key[32]; // the key of this session; the proof frame and the acknowledgement are checked with it
    uint8 ticket[16]; // the one-time ticket of this session
    mbedtls_md_context_t receive_mac; // the HMAC-SHA256 state set up with auth_key
    uint64 expires_at_ms; // proof deadline
    uint64 requested_at_ms; // last session request
    uint64 rate_window_started_ms; // first frame time
    uint64 rate_count; // frames received in that window
} audio_websocket_session_t;

// static function declarations
static uint64 _audio_websocket_internal__read_u32(const uint8 *bytes);
static boole _audio_websocket_internal__authentication_code(mbedtls_md_context_t *context, const uint8 *data, uint64 size, uint8 *out_code);
static boole _audio_websocket_internal__is_equal(const uint8 *left, const uint8 *right, uint64 size);
static boole _audio_websocket_internal__issue_session(client_t *client);
static uint64 _audio_websocket_internal__attach(ws_cli_conn_t *socket, const uint8 *data, uint64 size, uint64 now_ms);
static boole _audio_websocket_internal__is_frame_allowed(audio_websocket_session_t *session, uint64 now_ms, uint64 limit_per_second);
static boole _audio_websocket_internal__is_served(void);

/**
 * @brief queues one audio packet for the receiving client's attached WebSocket
 *
 * @param client_t* client -> receiving client
 * @param const uint8* data -> packet to copy into the socket queue
 * @param uint64 size -> packet length in bytes
 * @param boole is_music -> TRUE for music-bot audio, which may wait longer than voice
 *
 * @attention the caller holds the clients lock. The caller keeps data and may reuse it after this call
 *
 * @return boole -> TRUE when the packet was queued; FALSE if its size, socket, or queue is invalid
 */
boole audio_websocket__send(client_t *client, const uint8 *data, uint64 size, boole is_music)
{
    // refuse wrong size
    if (size < MEDIA_FRAME_OVERHEAD || size > WS_AUDIO_FRAME_MAX)
    {
        return FALSE;
    }

    // check session and socket
    if (client->audio_websocket == NULL_POINTER)
    {
        return FALSE;
    }
    if (client->audio_websocket->socket == NULL_POINTER)
    {
        return FALSE;
    }

    // queue the packet
    return ws_media_queue_frame(client->audio_websocket->socket, data, size, is_music == TRUE ? WS_MEDIA_KIND_MUSIC : WS_MEDIA_KIND_VOICE) == 0;
}

/**
 * @brief checks whether the session stores the supplied audio socket
 *
 * @param client_t* client -> client whose session is inspected
 * @param ws_cli_conn_t* socket -> socket pointer to compare with the session
 *
 * @attention the caller holds the clients lock
 *
 * @return boole -> TRUE when the session exists and stores this pointer. Otherwise FALSE
 */
boole audio_websocket__owns_socket(client_t *client, ws_cli_conn_t *socket)
{
    boole has_same_socket = FALSE;

    // compare the socket
    if (client->audio_websocket != NULL_POINTER)
    {
        has_same_socket = client->audio_websocket->socket == socket;
    }
    return has_same_socket;
}

/**
 * @brief issues audio connection details when the server policy and client state allow it
 *
 * @param client_t* client -> authenticated, active client requesting a audio WebSocket
 *
 * @attention the caller holds the clients write lock
 *
 * @return void
 */
void audio_websocket__request(client_t *client)
{
    boole is_service_disabled = FALSE;
    boole is_unauthenticated = FALSE;
    boole is_exchange_pending = FALSE;
    boole is_music_bot = FALSE;
    boole is_idle = FALSE;

    // check server and client
    is_service_disabled = _audio_websocket_internal__is_served() == FALSE;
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
        DBG_AUDIO_WEBSOCKET log_info("%s %llu %s", "session request of client", client->client_id, "refused: websocket audio is not served, or the client is not authenticated, a music bot, or idle");
        return;
    }

    // create the session
    _audio_websocket_internal__issue_session(client);
}

/**
 * @brief closes a newly opened audio socket when the server has disabled this connection
 *
 * @param ws_cli_conn_t* socket -> WebSocket opened on /audio
 *
 * @return void
 */
void audio_websocket__onopen(ws_cli_conn_t *socket)
{
    boole is_served = FALSE;

    // read the audio settings
    clib__read_lock(&g_clients_global_rwlock_guard);
    is_served = _audio_websocket_internal__is_served();
    clib__unlock(&g_clients_global_rwlock_guard);

    // close when not allowed
    if (is_served == FALSE)
    {
        DBG_AUDIO_WEBSOCKET log_info("%s", "an /audio socket opened while websocket audio is not served; closed");
        ws_abort_client(socket);
    }
}

/**
 * @brief handles an audio socket proof, keepalive or voice frame
 *
 * @param ws_cli_conn_t* socket -> socket that received the frame
 * @param uint8* data -> frame bytes
 * @param uint64 size -> frame length in bytes
 * @param int64 type -> WebSocket frame type. Only binary frames are accepted
 *
 * @return void
 */
void audio_websocket__onmessage(ws_cli_conn_t *socket, uint8 *data, uint64 size, int64 type)
{
    uint64 id = 0;
    audio_websocket_session_t *session = NULL_POINTER;
    client_t *client = NULL_POINTER;
    boole valid = FALSE;
    boole relay = FALSE;
    uint64 now_ms = 0;

    now_ms = util__get_timestamp_ms();
    id = ws_media_client_id(socket);

    // check type and size
    if (type != WS_FR_OP_BIN || size > WS_AUDIO_FRAME_MAX)
    {
        DBG_AUDIO_WEBSOCKET log_info("%s %llu %s", "audio frame of", size, "bytes refused: not binary or too large; socket closed");
        ws_abort_client(socket);
        return;
    }

    // check the first frame
    if (id == UINT64_MAX)
    {
        clib__write_lock(&g_clients_global_rwlock_guard);
        id = _audio_websocket_internal__attach(socket, data, size, now_ms);

        // the socket is attached
        if (id != UINT64_MAX)
        {
            valid = TRUE;
            client = &g_clients_array[id];

            // update the audio indicator
            if (client->audio_state == AUDIO_STATE__AUDIO_COMPLETELY_DISABLED)
            {
                client->audio_state = AUDIO_STATE__PUSH_TO_TALK_DISABLED_BUT_CAN_RECEIVE_AUDIO_FROM_OTHERS;
                server_msg__audio__send_state_of_client_to_all_clients(client, client->audio_state);
            }
        }

        // unlock the clients
        clib__unlock(&g_clients_global_rwlock_guard);

        // close a refused socket
        if (valid == FALSE)
        {
            ws_abort_client(socket);
        }
        return;
    }

    // lock the clients
    clib__read_lock(&g_clients_global_rwlock_guard);

    // check id and size
    if (id >= g_server_settings.max_client_count || size == 1)
    {
        goto done;
    }

    // check client and session
    client = &g_clients_array[id];
    session = client->audio_websocket;
    if (client->is_existing == FALSE || client->is_authenticated == FALSE || client->is_idle == TRUE || session == NULL_POINTER)
    {
        goto done;
    }

    // compare the socket
    if (session->socket != socket)
    {
        goto done;
    }

    // check the frame rate
    if (_audio_websocket_internal__is_frame_allowed(session, now_ms, LOCAL_DEFINE__AUDIO_WEBSOCKET_MAX_FRAMES_PER_SECOND) == FALSE)
    {
        DBG_AUDIO_WEBSOCKET log_info("%s %llu %s", "client", id, "sent more than 250 audio frames within a second; socket closed");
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
        audio_channel__relay_voice(id, socket, 0, data, size);
    }
}

/**
 * @brief an audio socket closed
 *
 * @param ws_cli_conn_t* socket -> the socket that closed
 *
 * @return void
 */
void audio_websocket__onclose(ws_cli_conn_t *socket)
{
    uint64 id = 0;
    client_t *client = NULL_POINTER;

    id = ws_media_client_id(socket);

    // lock clients and peers
    clib__write_lock(&g_clients_global_rwlock_guard);
    clib__read_lock(&g_webrtc_peers_rwlock_guard);

    // end the audio session
    if (id < g_server_settings.max_client_count)
    {
        client = &g_clients_array[id];
        if (audio_websocket__owns_socket(client, socket) == TRUE)
        {
            DBG_AUDIO_WEBSOCKET log_info("audio socket closed for client %llu", id);
            audio_websocket__disconnect(client);

            // send the disabled state
            if (g_server_settings.is_audio_over_webrtc_allowed == FALSE || audio_webrtc__is_connected(id) == FALSE)
            {
                client->audio_state = AUDIO_STATE__AUDIO_COMPLETELY_DISABLED;
                server_msg__audio__send_state_of_client_to_all_clients(client, client->audio_state);
            }
        }
    }

    // unlock peers and clients
    clib__unlock(&g_webrtc_peers_rwlock_guard);
    clib__unlock(&g_clients_global_rwlock_guard);
}

/**
 * @brief closes the audio session and clears its key
 *
 * @param client_t* client -> client whose audio session is removed
 *
 * @attention the caller must hold the clients write lock
 *
 * @return void
 */
void audio_websocket__disconnect(client_t *client)
{
    audio_websocket_session_t **slot = NULL_POINTER;
    audio_websocket_session_t *session = NULL_POINTER;

    slot = &client->audio_websocket;
    session = *slot;

    // remove session from client
    *slot = NULL_POINTER;
    client->is_audio_websocket_authenticated = FALSE;

    // nothing to free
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

    DBG_AUDIO_WEBSOCKET log_info("audio session ended for client %llu", client->client_id);
}

/**
 * @brief drops queued audio packets when a client changes channel
 *
 * @param client_t* client -> client whose attached audio socket queue is cleared
 *
 * @attention the caller holds the clients lock
 *
 * @return void
 */
void audio_websocket__clear_queue(client_t *client)
{
    boole has_socket = FALSE;

    // check the socket
    if (client->audio_websocket != NULL_POINTER)
    {
        has_socket = client->audio_websocket->socket != NULL_POINTER;
    }

    // clear the queue
    if (has_socket == TRUE)
    {
        ws_media_clear_queue(client->audio_websocket->socket);
    }
}

/**
 * @brief reads a four-byte number with the most significant byte first
 *
 * @param const uint8* bytes -> buffer containing at least four bytes
 *
 * @return uint64 -> number stored in those bytes
 */
static uint64 _audio_websocket_internal__read_u32(const uint8 *bytes)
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
static boole _audio_websocket_internal__authentication_code(mbedtls_md_context_t *context, const uint8 *data, uint64 size, uint8 *out_code)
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

    // write the result code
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
static boole _audio_websocket_internal__is_equal(const uint8 *left, const uint8 *right, uint64 size)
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
 * @brief issues an audio session and sends its connection details
 *
 * @param client_t* client -> client requesting a new audio WebSocket session
 *
 * @attention the caller must hold the clients write lock while this function replaces the previous session and copies the offer into the outgoing queue
 *
 * @return boole -> TRUE when the session offer was queued; FALSE when the request is too frequent or the offer could not be prepared or queued
 */
static boole _audio_websocket_internal__issue_session(client_t *client)
{
    audio_websocket_session_t **slot = NULL_POINTER;
    audio_websocket_session_t *session = NULL_POINTER;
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

    slot = &client->audio_websocket;
    session = *slot;
    now_ms = util__get_timestamp_ms();

    // a client that asks again and again gets one session per 3 seconds at most
    if (session != NULL_POINTER)
    {
        is_request_too_soon = now_ms - session->requested_at_ms < 3000;
    }
    if (is_request_too_soon == TRUE)
    {
        DBG_AUDIO_WEBSOCKET log_info("%s %s %llu %s", "audio", "session request of client", client->client_id, "ignored: the last one is under 3 s old");
        return FALSE;
    }

    // a new session replaces the old one: the old socket, when there is one, is closed
    audio_websocket__disconnect(client);

    // create the new session
    session = calloc(1, sizeof(*session));
    if (session == NULL_POINTER)
    {
        return FALSE;
    }
    *slot = session;
    session->requested_at_ms = now_ms;
    session->expires_at_ms = now_ms + 15000;

    // initialize the session once
    session_ready = util__fill_secure_random_bytes(session->auth_key, sizeof(session->auth_key)) && util__fill_secure_random_bytes(session->ticket, sizeof(session->ticket)) && mbedtls_md_setup(&session->receive_mac, mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 1) == 0 && mbedtls_md_hmac_starts(&session->receive_mac, session->auth_key, 32) == 0;
    if (session_ready == FALSE)
    {
        audio_websocket__disconnect(client);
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

    // build the message
    root = cJSON_CreateObject();
    message = cJSON_AddObjectToObject(root, "message");
    if (message != NULL_POINTER)
    {
        cJSON_AddStringToObject(message, "type", "audio_websocket_session");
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
            DBG_AUDIO_WEBSOCKET log_info("%s %s %llu", "audio", "websocket session issued to client", client->client_id);
        }

        // the key was in the plaintext: set to zero before the memory is given back
        mbedtls_platform_zeroize(plaintext, clib__strlen(plaintext));
        cJSON_free(plaintext);
    }

    // free JSON, clear key
    cJSON_Delete(root);
    mbedtls_platform_zeroize(key_hex, sizeof(key_hex));
    return is_issued;
}

/**
 * @brief checks the first frame and attaches the socket to the client that owns its ticket
 *
 * @param ws_cli_conn_t* socket -> newly opened audio WebSocket
 * @param const uint8* data -> first frame containing the client ID, ticket, and check value
 * @param uint64 size -> number of bytes in the first frame
 * @param uint64 now_ms -> current timestamp in milliseconds, used to check ticket expiry
 *
 * @attention the caller holds the clients write lock. If reply queueing fails after attachment, the caller must close the socket
 *
 * @return uint64 -> attached client ID, or UINT64_MAX if the proof or reply queueing fails
 */
static uint64 _audio_websocket_internal__attach(ws_cli_conn_t *socket, const uint8 *data, uint64 size, uint64 now_ms)
{
    uint8 code[32] = { 0 };
    uint8 acknowledgement[49] = { 0 };
    audio_websocket_session_t *session = NULL_POINTER;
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
    id = _audio_websocket_internal__read_u32(data + 1);
    if (id >= g_server_settings.max_client_count)
    {
        return UINT64_MAX;
    }
    client = &g_clients_array[id];
    session = client->audio_websocket;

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
    if (_audio_websocket_internal__is_equal(session->ticket, data + 5, 16) == FALSE)
    {
        goto rejected;
    }

    // calculate the expected authentication code for the packet
    if (_audio_websocket_internal__authentication_code(&session->receive_mac, data, 21, code) == FALSE)
    {
        goto rejected;
    }

    // reject a proof whose authentication code does not match
    if (_audio_websocket_internal__is_equal(code, data + 21, 32) == FALSE)
    {
        goto rejected;
    }

    // confirm the session
    acknowledgement[0] = 2;
    clib__memcpy(acknowledgement + 1, session->ticket, 16);
    if (_audio_websocket_internal__authentication_code(&session->receive_mac, acknowledgement, 17, acknowledgement + 17) == FALSE)
    {
        return UINT64_MAX;
    }

    // attach the verified socket and queue the acknowledgement
    session->socket = socket;
    ws_media_bind(socket, id);
    client->is_audio_websocket_authenticated = TRUE;
    if (ws_media_queue_frame(socket, acknowledgement, sizeof(acknowledgement), WS_MEDIA_KIND_CONTROL) != 0)
    {
        return UINT64_MAX;
    }
    DBG_AUDIO_WEBSOCKET log_info("%s %s %llu", "audio", "websocket attached for client", id);
    return id;

rejected:
    // log the refusal
    DBG_AUDIO_WEBSOCKET log_info("%s %s %llu %s", "audio", "proof frame for client", id, "refused: no session, wrong ticket or code, expired, idle, or already attached");
    return UINT64_MAX;
}

/**
 * @brief counts the incoming frame and checks the session's one-second limit
 *
 * @param audio_websocket_session_t* session -> session whose frame count and time window are updated
 * @param uint64 now_ms -> current timestamp in milliseconds
 * @param uint64 limit_per_second -> maximum frames allowed in one time window
 *
 * @attention only this socket's reader may update the session counters
 *
 * @return boole -> TRUE when this frame is within the limit. Otherwise FALSE
 */
static boole _audio_websocket_internal__is_frame_allowed(audio_websocket_session_t *session, uint64 now_ms, uint64 limit_per_second)
{
    // a one second window: when the current window is older than a second a new one starts at zero
    if (now_ms - session->rate_window_started_ms >= 1000)
    {
        session->rate_window_started_ms = now_ms;
        session->rate_count = 0;
    }

    // count the frame
    return ++session->rate_count <= limit_per_second;
}

/**
 * @brief checks whether WebSocket audio is allowed and voice or music-bot audio is enabled
 *
 * @return boole -> TRUE when the server offers the audio WebSocket. Otherwise FALSE
 */
static boole _audio_websocket_internal__is_served(void)
{
    // check the websocket setting
    if (g_server_settings.is_audio_over_websocket_allowed == FALSE)
    {
        return FALSE;
    }

    // check voice and music
    return g_server_settings.is_voice_chat_active == TRUE || g_server_settings.is_music_bot_audio_active == TRUE;
}
