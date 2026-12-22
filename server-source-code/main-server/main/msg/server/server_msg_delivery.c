// this file creates message objects and queues encrypted messages for delivery to clients

#include "../../clib/clib.h"
#include "server_msg.h"
#include <string.h>
#include "../../base.h"
#include "../../crypto/crypto_metadata.h"
#include "../../memory_manager.h"
#include "../../../third-party/rxi-log/log.h"
#include <stdatomic.h>

// local structs
struct server_msg_shared_text
{
    _Atomic(uint64) references;
    uint64 length;
    enum ws_chat_order order;
    char text[];
};

typedef struct outgoing_metadata
{
    crypto_session_keys_t session;
    crypto_password_set_t *passwords;
    server_msg_shared_text_t *shared;
    char text[];
} outgoing_metadata_t;

// static function declarations
static char *_server_msg_delivery_internal__encode_queued_text(void *context, uint64 *size);
static void _server_msg_delivery_internal__release_queued_text(void *context);
static void _server_msg_delivery_internal__send_text(client_t *client, char *dh_shared_secret, char *plaintext);
static int64 _server_msg_delivery_internal__queue_text(ws_cli_conn_t *socket, const crypto_session_keys_t *session, crypto_password_set_t *passwords, const char *plaintext, server_msg_shared_text_t *shared, boole bulk, enum ws_chat_order order);
static int64 _server_msg_delivery_internal__queue_to_client(client_t *client, const char *plaintext, server_msg_shared_text_t *shared, boole bulk, enum ws_chat_order order);

/**
 * @brief frees the encrypted text after the queue has sent it or cancelled delivery
 *
 * @param char* text -> encrypted message allocated by crypto_metadata__encrypt
 *
 * @return void
 */
void server_msg__delivery__release_encoded_text(char *text)
{
    memorymanager__free((nuint)text);
}

/**
 * @brief serializes one message for all recipients allowed to see this version
 *
 * @param cJSON* root -> message owned by the caller
 *
 * @return server_msg_shared_text_t* -> one producer reference or NULL_POINTER on failure
 */
server_msg_shared_text_t *server_msg__delivery__prepare_shared_text(cJSON *root)
{
    server_msg_shared_text_t *shared = NULL_POINTER;
    char *text = NULL_POINTER;
    char *type = NULL_POINTER;
    uint64 length = 0;

    // serialize once
    text = cJSON_PrintUnformatted(root);
    if (text == NULL_POINTER)
    {
        return NULL_POINTER;
    }

    // keep the producer reference
    length = clib__strlen(text);
    if (length <= SIZE_MAX - sizeof(*shared) - 1)
    {
        shared = (server_msg_shared_text_t *)memorymanager__allocate(sizeof(*shared) + length + 1, MEMALLOC_TYPE_ENCRYPT);
    }
    if (shared != NULL_POINTER)
    {
        atomic_init(&shared->references, 1);
        shared->length = length;
        shared->order = WS_CHAT_ORDERED;

        // preserve structural notifications
        type = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(root, "message"), "type"));
        if (type && (clib__is_string_equal(type, "channel_chat_message") || clib__is_string_equal(type, "typing_indicator")))
        {
            shared->order = WS_CHAT_PAYLOAD;
        }
        clib__memcpy(shared->text, text, length + 1);
    }
    else
    {
        DBG_SERVER_MESSAGE log_info("%s", "Could not allocate shared message text");
    }

    // clear the temporary text
    clib__null_memory(text, length + 1);
    cJSON_free(text);
    return shared;
}

/**
 * @brief releases one reference and clears the message when the last owner finishes
 *
 * @param server_msg_shared_text_t* shared -> owned reference or NULL_POINTER
 *
 * @return void
 */
void server_msg__delivery__release_shared_text(server_msg_shared_text_t *shared)
{
    if (shared != NULL_POINTER && atomic_fetch_sub_explicit(&shared->references, 1, memory_order_acq_rel) == 1)
    {
        // the allocator clears every byte
        memorymanager__free((nuint)shared);
    }
}

/**
 * @brief queues a shared message with this connection's keys
 *
 * @param client_t* client -> receiving connection
 * @param server_msg_shared_text_t* shared -> borrowed text held by the producer
 * @param boole bulk -> TRUE for a chunk that can be retried
 *
 * @attention the caller holds the clients lock and keeps its reference across this call
 *
 * @return int64 -> 0 queued, 1 busy, negative on failure
 */
int64 server_msg__delivery__queue_shared_text(client_t *client, server_msg_shared_text_t *shared, boole bulk)
{
    if (!shared)
    {
        return -1;
    }
    return _server_msg_delivery_internal__queue_to_client(client, NULL_POINTER, shared, bulk, bulk ? WS_CHAT_PAYLOAD : shared->order);
}

/**
 * @brief queues a copy of the message and keys for encrypted delivery
 *
 * @param ws_cli_conn_t* socket -> the chat connection that will receive the message
 * @param const crypto_session_keys_t* session -> connection keys to copy, or NULL_POINTER before the key exchange
 * @param crypto_password_set_t* passwords -> server password snapshot retained until the queue releases it
 * @param const char* plaintext -> terminated message to copy. The caller keeps the text
 * @param boole bulk -> TRUE lets file delivery retry when the queue is busy
 * @param boole keepalive -> TRUE sends a connection check reply before waiting messages
 *
 * @attention the caller holds the clients lock while choosing the socket and copying its keys
 *
 * @return int64 -> 0 queued, 1 busy for file delivery, -1 failed. Enqueue is not delivery confirmation
 */
int64 server_msg__delivery__queue_text(ws_cli_conn_t *socket, const crypto_session_keys_t *session, crypto_password_set_t *passwords, const char *plaintext, boole bulk, boole keepalive)
{
    return _server_msg_delivery_internal__queue_text(socket, session, passwords, plaintext, NULL_POINTER, bulk, keepalive ? WS_CHAT_CONTROL : WS_CHAT_ORDERED);
}

/**
 * @brief copies the message and connection keys for later encrypted delivery to the current socket
 *
 * @param client_t* client -> client whose current connection will receive the message
 * @param const char* plaintext -> zero terminated message to copy. the caller keeps the original text
 *
 * @attention the caller holds the clients lock until the text and keys have been copied
 *
 * @return boole -> TRUE when the message was queued. FALSE on failure
 */
boole server_msg__delivery__queue_text_to_client(client_t *client, const char *plaintext)
{
    return _server_msg_delivery_internal__queue_to_client(client, plaintext, NULL_POINTER, FALSE, WS_CHAT_ORDERED) == 0;
}

/**
 * @brief puts media setup ahead of waiting chat payloads
 *
 * @param client_t* client -> receiving connection under the clients lock
 * @param const char* plaintext -> message to copy
 *
 * @return boole -> TRUE when queued
 */
boole server_msg__delivery__queue_control(client_t *client, const char *plaintext)
{
    return _server_msg_delivery_internal__queue_to_client(client, plaintext, NULL_POINTER, FALSE, WS_CHAT_CONTROL) == 0;
}

/**
 * @brief creates a root object containing a message with the requested type
 *
 * @param const char* type -> the message type the client dispatches on
 * @param cJSON** out_message -> receives the message borrowed from the returned root
 *
 * @attention delete only the root after sending the message
 *
 * @return cJSON* -> caller owns the root and releases it with cJSON_Delete
 */
cJSON *server_msg__delivery__new_message(const char *type, cJSON **out_message)
{
    cJSON *root = NULL_POINTER;

    root = cJSON_CreateObject();

    *out_message = cJSON_AddObjectToObject(root, "message");
    cJSON_AddStringToObject(*out_message, "type", type);
    return root;
}

/**
 * @brief queues a printed message for encrypted delivery to one client's chat socket
 *
 * @param client_t* client -> client whose current connection will receive the message
 * @param char* plaintext -> zero terminated message to copy. the caller keeps the original text
 *
 * @attention the caller must hold the clients lock until the message and keys are copied
 *
 * @return void
 */
void server_msg__delivery__send_text_to_client(client_t *client, char *plaintext)
{
    server_msg__delivery__queue_text_to_client(client, plaintext);
}

/**
 * @brief queues a JSON message for encrypted delivery to one socket
 *
 * @param client_t* client -> receiving client
 * @param char* dh_shared_secret -> connection secret, or NULL_POINTER before key exchange
 * @param cJSON* json_root -> message owned by the caller
 *
 * @attention the caller holds the clients lock
 *
 * @return void
 */
void server_msg__delivery__send_json(client_t *client, char *dh_shared_secret, cJSON *json_root)
{
    char *plaintext = NULL_POINTER;

    plaintext = cJSON_PrintUnformatted(json_root);

    _server_msg_delivery_internal__send_text(client, dh_shared_secret, plaintext);
    cJSON_free(plaintext);
}

/**
 * @brief queues a JSON message for encrypted delivery to one client
 *
 * @param client_t* client -> receiving client
 * @param cJSON* json_root -> message owned by the caller
 *
 * @attention the caller holds the clients lock
 *
 * @return void
 */
void server_msg__delivery__send_json_to_client(client_t *client, cJSON *json_root)
{
    server_msg__delivery__send_json_in_order(client, json_root, WS_CHAT_ORDERED);
}

/**
 * @brief queues a JSON message with its required delivery order
 *
 * @param client_t* client -> receiving connection under the clients lock
 * @param cJSON* root -> message owned by the caller
 * @param enum ws_chat_order order -> allowed queue position
 *
 * @return void
 */
void server_msg__delivery__send_json_in_order(client_t *client, cJSON *root, enum ws_chat_order order)
{
    char *plaintext = NULL_POINTER;

    plaintext = cJSON_PrintUnformatted(root);
    if (plaintext)
    {
        _server_msg_delivery_internal__queue_to_client(client, plaintext, NULL_POINTER, FALSE, order);
        clib__null_memory(plaintext, clib__strlen(plaintext));
        cJSON_free(plaintext);
    }
}

/**
 * @brief queues a JSON message for all authenticated clients except music bots
 *
 * @param cJSON* json_root -> message owned by the caller
 * @param client_t* except -> client to skip, or NULL_POINTER
 *
 * @attention the caller holds the clients lock
 *
 * @return void
 */
void server_msg__delivery__send_json_to_all_clients(cJSON *json_root, client_t *except)
{
    uint64 i = 0;
    client_t *client = NULL_POINTER;
    server_msg_shared_text_t *shared = NULL_POINTER;

    shared = server_msg__delivery__prepare_shared_text(json_root);
    if (shared == NULL_POINTER)
    {
        return;
    }

    // send to authenticated clients
    for (i = 0; i < g_server_settings.max_client_count; i++)
    {
        client = &g_clients_array[i];
        if (client == except || client->is_existing == FALSE || client->is_authenticated == FALSE || client->is_music_bot == TRUE)
        {
            continue;
        }
        server_msg__delivery__queue_shared_text(client, shared, FALSE);
    }
    server_msg__delivery__release_shared_text(shared);
}

/**
 * @brief queues text for authenticated clients in one channel, excluding music bots
 *
 * @param cJSON* json_root -> message owned by the caller
 * @param uint64 channel_id -> receiving channel
 * @param client_t* except -> client to skip, or NULL_POINTER
 * @param cstring receive_type -> attachment type to check, or NULL_POINTER for ordinary messages
 *
 * @attention the caller holds the clients lock
 *
 * @return void
 */
void server_msg__delivery__send_json_to_channel_filtered(cJSON *json_root, uint64 channel_id, client_t *except, cstring receive_type)
{
    uint64 i = 0;
    uint64 recipients = 0;
    uint64 queued = 0;
    client_t *client = NULL_POINTER;
    server_msg_shared_text_t *shared = NULL_POINTER;

    shared = server_msg__delivery__prepare_shared_text(json_root);
    if (shared == NULL_POINTER)
    {
        return;
    }

    // respect each receiving preference
    for (i = 0; i < g_server_settings.max_client_count; i++)
    {
        client = &g_clients_array[i];
        if (client == except || client->is_existing == FALSE || client->is_authenticated == FALSE || client->is_music_bot == TRUE || client->channel_id != channel_id || (receive_type != NULL_POINTER && base__is_attachment_blocked(client, receive_type)))
        {
            continue;
        }
        DBG_SERVER_MESSAGE recipients++;
        if (server_msg__delivery__queue_shared_text(client, shared, FALSE) == 0)
        {
            DBG_SERVER_MESSAGE queued++;
        }
    }
    DBG_SERVER_MESSAGE log_info("channel %llu recipients %llu queued %llu", channel_id, recipients, queued);
    server_msg__delivery__release_shared_text(shared);
}

/**
 * @brief queues a JSON message for authenticated clients in one channel, excluding music bots
 *
 * @param cJSON* json_root -> message owned by the caller
 * @param uint64 channel_id -> receiving channel
 * @param client_t* except -> client to skip, or NULL_POINTER
 *
 * @attention the caller holds the clients lock
 *
 * @return void
 */
void server_msg__delivery__send_json_to_channel(cJSON *json_root, uint64 channel_id, client_t *except)
{
    server_msg__delivery__send_json_to_channel_filtered(json_root, channel_id, except, NULL_POINTER);
}

/**
 * @brief creates one queue entry with a private key snapshot
 *
 * @param ws_cli_conn_t* socket -> target connection
 * @param const crypto_session_keys_t* session -> ready keys or NULL_POINTER
 * @param crypto_password_set_t* passwords -> current server passwords
 * @param const char* plaintext -> borrowed text for a single recipient
 * @param server_msg_shared_text_t* shared -> producer reference for a broadcast
 * @param boole bulk -> TRUE to retry a full queue
 * @param enum ws_chat_order order -> allowed queue position
 *
 * @attention provide either plaintext or shared while holding the clients lock
 *
 * @return int64 -> 0 queued, 1 busy, negative on failure
 */
static int64 _server_msg_delivery_internal__queue_text(ws_cli_conn_t *socket, const crypto_session_keys_t *session, crypto_password_set_t *passwords, const char *plaintext, server_msg_shared_text_t *shared, boole bulk, enum ws_chat_order order)
{
    uint64 text_size = 0;
    uint64 charged_bytes = 0;
    uint64 envelope_capacity = 0;
    uint64 copy_size = 0;
    outgoing_metadata_t *outgoing = NULL_POINTER;

    // check socket and text
    if (socket == NULL_POINTER || (shared == NULL_POINTER && plaintext == NULL_POINTER))
    {
        return -1;
    }

    // check the text size
    text_size = shared != NULL_POINTER ? shared->length : clib__strlen(plaintext);
    envelope_capacity = crypto_metadata__envelope_capacity(text_size);
    if (text_size > (uint64)g_server_settings.websocket_message_max_length || !envelope_capacity || envelope_capacity > SIZE_MAX - sizeof(*outgoing) || text_size >= SIZE_MAX - sizeof(*outgoing) - envelope_capacity)
    {
        ws_abort_client(socket);
        return -1;
    }

    // keep single messages inline
    copy_size = shared == NULL_POINTER ? text_size + 1 : 0;
    outgoing = (outgoing_metadata_t *)memorymanager__allocate(sizeof(*outgoing) + copy_size, MEMALLOC_TYPE_ENCRYPT);
    if (outgoing == NULL_POINTER)
    {
        DBG_SERVER_MESSAGE log_info("Could not allocate outgoing message metadata");
        ws_abort_client(socket);
        return -1;
    }

    // retain before queue publication
    if (shared != NULL_POINTER)
    {
        atomic_fetch_add_explicit(&shared->references, 1, memory_order_relaxed);
        outgoing->shared = shared;
    }
    else
    {
        clib__memcpy(outgoing->text, plaintext, copy_size);
    }

    // snapshot connection keys
    outgoing->passwords = crypto_metadata__retain_passwords(passwords);
    if (session != NULL_POINTER)
    {
        outgoing->session = *session;
    }

    // reserve context and envelope
    charged_bytes = sizeof(*outgoing) + copy_size + envelope_capacity;

    // transfer ownership to the queue
    return ws_queue_ordered_text(socket, outgoing, charged_bytes, _server_msg_delivery_internal__encode_queued_text, _server_msg_delivery_internal__release_queued_text, server_msg__delivery__release_encoded_text, bulk, order);
}

/**
 * @brief selects the connection keys for a single or shared message
 *
 * @param client_t* client -> current receiver
 * @param const char* plaintext -> text to copy for a single recipient
 * @param server_msg_shared_text_t* shared -> borrowed broadcast text
 * @param boole bulk -> TRUE to retry a full queue
 * @param enum ws_chat_order order -> allowed queue position
 *
 * @return int64 -> 0 queued, 1 busy, negative on failure
 */
static int64 _server_msg_delivery_internal__queue_to_client(client_t *client, const char *plaintext, server_msg_shared_text_t *shared, boole bulk, enum ws_chat_order order)
{
    crypto_session_keys_t session = { 0 };
    int64 result = -1;

    // check client and text
    if (client == NULL_POINTER || client->p_ws_connection == NULL_POINTER || (shared == NULL_POINTER && plaintext == NULL_POINTER))
    {
        return -1;
    }

    // use the ready keys
    if (client->session_keys.is_ready == TRUE)
    {
        return _server_msg_delivery_internal__queue_text(client->p_ws_connection, &client->session_keys, client->password_keys, plaintext, shared, bulk, order);
    }

    // derive keys from secret
    if (client->dh_shared_secret[0] != 0)
    {
        if (!crypto_metadata__derive_session_keys(client->dh_shared_secret, &session))
        {
            ws_abort_client(client->p_ws_connection);
            return -1;
        }
    }

    // queue and clear keys
    result = _server_msg_delivery_internal__queue_text(client->p_ws_connection, session.is_ready ? &session : NULL_POINTER, client->password_keys, plaintext, shared, bulk, order);
    crypto_metadata__clear_session_keys(&session);
    return result;
}

/**
 * @brief encrypts the message for one recipient outside the clients lock
 *
 * @param void* context -> outgoing_metadata_t owned by this queued message
 * @param uint64* size -> receives the encrypted message length, excluding the terminating zero
 *
 * @return char* -> allocated encrypted text for the queue to release, or NULL_POINTER on failure
 */
static char *_server_msg_delivery_internal__encode_queued_text(void *context, uint64 *size)
{
    outgoing_metadata_t *outgoing = NULL_POINTER;
    int64 encoded_size = 0;
    char *encoded = NULL_POINTER;
    const char *plaintext = NULL_POINTER;

    outgoing = context;
    plaintext = outgoing->shared != NULL_POINTER ? outgoing->shared->text : outgoing->text;
    encoded = crypto_metadata__encrypt_for_connection(plaintext, &encoded_size, outgoing->session.is_ready ? &outgoing->session : NULL_POINTER, outgoing->passwords);

    *size = encoded_size > 0 ? (uint64)encoded_size - 1 : 0;
    return encoded;
}

/**
 * @brief releases the queued text and clears the private keys
 *
 * @param void* context -> outgoing_metadata_t to release, or NULL_POINTER
 *
 * @return void
 */
static void _server_msg_delivery_internal__release_queued_text(void *context)
{
    outgoing_metadata_t *outgoing = NULL_POINTER;

    outgoing = context;

    // release all queue references
    if (outgoing != NULL_POINTER)
    {
        crypto_metadata__release_passwords(outgoing->passwords);
        server_msg__delivery__release_shared_text(outgoing->shared);
        memorymanager__free((nuint)outgoing);
    }
}

/**
 * @brief queues a message using the client's socket and supplied shared secret
 *
 * @param client_t* client -> receiving client
 * @param char* dh_shared_secret -> shared secret, or NULL_POINTER before key exchange
 * @param char* plaintext -> terminated message to copy. The caller keeps the text
 *
 * @attention the caller holds the clients lock while choosing the socket and secret
 *
 * @return void
 */
static void _server_msg_delivery_internal__send_text(client_t *client, char *dh_shared_secret, char *plaintext)
{
    crypto_session_keys_t session = { 0 };
    ws_cli_conn_t *socket = NULL_POINTER;

    socket = client->p_ws_connection;

    // check socket and text
    if (socket == NULL_POINTER || plaintext == NULL_POINTER)
    {
        return;
    }

    // derive keys from secret
    if (dh_shared_secret != NULL_POINTER && dh_shared_secret[0] != 0 && !crypto_metadata__derive_session_keys(dh_shared_secret, &session))
    {
        ws_abort_client(socket);
        return;
    }

    // queue and clear keys
    server_msg__delivery__queue_text(socket, session.is_ready ? &session : NULL_POINTER, client->password_keys, plaintext, FALSE, FALSE);
    crypto_metadata__clear_session_keys(&session);
}
