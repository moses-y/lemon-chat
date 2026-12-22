// this file checks uploaded file pieces, completed uploads and attachment receive preferences

#include "client_msg.h"
#include "../../core/attachments.h"
#include "../../core/permissions.h"
#include "../server/server_msg.h"
#include "../../core/musicbot.h"
#include "../../base.h"
#include "../../memory_manager.h"
#include "../../clib/clib.h"
#include "../../util.h"
#include "../../../third-party/rxi-log/log.h"

// local structs
typedef enum
{
    ATTACHMENT_INTENT_INVALID,
    ATTACHMENT_INTENT_MUSIC,
    ATTACHMENT_INTENT_DIRECT_PICTURE,
    ATTACHMENT_INTENT_CHANNEL_PICTURE,
    ATTACHMENT_INTENT_DIRECT_FILE,
    ATTACHMENT_INTENT_CHANNEL_FILE
} attachment_intent_t;

typedef struct
{
    attachment_intent_t intent;
    cstring intent_name;
    cstring song_name;
    char *file_header;
    uint64 receiver_id;
    uint64 local_message_id;
} attachment_completion_t;

// static function declarations
static attachment_intent_t _client_msg_attachments_internal__read_intent(cstring intent);
static char *_client_msg_attachments_internal__policy_error(attachment_intent_t intent, uint64 length);
static uint64 _client_msg_attachments_internal__upload_time_ms(void);
static boole _client_msg_attachments_internal__read_completion(cJSON *json_root, attachment_completion_t *completion);

/**
 * @brief remembers which new attachments this client does not want to receive
 *
 * @param cJSON* json_root -> request with all four boolean receive preferences
 * @param uint64 sender_client_id -> client changing its own preferences
 * @param ws_cli_conn_t* socket -> connection that sent the request
 *
 * @return void
 */
void client_msg__attachments__process_attachment_receive_preferences(cJSON *json_root, uint64 sender_client_id, ws_cli_conn_t *socket)
{
    cJSON *message = NULL_POINTER;
    cJSON *direct_pictures = NULL_POINTER;
    cJSON *direct_files = NULL_POINTER;
    cJSON *channel_pictures = NULL_POINTER;
    cJSON *channel_files = NULL_POINTER;
    client_t *client = NULL_POINTER;

    message = cJSON_GetObjectItemCaseSensitive(json_root, "message");
    direct_pictures = cJSON_GetObjectItemCaseSensitive(message, "block_direct_chat_pictures");
    direct_files = cJSON_GetObjectItemCaseSensitive(message, "block_direct_chat_files");
    channel_pictures = cJSON_GetObjectItemCaseSensitive(message, "block_channel_chat_pictures");
    channel_files = cJSON_GetObjectItemCaseSensitive(message, "block_channel_chat_files");

    // check the four flags
    if (!cJSON_IsBool(direct_pictures) || !cJSON_IsBool(direct_files) || !cJSON_IsBool(channel_pictures) || !cJSON_IsBool(channel_files) || sender_client_id >= g_server_settings.max_client_count)
    {
        return;
    }

    // lock the clients
    clib__write_lock(&g_clients_global_rwlock_guard);
    client = &g_clients_array[sender_client_id];

    // store the four flags
    if ((base__is_current_client_request(sender_client_id)) != FALSE && (client->is_existing) != FALSE && (client->is_authenticated) != FALSE && client->p_ws_connection == socket)
    {
        client->block_direct_chat_pictures = cJSON_IsTrue(direct_pictures);
        client->block_direct_chat_files = cJSON_IsTrue(direct_files);
        client->block_channel_chat_pictures = cJSON_IsTrue(channel_pictures);
        DBG_FILE_UPLOAD log_info("Attachment preferences updated");
        client->block_channel_chat_files = cJSON_IsTrue(channel_files);
    }
    clib__unlock(&g_clients_global_rwlock_guard);
}

// keepalive traffic does not extend an upload deadline
/**
 * @brief discards an upload after its progress or total duration deadline
 *
 * @param client_t* client -> client whose upload may be released
 * @param uint64 now_ms -> current monotonic milliseconds, or zero to discard immediately
 *
 * @attention the caller holds the clients write lock
 *
 * @return void
 */
void client_msg__attachments__expire_upload(client_t *client, uint64 now_ms)
{
    if (client->file_upload_extension.file_upload_buffer != NULL_POINTER && (now_ms == 0 || now_ms - client->file_upload_extension.last_progress_ms >= 30000 || now_ms - client->file_upload_extension.started_ms >= 300000))
    {
        DBG_FILE_UPLOAD log_info("Pending upload discarded");
        file_transfer__discard_upload(client);
    }
}

/**
 * @brief validates and stores one upload chunk
 *
 * @param cJSON* json_root -> parsed client request
 * @param uint64 sender_client_id -> client sending the chunk
 *
 * @return void
 */
void client_msg__attachments__process_file_send_request(cJSON *json_root, uint64 sender_client_id)
{
    cJSON *message = NULL_POINTER;
    cJSON *new_file = NULL_POINTER;
    cJSON *extra = NULL_POINTER;
    cJSON *destination = NULL_POINTER;
    uint64 channel_id = UINT64_MAX;
    uint64 local_message_id = 0;
    cstring data = NULL_POINTER;
    cstring intent_name = NULL_POINTER;
    char *policy_error = NULL_POINTER;
    client_t *sender = NULL_POINTER;
    attachment_intent_t intent = ATTACHMENT_INTENT_INVALID;
    uint64 total_length = 0;
    uint64 maximum_chunk_length = 0;
    int64 data_length = 0;

    message = cJSON_GetObjectItemCaseSensitive(json_root, "message");
    new_file = cJSON_GetObjectItemCaseSensitive(message, "is_new_file");
    data = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(message, "data_part_base64"));

    // validate the chunk fields and upload length
    if (cJSON_IsObject(message) == FALSE || cJSON_IsBool(new_file) == FALSE || data == NULL_POINTER || util__json_read_uint64(cJSON_GetObjectItemCaseSensitive(message, "total_bytes_length"), 9007199254740991ULL, &total_length) == FALSE || total_length == 0)
    {
        return;
    }

    // keep the sender and upload buffer stable while accepting this chunk
    clib__write_lock(&g_clients_global_rwlock_guard);

    // check the sender connection
    if (sender_client_id >= g_server_settings.max_client_count || base__is_current_client_request(sender_client_id) == FALSE)
    {
        goto end;
    }

    // discard an expired upload
    sender = &g_clients_array[sender_client_id];
    client_msg__attachments__expire_upload(sender, _client_msg_attachments_internal__upload_time_ms());

    // check the sender state
    if (sender->is_authenticated == FALSE || sender->is_existing == FALSE || sender->is_idle == TRUE)
    {
        goto end;
    }

    // ignore cancelled chunks
    if (!cJSON_IsTrue(new_file) && sender->file_upload_extension.file_upload_buffer == NULL_POINTER)
    {
        goto end;
    }

    // use the saved type for later chunks
    intent_name = cJSON_IsTrue(new_file) ? cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(message, "file_send_intent")) : sender->file_upload_extension.intent;
    intent = _client_msg_attachments_internal__read_intent(intent_name);

    // check the upload policy
    policy_error = _client_msg_attachments_internal__policy_error(intent, total_length);
    if (policy_error != NULL_POINTER)
    {
        server_msg__attachments__send_file_send_error_to_single_client(sender, policy_error, 0);
        file_transfer__discard_upload(sender);
        goto end;
    }

    // check the sender has permission for this kind of upload
    if (permissions__can_upload(sender, intent_name) == FALSE)
    {
        server_msg__administration__send_permission_denied_to_single_client(sender, permissions__name(permissions__upload_permission(intent_name)));
        server_msg__attachments__send_file_send_error_to_single_client(sender, "insufficient_permissions", 0);
        file_transfer__discard_upload(sender);
        goto end;
    }

    // limit each chunk before scanning or copying its contents
    maximum_chunk_length = file_transfer__get_max_file_upload_length() / 400 + 1;
    if (maximum_chunk_length < 16384)
    {
        maximum_chunk_length = 16384;
    }

    // check the chunk length
    data_length = clib__utf8_string_length_check_max_length(data, maximum_chunk_length);
    if (data_length <= 0 || (uint64)data_length > total_length)
    {
        file_transfer__discard_upload(sender);
        goto end;
    }

    // for a new upload, replace the old buffer after checking the RAM budget
    if (cJSON_IsTrue(new_file))
    {
        // bind the original channel
        if (intent == ATTACHMENT_INTENT_CHANNEL_PICTURE || intent == ATTACHMENT_INTENT_CHANNEL_FILE)
        {
            extra = cJSON_GetObjectItemCaseSensitive(message, "file_send_intent_extra_data");
            destination = cJSON_GetObjectItemCaseSensitive(extra, "receiver_id");
            util__json_read_uint64(cJSON_GetObjectItemCaseSensitive(extra, "local_message_id"), 9007199254740991ULL, &local_message_id);

            // older clients specify the destination only at completion
            channel_id = sender->channel_id;
            if (channel_id >= g_server_settings.max_channel_count || (destination != NULL_POINTER && (!util__json_read_uint64(destination, g_server_settings.max_channel_count - 1, &channel_id) || channel_id != sender->channel_id)))
            {
                server_msg__attachments__send_file_send_error_to_single_client(sender, "channel_changed", local_message_id);
                file_transfer__discard_upload(sender);
                goto end;
            }
        }

        // check the RAM limit
        if (base__is_server_ram_budget_reached() != FALSE)
        {
            server_msg__attachments__send_file_send_error_to_single_client(sender, "server_ram_budget_reached", 0);
            goto end;
        }

        // allocate the new buffer
        file_transfer__discard_upload(sender);
        sender->file_upload_extension.file_upload_buffer = (uint8 *)memorymanager__allocate(total_length + 1, MEMALLOC_FILE_UPLOAD_BY_PARTS);
        if (sender->file_upload_extension.file_upload_buffer == NULL_POINTER)
        {
            server_msg__attachments__send_file_send_error_to_single_client(sender, "server_busy", 0);
            goto end;
        }

        // store the upload details
        clib__string_copy(sender->file_upload_extension.intent, sizeof(sender->file_upload_extension.intent), intent_name);
        sender->file_upload_extension.channel_id = channel_id;
        sender->file_upload_extension.local_message_id = local_message_id;
        sender->file_upload_extension.expected_file_length = total_length;
        sender->file_upload_extension.started_ms = _client_msg_attachments_internal__upload_time_ms();
    }
    else if (sender->file_upload_extension.file_upload_buffer == NULL_POINTER || sender->file_upload_extension.expected_file_length != total_length)
    {
        file_transfer__discard_upload(sender);
        goto end;
    }

    // check the remaining space by subtraction to avoid an overflowing sum
    if (sender->file_upload_extension.buffer_cursor > total_length || (uint64)data_length > total_length - sender->file_upload_extension.buffer_cursor)
    {
        file_transfer__discard_upload(sender);
        goto end;
    }

    // append the chunk and refresh the upload progress time
    clib__copy_memory(data, sender->file_upload_extension.file_upload_buffer + sender->file_upload_extension.buffer_cursor, data_length, data_length);
    sender->file_upload_extension.buffer_cursor += (uint64)data_length;
    sender->file_upload_extension.last_progress_ms = _client_msg_attachments_internal__upload_time_ms();

    // acknowledge completion only after all declared bytes have arrived
    if (sender->file_upload_extension.buffer_cursor == total_length)
    {
        DBG_FILE_UPLOAD log_info("All upload bytes received");
        server_msg__attachments__send_file_send_completed_status_to_single_client(sender);
    }

end:
    // unlock the clients
    clib__unlock(&g_clients_global_rwlock_guard);
}

/**
 * @brief routes a completed upload only after validating metadata and rechecking current policy
 *
 * @param cJSON* json_root -> parsed completion request
 * @param uint64 sender_client_id -> client completing the upload
 *
 * @return void
 */
void client_msg__attachments__process_file_send_completed_request(cJSON *json_root, uint64 sender_client_id)
{
    attachment_completion_t completion = { 0 };
    client_t *sender = NULL_POINTER;
    client_t *music_bot = NULL_POINTER;
    musicbot_add_song_arg_struct_t *arguments = NULL_POINTER;
    char *policy_error = NULL_POINTER;
    char *base64_data = NULL_POINTER;
    cstring refusal = NULL_POINTER;
    permission_power_t channel_power = PERMISSION_CHANNEL_PICTURE_POWER;

    // lock the clients
    clib__write_lock(&g_clients_global_rwlock_guard);

    // check the sender connection
    if (sender_client_id >= g_server_settings.max_client_count || base__is_current_client_request(sender_client_id) == FALSE)
    {
        goto end;
    }

    // discard an expired upload
    sender = &g_clients_array[sender_client_id];
    client_msg__attachments__expire_upload(sender, _client_msg_attachments_internal__upload_time_ms());

    // check the sender state
    if (sender->is_authenticated == FALSE || sender->is_existing == FALSE || sender->is_idle == TRUE)
    {
        goto end;
    }

    // read the completion fields
    if (_client_msg_attachments_internal__read_completion(json_root, &completion) == FALSE)
    {
        goto end;
    }

    // check upload is complete
    if (sender->file_upload_extension.file_upload_buffer == NULL_POINTER || sender->file_upload_extension.expected_file_length == 0 || sender->file_upload_extension.buffer_cursor != sender->file_upload_extension.expected_file_length)
    {
        goto end;
    }

    // check the upload policy
    policy_error = _client_msg_attachments_internal__policy_error(completion.intent, sender->file_upload_extension.expected_file_length);
    if (policy_error != NULL_POINTER)
    {
        server_msg__attachments__send_file_send_error_to_single_client(sender, policy_error, completion.local_message_id);
        goto discard;
    }

    // check the upload permission
    if (clib__strcmp(sender->file_upload_extension.intent, completion.intent_name) != 0 || permissions__can_upload(sender, completion.intent_name) == FALSE)
    {
        server_msg__administration__send_permission_denied_to_single_client(sender, permissions__name(permissions__upload_permission(completion.intent_name)));
        server_msg__attachments__send_file_send_error_to_single_client(sender, "insufficient_permissions", completion.local_message_id);
        goto discard;
    }

    // the completion request supplies the receiver to check
    if ((completion.intent == ATTACHMENT_INTENT_DIRECT_PICTURE || completion.intent == ATTACHMENT_INTENT_DIRECT_FILE) && completion.receiver_id < g_server_settings.max_client_count)
    {
        refusal = permissions__contact_refusal(sender, &g_clients_array[completion.receiver_id], completion.intent == ATTACHMENT_INTENT_DIRECT_PICTURE ? PERMISSION_SEND_DIRECT_PICTURES : PERMISSION_SEND_DIRECT_FILES);
        if (refusal != NULL_POINTER)
        {
            server_msg__administration__send_permission_denied_to_single_client(sender, refusal);
            server_msg__attachments__send_file_send_error_to_single_client(sender, "insufficient_permissions", completion.local_message_id);
            goto discard;
        }
    }

    DBG_FILE_UPLOAD log_info("Routing completed upload");

    // route the encoded upload
    base64_data = (char *)sender->file_upload_extension.file_upload_buffer;
    if (completion.intent == ATTACHMENT_INTENT_MUSIC)
    {
        // check the music bot
        music_bot = &g_clients_array[completion.receiver_id];
        if (music_bot->is_existing == FALSE || music_bot->is_music_bot == FALSE)
        {
            goto discard;
        }

        // allocate the song arguments
        arguments = (musicbot_add_song_arg_struct_t *)memorymanager__allocate(sizeof(musicbot_add_song_arg_struct_t), MEMALLOC_MUSICBOT_SONG);
        if (arguments == NULL_POINTER)
        {
            goto discard;
        }

        // fill the song arguments
        arguments->music_bot = music_bot;
        arguments->mp3_data_buffer_length = sender->file_upload_extension.expected_file_length;
        arguments->mp3_data_buffer = sender->file_upload_extension.file_upload_buffer;
        sender->file_upload_extension.file_upload_buffer = NULL_POINTER;
        arguments->sender_client_id = sender_client_id;
        clib__memcpy(arguments->sender_identity, sender->public_key, sizeof(arguments->sender_identity));
        clib__string_copy(arguments->song_name, sizeof(arguments->song_name), completion.song_name);

        // start the song decoding
        file_transfer__add_uploaded_song(arguments);
    }
    else if (completion.intent == ATTACHMENT_INTENT_DIRECT_PICTURE)
    {
        file_transfer__process_direct_chat_picture(sender_client_id, completion.receiver_id, completion.local_message_id, base64_data);
    }
    else if (completion.intent == ATTACHMENT_INTENT_DIRECT_FILE)
    {
        file_transfer__process_direct_chat_file(sender_client_id, completion.receiver_id, completion.local_message_id, base64_data, completion.file_header);
    }
    else
    {
        // recheck the destination
        if (completion.receiver_id != sender->file_upload_extension.channel_id || completion.receiver_id != sender->channel_id)
        {
            server_msg__attachments__send_file_send_error_to_single_client(sender, "channel_changed", completion.local_message_id);
            goto discard;
        }

        // choose the required power
        channel_power = completion.intent == ATTACHMENT_INTENT_CHANNEL_PICTURE ? PERMISSION_CHANNEL_PICTURE_POWER : PERMISSION_CHANNEL_FILE_POWER;

        // lock the channels
        clib__read_lock(&g_channels_global_rwlock_guard);

        // check the channel power
        if (completion.receiver_id < g_server_settings.max_channel_count && g_channel_array[completion.receiver_id].is_existing && permissions__can_use_channel(sender, &g_channel_array[completion.receiver_id], channel_power))
        {
            if (completion.intent == ATTACHMENT_INTENT_CHANNEL_PICTURE)
            {
                file_transfer__process_channel_chat_picture(sender_client_id, completion.local_message_id, base64_data);
            }
            else
            {
                file_transfer__process_channel_chat_file(sender_client_id, completion.local_message_id, base64_data, completion.file_header);
            }
        }
        else
        {
            server_msg__administration__send_permission_denied_to_single_client(sender, permissions__power_name(channel_power));
            server_msg__attachments__send_file_send_error_to_single_client(sender, "insufficient_permissions", completion.local_message_id);
        }
        clib__unlock(&g_channels_global_rwlock_guard);
    }

discard:
    // discard the upload
    file_transfer__discard_upload(sender);
end:
    // unlock the clients
    clib__unlock(&g_clients_global_rwlock_guard);
}

/**
 * @brief recognizes every supported upload intent independently of server policy
 *
 * @param cstring intent -> upload type name
 *
 * @return attachment_intent_t -> matching type, or ATTACHMENT_INTENT_INVALID
 */
static attachment_intent_t _client_msg_attachments_internal__read_intent(cstring intent)
{
    // refuse a missing intent
    if (intent == NULL_POINTER)
    {
        return ATTACHMENT_INTENT_INVALID;
    }

    // compare the intent names
    if (clib__strcmp(intent, "musicbot_file") == 0)
    {
        return ATTACHMENT_INTENT_MUSIC;
    }
    if (clib__strcmp(intent, "direct_chat_picture_file") == 0)
    {
        return ATTACHMENT_INTENT_DIRECT_PICTURE;
    }
    if (clib__strcmp(intent, "channel_chat_picture_file") == 0)
    {
        return ATTACHMENT_INTENT_CHANNEL_PICTURE;
    }
    if (clib__strcmp(intent, "direct_chat_file") == 0)
    {
        return ATTACHMENT_INTENT_DIRECT_FILE;
    }
    if (clib__strcmp(intent, "channel_chat_file") == 0)
    {
        return ATTACHMENT_INTENT_CHANNEL_FILE;
    }
    return ATTACHMENT_INTENT_INVALID;
}

/**
 * @brief returns the current reason for refusing an upload
 *
 * @param attachment_intent_t intent -> upload type to check
 * @param uint64 length -> declared upload length in bytes
 *
 * @attention the caller holds the clients lock
 *
 * @return char* -> static error name, or NULL_POINTER if the upload is allowed
 */
static char *_client_msg_attachments_internal__policy_error(attachment_intent_t intent, uint64 length)
{
    uint64 maximum_length = MAX_CLIENT_FILE_UPLOAD_LENGTH;

    // refuse an invalid intent
    if (intent == ATTACHMENT_INTENT_INVALID)
    {
        return "invalid_upload_intent";
    }

    // check private messages setting
    if ((intent == ATTACHMENT_INTENT_DIRECT_PICTURE || intent == ATTACHMENT_INTENT_DIRECT_FILE) && g_server_settings.is_private_messaging_allowed == FALSE)
    {
        return "private_messages_disabled";
    }

    // check setting, choose limit
    if (intent == ATTACHMENT_INTENT_DIRECT_PICTURE || intent == ATTACHMENT_INTENT_CHANNEL_PICTURE)
    {
        if (!file_transfer__is_picture_allowed(intent == ATTACHMENT_INTENT_DIRECT_PICTURE))
        {
            return "chat_pictures_disabled";
        }
        maximum_length = file_transfer__get_max_chat_picture_encrypted_length();
    }
    else if (intent == ATTACHMENT_INTENT_DIRECT_FILE || intent == ATTACHMENT_INTENT_CHANNEL_FILE)
    {
        if (g_server_settings.is_file_upload_allowed == FALSE)
        {
            return "file_uploads_disabled";
        }
        maximum_length = file_transfer__get_max_chat_file_encrypted_length();
    }

    // check the file length
    if (length == 0 || length > maximum_length)
    {
        return "file_too_large";
    }
    return NULL_POINTER;
}

/**
 * @brief reads the monotonic clock for upload deadlines
 *
 * @return uint64 -> milliseconds or zero when the clock cannot be read
 */
static uint64 _client_msg_attachments_internal__upload_time_ms(void)
{
    uint64 now_ms = 0;

    util__get_monotonic_ms(&now_ms);
    return now_ms;
}

/**
 * @brief validates the upload completion fields before delivery
 *
 * @param cJSON* json_root -> parsed completion request
 * @param attachment_completion_t* completion -> validated fields with text borrowed from json_root
 *
 * @attention the caller holds the clients lock and keeps the request alive throughout delivery
 *
 * @return boole -> TRUE if all required fields are valid
 */
static boole _client_msg_attachments_internal__read_completion(cJSON *json_root, attachment_completion_t *completion)
{
    cJSON *message = NULL_POINTER;
    cJSON *extra = NULL_POINTER;
    uint64 receiver_count = 0;
    int64 string_length = 0;

    message = cJSON_GetObjectItemCaseSensitive(json_root, "message");
    extra = cJSON_GetObjectItemCaseSensitive(message, "file_send_intent_extra_data");
    receiver_count = g_server_settings.max_client_count;

    // check both objects
    if (cJSON_IsObject(message) == FALSE || cJSON_IsObject(extra) == FALSE)
    {
        return FALSE;
    }

    // read the intent
    completion->intent_name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(message, "file_send_intent"));
    completion->intent = _client_msg_attachments_internal__read_intent(completion->intent_name);
    if (completion->intent == ATTACHMENT_INTENT_INVALID)
    {
        return FALSE;
    }

    // read the song fields
    if (completion->intent == ATTACHMENT_INTENT_MUSIC)
    {
        completion->song_name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(extra, "song_name"));
        if (completion->song_name == NULL_POINTER || receiver_count == 0 || util__json_read_uint64(cJSON_GetObjectItemCaseSensitive(extra, "musicbot_id"), receiver_count - 1, &completion->receiver_id) == FALSE)
        {
            return FALSE;
        }
        string_length = clib__utf8_string_length_check_max_length(completion->song_name, SONG_NAME_MAX_LENGTH - 1);
        return string_length > 0;
    }

    // choose the receiver count
    if (completion->intent == ATTACHMENT_INTENT_CHANNEL_PICTURE || completion->intent == ATTACHMENT_INTENT_CHANNEL_FILE)
    {
        receiver_count = g_server_settings.max_channel_count;
    }

    // read the two ids
    if (receiver_count == 0 || util__json_read_uint64(cJSON_GetObjectItemCaseSensitive(extra, "receiver_id"), receiver_count - 1, &completion->receiver_id) == FALSE || util__json_read_uint64(cJSON_GetObjectItemCaseSensitive(extra, "local_message_id"), 9007199254740991ULL, &completion->local_message_id) == FALSE)
    {
        return FALSE;
    }

    // read the file header
    if (completion->intent == ATTACHMENT_INTENT_DIRECT_FILE || completion->intent == ATTACHMENT_INTENT_CHANNEL_FILE)
    {
        completion->file_header = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(extra, "file_header"));
        if (completion->file_header == NULL_POINTER)
        {
            return FALSE;
        }
        string_length = clib__utf8_string_length_check_max_length(completion->file_header, FILE_HEADER_MAX_LENGTH);
        if (string_length <= 0)
        {
            return FALSE;
        }
    }
    return TRUE;
}
