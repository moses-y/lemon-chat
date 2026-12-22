// this file sends picture and file information, file chunks and transfer results

#include "server_msg.h"
#include "../../base.h"
#include "../../../third-party/rxi-log/log.h"

/**
 * @brief sends chat picture metadata to all clients in the sender's channel
 *
 * @param client_t* sender -> client that sent the picture
 * @param uint64 channel_id -> channel whose other members receive the picture details
 * @param uint64 server_chat_message_id -> server assigned id of the picture
 * @param uint64 encrypted_size -> encrypted picture length in bytes
 *
 * @attention the caller holds at least the clients read lock
 *
 * @return void
 */
void server_msg__attachments__send_channel_chat_picture_metadata_to_clients_in_same_channel(client_t *sender, uint64 channel_id, uint64 server_chat_message_id, uint64 encrypted_size)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;

    // write the debug log
    DBG_SERVER_MESSAGE_HIGH_LVL_PERSPECTIVE log_info("%s", __func__);

    // create picture metadata message
    root = server_msg__delivery__new_message("channel_chat_picture_metadata", &message);

    // add the three ids
    cJSON_AddNumberToObject(message, "sender_id", (double)sender->client_id);
    cJSON_AddNumberToObject(message, "channel_id", channel_id);
    cJSON_AddNumberToObject(message, "picture_id", server_chat_message_id);

    // the encrypted length the receiver counts its chunks against, for the progress ring
    cJSON_AddNumberToObject(message, "size", (double)encrypted_size);

    // send to other members
    server_msg__delivery__send_json_to_channel_filtered(root, channel_id, sender, "channel_chat_picture");

    // free the message
    cJSON_Delete(root);
}

/**
 * @brief sends a picture to all clients in the same channel
 *
 * @param client_t* sender -> the client that sent it
 * @param uint64 channel_id -> the channel whose members receive it
 * @param uint64 server_chat_message_id -> server assigned id of the picture message
 * @param char* chat_message_value -> self explanatory
 *
 * @attention the caller holds at least the clients read lock
 *
 * @return void
 */
void server_msg__attachments__send_channel_chat_picture_to_clients_in_same_channel(client_t *sender, uint64 channel_id, uint64 server_chat_message_id, char *chat_message_value)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;

    // write the debug log
    DBG_SERVER_MESSAGE_HIGH_LVL_PERSPECTIVE log_info("%s", __func__);

    // create chat picture message
    root = server_msg__delivery__new_message("channel_chat_picture", &message);

    // add picture and sender
    cJSON_AddStringToObject(message, "value", chat_message_value);
    cJSON_AddStringToObject(message, "username", sender->username);
    cJSON_AddNumberToObject(message, "sender_id", (double)sender->client_id);
    cJSON_AddNumberToObject(message, "channel_id", channel_id);
    cJSON_AddNumberToObject(message, "picture_id", server_chat_message_id);

    // send to other members
    server_msg__delivery__send_json_to_channel(root, channel_id, sender);

    // free the message
    cJSON_Delete(root);
}

/**
 * @brief tells the sender whether the server handled the image
 *
 * @param client_t* receiver -> self explanatory
 * @param char* status -> status string that is put into the "value" field of the image_sent_status message
 *
 * @return void
 */
void server_msg__attachments__send_image_status_to_single_client(client_t *receiver, char *status)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;

    // create image status message
    root = server_msg__delivery__new_message("image_sent_status", &message);

    // write the debug log
    DBG_SERVER_MESSAGE_HIGH_LVL_PERSPECTIVE log_info("%s", __func__);

    // add the status text
    cJSON_AddStringToObject(message, "value", status);

    // send to the receiver
    server_msg__delivery__send_json_to_client(receiver, root);
    cJSON_Delete(root);
}

/**
 * @brief send chat picture metadata to a single client
 *
 * @param client_t* receiver -> the client that receives the message
 * @param client_t* sender -> the client that sent it
 * @param uint64 server_chat_message_id -> server assigned id of the picture
 * @param uint64 encrypted_size -> encrypted picture length in bytes
 *
 * @attention the caller holds at least the clients read lock
 *
 * @return void
 */
void server_msg__attachments__send_chat_picture_metadata_to_single_client(client_t *receiver, client_t *sender, uint64 server_chat_message_id, uint64 encrypted_size)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;

    // write the debug log
    DBG_SERVER_MESSAGE_HIGH_LVL_PERSPECTIVE log_info("%s", __func__);

    // create picture metadata message
    root = server_msg__delivery__new_message("direct_chat_picture_metadata", &message);

    // add sender and picture
    cJSON_AddStringToObject(message, "sender_username", sender->username);
    cJSON_AddNumberToObject(message, "sender_id", sender->client_id);
    cJSON_AddNumberToObject(message, "picture_id", server_chat_message_id);

    // the encrypted length the receiver counts its chunks against, for the progress ring
    cJSON_AddNumberToObject(message, "size", (double)encrypted_size);

    // send to the receiver
    server_msg__delivery__send_json_to_client(receiver, root);
    cJSON_Delete(root);
}

/**
 * @brief sends an opaque encrypted file header and encrypted body length to channel members
 *
 * @param client_t* sender -> client that sent the file
 * @param uint64 channel_id -> channel whose other members receive the file details
 * @param uint64 server_chat_message_id -> server assigned id of the file
 * @param char* file_header -> the sender's encrypted header, forwarded as is
 * @param uint64 encrypted_size -> length of the encrypted body that follows in chunks
 *
 * @attention the caller holds at least the clients read lock
 *
 * @return void
 */
void server_msg__attachments__send_channel_chat_file_metadata_to_clients_in_same_channel(client_t *sender, uint64 channel_id, uint64 server_chat_message_id, char *file_header, uint64 encrypted_size)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;

    // write the debug log
    DBG_SERVER_MESSAGE_HIGH_LVL_PERSPECTIVE log_info("%s", __func__);

    // create file metadata message
    root = server_msg__delivery__new_message("channel_chat_file_metadata", &message);

    // add ids, header, size
    cJSON_AddNumberToObject(message, "sender_id", (double)sender->client_id);
    cJSON_AddNumberToObject(message, "channel_id", channel_id);
    cJSON_AddNumberToObject(message, "file_id", server_chat_message_id);
    cJSON_AddStringToObject(message, "file_header", file_header);
    cJSON_AddNumberToObject(message, "encrypted_size", (double)encrypted_size);

    // send to other members
    server_msg__delivery__send_json_to_channel_filtered(root, channel_id, sender, "channel_chat_file");

    // free the message
    cJSON_Delete(root);
}

/**
 * @brief sends the encrypted file header and body length to the direct recipient
 *
 * @param client_t* receiver -> the client that receives the message
 * @param client_t* sender -> the client that sent it
 * @param uint64 server_chat_message_id -> server assigned id of the file
 * @param char* file_header -> the sender's encrypted header, forwarded as is
 * @param uint64 encrypted_size -> length of the encrypted body that follows in chunks
 *
 * @attention the caller holds at least the clients read lock
 *
 * @return void
 */
void server_msg__attachments__send_chat_file_metadata_to_single_client(client_t *receiver, client_t *sender, uint64 server_chat_message_id, char *file_header, uint64 encrypted_size)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;

    // write the debug log
    DBG_SERVER_MESSAGE_HIGH_LVL_PERSPECTIVE log_info("%s", __func__);

    // create file metadata message
    root = server_msg__delivery__new_message("direct_chat_file_metadata", &message);

    // add sender, header, size
    cJSON_AddStringToObject(message, "sender_username", sender->username);
    cJSON_AddNumberToObject(message, "sender_id", sender->client_id);
    cJSON_AddNumberToObject(message, "file_id", server_chat_message_id);
    cJSON_AddStringToObject(message, "file_header", file_header);
    cJSON_AddNumberToObject(message, "encrypted_size", (double)encrypted_size);

    // send to the receiver
    server_msg__delivery__send_json_to_client(receiver, root);
    cJSON_Delete(root);
}

/**
 * @brief returns the file refusal reason and local message identifier to its sender
 *
 * @param client_t* receiver -> the sender
 * @param char* reason -> one of the reason strings above
 * @param uint64 local_message_id -> the sender's own id of the refused message, so it can mark that card
 *
 * @attention the caller holds the clients lock
 *
 * @return void
 */
void server_msg__attachments__send_file_send_error_to_single_client(client_t *receiver, char *reason, uint64 local_message_id)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;

    // write the debug log
    DBG_SERVER_MESSAGE_HIGH_LVL_PERSPECTIVE log_info("%s %s %s", "server_msg__attachments__send_file_send_error_to_single_client", reason, "\n");

    // create file error message
    root = server_msg__delivery__new_message("file_send_error", &message);

    // add reason, id, limit
    cJSON_AddStringToObject(message, "reason", reason);
    cJSON_AddNumberToObject(message, "local_message_id", (double)local_message_id);
    cJSON_AddNumberToObject(message, "file_upload_max_size", (double)g_server_settings.file_upload_max_size_bytes);

    // send to the receiver
    server_msg__delivery__send_json_to_client(receiver, root);
    cJSON_Delete(root);
}

/**
 * @brief tells the sender that the upload is complete and ready for delivery instructions
 *
 * @param client_t* receiver -> the client whose file upload completed
 *
 * @attention the caller holds at least the clients read lock
 *
 * @return void
 */
void server_msg__attachments__send_file_send_completed_status_to_single_client(client_t *receiver)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;

    // write the debug log
    DBG_SERVER_MESSAGE_HIGH_LVL_PERSPECTIVE log_info("%s", __func__);

    // create file success message
    root = server_msg__delivery__new_message("file_send_success", &message);

    // send to the receiver
    server_msg__delivery__send_json_to_client(receiver, root);
    cJSON_Delete(root);
}

/**
 * @brief queues an unchanged file chunk and its identifiers using the receiver's transport encryption
 *
 * @param client_t* receiver -> the client this chunk goes to
 * @param client_t* sender -> the client that sends the file
 * @param char* chunk -> prepared chunk payload for the value field
 * @param uint64 current_size -> size counter of the transfer so far, not written into the message
 * @param uint64 server_chat_message_id -> id of the chat message this file belongs to
 *
 * @return int64 -> 0 queued, 1 retry later, -1 connection unavailable
 */
int64 server_msg__attachments__send_file_by_chunk_to_single_client(client_t *receiver, client_t *sender, char *chunk, uint64 current_size, uint64 server_chat_message_id)
{
    server_msg_shared_text_t *plaintext = NULL_POINTER;
    int64 result = -1;

    plaintext = server_msg__attachments__prepare_file_chunk(sender->client_id, chunk, server_chat_message_id);

    // queue the chunk message
    if (plaintext != NULL_POINTER)
    {
        result = server_msg__delivery__queue_shared_text(receiver, plaintext, TRUE);
    }
    server_msg__delivery__release_shared_text(plaintext);
    return result;
}

/**
 * @brief builds one file piece message so it can be reused for every receiver
 *
 * @param uint64 sender_id -> client sending the file
 * @param char* chunk -> encrypted file bytes, ending with a zero byte
 * @param uint64 server_chat_message_id -> message containing the file
 *
 * @return server_msg_shared_text_t* -> owned chunk reference or NULL_POINTER on failure
 */
server_msg_shared_text_t *server_msg__attachments__prepare_file_chunk(uint64 sender_id, char *chunk, uint64 server_chat_message_id)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;
    server_msg_shared_text_t *plaintext = NULL_POINTER;

    // create file chunk message
    root = server_msg__delivery__new_message("file_receive_chunk", &message);

    // require every chunk field
    if (message != NULL_POINTER && cJSON_IsString(cJSON_GetObjectItemCaseSensitive(message, "type")) && cJSON_AddStringToObject(message, "value", chunk) && cJSON_AddNumberToObject(message, "sender_id", (double)sender_id) && cJSON_AddNumberToObject(message, "server_chat_message_id", (double)server_chat_message_id))
    {
        plaintext = server_msg__delivery__prepare_shared_text(root);
    }
    cJSON_Delete(root);
    return plaintext;
}

/**
 * @brief prepares the completion notice once for the whole transfer
 *
 * @param data_for_file_send_thread_t* info -> transfer owned by the worker
 *
 * @return server_msg_shared_text_t* -> owned notice reference or NULL_POINTER on failure
 */
server_msg_shared_text_t *server_msg__attachments__prepare_file_completion(data_for_file_send_thread_t *info)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;
    server_msg_shared_text_t *plaintext = NULL_POINTER;

    DBG_SERVER_MESSAGE_HIGH_LVL_PERSPECTIVE log_info("%s", __func__);

    // require the complete notice
    root = server_msg__delivery__new_message("file_receive_completed", &message);
    if (message != NULL_POINTER && cJSON_IsString(cJSON_GetObjectItemCaseSensitive(message, "type")) && cJSON_AddStringToObject(message, "receive_type", info->receive_type) && cJSON_AddNumberToObject(message, "sender_id", (double)info->client_sender_id) && cJSON_AddNumberToObject(message, "server_chat_message_id", (double)info->server_chat_message_id))
    {
        plaintext = server_msg__delivery__prepare_shared_text(root);
    }
    cJSON_Delete(root);
    return plaintext;
}

/**
 * @brief tells the original recipient to discard an interrupted transfer
 *
 * @param client_t* receiver -> borrowed recipient of the incomplete upload
 * @param uint64 server_chat_message_id -> transfer to cancel
 *
 * @attention the caller holds the clients lock and checks the receiving session
 *
 * @return void
 */
void server_msg__attachments__send_receive_cancelled(client_t *receiver, uint64 server_chat_message_id)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;

    DBG_FILE_UPLOAD log_info("Cancelling incomplete direct transfer");

    // identify the partial transfer
    root = server_msg__delivery__new_message("file_receive_cancelled", &message);
    if (message != NULL_POINTER && cJSON_AddNumberToObject(message, "server_chat_message_id", (double)server_chat_message_id))
    {
        server_msg__delivery__send_json_to_client(receiver, root);
    }
    cJSON_Delete(root);
}
