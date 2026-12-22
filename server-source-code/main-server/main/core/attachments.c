// this file routes uploaded pictures and files to clients and music bots

#include "channel.h"
#include "attachments.h"
#include "../definitions.h"
#include "../../third-party/dave-g-json/cJSON.h"
#include "../../third-party/rxi-log/log.h"
#include "../../third-party/eteran-cvector/cvector.h"
#include "../base.h"
#include "../msg/server/server_msg.h"
#include "../memory_manager.h"
#include "../clib/clib.h"
#include "../util.h"
#include "musicbot.h"
#include "../../third-party/zhicheng/base64.h"
#include <mbedtls/platform_util.h>

// local structs
typedef struct download_chunk_t
{
    server_msg_shared_text_t *text;
    uint64 waiting;
} download_chunk_t;

typedef struct download_receiver_t
{
    uint64 offset;
    uint64 retry_ms;
    uint64 timeout_ms;
    boole finished;
} download_receiver_t;

typedef struct download_worker_t
{
    data_for_file_send_thread_t *transfer;
    char chunk[16384 + 1];
    download_receiver_t receivers[];
} download_worker_t;

// static function declarations
static boole _file_transfer_internal__owns_upload(uint64 sender_id, char *message_value);
static boole _file_transfer_internal__is_upload_complete(client_t *sender, uint64 limit_bytes);
static boole _file_transfer_internal__can_receive_direct_upload(client_t *receiver);
static boole _file_transfer_internal__admit_download(data_for_file_send_thread_t *arg);
static void _file_transfer_internal__release_download(data_for_file_send_thread_t *arg);
static boole _file_transfer_internal__file_client_is_current(uint64 client_id, const crypto_key_t *authentication_key);
static int64 _file_transfer_internal__queue_file_chunk(data_for_file_send_thread_t *arg, uint64 receiver_id, const crypto_key_t *receiver_key, server_msg_shared_text_t *chunk, server_msg_shared_text_t *completion);
static void _file_transfer_internal__cancel_download(data_for_file_send_thread_t *arg, uint64 index);
static void *_file_transfer_internal__file_download_thread(void *argument);
static boole _file_transfer_internal__start_file_download(data_for_file_send_thread_t *arg);
static void *_file_transfer_internal__add_song_thread(void *argument);

// file globals
// admission is independent of reusable client slots and follows each worker's argument
static pthread_mutex_t g_download_mutex = PTHREAD_MUTEX_INITIALIZER;
static data_for_file_send_thread_t *g_downloads[8];
static uint64 g_song_upload_workers; // protected by the clients write lock

/**
 * @brief releases the current upload and clears its routing and length state
 *
 * @param client_t* client -> client whose upload is discarded
 *
 * @attention the caller holds the clients write lock
 *
 * @return void
 */
void file_transfer__discard_upload(client_t *client)
{
    // free the upload buffer
    if (client->file_upload_extension.file_upload_buffer != NULL_POINTER)
    {
        memorymanager__free((nuint)client->file_upload_extension.file_upload_buffer);
    }

    // clear the upload state
    clib__null_memory(&client->file_upload_extension, sizeof(client->file_upload_extension));
}

/**
 * @brief cancels only the upload bound to the channel being left
 *
 * @param client_t* client -> borrowed client about to change channels
 *
 * @attention the caller holds the clients write lock
 *
 * @return void
 */
void file_transfer__cancel_channel_upload(client_t *client)
{
    client_file_upload_extension_t *upload = NULL_POINTER;

    // keep direct transfers
    upload = &client->file_upload_extension;
    if (upload->file_upload_buffer == NULL_POINTER || upload->channel_id == UINT64_MAX)
    {
        return;
    }

    // cancel before moving
    DBG_FILE_UPLOAD log_info("Channel upload cancelled on departure");
    server_msg__attachments__send_file_send_error_to_single_client(client, "channel_changed", upload->local_message_id);
    file_transfer__discard_upload(client);
}

/**
 * @brief relays an uploaded picture to the sender's channel
 *
 * @param uint64 client_sender_id -> id of the client that sent the picture
 * @param uint64 local_message_id -> the client side message id of the picture
 * @param char* message_value -> upload owned by the sender until detached for delivery
 *
 * @attention the caller holds the clients write lock and channels read lock
 *
 * @return void
 */
void file_transfer__process_channel_chat_picture(uint64 client_sender_id, uint64 local_message_id, char *message_value)
{
    boole is_channel_existing = FALSE;
    uint64 channel_id = 0;
    uint64 server_chat_message_id = 0;
    data_for_file_send_thread_t *arg = NULL_POINTER;
    uint64 upload_size_bytes = 0;

    // check upload ownership
    if (!_file_transfer_internal__owns_upload(client_sender_id, message_value))
    {
        return;
    }

    // check the picture setting
    if (!file_transfer__is_picture_allowed(FALSE))
    {
        server_msg__attachments__send_file_send_error_to_single_client(&g_clients_array[client_sender_id], "chat_pictures_disabled", local_message_id);
        return;
    }

    // check the upload size
    if (!_file_transfer_internal__is_upload_complete(&g_clients_array[client_sender_id], file_transfer__get_max_chat_picture_encrypted_length()))
    {
        server_msg__attachments__send_file_send_error_to_single_client(&g_clients_array[client_sender_id], "file_too_large", local_message_id);
        return;
    }

    // read the sender's channel
    channel_id = g_clients_array[client_sender_id].file_upload_extension.channel_id;

    is_channel_existing = (channel_id < g_server_settings.max_channel_count) && g_channel_array[channel_id].is_existing;

    // send to existing channel
    if (is_channel_existing == TRUE)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "file_transfer__process_channel_chat_picture receiving channel exists: ", channel_id, "\n");

        // reserve the message id
        server_chat_message_id = base__get_chat_message_id();
        base__increment_chat_message_id();
        upload_size_bytes = g_clients_array[client_sender_id].file_upload_extension.expected_file_length;

        // allocate the thread argument
        arg = (data_for_file_send_thread_t *)memorymanager__allocate(sizeof(data_for_file_send_thread_t) + sizeof(uint64) * g_server_settings.max_client_count, MEMALLOC_FILE_DOWNLOAD_BY_PARTS);
        if (arg == NULL_POINTER)
        {
            server_msg__attachments__send_file_send_error_to_single_client(&g_clients_array[client_sender_id], "server_busy", local_message_id);
            return;
        }
        clib__null_memory(arg, sizeof(data_for_file_send_thread_t));

        // give the worker the completed upload instead of copying the whole picture
        arg->buffer = message_value;
        g_clients_array[client_sender_id].file_upload_extension.file_upload_buffer = NULL_POINTER;
        arg->client_sender_id = client_sender_id;
        arg->receiving_clients_count = channel__get_other_clients_in_channel(client_sender_id, channel_id, &arg->receiving_client_ids[0]);
        arg->send_type = FILE_SEND_TYPE_TO_CHANNEL;
        arg->size = upload_size_bytes;
        arg->server_chat_message_id = server_chat_message_id;
        arg->local_chat_message_id = local_message_id;
        clib__string_copy(arg->receive_type, sizeof(arg->receive_type), "channel_chat_picture");

        // start before announcing
        if (_file_transfer_internal__start_file_download(arg))
        {
            server_msg__attachments__send_channel_chat_picture_metadata_to_clients_in_same_channel(&g_clients_array[client_sender_id], channel_id, server_chat_message_id, upload_size_bytes);
        }
    }
    else
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "file_transfer__process_channel_chat_picture receiving channel does not exist: ", channel_id, "\n");
    }
}

/**
 * @brief relays an uploaded picture to one recipient
 *
 * @param uint64 sender_client_id -> id of the client that sent the picture
 * @param uint64 receiver_id -> id of the client that receives the picture
 * @param uint64 local_message_id -> the client side message id of the picture
 * @param char* message_value -> upload owned by the sender until detached for delivery
 *
 * @attention the caller holds the clients write lock
 *
 * @return void
 */
void file_transfer__process_direct_chat_picture(uint64 sender_client_id, uint64 receiver_id, uint64 local_message_id, char *message_value)
{
    uint64 server_chat_message_id = 0;
    data_for_file_send_thread_t *arg = NULL_POINTER;
    uint64 upload_size_bytes = 0;

    // check upload ownership
    if (!_file_transfer_internal__owns_upload(sender_client_id, message_value))
    {
        return;
    }

    // check the picture setting
    if (!file_transfer__is_picture_allowed(TRUE))
    {
        server_msg__attachments__send_file_send_error_to_single_client(&g_clients_array[sender_client_id], "chat_pictures_disabled", local_message_id);
        return;
    }

    // check the upload size
    if (!_file_transfer_internal__is_upload_complete(&g_clients_array[sender_client_id], file_transfer__get_max_chat_picture_encrypted_length()))
    {
        server_msg__attachments__send_file_send_error_to_single_client(&g_clients_array[sender_client_id], "file_too_large", local_message_id);
        return;
    }

    // check the receiver id
    if (receiver_id >= g_server_settings.max_client_count)
    {
        server_msg__attachments__send_file_send_error_to_single_client(&g_clients_array[sender_client_id], "receiver_unavailable", local_message_id);
        return;
    }

    // check the messaging setting
    if (g_server_settings.is_private_messaging_allowed == FALSE)
    {
        server_msg__attachments__send_file_send_error_to_single_client(&g_clients_array[sender_client_id], "private_messages_disabled", local_message_id);
        return;
    }

    DBG_CLIENT_MESSAGE log_info("%s", "receiving a direct picture");

    // refuse a blocked attachment
    if (base__is_attachment_blocked(&g_clients_array[receiver_id], "direct_chat_picture"))
    {
        server_msg__attachments__send_file_send_error_to_single_client(&g_clients_array[sender_client_id], "receiver_blocked_attachment", local_message_id);
        return;
    }

    // send to valid receiver
    if (_file_transfer_internal__can_receive_direct_upload(&g_clients_array[receiver_id]))
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "receiver is_existing: ", receiver_id, "\n");

        // reserve the message id
        server_chat_message_id = base__get_chat_message_id();
        base__increment_chat_message_id();
        upload_size_bytes = g_clients_array[sender_client_id].file_upload_extension.expected_file_length;

        // allocate the thread argument
        arg = (data_for_file_send_thread_t *)memorymanager__allocate(sizeof(data_for_file_send_thread_t), MEMALLOC_FILE_DOWNLOAD_BY_PARTS);
        if (arg == NULL_POINTER)
        {
            server_msg__attachments__send_file_send_error_to_single_client(&g_clients_array[sender_client_id], "server_busy", local_message_id);
            return;
        }
        clib__null_memory(arg, sizeof(data_for_file_send_thread_t));

        // fill the thread argument
        arg->buffer = message_value;
        g_clients_array[sender_client_id].file_upload_extension.file_upload_buffer = NULL_POINTER;
        arg->client_sender_id = sender_client_id;
        arg->client_receiver_id = receiver_id;
        arg->send_type = FILE_SEND_TYPE_TO_CLIENT;
        arg->size = upload_size_bytes;
        arg->server_chat_message_id = server_chat_message_id;
        arg->local_chat_message_id = local_message_id;
        clib__string_copy(arg->receive_type, sizeof(arg->receive_type), "direct_chat_picture");

        // start before announcing
        if (_file_transfer_internal__start_file_download(arg))
        {
            server_msg__attachments__send_chat_picture_metadata_to_single_client(&g_clients_array[receiver_id], &g_clients_array[sender_client_id], server_chat_message_id, upload_size_bytes);
        }
    }
}

/**
 * @brief relays an uploaded file to the sender's channel
 *
 * @param uint64 client_sender_id -> id of the client that sent the file
 * @param uint64 local_message_id -> the local message ID of the file
 * @param char* message_value -> upload owned by the sender until detached for delivery
 * @param char* file_header -> borrowed encrypted header used during this call
 *
 * @attention the caller holds the clients write lock and channels read lock
 *
 * @return void
 */
void file_transfer__process_channel_chat_file(uint64 client_sender_id, uint64 local_message_id, char *message_value, char *file_header)
{
    boole is_channel_existing = FALSE;
    uint64 channel_id = 0;
    uint64 server_chat_message_id = 0;
    data_for_file_send_thread_t *arg = NULL_POINTER;
    uint64 upload_size_bytes = 0;

    // check upload ownership
    if (!_file_transfer_internal__owns_upload(client_sender_id, message_value))
    {
        return;
    }

    // check the upload setting
    if (g_server_settings.is_file_upload_allowed == FALSE)
    {
        server_msg__attachments__send_file_send_error_to_single_client(&g_clients_array[client_sender_id], "file_uploads_disabled", local_message_id);
        return;
    }

    // check the upload size
    if (!_file_transfer_internal__is_upload_complete(&g_clients_array[client_sender_id], file_transfer__get_max_chat_file_encrypted_length()))
    {
        server_msg__attachments__send_file_send_error_to_single_client(&g_clients_array[client_sender_id], "file_too_large", local_message_id);
        return;
    }

    // check the file header
    if (file_header == NULL_POINTER)
    {
        return;
    }

    // find the sender's channel
    channel_id = g_clients_array[client_sender_id].file_upload_extension.channel_id;
    is_channel_existing = (channel_id < g_server_settings.max_channel_count) && g_channel_array[channel_id].is_existing;

    // refuse a missing channel
    if (is_channel_existing == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "file_transfer__process_channel_chat_file receiving channel does not exist: ", channel_id, "\n");
        server_msg__attachments__send_file_send_error_to_single_client(&g_clients_array[client_sender_id], "receiver_unavailable", local_message_id);
        return;
    }

    // read the upload size
    upload_size_bytes = g_clients_array[client_sender_id].file_upload_extension.expected_file_length;

    // reserve the message id
    server_chat_message_id = base__get_chat_message_id();
    base__increment_chat_message_id();

    // allocate the thread argument
    arg = (data_for_file_send_thread_t *)memorymanager__allocate(sizeof(data_for_file_send_thread_t) + sizeof(uint64) * g_server_settings.max_client_count, MEMALLOC_FILE_DOWNLOAD_BY_PARTS);
    if (arg == NULL_POINTER)
    {
        server_msg__attachments__send_file_send_error_to_single_client(&g_clients_array[client_sender_id], "server_busy", local_message_id);
        return;
    }
    clib__null_memory(arg, sizeof(data_for_file_send_thread_t));

    // fill the thread argument
    arg->buffer = message_value;
    g_clients_array[client_sender_id].file_upload_extension.file_upload_buffer = NULL_POINTER;
    arg->client_sender_id = client_sender_id;
    arg->receiving_clients_count = channel__get_other_clients_in_channel(client_sender_id, channel_id, &arg->receiving_client_ids[0]);
    arg->send_type = FILE_SEND_TYPE_TO_CHANNEL;
    arg->size = upload_size_bytes;
    arg->server_chat_message_id = server_chat_message_id;
    arg->local_chat_message_id = local_message_id;
    clib__string_copy(arg->receive_type, sizeof(arg->receive_type), "channel_chat_file");

    // start before announcing
    if (_file_transfer_internal__start_file_download(arg))
    {
        server_msg__attachments__send_channel_chat_file_metadata_to_clients_in_same_channel(&g_clients_array[client_sender_id], channel_id, server_chat_message_id, file_header, upload_size_bytes);
    }
}

/**
 * @brief relays an uploaded file to one recipient
 *
 * @param uint64 sender_client_id -> id of the client that sent the file
 * @param uint64 receiver_id -> id of the client that receives the file
 * @param uint64 local_message_id -> the local message ID of the file
 * @param char* message_value -> upload owned by the sender until detached for delivery
 * @param char* file_header -> borrowed encrypted header used during this call
 *
 * @attention the caller holds the clients write lock
 *
 * @return void
 */
void file_transfer__process_direct_chat_file(uint64 sender_client_id, uint64 receiver_id, uint64 local_message_id, char *message_value, char *file_header)
{
    uint64 server_chat_message_id = 0;
    data_for_file_send_thread_t *arg = NULL_POINTER;
    uint64 upload_size_bytes = 0;

    // check upload ownership
    if (!_file_transfer_internal__owns_upload(sender_client_id, message_value))
    {
        return;
    }

    // check the upload setting
    if (g_server_settings.is_file_upload_allowed == FALSE)
    {
        server_msg__attachments__send_file_send_error_to_single_client(&g_clients_array[sender_client_id], "file_uploads_disabled", local_message_id);
        return;
    }

    // check the upload size
    if (!_file_transfer_internal__is_upload_complete(&g_clients_array[sender_client_id], file_transfer__get_max_chat_file_encrypted_length()))
    {
        server_msg__attachments__send_file_send_error_to_single_client(&g_clients_array[sender_client_id], "file_too_large", local_message_id);
        return;
    }

    // check the file header
    if (file_header == NULL_POINTER)
    {
        return;
    }

    // check the receiver id
    if (receiver_id >= g_server_settings.max_client_count)
    {
        server_msg__attachments__send_file_send_error_to_single_client(&g_clients_array[sender_client_id], "receiver_unavailable", local_message_id);
        return;
    }

    // check the messaging setting
    if (g_server_settings.is_private_messaging_allowed == FALSE)
    {
        server_msg__attachments__send_file_send_error_to_single_client(&g_clients_array[sender_client_id], "private_messages_disabled", local_message_id);
        return;
    }

    // refuse a blocked attachment
    if (base__is_attachment_blocked(&g_clients_array[receiver_id], "direct_chat_file"))
    {
        server_msg__attachments__send_file_send_error_to_single_client(&g_clients_array[sender_client_id], "receiver_blocked_attachment", local_message_id);
        return;
    }

    // check the receiver state
    if (receiver_id == sender_client_id || !_file_transfer_internal__can_receive_direct_upload(&g_clients_array[receiver_id]))
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "file_transfer__process_direct_chat_file receiver unavailable: ", receiver_id, "\n");
        server_msg__attachments__send_file_send_error_to_single_client(&g_clients_array[sender_client_id], "receiver_unavailable", local_message_id);
        return;
    }

    // read the upload size
    upload_size_bytes = g_clients_array[sender_client_id].file_upload_extension.expected_file_length;

    // reserve the message id
    server_chat_message_id = base__get_chat_message_id();
    base__increment_chat_message_id();

    // allocate the thread argument
    arg = (data_for_file_send_thread_t *)memorymanager__allocate(sizeof(data_for_file_send_thread_t), MEMALLOC_FILE_DOWNLOAD_BY_PARTS);
    if (arg == NULL_POINTER)
    {
        server_msg__attachments__send_file_send_error_to_single_client(&g_clients_array[sender_client_id], "server_busy", local_message_id);
        return;
    }
    clib__null_memory(arg, sizeof(data_for_file_send_thread_t));

    // fill the thread argument
    arg->buffer = message_value;
    g_clients_array[sender_client_id].file_upload_extension.file_upload_buffer = NULL_POINTER;
    arg->client_sender_id = sender_client_id;
    arg->client_receiver_id = receiver_id;
    arg->send_type = FILE_SEND_TYPE_TO_CLIENT;
    arg->size = upload_size_bytes;
    arg->server_chat_message_id = server_chat_message_id;
    arg->local_chat_message_id = local_message_id;
    clib__string_copy(arg->receive_type, sizeof(arg->receive_type), "direct_chat_file");

    // start before announcing
    if (_file_transfer_internal__start_file_download(arg))
    {
        server_msg__attachments__send_chat_file_metadata_to_single_client(&g_clients_array[receiver_id], &g_clients_array[sender_client_id], server_chat_message_id, file_header, upload_size_bytes);
    }
}

/**
 * @brief computes the encrypted attachment limit from the raw file size setting
 *
 * @return uint64 -> maximum base64 length including encoding and message overhead
 */
uint64 file_transfer__get_max_chat_file_encrypted_length(void)
{
    return (((uint64)g_server_settings.file_upload_max_size_bytes * 16) / 9) + 16384;
}

/**
 * @brief checks whether this type of chat accepts pictures
 *
 * @param boole direct -> TRUE for a private message
 *
 * @attention the caller holds the clients lock
 *
 * @return boole -> TRUE when the server allows the destination
 */
boole file_transfer__is_picture_allowed(boole direct)
{
    if (!g_server_settings.is_chat_picture_allowed)
    {
        return FALSE;
    }

    return clib__is_string_equal(g_server_settings.chat_picture_scope, "all") || clib__is_string_equal(g_server_settings.chat_picture_scope, direct ? "private" : "channel");
}

/**
 * @brief returns the encrypted size limit for inline pictures
 *
 * @note same expansion as a chat file, without the name/mime header
 *
 * @return uint64 -> length in base64 chars
 */
uint64 file_transfer__get_max_chat_picture_encrypted_length(void)
{
    return (((uint64)g_server_settings.chat_picture_max_size_bytes * 16) / 9) + 16384;
}

/**
 * @brief returns the largest enabled upload limit
 *
 * @return uint64 -> length in base64 chars
 */
uint64 file_transfer__get_max_file_upload_length(void)
{
    uint64 longest = MAX_CLIENT_FILE_UPLOAD_LENGTH;
    uint64 candidate = 0;

    // compare with file limit
    if (g_server_settings.is_file_upload_allowed == TRUE)
    {
        candidate = file_transfer__get_max_chat_file_encrypted_length();

        if (candidate > longest)
        {
            longest = candidate;
        }
    }

    // compare with picture limit
    if (g_server_settings.is_chat_picture_allowed == TRUE)
    {
        candidate = file_transfer__get_max_chat_picture_encrypted_length();

        if (candidate > longest)
        {
            longest = candidate;
        }
    }

    return longest;
}

/**
 * @brief starts a thread to decode an uploaded song and add it to the music bot
 *
 * @param musicbot_add_song_arg_struct_t* arguments -> song and buffer owned by this function
 *
 * @attention the caller holds the clients write lock
 *
 * @return void
 */
void file_transfer__add_uploaded_song(musicbot_add_song_arg_struct_t *arguments)
{
    // check the upload limits
    if (g_song_upload_workers >= 4 || arguments->music_bot->music_bot_client_extension.pending_song_uploads >= 1)
    {
        memorymanager__free((nuint)arguments->mp3_data_buffer);
        memorymanager__free((nuint)arguments);
        return;
    }

    // increase the counters
    g_song_upload_workers++;
    arguments->music_bot->music_bot_client_extension.pending_song_uploads++;

    DBG_FILE_UPLOAD log_info("%s", "starting song decoding");

    // start the decoding thread
    if (util__start_detached_thread(_file_transfer_internal__add_song_thread, arguments) == FALSE)
    {
        memorymanager__free((nuint)arguments->mp3_data_buffer);
        arguments->music_bot->music_bot_client_extension.pending_song_uploads--;
        g_song_upload_workers--;
        memorymanager__free((nuint)arguments);
    }
}

/**
 * @brief checks that the active sender owns this upload
 *
 * @param uint64 sender_id -> client slot to check
 * @param char* message_value -> borrowed upload buffer
 *
 * @attention the caller holds the clients lock
 *
 * @return boole -> TRUE when the sender can continue this upload
 */
static boole _file_transfer_internal__owns_upload(uint64 sender_id, char *message_value)
{
    client_t *sender = NULL_POINTER;

    // check the slot
    if (sender_id >= g_server_settings.max_client_count || message_value == NULL_POINTER)
    {
        return FALSE;
    }

    // match the current upload
    sender = &g_clients_array[sender_id];
    return sender->is_existing && sender->is_authenticated && !sender->is_idle && message_value == (char *)sender->file_upload_extension.file_upload_buffer;
}

/**
 * @brief checks the received length against the declared size and upload limit
 *
 * @param client_t* sender -> borrowed client owning the upload
 * @param uint64 limit_bytes -> maximum encrypted length in bytes
 *
 * @attention the caller holds the clients lock
 *
 * @return boole -> TRUE for a complete upload within the limit
 */
static boole _file_transfer_internal__is_upload_complete(client_t *sender, uint64 limit_bytes)
{
    uint64 expected_bytes = 0;

    expected_bytes = sender->file_upload_extension.expected_file_length;
    return expected_bytes > 0 && expected_bytes <= limit_bytes && sender->file_upload_extension.buffer_cursor == expected_bytes;
}

/**
 * @brief checks whether a client can receive a direct upload
 *
 * @param client_t* receiver -> borrowed recipient slot
 *
 * @attention the caller holds the clients lock
 *
 * @return boole -> TRUE for an authenticated human recipient outside idle mode
 */
static boole _file_transfer_internal__can_receive_direct_upload(client_t *receiver)
{
    return receiver->is_existing && receiver->is_authenticated && !receiver->is_idle && !receiver->is_music_bot;
}

/**
 * @brief reserves one download slot within global and sender limits
 *
 * @param data_for_file_send_thread_t* arg -> transfer whose sender is checked
 *
 * @return boole -> TRUE when the transfer was registered
 */
static boole _file_transfer_internal__admit_download(data_for_file_send_thread_t *arg)
{
    uint64 i = 0;
    int64 available = -1;
    uint64 sender_count = 0;

    // find a free slot
    pthread_mutex_lock(&g_download_mutex);
    for (i = 0; i < 8; i++)
    {
        if (g_downloads[i] == NULL_POINTER)
        {
            available = i;
        }
        else if (g_downloads[i]->client_sender_id == arg->client_sender_id)
        {
            sender_count++;
        }
    }

    // store if limit allows
    if (available >= 0 && sender_count < 2)
    {
        g_downloads[available] = arg;
    }
    else
    {
        available = -1;
    }
    pthread_mutex_unlock(&g_download_mutex);
    return available >= 0;
}

/**
 * @brief releases the slots registered for a completed download
 *
 * @param data_for_file_send_thread_t* arg -> registered transfer to remove
 *
 * @return void
 */
static void _file_transfer_internal__release_download(data_for_file_send_thread_t *arg)
{
    uint64 i = 0;

    // clear the download slot
    pthread_mutex_lock(&g_download_mutex);
    for (i = 0; i < 8; i++)
    {
        if (g_downloads[i] == arg)
        {
            g_downloads[i] = NULL_POINTER;
        }
    }
    pthread_mutex_unlock(&g_download_mutex);
}

/**
 * @brief checks that a file recipient or sender still uses the original connection
 *
 * @param uint64 client_id -> client slot to check
 * @param const crypto_key_t* authentication_key -> key copied when delivery began
 *
 * @attention the caller holds the clients lock
 *
 * @return boole -> TRUE for the original authenticated connection
 */
static boole _file_transfer_internal__file_client_is_current(uint64 client_id, const crypto_key_t *authentication_key)
{
    // check the client slot
    if (client_id >= g_server_settings.max_client_count || base__is_client_valid_and_not_music_bot(client_id) == FALSE)
    {
        return FALSE;
    }

    // check the session keys
    if (g_clients_array[client_id].session_keys.is_ready == FALSE)
    {
        return FALSE;
    }

    // compare the key type
    if (g_clients_array[client_id].session_keys.authentication.type != authentication_key->type)
    {
        return FALSE;
    }

    // compare the key material
    return clib__memcmp(&g_clients_array[client_id].session_keys.authentication.material, &authentication_key->material, sizeof(authentication_key->material)) == 0;
}

/**
 * @brief checks the original connections and tries to queue a prepared file piece
 *
 * @param data_for_file_send_thread_t* arg -> file and original sender connection
 * @param uint64 receiver_id -> receiving client slot
 * @param const crypto_key_t* receiver_key -> recipient's original connection key
 * @param server_msg_shared_text_t* chunk -> borrowed file chunk
 * @param server_msg_shared_text_t* completion -> borrowed notice for the last chunk or NULL_POINTER
 *
 * @return int64 -> 0 queued, 1 retry later, negative on failure
 */
static int64 _file_transfer_internal__queue_file_chunk(data_for_file_send_thread_t *arg, uint64 receiver_id, const crypto_key_t *receiver_key, server_msg_shared_text_t *chunk, server_msg_shared_text_t *completion)
{
    int64 result = -1;

    // check clients and queue
    clib__read_lock(&g_clients_global_rwlock_guard);
    if (_file_transfer_internal__file_client_is_current(arg->client_sender_id, &arg->sender_authentication_key) && _file_transfer_internal__file_client_is_current(receiver_id, receiver_key))
    {
        result = server_msg__delivery__queue_shared_text(&g_clients_array[receiver_id], chunk, TRUE);
        if (result == 0 && completion != NULL_POINTER && server_msg__delivery__queue_shared_text(&g_clients_array[receiver_id], completion, FALSE) != 0)
        {
            result = -2;
        }
    }
    clib__unlock(&g_clients_global_rwlock_guard);
    return result;
}

/**
 * @brief asks the original receiver to discard a partial download
 *
 * @param data_for_file_send_thread_t* arg -> transfer owned by the worker
 * @param uint64 index -> recipient in the original list
 *
 * @return void
 */
static void _file_transfer_internal__cancel_download(data_for_file_send_thread_t *arg, uint64 index)
{
    uint64 id = 0;

    id = arg->send_type == FILE_SEND_TYPE_TO_CHANNEL ? arg->receiving_client_ids[index] : arg->client_receiver_id;
    clib__read_lock(&g_clients_global_rwlock_guard);
    if (_file_transfer_internal__file_client_is_current(id, &arg->receiver_authentication_keys[index]))
    {
        server_msg__attachments__send_receive_cancelled(&g_clients_array[id], arg->server_chat_message_id);
    }
    clib__unlock(&g_clients_global_rwlock_guard);
}

/**
 * @brief forwards an encrypted upload in chunks to its selected client or channel recipients
 *
 * @param void* argument -> owned download worker and transfer
 *
 * @return void* -> NULL_POINTER after releasing the upload buffer and arguments
 */
static void *_file_transfer_internal__file_download_thread(void *argument)
{
    download_worker_t *worker = NULL_POINTER;
    data_for_file_send_thread_t *arg = NULL_POINTER;
    download_receiver_t *receiver = NULL_POINTER;
    uint64 deadline_ms = 0;
    uint64 now_ms = 0;
    uint64 chunk_size = 0;
    uint64 chunk_capacity = 0;
    uint64 chunk_count = 0;
    uint64 chunk_index = 0;
    uint64 receiver_id = 0;
    uint64 receiver_count = 0;
    uint64 pending = 0;
    uint64 i = 0;
    int64 result = 0;
    download_chunk_t *chunks = NULL_POINTER;
    download_chunk_t *chunk = NULL_POINTER;
    server_msg_shared_text_t *completion = NULL_POINTER;
    char *failure = "server_busy";
    boole progressed = FALSE;
    boole completed = FALSE;
    boole last = FALSE;

    // read the transfer
    worker = (download_worker_t *)argument;
    arg = worker->transfer;
    receiver_count = arg->send_type == FILE_SEND_TYPE_TO_CHANNEL ? arg->receiving_clients_count : 1;
    pending = receiver_count;
    if (!util__get_monotonic_ms(&deadline_ms))
    {
        goto file_download_end;
    }
    deadline_ms += 120000;

    // count receivers at each offset
    if (pending > 0)
    {
        chunk_capacity = sizeof(worker->chunk) - 1;
        if (arg->size == 0)
        {
            goto file_download_end;
        }
        chunk_count = 1 + (arg->size - 1) / chunk_capacity;
        if (chunk_count > SIZE_MAX / sizeof(*chunks))
        {
            goto file_download_end;
        }
        chunks = (download_chunk_t *)memorymanager__allocate(chunk_count * sizeof(*chunks), MEMALLOC_FILE_DOWNLOAD_BY_PARTS);
        if (chunks == NULL_POINTER)
        {
            goto file_download_end;
        }
        chunks[0].waiting = pending;
        completion = server_msg__attachments__prepare_file_completion(arg);
        if (completion == NULL_POINTER)
        {
            goto file_download_end;
        }
    }

    // advance each ready receiver
    while (pending > 0)
    {
        if (!util__get_monotonic_ms(&now_ms) || now_ms >= deadline_ms)
        {
            goto file_download_end;
        }

        progressed = FALSE;
        for (i = 0; i < receiver_count; i++)
        {
            receiver = &worker->receivers[i];
            if (receiver->finished || now_ms < receiver->retry_ms)
            {
                continue;
            }

            // share across matching offsets
            chunk_index = receiver->offset / chunk_capacity;
            chunk = &chunks[chunk_index];
            last = chunk_index + 1 == chunk_count;
            chunk_size = last ? arg->size - receiver->offset : chunk_capacity;
            if (chunk->text == NULL_POINTER)
            {
                clib__copy_memory(arg->buffer + receiver->offset, worker->chunk, chunk_size, sizeof(worker->chunk));
                worker->chunk[chunk_size] = '\0';
                chunk->text = server_msg__attachments__prepare_file_chunk(arg->client_sender_id, worker->chunk, arg->server_chat_message_id);
                if (chunk->text == NULL_POINTER)
                {
                    goto file_download_end;
                }
            }

            // queue in order
            receiver_id = arg->send_type == FILE_SEND_TYPE_TO_CHANNEL ? arg->receiving_client_ids[i] : arg->client_receiver_id;
            result = _file_transfer_internal__queue_file_chunk(arg, receiver_id, &arg->receiver_authentication_keys[i], chunk->text, last ? completion : NULL_POINTER);
            if (result == 1)
            {
                // retry only this receiver
                if (receiver->timeout_ms == 0)
                {
                    receiver->timeout_ms = now_ms + 10000;
                }
                if (now_ms < receiver->timeout_ms)
                {
                    receiver->retry_ms = now_ms + 5;
                    continue;
                }
            }

            // only this worker changes waiting
            chunk->waiting--;
            if (chunk->waiting == 0)
            {
                server_msg__delivery__release_shared_text(chunk->text);
                chunk->text = NULL_POINTER;
            }

            if (result == 0)
            {
                progressed = TRUE;
                receiver->offset += chunk_size;
                receiver->timeout_ms = 0;
                receiver->retry_ms = 0;
                if (!last)
                {
                    chunks[chunk_index + 1].waiting++;
                    continue;
                }
            }
            else if (arg->send_type == FILE_SEND_TYPE_TO_CLIENT)
            {
                failure = result == -1 ? "receiver_unavailable" : "server_busy";
                goto file_download_end;
            }
            else
            {
                _file_transfer_internal__cancel_download(arg, i);
            }

            receiver->finished = TRUE;
            pending--;
        }

        // wait only when stalled
        if (!progressed && pending > 0)
        {
            util__sleep_for_milliseconds(5);
        }
    }
    completed = TRUE;

file_download_end:
    if (!completed)
    {
        // discard unfinished transfers
        for (i = 0; i < receiver_count; i++)
        {
            receiver = &worker->receivers[i];
            if (!receiver->finished)
            {
                _file_transfer_internal__cancel_download(arg, i);
            }
        }
    }

    // notify the original sender
    clib__read_lock(&g_clients_global_rwlock_guard);
    if (_file_transfer_internal__file_client_is_current(arg->client_sender_id, &arg->sender_authentication_key))
    {
        if (completed)
        {
            server_msg__attachments__send_image_status_to_single_client(&g_clients_array[arg->client_sender_id], "success");
            server_msg__chat__send_server_chat_message_id_for_local_chat_message_id_to_single_client(&g_clients_array[arg->client_sender_id], arg->server_chat_message_id, arg->local_chat_message_id);
        }
        else
        {
            server_msg__attachments__send_file_send_error_to_single_client(&g_clients_array[arg->client_sender_id], failure, arg->local_chat_message_id);
        }
    }
    clib__unlock(&g_clients_global_rwlock_guard);

    DBG_FILE_UPLOAD log_info("download worker finished with status %s", completed ? "complete" : failure);

    // release remaining producer references
    if (chunks != NULL_POINTER)
    {
        for (i = 0; i < chunk_count; i++)
        {
            server_msg__delivery__release_shared_text(chunks[i].text);
        }
        memorymanager__free((nuint)chunks);
    }
    server_msg__delivery__release_shared_text(completion);

    // free slot and buffers
    _file_transfer_internal__release_download(arg);
    memorymanager__free((nuint)worker);
    mbedtls_platform_zeroize(arg->receiver_authentication_keys, (arg->send_type == FILE_SEND_TYPE_TO_CHANNEL ? arg->receiving_clients_count : 1) * sizeof(crypto_key_t));
    free(arg->receiver_authentication_keys);
    mbedtls_platform_zeroize(&arg->sender_authentication_key, sizeof(crypto_key_t));
    memorymanager__free((nuint)arg->buffer);
    memorymanager__free((nuint)arg);
    return NULL_POINTER;
}

/**
 * @brief starts sending an uploaded file, or reports server_busy if no worker can be started
 *
 * @param data_for_file_send_thread_t* arg -> transfer and buffer consumed on success and failure
 *
 * @attention hold the clients write lock through metadata delivery
 *
 * @return boole -> TRUE when the worker owns the transfer, FALSE after cleanup
 */
static boole _file_transfer_internal__start_file_download(data_for_file_send_thread_t *arg)
{
    uint64 count = 0;
    download_worker_t *worker = NULL_POINTER;
    uint64 i = 0;
    uint64 receiver_id = 0;

    count = arg->send_type == FILE_SEND_TYPE_TO_CHANNEL ? arg->receiving_clients_count : 1;

    // check the download limits
    if (count > (SIZE_MAX - sizeof(*worker)) / sizeof(download_receiver_t) || !_file_transfer_internal__admit_download(arg))
    {
        DBG_FILE_UPLOAD log_info("%s", "download limit reached");
        server_msg__attachments__send_file_send_error_to_single_client(&g_clients_array[arg->client_sender_id], "server_busy", arg->local_chat_message_id);
        memorymanager__free((nuint)arg->buffer);
        memorymanager__free((nuint)arg);
        return FALSE;
    }

    // apply new receiving preferences only to later transfers
    if (arg->send_type == FILE_SEND_TYPE_TO_CHANNEL)
    {
        count = 0;
        for (i = 0; i < arg->receiving_clients_count; i++)
        {
            receiver_id = arg->receiving_client_ids[i];
            if (base__is_attachment_blocked(&g_clients_array[receiver_id], arg->receive_type) == FALSE)
            {
                arg->receiving_client_ids[count++] = receiver_id;
            }
        }
        arg->receiving_clients_count = count;
    }

    // remember the connection keys so a reused slot cannot receive the remaining chunks
    arg->sender_authentication_key = g_clients_array[arg->client_sender_id].session_keys.authentication;
    arg->receiver_authentication_keys = calloc(count > 0 ? count : 1, sizeof(crypto_key_t));
    if (arg->receiver_authentication_keys != NULL_POINTER)
    {
        for (i = 0; i < count; i++)
        {
            receiver_id = arg->send_type == FILE_SEND_TYPE_TO_CHANNEL ? arg->receiving_client_ids[i] : arg->client_receiver_id;
            arg->receiver_authentication_keys[i] = g_clients_array[receiver_id].session_keys.authentication;
        }
    }

    // start the sending thread
    if (arg->receiver_authentication_keys != NULL_POINTER)
    {
        worker = (download_worker_t *)memorymanager__allocate(sizeof(*worker) + count * sizeof(download_receiver_t), MEMALLOC_FILE_DOWNLOAD_BY_PARTS);
        if (worker != NULL_POINTER)
        {
            clib__null_memory(worker, sizeof(*worker) + count * sizeof(download_receiver_t));
            worker->transfer = arg;
        }
    }
    if (worker == NULL_POINTER || !util__start_detached_thread(_file_transfer_internal__file_download_thread, worker))
    {
        DBG_FILE_UPLOAD log_info("%s", "could not start the download worker");
        // report the failure
        _file_transfer_internal__release_download(arg);
        memorymanager__free((nuint)worker);
        server_msg__attachments__send_file_send_error_to_single_client(&g_clients_array[arg->client_sender_id], "server_busy", arg->local_chat_message_id);

        // free keys and buffers
        if (arg->receiver_authentication_keys != NULL_POINTER)
        {
            mbedtls_platform_zeroize(arg->receiver_authentication_keys, count * sizeof(crypto_key_t));
            free(arg->receiver_authentication_keys);
        }
        mbedtls_platform_zeroize(&arg->sender_authentication_key, sizeof(crypto_key_t));
        memorymanager__free((nuint)arg->buffer);
        memorymanager__free((nuint)arg);
        return FALSE;
    }
    DBG_FILE_UPLOAD log_info("download worker started for %llu recipients", count);
    return TRUE;
}

/**
 * @brief decodes an uploaded song outside the clients lock, then adds it to the music bot
 *
 * @param void* argument -> owned musicbot_add_song_arg_struct_t containing the base64 upload
 *
 * @return void* -> NULL_POINTER when the worker finishes
 */
static void *_file_transfer_internal__add_song_thread(void *argument)
{
    musicbot_add_song_arg_struct_t *upload = NULL_POINTER;
    client_t *bot = NULL_POINTER;
    uint64 decoded_length = 0;

    upload = argument;
    bot = upload->music_bot;

    // decode in place because each character is read before it is overwritten
    decoded_length = zchg_base64_decode((char *)upload->mp3_data_buffer, upload->mp3_data_buffer_length, upload->mp3_data_buffer);
    if (decoded_length > 0)
    {
        upload->mp3_data_buffer_length = decoded_length;
        musicbot__add_song(upload);
    }
    else
    {
        memorymanager__free((nuint)upload->mp3_data_buffer);
        memorymanager__free((nuint)upload);
    }

    // decrease the counters
    clib__write_lock(&g_clients_global_rwlock_guard);
    bot->music_bot_client_extension.pending_song_uploads--;
    g_song_upload_workers--;
    clib__unlock(&g_clients_global_rwlock_guard);
    return NULL_POINTER;
}
