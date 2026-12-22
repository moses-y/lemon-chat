// this file checks incoming chat messages, edits, typing notifications, pokes and URL preview requests

#include "client_msg.h"
#include "../../core/permissions.h"
#include <string.h>
#include "../../core/identity_store.h"
#include "../server/server_msg.h"
#include "../../httpclient/url_resolver.h"
#include "../../httpclient/httpclient.h"
#include "../../base.h"
#include "../../util.h"
#include "../../clib/clib.h"
#include "../../../third-party/rxi-log/log.h"
#include "../../../third-party/zhicheng/base64.h"

// local defines
// the purposes a direct message can name in its "purpose" field
#define LOCAL_DEFINE__DIRECT_MESSAGE_PURPOSE_CONVERSATION "conversation"
#define LOCAL_DEFINE__DIRECT_MESSAGE_PURPOSE_CHANNEL_KEYS "channel_keys"
#define LOCAL_DEFINE__DIRECT_MESSAGE_PURPOSE_SEEN_RECEIPT "seen_receipt"

// static function declarations
static boole _client_msg_chat_internal__is_json_chat_message_format_valid(cJSON *json_root, uint64 client_id);
static cstring _client_msg_chat_internal__read_direct_message_purpose(cJSON *json_message_object);
static cstring _client_msg_chat_internal__channel_message_refusal(client_t *sender, channel_t *channel);
static void _client_msg_chat_internal__process_chat_message_action(cJSON *json_root, uint64 sender_client_id, char *outbound_action_type, boole is_edit);
static boole _client_msg_chat_internal__is_json_poke_client_request_format_valid(cJSON *json_root, uint64 client_id);
static boole _client_msg_chat_internal__is_offline_chat_message_valid(cJSON *json_root);
static boole _client_msg_chat_internal__is_call_idle_client_message_valid(cJSON *json_root);

/**
 * @brief processes direct chat message
 *
 * @param cJSON* json_root -> the parsed client request
 * @param uint64 sender_client_id -> id of the client that sent the request
 *
 * @return void
 */
void client_msg__chat__process_direct_chat_message(cJSON *json_root, uint64 sender_client_id)
{
    boole is_message_valid = FALSE;
    boole is_receiver_existing = FALSE;
    boole is_receiver_idle = FALSE;
    boole is_receiver_music_bot = FALSE;
    boole is_receipt = FALSE;
    cJSON *json_receiver_id = NULL_POINTER;
    cJSON *json_local_message_id = NULL_POINTER;
    cJSON *json_chat_message_value = NULL_POINTER;
    cJSON *json_message_object = NULL_POINTER;
    client_t *sender = NULL_POINTER;
    client_t *receiver = NULL_POINTER;
    cstring purpose = NULL_POINTER;
    cstring refusal = NULL_POINTER;
    uint64 server_chat_message_id = 0;

    // channel key distribution can send many direct messages at once
    // the ordinary request rate limit is therefore not applied here
    is_message_valid = _client_msg_chat_internal__is_json_chat_message_format_valid(json_root, sender_client_id);

    if (is_message_valid == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "client_msg__chat__process_direct_chat_message client_msg__is_json_chat_message_format_valid == FALSE \n");
        return;
    }

    // read the message fields
    DBG_CLIENT_MESSAGE log_info("%s", "client_msg__chat__process_direct_chat_message got here \n");
    json_message_object = cJSON_GetObjectItemCaseSensitive(json_root, "message");

    json_chat_message_value = cJSON_GetObjectItemCaseSensitive(json_message_object, "value");
    json_receiver_id = cJSON_GetObjectItemCaseSensitive(json_message_object, "receiver_id");
    json_local_message_id = cJSON_GetObjectItemCaseSensitive(json_message_object, "local_message_id");

    // check the recipient index before reading the clients array
    if (json_receiver_id->valueint < 0 || json_receiver_id->valueint >= g_server_settings.max_client_count)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client_msg__chat__process_direct_chat_message client : ", sender_client_id, " json_receiver_id->valueint < 0 || json_receiver_id->valueint >= g_server_settings.max_client_count \n");
        return;
    }

    // lock the clients
    clib__read_lock(&g_clients_global_rwlock_guard);
    if (base__is_current_client_request(sender_client_id) == FALSE)
    {
        clib__unlock(&g_clients_global_rwlock_guard);
        return;
    }

    // sender and receiver
    sender = &g_clients_array[sender_client_id];
    receiver = &g_clients_array[json_receiver_id->valueint];

    // read the purpose
    purpose = _client_msg_chat_internal__read_direct_message_purpose(json_message_object);

    // read the recipient state while holding the clients lock
    is_receiver_existing = receiver->is_authenticated;
    is_receiver_idle = receiver->is_idle;
    is_receiver_music_bot = receiver->is_music_bot;

    // channel keys
    if (clib__strcmp(purpose, LOCAL_DEFINE__DIRECT_MESSAGE_PURPOSE_CHANNEL_KEYS) == 0)
    {
        // distribute channel keys only within the sender's channel
        if (is_receiver_existing == FALSE || sender->is_idle == TRUE || is_receiver_idle == TRUE || sender->channel_id != receiver->channel_id)
        {
            clib__unlock(&g_clients_global_rwlock_guard);
            return;
        }
    }
    else
    {
        // allow music bot messages when private chat is disabled
        if (g_server_settings.is_private_messaging_allowed == FALSE && is_receiver_music_bot == FALSE)
        {
            DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client_msg__chat__process_direct_chat_message client : ", sender_client_id, " private messages are disabled on this server \n");
            clib__unlock(&g_clients_global_rwlock_guard);
            return;
        }

        // silently drop undeliverable read receipts
        is_receipt = (boole)(clib__strcmp(purpose, LOCAL_DEFINE__DIRECT_MESSAGE_PURPOSE_SEEN_RECEIPT) == 0);

        // require both the server setting and permission to message an idle recipient
        if (is_receiver_idle == TRUE && (g_server_settings.is_sending_text_to_idle_clients_allowed == FALSE || permissions__is_allowed(sender, PERMISSION_MESSAGE_IDLE_CLIENTS) == FALSE))
        {
            if (is_receipt == FALSE)
            {
                server_msg__administration__send_permission_denied_to_single_client(sender, permissions__name(PERMISSION_MESSAGE_IDLE_CLIENTS));
            }
            clib__unlock(&g_clients_global_rwlock_guard);
            return;
        }

        // the sender needs the permission and enough power against the receiver's protection
        if (is_receipt == FALSE && is_receiver_existing == TRUE && is_receiver_music_bot == FALSE)
        {
            refusal = permissions__contact_refusal(sender, receiver, PERMISSION_SEND_DIRECT_MESSAGES);
            if (refusal != NULL_POINTER)
            {
                server_msg__administration__send_permission_denied_to_single_client(sender, refusal);
                clib__unlock(&g_clients_global_rwlock_guard);
                return;
            }
        }
    }

    // forward the message
    if (is_receiver_existing == TRUE && (is_receiver_idle == FALSE || g_server_settings.is_sending_text_to_idle_clients_allowed == TRUE) && is_receiver_music_bot == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s %d %s", "client_msg__chat__process_direct_chat_message receiver is_existing: ", json_receiver_id->valueint, "\n");

        // assign a server message ID, acknowledge it and forward the encrypted content
        server_chat_message_id = base__get_chat_message_id();
        base__increment_chat_message_id();
        server_msg__chat__send_server_chat_message_id_for_local_chat_message_id_to_single_client(sender, server_chat_message_id, (uint64)json_local_message_id->valuedouble);
        server_msg__chat__send_message_to_single_client(receiver, sender, server_chat_message_id, json_chat_message_value->valuestring, purpose);
    }
    else
    {
        DBG_CLIENT_MESSAGE log_info("%s %d %s", "client_msg__chat__process_direct_chat_message receiver is_existing not is_existing or is in idle mode", json_receiver_id->valueint, "\n");
    }

    // unlock the clients
    clib__unlock(&g_clients_global_rwlock_guard);
}

/**
 * @brief broadcasts a chat message to clients in the sender's channel
 *
 * @param cJSON* json_root -> the parsed client request
 * @param uint64 sender_client_id -> id of the client that sent the request
 *
 * @return void
 */
void client_msg__chat__process_channel_chat_message(cJSON *json_root, uint64 sender_client_id)
{
    boole is_channel_existing = FALSE;

    // use the channel from the sender's current session
    cJSON *json_local_message_id = NULL_POINTER;
    cJSON *json_chat_message_value = NULL_POINTER;
    cJSON *json_message_object = NULL_POINTER;
    cstring refusal = NULL_POINTER;
    uint64 channel_id = 0;
    uint64 server_chat_message_id = 0;

    // check the spam protection
    if (base__is_request_allowed_based_on_spam_protection(sender_client_id) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "client_msg__chat__process_channel_chat_message base__is_request_allowed_based_on_spam_protection == FALSE \n");
        return;
    }

    // check the message format
    if (_client_msg_chat_internal__is_json_chat_message_format_valid(json_root, sender_client_id) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "client_msg__chat__process_channel_chat_message client_msg__is_json_chat_message_format_valid == FALSE \n");
        return;
    }

    // read the message fields
    DBG_CLIENT_MESSAGE log_info("%s", "client_msg__chat__process_channel_chat_message got here \n");
    json_message_object = cJSON_GetObjectItemCaseSensitive(json_root, "message");

    json_chat_message_value = cJSON_GetObjectItemCaseSensitive(json_message_object, "value");
    json_local_message_id = cJSON_GetObjectItemCaseSensitive(json_message_object, "local_message_id");

    // lock the clients
    clib__read_lock(&g_clients_global_rwlock_guard);
    if (base__is_current_client_request(sender_client_id) == FALSE)
    {
        clib__unlock(&g_clients_global_rwlock_guard);
        return;
    }

    // lock the channels
    clib__read_lock(&g_channels_global_rwlock_guard);

    // find the sender channel
    channel_id = g_clients_array[sender_client_id].channel_id;
    is_channel_existing = channel_id < g_server_settings.max_channel_count && g_channel_array[channel_id].is_existing;

    // forward the message
    if (is_channel_existing == TRUE)
    {
        // check the send rights
        refusal = _client_msg_chat_internal__channel_message_refusal(&g_clients_array[sender_client_id], &g_channel_array[channel_id]);
        if (refusal != NULL_POINTER)
        {
            server_msg__administration__send_permission_denied_to_single_client(&g_clients_array[sender_client_id], refusal);
            goto channel_message_done;
        }
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "receiving channel exists: ", channel_id, "\n");

        // assign id, send message
        server_chat_message_id = base__get_chat_message_id();
        base__increment_chat_message_id();
        server_msg__chat__send_server_chat_message_id_for_local_chat_message_id_to_single_client(&g_clients_array[sender_client_id], server_chat_message_id, (uint64)json_local_message_id->valuedouble);
        server_msg__chat__send_message_to_clients_in_same_channel(&g_clients_array[sender_client_id], channel_id, server_chat_message_id, json_chat_message_value->valuestring);
    }
    else
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "receiving channel does not exist: ", channel_id, "\n");
    }

channel_message_done:
    // unlock channels and clients
    clib__unlock(&g_channels_global_rwlock_guard);
    clib__unlock(&g_clients_global_rwlock_guard);
}

/**
 * @brief forwards a deletion request to the original conversation
 *
 * @param cJSON* json_root -> the parsed client request
 * @param uint64 sender_client_id -> id of the client that sent the request
 *
 * @return void
 */
void client_msg__chat__process_delete_chat_message_request(cJSON *json_root, uint64 sender_client_id)
{
    _client_msg_chat_internal__process_chat_message_action(json_root, sender_client_id, "chat_message_delete", FALSE);
}

/**
 * @brief forwards an edit request to the original conversation
 *
 * @param cJSON* json_root -> the parsed client request
 * @param uint64 sender_client_id -> id of the client that sent the request
 *
 * @return void
 */
void client_msg__chat__process_edit_chat_message_request(cJSON *json_root, uint64 sender_client_id)
{
    _client_msg_chat_internal__process_chat_message_action(json_root, sender_client_id, "chat_message_edit", TRUE);
}

/**
 * @brief forwards a poke to the requested client
 *
 * @param cJSON* json_root -> the parsed client request
 * @param uint64 sender_client_id -> id of the client that sent the request
 *
 * @return void
 */
void client_msg__chat__process_poke_client_request(cJSON *json_root, uint64 sender_client_id)
{
    cJSON *json_message_object = NULL_POINTER;
    cJSON *json_receiver_id = NULL_POINTER;
    cJSON *json_poke_message = NULL_POINTER;
    cstring refusal = NULL_POINTER;

    // check the spam protection
    if (base__is_request_allowed_based_on_spam_protection(sender_client_id) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "client_msg__chat__process_poke_client_request base__is_request_allowed_based_on_spam_protection == FALSE \n");
        return;
    }

    // check the poke request
    if (_client_msg_chat_internal__is_json_poke_client_request_format_valid(json_root, sender_client_id) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "client_msg__chat__process_poke_client_request client_msg__is_json_poke_client_request_format_valid == FALSE \n");
        return;
    }

    // read message and receiver
    json_message_object = cJSON_GetObjectItemCaseSensitive(json_root, "message");

    json_poke_message = cJSON_GetObjectItemCaseSensitive(json_message_object, "poke_message");
    json_receiver_id = cJSON_GetObjectItemCaseSensitive(json_message_object, "client_id");

    // lock the clients
    clib__read_lock(&g_clients_global_rwlock_guard);
    if (base__is_current_client_request(sender_client_id) == FALSE)
    {
        clib__unlock(&g_clients_global_rwlock_guard);
        return;
    }

    // check rights, send poke
    if (g_clients_array[json_receiver_id->valueint].is_authenticated == TRUE)
    {
        // the sender needs the poke permission and enough poke power against the receiver's protection
        refusal = permissions__contact_refusal(&g_clients_array[sender_client_id], &g_clients_array[json_receiver_id->valueint], PERMISSION_SEND_POKES);
        if (refusal != NULL_POINTER)
        {
            server_msg__administration__send_permission_denied_to_single_client(&g_clients_array[sender_client_id], refusal);
        }
        else
        {
            server_msg__chat__send_poke_to_single_client(&g_clients_array[json_receiver_id->valueint], &g_clients_array[sender_client_id], json_poke_message->valuestring);
        }
    }

    // unlock the clients
    clib__unlock(&g_clients_global_rwlock_guard);
}

/**
 * @brief forwards typing metadata when enabled. No message content is sent or stored
 *
 * @param cJSON* json_root -> the parsed client request
 * @param uint64 sender_client_id -> id of the client that is typing
 *
 * @attention this function takes the clients read lock
 *
 * @return void
 */
void client_msg__chat__process_typing_indicator_request(cJSON *json_root, uint64 sender_client_id)
{
    boole is_direct_message = FALSE;
    cJSON *json_message_object = NULL_POINTER;
    cJSON *json_receiver_type = NULL_POINTER;
    cJSON *json_receiver_id = NULL_POINTER;
    uint64 receiver_id = 0;
    uint64 receiver_count = 0;

    // check the typing setting
    if (g_server_settings.is_typing_indicator_allowed == FALSE)
    {
        return;
    }

    // check the spam protection
    if (base__is_request_allowed_based_on_spam_protection(sender_client_id) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "client_msg__chat__process_typing_indicator_request spam protection == FALSE \n");
        return;
    }

    // check the message object
    json_message_object = cJSON_GetObjectItemCaseSensitive(json_root, "message");
    if (json_message_object == NULL_POINTER)
    {
        return;
    }

    // read the receiver fields
    json_receiver_type = cJSON_GetObjectItemCaseSensitive(json_message_object, "receiver_type");
    json_receiver_id = cJSON_GetObjectItemCaseSensitive(json_message_object, "receiver_id");

    // check the receiver type
    if (cJSON_IsString(json_receiver_type) == FALSE || json_receiver_type->valuestring == NULL_POINTER)
    {
        return;
    }

    // allow user or channel
    is_direct_message = clib__is_string_equal(json_receiver_type->valuestring, "user");

    if (is_direct_message == FALSE && clib__is_string_equal(json_receiver_type->valuestring, "channel") == FALSE)
    {
        // only those two kinds of conversation exist
        return;
    }

    // check the receiver id
    receiver_count = is_direct_message == TRUE ? g_server_settings.max_client_count : g_server_settings.max_channel_count;
    if (receiver_count == 0 || util__json_read_uint64(json_receiver_id, receiver_count - 1, &receiver_id) == FALSE)
    {
        return;
    }

    // lock the clients
    clib__read_lock(&g_clients_global_rwlock_guard);
    if (base__is_current_client_request(sender_client_id) == FALSE)
    {
        goto label_client_msg__process_typing_indicator_request_end;
    }

    // limit typing indicators to the sender's channel
    if (is_direct_message == FALSE && g_clients_array[sender_client_id].channel_id != receiver_id)
    {
        goto label_client_msg__process_typing_indicator_request_end;
    }

    // a client that may not send a direct message to somebody may not announce typing to them either
    if (is_direct_message == TRUE && (g_server_settings.is_private_messaging_allowed == FALSE || permissions__contact_refusal(&g_clients_array[sender_client_id], &g_clients_array[receiver_id], PERMISSION_SEND_DIRECT_MESSAGES) != NULL_POINTER))
    {
        goto label_client_msg__process_typing_indicator_request_end;
    }

    // send the typing indicator
    server_msg__chat__send_typing_indicator(&g_clients_array[sender_client_id], json_receiver_type->valuestring, receiver_id);

label_client_msg__process_typing_indicator_request_end:
    // unlock the clients
    clib__unlock(&g_clients_global_rwlock_guard);
}

/**
 * @brief queues an offline message and tells the sender whether it was stored
 *
 * @param cJSON* json_root -> request containing the recipient identity and encrypted message
 * @param uint64 sender_client_id -> client sending the message
 *
 * @return void
 */
void client_msg__chat__process_offline_chat_message(cJSON *json_root, uint64 sender_client_id)
{
    client_t *sender = NULL_POINTER;
    cJSON *message = NULL_POINTER;
    cJSON *id = NULL_POINTER;
    char *recipient = NULL_POINTER;
    cstring result = "invalid";
    char sender_hash[IDENTITY_HASH_MAX_LENGTH] = { 0 };
    char connected_hash[IDENTITY_HASH_MAX_LENGTH] = { 0 };
    uint64 i = 0;
    uint64 local_message_id = 0;
    boole stored = FALSE;

    // identify the request
    message = cJSON_GetObjectItemCaseSensitive(json_root, "message");
    id = cJSON_GetObjectItemCaseSensitive(message, "local_message_id");
    if (id != NULL_POINTER && !util__json_read_uint64(id, 9007199254740991ULL, &local_message_id))
    {
        return;
    }

    // retain the original sender
    clib__read_lock(&g_clients_global_rwlock_guard);
    if (!base__is_current_client_request(sender_client_id))
    {
        clib__unlock(&g_clients_global_rwlock_guard);
        return;
    }

    // validate the message
    sender = &g_clients_array[sender_client_id];
    if (!_client_msg_chat_internal__is_offline_chat_message_valid(json_root))
    {
        goto label_offline_message_end;
    }
    recipient = cJSON_GetObjectItemCaseSensitive(message, "recipient_identity_hash")->valuestring;

    // check both permissions
    if (!g_server_settings.is_identity_storage_enabled || !g_server_settings.is_offline_messaging_allowed || !permissions__is_allowed(sender, PERMISSION_SEND_OFFLINE_MESSAGES) || !permissions__is_identity_allowed(recipient, PERMISSION_RECEIVE_OFFLINE_MESSAGES))
    {
        result = "not_allowed";
        if (id == NULL_POINTER)
        {
            server_msg__administration__send_access_denied_to_single_client(sender, NULL_POINTER);
        }
        goto label_offline_message_end;
    }

    // recipient must be offline
    for (i = 0; i < (uint64)g_server_settings.max_client_count; i++)
    {
        if (g_clients_array[i].is_existing == FALSE || g_clients_array[i].is_authenticated == FALSE || g_clients_array[i].public_key[0] == 0)
        {
            continue;
        }
        util__hash_password_to_base64(g_clients_array[i].public_key, connected_hash, sizeof(connected_hash));
        if (clib__is_string_equal(connected_hash, recipient) == TRUE)
        {
            result = "online";
            goto label_offline_message_end;
        }
    }

    // store the offline message
    util__hash_password_to_base64(sender->public_key, sender_hash, sizeof(sender_hash));
    DBG_CLIENT_MESSAGE log_info("Submitting offline message for storage");
    stored = identity_store__queue_offline_message(recipient, sender_hash, sender->username, cJSON_GetObjectItemCaseSensitive(message, "value")->valuestring);
    result = stored ? "queued" : "storage_unavailable";

label_offline_message_end:
    // report the outcome
    server_msg__chat__send_offline_message_result(sender, local_message_id, result);
    clib__unlock(&g_clients_global_rwlock_guard);
}

/**
 * @brief processes a request to call an idle client (notify them so they can come back)
 *
 * @param cJSON* json_root -> the parsed client request
 * @param uint64 sender_client_id -> id of the client that sent the request
 *
 * @return void
 */
void client_msg__chat__process_call_idle_client_message(cJSON *json_root, uint64 sender_client_id)
{
    boole is_invalid_caller = FALSE;
    boole is_unavailable_callee = FALSE;
    client_t *caller = NULL_POINTER;
    client_t *callee = NULL_POINTER;
    cJSON *json_message_object = NULL_POINTER;
    cJSON *json_callee_client_id = NULL_POINTER;

    // check the call request
    if (_client_msg_chat_internal__is_call_idle_client_message_valid(json_root) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "client_msg__chat__process_call_idle_client_message is not valid");
        return;
    }

    // read the callee id
    json_message_object = cJSON_GetObjectItemCaseSensitive(json_root, "message");
    json_callee_client_id = cJSON_GetObjectItemCaseSensitive(json_message_object, "client_id");

    // lock the clients
    clib__write_lock(&g_clients_global_rwlock_guard);

    // recheck the sender under the write lock
    caller = &g_clients_array[sender_client_id];

    // caller must be authenticated
    is_invalid_caller = (base__is_current_client_request(sender_client_id) == FALSE) || (caller->is_authenticated == FALSE || caller->is_existing == FALSE);
    if (is_invalid_caller == TRUE)
    {
        goto label_client_msg__process_call_idle_client_message_end;
    }

    // check the call permission
    if (g_server_settings.is_idle_mode_allowed == FALSE || permissions__is_allowed(caller, PERMISSION_CALL_IDLE_CLIENTS) == FALSE)
    {
        server_msg__administration__send_permission_denied_to_single_client(caller, g_server_settings.is_idle_mode_allowed == TRUE ? permissions__name(PERMISSION_CALL_IDLE_CLIENTS) : NULL_POINTER);
        goto label_client_msg__process_call_idle_client_message_end;
    }

    // find the callee
    callee = &g_clients_array[json_callee_client_id->valueint];

    // callee must be idle
    is_unavailable_callee = callee->is_authenticated == FALSE || callee->is_existing == FALSE || callee->is_idle == FALSE || callee->is_music_bot == TRUE;
    if (is_unavailable_callee == TRUE)
    {
        goto label_client_msg__process_call_idle_client_message_end;
    }

    // send the call event
    server_msg__channel__send_call_event_to_idle_client(callee, caller);

label_client_msg__process_call_idle_client_message_end:
    // unlock the clients
    clib__unlock(&g_clients_global_rwlock_guard);
}

/**
 * @brief checks a URL preview request and asks the HTTP client to look up the page
 *
 * @param cJSON* json_root -> message containing the URL and request ID
 * @param uint64 client_id -> client requesting the preview
 * @param ws_cli_conn_t* socket -> connection that sent the request
 *
 * @return void
 */
void client_msg__chat__process_resolve_url_request(cJSON *json_root, uint64 client_id, ws_cli_conn_t *socket)
{
    cJSON *message = NULL_POINTER;
    cJSON *url = NULL_POINTER;
    cJSON *request_id = NULL_POINTER;
    httpclient_url_t parsed;

    message = cJSON_GetObjectItemCaseSensitive(json_root, "message");
    url = cJSON_GetObjectItemCaseSensitive(message, "url");
    request_id = cJSON_GetObjectItemCaseSensitive(message, "request_id");

    // check the request fields
    if (!cJSON_IsString(url) || !cJSON_IsString(request_id) || clib__strlen(url->valuestring) > 2048 || !request_id->valuestring[0] || clib__strlen(request_id->valuestring) > 64 || httpclient__parse_url(url->valuestring, &parsed) != HTTPCLIENT_OK)
    {
        return;
    }

    // add lookup to queue
    DBG_URL_PREVIEW log_info("Requesting URL preview");
    url_resolver__queue_lookup(url->valuestring, request_id->valuestring, client_id, socket);
}

/**
 * @brief checks the request fields and values
 *
 * @param cJSON* json_root -> the parsed client request
 * @param uint64 client_id -> id of the client
 *
 * @return boole -> TRUE when the request fields are valid, otherwise FALSE
 */
static boole _client_msg_chat_internal__is_json_chat_message_format_valid(cJSON *json_root, uint64 client_id)
{
    cJSON *json_chat_message_value = NULL_POINTER;
    cJSON *json_receiver_id = NULL_POINTER;
    cJSON *json_local_message_id = NULL_POINTER;
    cJSON *json_message_object = NULL_POINTER;
    uint64 validated_id = 0;
    uint64 receiver_count = 0;

    receiver_count = g_server_settings.max_client_count > g_server_settings.max_channel_count ? g_server_settings.max_client_count : g_server_settings.max_channel_count;

    // existence of "message" has already been checked at this point
    json_message_object = cJSON_GetObjectItemCaseSensitive(json_root, "message");

    // json_message_object exists, continue validating received json
    json_chat_message_value = cJSON_GetObjectItemCaseSensitive(json_message_object, "value");
    if (cJSON_IsString(json_chat_message_value) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " cJSON_IsString(json_chat_message_value) \n");
        return FALSE;
    }

    // refuse a null value
    if (json_chat_message_value->valuestring == NULL_POINTER)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " json_chat_message_value->valuestring == NULL \n");
        return FALSE;
    }

    // refuse an empty value
    if (clib__utf8_string_length(json_chat_message_value->valuestring) == 0)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " clib__utf8_string_length(json_chat_message_value->valuestring) \n");
        return FALSE;
    }

    // reserve space for base64 expansion, sender fields and the transport envelope
    // reject values that would exceed the configured WebSocket frame limit
    if (clib__utf8_string_length_check_max_length(json_chat_message_value->valuestring, (int64)((g_server_settings.websocket_message_max_length * 3) / 4 - 2048)) == -1)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " chat message value too large \n");
        return FALSE;
    }

    // check the receiver id
    json_receiver_id = cJSON_GetObjectItemCaseSensitive(json_message_object, "receiver_id");
    if (receiver_count == 0 || util__json_read_uint64(json_receiver_id, receiver_count - 1, &validated_id) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " cJSON_IsNumber(json_receiver_id) \n");
        return FALSE;
    }

    // check local message id
    json_local_message_id = cJSON_GetObjectItemCaseSensitive(json_message_object, "local_message_id");
    if (util__json_read_uint64(json_local_message_id, 9007199254740991ULL, &validated_id) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " cJSON_IsNumber(json_local_message_id) \n");
        return FALSE;
    }

    return TRUE;
}

/**
 * @brief reads the declared purpose of an encrypted direct message for permission checks
 *
 * @param cJSON* json_message_object -> the "message" object of the request
 *
 * @return cstring -> channel key, seen receipt or conversation purpose, defaulting to conversation
 */
static cstring _client_msg_chat_internal__read_direct_message_purpose(cJSON *json_message_object)
{
    cJSON *json_purpose = NULL_POINTER;

    json_purpose = cJSON_GetObjectItemCaseSensitive(json_message_object, "purpose");

    // default is conversation
    if (cJSON_IsString(json_purpose) == FALSE || json_purpose->valuestring == NULL_POINTER)
    {
        return LOCAL_DEFINE__DIRECT_MESSAGE_PURPOSE_CONVERSATION;
    }

    // known purposes
    if (clib__strcmp(json_purpose->valuestring, LOCAL_DEFINE__DIRECT_MESSAGE_PURPOSE_CHANNEL_KEYS) == 0)
    {
        return LOCAL_DEFINE__DIRECT_MESSAGE_PURPOSE_CHANNEL_KEYS;
    }
    if (clib__strcmp(json_purpose->valuestring, LOCAL_DEFINE__DIRECT_MESSAGE_PURPOSE_SEEN_RECEIPT) == 0)
    {
        return LOCAL_DEFINE__DIRECT_MESSAGE_PURPOSE_SEEN_RECEIPT;
    }
    return LOCAL_DEFINE__DIRECT_MESSAGE_PURPOSE_CONVERSATION;
}

/**
 * @brief checks whether a client may send or edit text in the channel it is in
 *
 * @param client_t* sender -> client making the request
 * @param channel_t* channel -> the sender's channel
 *
 * @attention the caller holds the clients lock
 *
 * @attention the caller holds the channels lock
 *
 * @return cstring -> NULL_POINTER when allowed. otherwise the name of the permission or power that refused it
 */
static cstring _client_msg_chat_internal__channel_message_refusal(client_t *sender, channel_t *channel)
{
    // check the send permission
    if (permissions__is_allowed(sender, PERMISSION_SEND_CHANNEL_MESSAGES) == FALSE)
    {
        return permissions__name(PERMISSION_SEND_CHANNEL_MESSAGES);
    }

    // check the channel power
    if (permissions__can_use_channel(sender, channel, PERMISSION_CHANNEL_MESSAGE_POWER) == FALSE)
    {
        return permissions__power_name(PERMISSION_CHANNEL_MESSAGE_POWER);
    }
    return NULL_POINTER;
}

/**
 * @brief forwards a message action with the identity and administrator status recipients need to authorize it
 *
 * @param cJSON* json_root -> the parsed client request
 * @param uint64 sender_client_id -> id of the client that sent the request
 * @param char* outbound_action_type -> "chat_message_delete" or "chat_message_edit"
 * @param boole is_edit -> TRUE for edit (reads and validates new_message_value), FALSE for delete
 *
 * @return void
 */
static void _client_msg_chat_internal__process_chat_message_action(cJSON *json_root, uint64 sender_client_id, char *outbound_action_type, boole is_edit)
{
    cJSON *json_message_object = NULL_POINTER;
    cJSON *json_message_id = NULL_POINTER;
    cJSON *json_receiver_type = NULL_POINTER;
    cJSON *json_receiver_id = NULL_POINTER;
    cJSON *json_new_message_value = NULL_POINTER;
    char *receiver_type = NULL_POINTER;
    char *new_message_value = NULL_POINTER;
    char *requester_public_key = NULL_POINTER;
    cstring refusal = NULL_POINTER;
    uint64 target_chat_message_id = 0;
    uint64 channel_id = 0;
    uint64 receiver_id = 0;
    boole requester_is_admin = FALSE;

    // check the spam protection
    if (base__is_request_allowed_based_on_spam_protection(sender_client_id) == FALSE)
    {
        return;
    }

    // check the message object
    json_message_object = cJSON_GetObjectItemCaseSensitive(json_root, "message");
    if (json_message_object == NULL_POINTER)
    {
        return;
    }

    // read id and type
    json_message_id = cJSON_GetObjectItemCaseSensitive(json_message_object, "message_id");
    json_receiver_type = cJSON_GetObjectItemCaseSensitive(json_message_object, "receiver_type");

    // check id and type
    if (util__json_read_uint64(json_message_id, 9007199254740991ULL, &target_chat_message_id) == FALSE || cJSON_IsString(json_receiver_type) == FALSE)
    {
        return;
    }

    // store the receiver type
    receiver_type = json_receiver_type->valuestring;

    // check the new value
    if (is_edit == TRUE)
    {
        json_new_message_value = cJSON_GetObjectItemCaseSensitive(json_message_object, "new_message_value");
        if (cJSON_IsString(json_new_message_value) == FALSE || json_new_message_value->valuestring == NULL_POINTER)
        {
            return;
        }

        // refuse an empty value
        if (clib__utf8_string_length(json_new_message_value->valuestring) == 0)
        {
            return;
        }

        // same oversize guard a normal chat message gets (see _client_msg_chat_internal__is_json_chat_message_format_valid)
        if (clib__utf8_string_length_check_max_length(json_new_message_value->valuestring, (int64)((g_server_settings.websocket_message_max_length * 3) / 4 - 2048)) == -1)
        {
            return;
        }

        // store the new value
        new_message_value = json_new_message_value->valuestring;
    }

    // lock the clients
    clib__read_lock(&g_clients_global_rwlock_guard);
    if (base__is_current_client_request(sender_client_id) == FALSE)
    {
        clib__unlock(&g_clients_global_rwlock_guard);
        return;
    }

    // read the requester fields
    requester_public_key = g_clients_array[sender_client_id].public_key;
    requester_is_admin = g_clients_array[sender_client_id].is_admin;

    // send to one user
    if (clib__is_string_equal(receiver_type, "user") == TRUE)
    {
        DBG_CLIENT_MESSAGE log_info("Processing message edit or deletion");
        // read the receiver id
        json_receiver_id = cJSON_GetObjectItemCaseSensitive(json_message_object, "receiver_id");
        if (g_server_settings.max_client_count > 0 && util__json_read_uint64(json_receiver_id, g_server_settings.max_client_count - 1, &receiver_id) == TRUE)
        {
            // check the receiver state
            if (g_clients_array[receiver_id].is_existing == TRUE && g_clients_array[receiver_id].is_authenticated == TRUE && g_clients_array[receiver_id].is_music_bot == FALSE)
            {
                // an edit carries new content and follows the same delivery policy as a new message
                // deletion remains available when sending new private content has been disabled
                if (is_edit == TRUE && (g_server_settings.is_private_messaging_allowed == FALSE || (g_clients_array[receiver_id].is_idle == TRUE && (g_server_settings.is_sending_text_to_idle_clients_allowed == FALSE || permissions__is_allowed(&g_clients_array[sender_client_id], PERMISSION_MESSAGE_IDLE_CLIENTS) == FALSE))))
                {
                    server_msg__administration__send_permission_denied_to_single_client(&g_clients_array[sender_client_id], permissions__name(PERMISSION_MESSAGE_IDLE_CLIENTS));
                    clib__unlock(&g_clients_global_rwlock_guard);
                    return;
                }

                // an edit carries new text, so it needs the same rights as a new direct message
                refusal = is_edit == TRUE ? permissions__contact_refusal(&g_clients_array[sender_client_id], &g_clients_array[receiver_id], PERMISSION_SEND_DIRECT_MESSAGES) : NULL_POINTER;
                if (refusal != NULL_POINTER)
                {
                    server_msg__administration__send_permission_denied_to_single_client(&g_clients_array[sender_client_id], refusal);
                    clib__unlock(&g_clients_global_rwlock_guard);
                    return;
                }

                // deliver to the private counterpart and back to the requester so both views update
                server_msg__chat__send_message_action_to_single_client(&g_clients_array[receiver_id], outbound_action_type, target_chat_message_id, requester_public_key, requester_is_admin, new_message_value);
                server_msg__chat__send_message_action_to_single_client(&g_clients_array[sender_client_id], outbound_action_type, target_chat_message_id, requester_public_key, requester_is_admin, new_message_value);
            }
        }
    }
    else
    {
        // send to the channel
        clib__read_lock(&g_channels_global_rwlock_guard);
        channel_id = g_clients_array[sender_client_id].channel_id;
        if (channel_id < g_server_settings.max_channel_count && g_channel_array[channel_id].is_existing == TRUE)
        {
            // check rights, then send
            refusal = is_edit == TRUE ? _client_msg_chat_internal__channel_message_refusal(&g_clients_array[sender_client_id], &g_channel_array[channel_id]) : NULL_POINTER;
            if (refusal != NULL_POINTER)
            {
                server_msg__administration__send_permission_denied_to_single_client(&g_clients_array[sender_client_id], refusal);
            }
            else
            {
                server_msg__chat__send_message_action_to_clients_in_same_channel(channel_id, outbound_action_type, target_chat_message_id, requester_public_key, requester_is_admin, new_message_value);
            }
        }
        clib__unlock(&g_channels_global_rwlock_guard);
    }

    // unlock the clients
    clib__unlock(&g_clients_global_rwlock_guard);
}

/**
 * @brief checks the request fields and values
 *
 * @param cJSON* json_root -> the parsed client request
 * @param uint64 client_id -> id of the client
 *
 * @return boole -> TRUE when the request fields are valid, otherwise FALSE
 */
static boole _client_msg_chat_internal__is_json_poke_client_request_format_valid(cJSON *json_root, uint64 client_id)
{
    uint64 validated_id = 0;
    cJSON *json_poke_message = NULL_POINTER;
    cJSON *json_receiver_id = NULL_POINTER;
    cJSON *json_message_object = NULL_POINTER;

    // existence of "message" has already been checked at this point
    json_message_object = cJSON_GetObjectItemCaseSensitive(json_root, "message");

    // json_message_object exists, continue validating received json
    json_receiver_id = cJSON_GetObjectItemCaseSensitive(json_message_object, "client_id");
    if (g_server_settings.max_client_count == 0 || util__json_read_uint64(json_receiver_id, g_server_settings.max_client_count - 1, &validated_id) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " cJSON_IsNumber(json_receiver_id) \n");
        return FALSE;
    }

    // check the receiver range
    if (json_receiver_id->valueint < 0 || json_receiver_id->valueint >= g_server_settings.max_client_count)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " json_receiver_id->valueint < 0 || json_receiver_id->valueint >= g_server_settings.max_client_count \n");
        return FALSE;
    }

    // check the poke message
    json_poke_message = cJSON_GetObjectItemCaseSensitive(json_message_object, "poke_message");
    if (cJSON_IsString(json_poke_message) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " cJSON_IsString(json_poke_message) \n");
        return FALSE;
    }

    // refuse a null message
    if (json_poke_message->valuestring == NULL_POINTER)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " json_poke_message->valuestring == NULL \n");
        return FALSE;
    }

    // refuse an empty message
    if (clib__utf8_string_length(json_poke_message->valuestring) == 0)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " clib__utf8_string_length(json_poke_message->valuestring) \n");
        return FALSE;
    }

    return TRUE;
}

/**
 * @brief checks the saved recipient identity and encrypted offline message
 *
 * @param cJSON* json_root -> Parsed request
 *
 * @return boole -> TRUE if the recipient hash and encrypted message have valid types and lengths
 */
static boole _client_msg_chat_internal__is_offline_chat_message_valid(cJSON *json_root)
{
    cJSON *json_message_object = NULL_POINTER;
    cJSON *json_recipient_identity_hash = NULL_POINTER;
    cJSON *json_value = NULL_POINTER;

    // check the message object
    json_message_object = cJSON_GetObjectItemCaseSensitive(json_root, "message");
    if (json_message_object == NULL_POINTER)
    {
        return FALSE;
    }

    // check the recipient hash
    json_recipient_identity_hash = cJSON_GetObjectItemCaseSensitive(json_message_object, "recipient_identity_hash");
    if (cJSON_IsString(json_recipient_identity_hash) == FALSE || json_recipient_identity_hash->valuestring == NULL_POINTER)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "_client_msg_chat_internal__is_offline_chat_message_valid recipient_identity_hash \n");
        return FALSE;
    }

    // check the hash length
    if (clib__string_length(json_recipient_identity_hash->valuestring, IDENTITY_HASH_MAX_LENGTH) <= 0)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "_client_msg_chat_internal__is_offline_chat_message_valid recipient_identity_hash length \n");
        return FALSE;
    }

    // check the value field
    json_value = cJSON_GetObjectItemCaseSensitive(json_message_object, "value");
    if (cJSON_IsString(json_value) == FALSE || json_value->valuestring == NULL_POINTER)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "_client_msg_chat_internal__is_offline_chat_message_valid value \n");
        return FALSE;
    }

    // check the value length
    if (clib__string_length(json_value->valuestring, MAX_OFFLINE_MESSAGE_LENGTH) <= 0)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "_client_msg_chat_internal__is_offline_chat_message_valid value length \n");
        return FALSE;
    }

    return TRUE;
}

/**
 * @brief validates a call idle client message: the target client id is present and within range
 *
 * @param cJSON* json_root -> the parsed client request
 *
 * @return boole -> TRUE when the request fields are valid, otherwise FALSE
 */
static boole _client_msg_chat_internal__is_call_idle_client_message_valid(cJSON *json_root)
{
    uint64 validated_id = 0;
    cJSON *json_message_object = NULL_POINTER;
    cJSON *json_client_id = NULL_POINTER;

    // read the message field
    json_message_object = cJSON_GetObjectItemCaseSensitive(json_root, "message");

    // check the client id
    json_client_id = cJSON_GetObjectItemCaseSensitive(json_message_object, "client_id");
    if (g_server_settings.max_client_count == 0 || util__json_read_uint64(json_client_id, g_server_settings.max_client_count - 1, &validated_id) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "_client_msg_chat_internal__is_call_idle_client_message_valid cJSON_IsNumber(json_client_id)");
        return FALSE;
    }

    // check the id range
    if (json_client_id->valueint < 0 || json_client_id->valueint >= g_server_settings.max_client_count)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "json_client_id is invalid");
        return FALSE;
    }

    return TRUE;
}
