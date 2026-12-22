// this file sends chat messages, edits, typing notices, pokes, offline messages and URL previews

#include "server_msg.h"
#include "../../base.h"
#include "../../core/identity_store.h"
#include "../../memory_manager.h"
#include "../../util.h"
#include "../../clib/clib.h"
#include "../../../third-party/rxi-log/log.h"
#include "../../../third-party/zhicheng/base64.h"

// static function declarations
static boole _server_msg_chat_internal__queue_offline_message(client_t *receiver, offline_chat_message_t *entry);

/**
 * @brief links the sender's local message ID to the server message ID
 *
 * @param client_t* receiver -> the client that sent the message
 * @param uint64 chat_message_id -> id of server message
 * @param uint64 local_message_id -> id of local message
 *
 * @attention the caller holds at least the clients read lock
 *
 * @return void
 */
void server_msg__chat__send_server_chat_message_id_for_local_chat_message_id_to_single_client(client_t *receiver, uint64 chat_message_id, uint64 local_message_id)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;

    // create the id message
    root = server_msg__delivery__new_message("server_chat_message_id_for_local_message_id", &message);

    // write the debug log
    DBG_SERVER_MESSAGE_HIGH_LVL_PERSPECTIVE log_info("%s", __func__);

    // add both message ids
    cJSON_AddNumberToObject(message, "server_chat_message_id", chat_message_id);
    cJSON_AddNumberToObject(message, "local_message_id", local_message_id);

    // send to the receiver
    server_msg__delivery__send_json_to_client(receiver, root);
    cJSON_Delete(root);
}

/**
 * @brief sends a chat message to one client
 *
 * @param client_t* receiver -> the client that receives the message
 * @param client_t* sender -> the client that sent it
 * @param uint64 server_chat_message_id -> server assigned id of the chat message
 * @param char* chat_message_value -> text content of the chat message
 * @param cstring purpose -> declared message type that the receiver checks after decryption
 *
 * @attention the caller holds at least the clients read lock
 *
 * @return void
 */
void server_msg__chat__send_message_to_single_client(client_t *receiver, client_t *sender, uint64 server_chat_message_id, char *chat_message_value, cstring purpose)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;
    enum ws_chat_order order = WS_CHAT_PAYLOAD;
    channel_t *channel = NULL_POINTER;

    // prioritize the current maintainer
    if (purpose && clib__is_string_equal(purpose, "channel_keys"))
    {
        clib__read_lock(&g_channels_global_rwlock_guard);
        if (sender->channel_id < g_server_settings.max_channel_count)
        {
            channel = &g_channel_array[sender->channel_id];
            if (channel->is_existing && channel->is_channel_maintainer_present && channel->maintainer_id == sender->client_id)
            {
                order = WS_CHAT_KEY;
            }
        }
        clib__unlock(&g_channels_global_rwlock_guard);
    }

    // write the debug log
    DBG_SERVER_MESSAGE_HIGH_LVL_PERSPECTIVE log_info("%s", __func__);

    // create direct chat message
    root = server_msg__delivery__new_message("direct_chat_message", &message);

    // add text, purpose, sender
    cJSON_AddStringToObject(message, "value", chat_message_value);
    cJSON_AddStringToObject(message, "purpose", purpose);
    cJSON_AddStringToObject(message, "sender_username", sender->username);
    cJSON_AddNumberToObject(message, "sender_id", sender->client_id);
    cJSON_AddNumberToObject(message, "server_chat_message_id", server_chat_message_id);

    // send to the receiver
    server_msg__delivery__send_json_in_order(receiver, root, order);
    cJSON_Delete(root);
}

/**
 * @brief sends the message to all clients in the same channel
 *
 * @param client_t* sender -> client that sent the message
 * @param uint64 channel_id -> channel whose other members receive the message
 * @param uint64 server_chat_message_id -> server assigned id of the chat message
 * @param char* chat_message_value -> message content to forward
 *
 * @attention the caller holds at least the clients read lock
 *
 * @return void
 */
void server_msg__chat__send_message_to_clients_in_same_channel(client_t *sender, uint64 channel_id, uint64 server_chat_message_id, char *chat_message_value)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;

    // write the debug log
    DBG_SERVER_MESSAGE_HIGH_LVL_PERSPECTIVE log_info("%s", __func__);

    // create channel chat message
    root = server_msg__delivery__new_message("channel_chat_message", &message);

    // add text and sender
    cJSON_AddStringToObject(message, "value", chat_message_value);
    cJSON_AddStringToObject(message, "sender_username", sender->username);
    cJSON_AddNumberToObject(message, "sender_id", (double)sender->client_id);
    cJSON_AddNumberToObject(message, "channel_id", channel_id);
    cJSON_AddNumberToObject(message, "server_chat_message_id", server_chat_message_id);

    // send to other members
    server_msg__delivery__send_json_to_channel(root, channel_id, sender);

    // free the message
    cJSON_Delete(root);
}

/**
 * @brief sends one message action with the requester identity used by the receiver to authorize it
 *
 * @param client_t* receiver -> the client to send the action to
 * @param char* action_type -> "chat_message_delete" or "chat_message_edit"
 * @param uint64 target_chat_message_id -> server chat id of the message to act on
 * @param char* requester_public_key -> public key of the client that requested the action
 * @param boole requester_is_admin -> whether the requester is an admin
 * @param char* new_message_value -> new text for an edit, or NULL_POINTER for a delete
 *
 * @attention the caller holds at least the clients read lock
 *
 * @return void
 */
void server_msg__chat__send_message_action_to_single_client(client_t *receiver, char *action_type, uint64 target_chat_message_id, char *requester_public_key, boole requester_is_admin, char *new_message_value)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;

    // create the action message
    root = server_msg__delivery__new_message(action_type, &message);

    // add target and requester
    cJSON_AddNumberToObject(message, "chat_message_id", target_chat_message_id);
    cJSON_AddStringToObject(message, "requester_public_key", requester_public_key);
    cJSON_AddBoolToObject(message, "requester_is_admin", requester_is_admin == TRUE);

    // add the new text
    if (new_message_value != NULL_POINTER)
    {
        cJSON_AddStringToObject(message, "new_message_value", new_message_value);
    }

    // send to the receiver
    server_msg__delivery__send_json_to_client(receiver, root);
    cJSON_Delete(root);
}

/**
 * @brief sends a message action to every channel member, including the requester
 *
 * @param uint64 receiving_channel_id -> the channel whose clients receive the action
 * @param char* action_type -> "chat_message_delete" or "chat_message_edit"
 * @param uint64 target_chat_message_id -> server chat id of the message to act on
 * @param char* requester_public_key -> public key of the client that requested the action
 * @param boole requester_is_admin -> whether the requester is an admin
 * @param char* new_message_value -> new text for an edit, or NULL_POINTER for a delete
 *
 * @attention the caller holds at least the clients read lock
 *
 * @return void
 */
void server_msg__chat__send_message_action_to_clients_in_same_channel(uint64 receiving_channel_id, char *action_type, uint64 target_chat_message_id, char *requester_public_key, boole requester_is_admin, char *new_message_value)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;

    // create the action message
    root = server_msg__delivery__new_message(action_type, &message);

    // add target and requester
    cJSON_AddNumberToObject(message, "chat_message_id", target_chat_message_id);
    cJSON_AddStringToObject(message, "requester_public_key", requester_public_key);
    cJSON_AddBoolToObject(message, "requester_is_admin", requester_is_admin == TRUE);

    // add the new text
    if (new_message_value != NULL_POINTER)
    {
        cJSON_AddStringToObject(message, "new_message_value", new_message_value);
    }

    // send to channel members
    server_msg__delivery__send_json_to_channel(root, receiving_channel_id, NULL_POINTER);

    // free the message
    cJSON_Delete(root);
}

/**
 * @brief sends a poke message to a single client
 *
 * @param client_t* receiver -> the client to poke
 * @param client_t* sender -> the client sending the poke
 * @param char* poke_message -> the poke text
 *
 * @return void
 */
void server_msg__chat__send_poke_to_single_client(client_t *receiver, client_t *sender, char *poke_message)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;

    // write the debug log
    DBG_SERVER_MESSAGE_HIGH_LVL_PERSPECTIVE log_info("%s", __func__);

    // create the poke message
    root = server_msg__delivery__new_message("poke", &message);

    // add sender and text
    cJSON_AddNumberToObject(message, "client_id", (double)sender->client_id);
    cJSON_AddStringToObject(message, "poke_message", poke_message);

    // send to the receiver
    server_msg__delivery__send_json_to_client(receiver, root);
    cJSON_Delete(root);
}

/**
 * @brief sends the typing client's identity and conversation context without message content
 *
 * @param client_t* subject -> the client that is typing
 * @param char* receiver_type -> "channel" or "user", the kind of conversation being written to
 * @param uint64 receiver_id -> channel id for "channel", target client id for "user"
 *
 * @attention the caller must already hold a read lock on clients_global_rwlock_guard
 *
 * @return void
 */
void server_msg__chat__send_typing_indicator(client_t *subject, char *receiver_type, uint64 receiver_id)
{
    boole is_direct_message = FALSE;
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;

    // write the debug log
    DBG_SERVER_MESSAGE_HIGH_LVL_PERSPECTIVE log_info("%s", __func__);

    // check the receiver type
    is_direct_message = clib__is_string_equal(receiver_type, "user");

    // create typing indicator message
    root = server_msg__delivery__new_message("typing_indicator", &message);

    // add client and receiver
    cJSON_AddNumberToObject(message, "client_id", (double)subject->client_id);
    cJSON_AddStringToObject(message, "receiver_type", receiver_type);
    cJSON_AddNumberToObject(message, "receiver_id", (double)receiver_id);

    // share channel typing notices
    if (is_direct_message == FALSE)
    {
        server_msg__delivery__send_json_to_channel(root, receiver_id, subject);
    }
    else if (base__is_client_valid_and_not_music_bot(receiver_id) && &g_clients_array[receiver_id] != subject)
    {
        server_msg__delivery__send_json_to_client(&g_clients_array[receiver_id], root);
    }

    // free the message
    cJSON_Delete(root);
}

/**
 * @brief reports whether the server stored a specific offline message
 *
 * @param client_t* sender -> borrowed client awaiting the result
 * @param uint64 local_message_id -> message number assigned by the sender
 * @param cstring result -> borrowed status name
 *
 * @attention the caller holds the clients lock
 *
 * @return void
 */
void server_msg__chat__send_offline_message_result(client_t *sender, uint64 local_message_id, cstring result)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;

    // match the pending message
    root = server_msg__delivery__new_message("offline_chat_message_result", &message);
    if (message != NULL_POINTER && cJSON_AddNumberToObject(message, "local_message_id", (double)local_message_id) && cJSON_AddStringToObject(message, "result", result))
    {
        DBG_SERVER_MESSAGE log_info("Offline message status %s", result);
        server_msg__delivery__send_json_to_client(sender, root);
    }
    cJSON_Delete(root);
}

/**
 * @brief removes offline messages in order once the outgoing queue accepts each copy
 *
 * @param client_t* receiver -> the freshly authenticated client
 *
 * @attention hold the clients lock before this function takes the offline messages mutex
 *
 * @return void
 */
void server_msg__chat__send_queued_offline_messages_to_single_client(client_t *receiver)
{
    offline_chat_message_t *entry = NULL_POINTER;
    char recipient_identity_hash[BASE64_ENCODE_OUT_SIZE(32)] = { 0 };
    uint64 i = 0;
    uint64 queued_count = 0;
    uint64 lowest_sequence_number = 0;
    int64 next_slot = 0;

    // check queue and receiver
    if (g_offline_messages == NULL_POINTER || receiver == NULL_POINTER || receiver->public_key[0] == 0)
    {
        return;
    }

    // hash the public key
    util__hash_password_to_base64(receiver->public_key, recipient_identity_hash, sizeof(recipient_identity_hash));

    // deliver the oldest queued message for this identity first
    while (TRUE)
    {
        // reset the found slot
        next_slot = -1;
        lowest_sequence_number = 0;

        // lock the message queue
        pthread_mutex_lock(&g_offline_messages_mutex);

        // find the oldest message
        for (i = 0; i < MAX_OFFLINE_MESSAGES; i++)
        {
            // skip unused slots
            if (g_offline_messages[i].is_used == FALSE)
            {
                continue;
            }

            // skip other receivers
            if (clib__is_string_equal(&g_offline_messages[i].recipient_identity_hash[0], recipient_identity_hash) == FALSE)
            {
                continue;
            }

            // keep the lowest number
            if (next_slot == -1 || g_offline_messages[i].sequence_number < lowest_sequence_number)
            {
                next_slot = (int64)i;
                lowest_sequence_number = g_offline_messages[i].sequence_number;
            }
        }

        // nothing left to send
        if (next_slot == -1)
        {
            pthread_mutex_unlock(&g_offline_messages_mutex);
            break;
        }

        // retain unsent messages
        entry = &g_offline_messages[next_slot];
        if (!_server_msg_chat_internal__queue_offline_message(receiver, entry))
        {
            pthread_mutex_unlock(&g_offline_messages_mutex);
            DBG_SERVER_MESSAGE log_info("Offline delivery postponed");
            break;
        }

        // release the stored copy
        memorymanager__free((nuint)entry->base64_encrypted_message);
        clib__null_memory(entry, sizeof(*entry));
        pthread_mutex_unlock(&g_offline_messages_mutex);

        // count the sent message
        queued_count++;
    }

    // write the debug log
    if (queued_count > 0)
    {
        DBG_SERVER_MESSAGE log_info("%s %llu %s", "queued", queued_count, "offline message(s) on connect \n");
    }
}

/**
 * @brief queues an encrypted URL preview reply for the client that requested it
 *
 * @param client_t* client -> receiving client
 * @param const char* request_id -> id used to match the reply to its request
 * @param const char* url -> requested website URL
 * @param const cJSON* result -> preview to copy, or NULL_POINTER when unavailable or disabled
 *
 * @attention the caller holds the clients lock and keeps ownership of result
 *
 * @return void
 */
void server_msg__chat__send_url_resolved_to_single_client(client_t *client, const char *request_id, const char *url, const cJSON *result)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;

    root = cJSON_CreateObject();
    message = result != NULL_POINTER ? cJSON_Duplicate(result, TRUE) : cJSON_CreateObject();

    // add message to root
    if (!util__json_add_owned_object(root, "message", message))
    {
        cJSON_Delete(root);
        return;
    }

    // add type and id
    cJSON_AddStringToObject(message, "type", "url_resolved");
    cJSON_AddStringToObject(message, "request_id", request_id);

    // add status without preview
    if (result == NULL_POINTER)
    {
        cJSON_AddStringToObject(message, "url", url);
        cJSON_AddStringToObject(message, "status", g_server_settings.is_link_preview_allowed ? "unavailable" : "disabled");
    }

    // send to the client
    server_msg__delivery__send_json_to_client(client, root);
    cJSON_Delete(root);
}

/**
 * @brief queues a complete copy of one stored message for its recipient
 *
 * @param client_t* receiver -> borrowed client signing in
 * @param offline_chat_message_t* entry -> borrowed inbox entry kept on failure
 *
 * @attention the caller holds the clients lock and the offline messages mutex
 *
 * @return boole -> TRUE when the outgoing queue owns a copy
 */
static boole _server_msg_chat_internal__queue_offline_message(client_t *receiver, offline_chat_message_t *entry)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;
    char *plaintext = NULL_POINTER;
    boole queued = FALSE;

    // require every field
    root = server_msg__delivery__new_message("offline_chat_message", &message);
    if (root != NULL_POINTER && message != NULL_POINTER && cJSON_IsString(cJSON_GetObjectItemCaseSensitive(message, "type")) && cJSON_AddStringToObject(message, "value", entry->base64_encrypted_message) && cJSON_AddStringToObject(message, "sender_identity_hash", entry->sender_identity_hash) && cJSON_AddStringToObject(message, "sender_name", entry->sender_name) && cJSON_AddNumberToObject(message, "queued_unix_seconds", (double)entry->queued_unix_seconds) && cJSON_AddNumberToObject(message, "sequence_number", (double)entry->sequence_number))
    {
        plaintext = cJSON_PrintUnformatted(root);
    }
    cJSON_Delete(root);

    // queue the copy
    if (plaintext != NULL_POINTER)
    {
        queued = server_msg__delivery__queue_text_to_client(receiver, plaintext);
        cJSON_free(plaintext);
    }
    return queued;
}
