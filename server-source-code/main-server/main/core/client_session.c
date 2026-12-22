// this file manages client slots and connection state

#include "../../third-party/zhicheng/base64.h"
#include "../crypto/ciphers.h"
#include "channel.h"
#include "client_session.h"
#include "../crypto/crypto_metadata.h"
#include "identity_store.h"
#include "../definitions.h"
#include "../../third-party/dave-g-json/cJSON.h"
#include "../../third-party/rxi-log/log.h"
#include "../../third-party/eteran-cvector/cvector.h"
#include "../base.h"
#include "../msg/server/server_msg.h"
#include "../memory_manager.h"
#include "../clib/clib.h"
#include "../util.h"
#include "audio_channel.h"
#include "../audio_websocket.h"
#include "../video_websocket.h"
#include "video_channel.h"
#include "server_logs.h"

/**
 * @brief closes connection in thread safe way
 *
 * @param uint64 client_index -> id of the client whose connection to close
 * @param boole use_readlock -> TRUE to acquire the read lock inside this function
 *
 * @return void
 */
void client_session__close_websocket_connection(uint64 client_index, boole use_readlock)
{
    // lock the clients
    if (use_readlock == TRUE)
    {
        clib__read_lock(&g_clients_global_rwlock_guard);
    }

    // close the socket
    if (g_clients_array[client_index].is_existing == TRUE)
    {
        if (g_clients_array[client_index].is_authenticated == TRUE)
        {
            DBG_CLOSE_CONNECTION log_info("%s", "closing an authenticated connection");
            ws_close_client(g_clients_array[client_index].p_ws_connection);
        }
        else
        {
            DBG_CLOSE_CONNECTION log_info("%s", "closing a pending connection");
            ws_close_client(g_clients_array[client_index].p_ws_connection);
        }
    }
    else
    {
        DBG_CLOSE_CONNECTION log_info("%s", "connection already closed");
    }

    // unlock the clients
    if (use_readlock == TRUE)
    {
        clib__unlock(&g_clients_global_rwlock_guard);
    }
}

/**
 * @brief assigns an available numbered name using the server's default name
 *
 * @param uint64 client_index -> client whose name is updated
 * @param cstring default_name -> unused legacy argument
 *
 * @return boole -> TRUE if a new name was assigned, otherwise FALSE
 */
boole client_session__assign_username_for_newly_joined_client(uint64 client_index, cstring default_name)
{
    char *public_key = NULL_POINTER;
    char candidate_username[USERNAME_MAX_LENGTH] = { 0 };
    char index_suffix_buffer[16] = { 0 };
    uint64 username_suffix_number = 0;
    uint64 i = 0;
    boole result = FALSE;

    // read the public key
    public_key = &g_clients_array[client_index].public_key[0];

    // check for stored key
    if (identity_store__is_public_key_present_in_client_stored_data(public_key) == TRUE)
    {
        DBG_AUTHENTICATION log_info("%s", "public key present \n");
    }
    else
    {
        DBG_AUTHENTICATION log_info("%s", "public key not present \n");

        // reserve space for the numeric suffix

        // try successive suffixes until the name is available
        for (username_suffix_number = 0; username_suffix_number < g_server_settings.max_client_count; username_suffix_number++)
        {
            // build candidate username
            clib__null_memory(candidate_username, USERNAME_MAX_LENGTH);
            clib__string_copy(candidate_username, sizeof(candidate_username), g_server_settings.default_client_name);

            clib__null_memory(index_suffix_buffer, 16);

            clib__string_format(index_suffix_buffer, sizeof(index_suffix_buffer), "%llu", username_suffix_number);

            if (!clib__string_append(candidate_username, sizeof(candidate_username), index_suffix_buffer))
            {
                break;
            }

            // compare with all clients
            for (i = 0; i < g_server_settings.max_client_count; i++)
            {
                // guard the slot with the mutex while the connection opens

                if (g_clients_array[i].is_existing == FALSE)
                { // client not is_existing, skip, this needs global lock
                    goto final_check;
                }

                // skip unauthenticated clients
                if (g_clients_array[i].is_authenticated == FALSE)
                {
                    goto final_check;
                }

                // skip this client
                if (i == client_index)
                { // skip current client
                    goto final_check;
                }

                // username already used
                if (clib__is_string_equal(g_clients_array[i].username, candidate_username) == TRUE)
                { // username used by some of the clients, start another loop, with incremented numeric part of client's username
                    break;
                }

final_check:

                // username is free
                if ((i + 1) == g_server_settings.max_client_count)
                { // if loop reached its end and username currently used in this loop was found to not be used by any of the clients

                    // assign the available name
                    result = TRUE;
                    goto end_loop;
                }

                // still some clients that need to be checked, not needed , included just for
            }
        }
    }

    // no username assigned
    return result; // either code jumps to end_loop or it returns false here

end_loop:
    // store the username
    clib__string_copy(g_clients_array[client_index].username, sizeof(g_clients_array[client_index].username), candidate_username);
    DBG_AUTHENTICATION log_info("%s", "finished checking the client name");

    return result;
}

/**
 * @brief finds the index of the first free client slot, or -1 if the server is full
 *
 * @return int64 -> free client index, or -1 if none available
 */
int64 client_session__get_new_index_for_client(void)
{
    int64 new_index = -1;
    uint64 i = 0;

    /* Reserved slots include bots and bots still winding down, while the
     * socket counter does not. The actual slot table is the source of truth. */
    for (i = 0; i < g_server_settings.max_client_count; i++)
    {
        if (g_clients_array[i].timestamp_connected == 0)
        {
            new_index = i;
            break;
        }
    }

    return new_index;
}

/**
 * @brief disconnects older sessions after the returning client proves its identity
 *
 * @param uint64 client_index_to_keep -> the client that just proved it owns the key
 * @param cstring public_key -> the public key both sessions carry
 *
 * @attention hold the clients write lock and verify ownership through the challenge response first
 *
 * @return uint64 -> how many stale sessions were closed
 */
uint64 client_session__disconnect_other_clients_with_same_public_key(uint64 client_index_to_keep, cstring public_key)
{
    uint64 disconnected_count = 0;
    uint64 i = 0;

    // check the key
    if (public_key == NULL_POINTER || public_key[0] == 0)
    {
        return 0;
    }

    // disconnect the other sessions
    for (i = 0; i < g_server_settings.max_client_count; i++)
    {
        // skip the kept client
        if (i == client_index_to_keep)
        {
            continue;
        }

        // skip unauthenticated clients
        if (g_clients_array[i].is_existing == FALSE || g_clients_array[i].is_authenticated == FALSE)
        {
            continue;
        }

        // skip other keys
        if (clib__is_string_equal(g_clients_array[i].public_key, public_key) == FALSE)
        {
            continue;
        }

        // let the old socket reader finish its disconnect
        log_info("%s %llu %s %llu %s", "identity takeover: client", i, "is replaced by the returning client", client_index_to_keep, "\n");
        server_logs__client_disconnect_reason(&g_clients_array[i], "identity takeover");
        client_session__close_websocket_connection(i, FALSE);

        // announce the old departure before the new client joins
        clib__write_lock(&g_channels_global_rwlock_guard);
        client_session__process_client_disconnect(i);
        clib__unlock(&g_channels_global_rwlock_guard);
        disconnected_count++;
    }

    return disconnected_count;
}

/**
 * @brief transfers the new socket to the existing session without announcing a new login
 *
 * @param uint64 new_client_index -> the entry the new socket got at _chat_websocket_internal__onopen, emptied on success
 * @param cstring public_key -> the key the new socket just proved it owns
 *
 * @attention hold the clients write lock and verify ownership through the challenge response first
 *
 * @return int64 -> index of the adopted session, -1 when this key has no open session
 */
int64 client_session__adopt_socket_into_existing_session(uint64 new_client_index, cstring public_key)
{
    uint64 i = 0;
    uint64 timestamp_now = 0;
    client_t *old_session = NULL_POINTER;
    client_t *new_entry = NULL_POINTER;
    ws_cli_conn_t *old_ws_connection = NULL_POINTER;

    // check the key
    if (public_key == NULL_POINTER || public_key[0] == 0)
    {
        return -1;
    }

    // find the old session
    for (i = 0; i < g_server_settings.max_client_count; i++)
    {
        if (i == new_client_index || g_clients_array[i].is_existing == FALSE || g_clients_array[i].is_authenticated == FALSE)
        {
            continue;
        }

        if (clib__is_string_equal(g_clients_array[i].public_key, public_key) == TRUE)
        {
            old_session = &g_clients_array[i];
            break;
        }
    }

    // no open session
    if (old_session == NULL_POINTER)
    {
        return -1;
    }

    // disconnect audio and video
    new_entry = &g_clients_array[new_client_index];
    audio_websocket__disconnect(old_session);
    video_websocket__disconnect(old_session);
    old_ws_connection = old_session->p_ws_connection;
    timestamp_now = util__get_timestamp_ms();

    // replace the socket state and keep the existing session
    old_session->p_ws_connection = new_entry->p_ws_connection;
    old_session->is_dh_shared_secret_agreed_upon = new_entry->is_dh_shared_secret_agreed_upon;
    old_session->is_public_key_challenge_sent = new_entry->is_public_key_challenge_sent;
    clib__copy_memory(new_entry->dh_shared_secret, old_session->dh_shared_secret, SHARED_SECRET_LENGTH, SHARED_SECRET_LENGTH);
    old_session->session_keys = new_entry->session_keys;
    crypto_metadata__release_passwords(old_session->password_keys);
    old_session->password_keys = new_entry->password_keys;
    new_entry->password_keys = NULL_POINTER;
    atomic_store_explicit(&old_session->media_send_counter, atomic_load_explicit(&new_entry->media_send_counter, memory_order_relaxed), memory_order_relaxed);
    clib__copy_memory(new_entry->challenge_string, old_session->challenge_string, CHALLENGE_STRING_LENGTH, CHALLENGE_STRING_LENGTH);

    // copy address and country
    clib__null_memory(old_session->ip_address, sizeof(old_session->ip_address));
    clib__string_copy(old_session->ip_address, sizeof(old_session->ip_address), new_entry->ip_address);
    clib__null_memory(old_session->country_iso_code, sizeof(old_session->country_iso_code));
    clib__string_copy(old_session->country_iso_code, sizeof(old_session->country_iso_code), new_entry->country_iso_code);

    // update the timestamps
    old_session->timestamp_last_maintain_connection_message_received = timestamp_now;
    old_session->timestamp_last_action = timestamp_now;

    // preserve idle mode during reconnect
    old_session->has_pending_maintainer_reset_vote = FALSE;

    // an upload that was running on the old socket ended with it
    if (old_session->file_upload_extension.file_upload_buffer != NULL_POINTER)
    {
        memorymanager__free((nuint)old_session->file_upload_extension.file_upload_buffer);
    }
    clib__null_memory(&old_session->file_upload_extension, sizeof(old_session->file_upload_extension));

    // release the temporary entry using the normal cleanup steps
    if (new_entry->group_ids != NULL_POINTER)
    {
        cvector_free(new_entry->group_ids);
    }
    if (new_entry->base64_avatar != NULL_POINTER)
    {
        memorymanager__free((nuint)new_entry->base64_avatar);
    }
    if (new_entry->file_upload_extension.file_upload_buffer != NULL_POINTER)
    {
        memorymanager__free((nuint)new_entry->file_upload_extension.file_upload_buffer);
    }

    // clear the new entry
    clib__null_memory(new_entry, sizeof(client_t));

    log_info("%s %llu %s %llu %s", "fast reconnect: session", i, "adopted the socket of entry", new_client_index, "\n");

    // the late close callback can no longer find this socket
    ws_close_client(old_ws_connection);

    return (int64)i;
}

/**
 * @brief checks for another authenticated session using this public key
 *
 * @param uint64 client_index -> the newcomer, skipped
 * @param cstring public_key -> the key it just proved
 *
 * @return boole -> TRUE when another authenticated session carries the same key
 */
boole client_session__is_there_another_authenticated_client_with_same_public_key(uint64 client_index, cstring public_key)
{
    uint64 i = 0;

    // check the key
    if (public_key == NULL_POINTER || public_key[0] == 0)
    {
        return FALSE;
    }

    // find the same key
    for (i = 0; i < g_server_settings.max_client_count; i++)
    {
        if (i == client_index || g_clients_array[i].is_existing == FALSE || g_clients_array[i].is_authenticated == FALSE)
        {
            continue;
        }

        if (clib__is_string_equal(g_clients_array[i].public_key, public_key) == TRUE)
        {
            return TRUE;
        }
    }

    return FALSE;
}

/**
 * @brief checks whether an existing authenticated client has the given public key
 *
 * @param cstring public_key -> public key to look for
 *
 * @attention the caller holds the clients lock
 *
 * @return boole -> TRUE when a matching client exists, FALSE otherwise
 */
boole client_session__is_there_a_client_with_same_public_key(cstring public_key)
{
    boole result = FALSE;
    uint64 i = 0;

    // find the same key
    for (i = 0; i < g_server_settings.max_client_count; i++)
    {
        if (g_clients_array[i].is_existing == FALSE)
        {
            continue;
        }

        if (g_clients_array[i].is_authenticated == FALSE)
        {
            continue;
        }

        if (clib__is_string_equal(g_clients_array[i].public_key, public_key))
        {
            result = TRUE;
            break;
        }
    }
    return result;
}

/**
 * @brief checks whether an existing handshake already uses this IP address
 *
 * @param cstring ip_address -> address of the newly opened socket
 *
 * @attention the caller holds the clients write lock
 *
 * @return boole -> TRUE if an unfinished handshake uses this address, otherwise FALSE
 */
boole client_session__is_there_an_unfinished_handshake_from_same_ip_address(cstring ip_address)
{
    uint64 i = 0;

    // find an unfinished handshake
    for (i = 0; i < g_server_settings.max_client_count; i++)
    {
        if (g_clients_array[i].is_existing == FALSE || g_clients_array[i].is_authenticated == TRUE)
        {
            continue;
        }

        if (clib__is_string_equal(g_clients_array[i].ip_address, ip_address) == TRUE)
        {
            return TRUE;
        }
    }

    return FALSE;
}

/**
 * @brief checks for another authenticated identity on the same IP address
 *
 * @param uint64 client_index -> client slot to exclude
 * @param cstring ip_address -> address to check
 * @param cstring public_key -> identity to exclude, including its earlier sessions
 *
 * @attention the caller holds the clients write lock
 *
 * @return boole -> TRUE if another identity is connected from this address, otherwise FALSE
 */
boole client_session__is_there_another_authenticated_client_with_same_ip_address(uint64 client_index, cstring ip_address, cstring public_key)
{
    uint64 i = 0;

    // find the same address
    for (i = 0; i < g_server_settings.max_client_count; i++)
    {
        // skip unauthenticated clients
        if (i == client_index || g_clients_array[i].is_existing == FALSE || g_clients_array[i].is_authenticated == FALSE)
        {
            continue;
        }

        // skip the same identity
        if (clib__is_string_equal(g_clients_array[i].public_key, public_key) == TRUE)
        {
            continue;
        }

        // compare the address
        if (clib__is_string_equal(g_clients_array[i].ip_address, ip_address) == TRUE)
        {
            return TRUE;
        }
    }

    return FALSE;
}

/**
 * @brief releases the client slot and reports the departure
 *
 * @param uint64 client_index -> slot of the disconnecting client
 *
 * @attention the caller holds the clients and channels write locks in that order
 *
 * @return void
 */
void client_session__process_client_disconnect(uint64 client_index)
{
    char last_seen_identity_hash[BASE64_ENCODE_OUT_SIZE(32)] = { 0 };
    const char *disconnect_reason = NULL_POINTER;
    uint64 channel_id = 0;
    boole is_client_also_channel_maintainer = FALSE;
    boole owns_temp_channel = FALSE;
    uint64 owned_temp_channel_id = 0;
    client_t *client = NULL_POINTER;

    DBG_CLIENT_DISCONNECT log_info("%s", "processing client disconnect");

    // find the client
    client = &g_clients_array[client_index];

    // check the client exists
    if (client->is_existing == TRUE)
    {
        // record only authenticated departures
        server_logs__client_disconnected(client);

        // record the visit before clearing the identity
        if (g_server_settings.is_last_seen_enabled == TRUE && client->public_key[0] != 0 && client->is_music_bot == FALSE)
        {
            clib__memset(last_seen_identity_hash, 0, sizeof(last_seen_identity_hash));
            util__hash_password_to_base64(client->public_key, last_seen_identity_hash, sizeof(last_seen_identity_hash));
            identity_store__touch_identity_last_seen_by_hash(last_seen_identity_hash);
        }

        // disconnect audio and video
        audio_channel__process_client_disconnect(client);
        video_websocket__disconnect(client);

        // stop the stream or update its viewer count
        video_channel__process_client_leaving_channel(client, client->channel_id);

        // copy the channel id
        channel_id = g_clients_array[client_index].channel_id;

        /* Idle clients use a marker value outside the valid channel range instead of a real channel. */
        is_client_also_channel_maintainer = (boole)(channel_id < g_server_settings.max_channel_count && g_channel_array[channel_id].is_existing == TRUE && g_channel_array[channel_id].is_channel_maintainer_present == TRUE && g_channel_array[channel_id].maintainer_id == client_index);

        // copy temporary channel state
        owns_temp_channel = client->is_temp_admin_channel;
        owned_temp_channel_id = client->temp_channel_id;

        // free the group list
        if (client->group_ids != NULL_POINTER)
        {
            cvector_free(client->group_ids);
        }

        // group_ids are the only thing stored in vector
        // if vector is NULL, that's okay

        // clear out file upload buffer
        if (client->file_upload_extension.file_upload_buffer != NULL_POINTER)
        {
            memorymanager__free((nuint)client->file_upload_extension.file_upload_buffer);
        }

        // free the avatar before clearing the slot
        if (client->base64_avatar != NULL_POINTER)
        {
            memorymanager__free((nuint)client->base64_avatar);
            client->base64_avatar = NULL_POINTER;
        }

        // clear the client record
        disconnect_reason = client->is_disconnect_ban ? "ban" : NULL_POINTER;
        crypto_metadata__release_passwords(client->password_keys);
        ciphers__clear(client, sizeof(client_t));

        // send disconnect message
        server_msg__connection__send_client_disconnect_message_to_all_clients(client_index, disconnect_reason);

        // destroy temporary channel
        if (owns_temp_channel == TRUE)
        {
            // remove any temporary channel this client still owns
            channel__destroy_temp_channel(owned_temp_channel_id);
        }

        // after returning from idle, the client may maintain a different channel
        if (is_client_also_channel_maintainer == TRUE && g_channel_array[channel_id].is_existing == TRUE)
        {
            DBG_CLIENT_DISCONNECT log_info("%s", "disconnected client was the channel maintainer");

            if (channel__replace_departed_maintainer(&g_channel_array[channel_id], client_index) == TRUE)
            {
                server_msg__channel__send_maintainer_id_to_clients_in_same_channel(&g_channel_array[channel_id], g_channel_array[channel_id].maintainer_id);
            }
        }
    }
}
