// this file checks requests to set up WebRTC and change the client's microphone state

#include "client_msg.h"
#include "../server/server_msg.h"
#include "../../audio_webrtc.h"
#include "../../audio_websocket.h"
#include "../../core/permissions.h"
#include "../../base.h"
#include "../../util.h"
#include "../../memory_manager.h"
#include "../../clib/clib.h"
#include "../../../third-party/rxi-log/log.h"

// static function declarations
static boole _client_msg_audio_internal__is_json_sdp_answer_format_valid(cJSON *json_root, uint64 client_id, cJSON **checked_value);
static boole _client_msg_audio_internal__is_ice_candidate_format_valid(cJSON *json_root, uint64 client_id, cJSON **checked_value);
static boole _client_msg_audio_internal__is_json_process_microphone_usage_valid(cJSON *json_root);

/**
 * @brief replaces the senders this listener has muted locally
 *
 * @param cJSON* json_root -> request containing an array of client IDs
 * @param uint64 sender_client_id -> listener making the request
 *
 * @return void
 */
void client_msg__audio__process_local_mutes(cJSON *json_root, uint64 sender_client_id)
{
    cJSON *message = NULL_POINTER;
    cJSON *ids = NULL_POINTER;
    cJSON *entry = NULL_POINTER;
    uint64 target_id = 0;
    uint64 count = 0;
    client_t *client = NULL_POINTER;
    uint8 *mutes = NULL_POINTER;

    message = cJSON_GetObjectItemCaseSensitive(json_root, "message");
    ids = cJSON_GetObjectItemCaseSensitive(message, "ids");

    if (cJSON_IsArray(ids) == FALSE || g_server_settings.max_client_count == 0)
    {
        return;
    }
    // validate the full list before replacing any of the listener's mutes
    cJSON_ArrayForEach(entry, ids)
    {
        if (++count > g_server_settings.max_client_count || util__json_read_uint64(entry, g_server_settings.max_client_count - 1, &target_id) == FALSE)
        {
            return;
        }
    }

    clib__write_lock(&g_clients_global_rwlock_guard);
    if (base__is_current_client_request(sender_client_id) == FALSE)
    {
        goto done;
    }
    client = &g_clients_array[sender_client_id];
    if (client->is_authenticated == FALSE)
    {
        goto done;
    }
    if (count > 0 && client->local_audio_mutes == NULL_POINTER)
    {
        mutes = (uint8 *)memorymanager__allocate(g_server_settings.max_client_count, MEMALLOC_LOCAL_AUDIO_MUTES);
        if (mutes == NULL_POINTER)
        {
            goto done;
        }
        client->local_audio_mutes = mutes;
        client->local_audio_mutes_capacity = g_server_settings.max_client_count;
    }
    if (count > 0)
    {
        // drop queued frames that may already contain audio from a muted sender
        DBG_AUDIO_WEBRTC log_info("Applying local mute list");
        audio_websocket__clear_queue(client);
    }
    if (client->local_audio_mutes != NULL_POINTER)
    {
        // unmute senders missing from the new list
        clib__null_memory(client->local_audio_mutes, client->local_audio_mutes_capacity);
        cJSON_ArrayForEach(entry, ids)
        {
            if (util__json_read_uint64(entry, client->local_audio_mutes_capacity - 1, &target_id) == TRUE && g_clients_array[target_id].is_existing == TRUE)
            {
                client->local_audio_mutes[target_id] = TRUE;
            }
        }
        if (count == 0)
        {
            memorymanager__free((nuint)client->local_audio_mutes);
            client->local_audio_mutes = NULL_POINTER;
            client->local_audio_mutes_capacity = 0;
        }
    }
done:
    clib__unlock(&g_clients_global_rwlock_guard);
}

/**
 * @brief applies the client's answer to the server's WebRTC audio offer
 *
 * @param cJSON* json_root -> the parsed client request
 * @param uint64 sender_client_id -> id of the client that sent the request
 *
 * @return void
 */
void client_msg__audio__process_sdp_answer(cJSON *json_root, uint64 sender_client_id)
{
    cJSON *json_message_value = NULL_POINTER;

    // log the request
    DBG_AUDIO_WEBRTC log_info("%s", "client_msg__audio__process_sdp_answer");

    // check the answer format
    if (_client_msg_audio_internal__is_json_sdp_answer_format_valid(json_root, sender_client_id, &json_message_value) == FALSE)
    {
        DBG_AUDIO_WEBRTC log_info("%s", "client_msg__audio__process_sdp_answer client_msg__is_json_sdp_answer_format_valid == FALSE \n");
        return;
    }

    // use the validated object with the original field casing
    clib__read_lock(&g_clients_global_rwlock_guard);
    if (base__is_current_client_request(sender_client_id) == FALSE)
    {
        clib__unlock(&g_clients_global_rwlock_guard);
        return;
    }

    // set the remote description
    if (g_clients_array[sender_client_id].is_authenticated == TRUE)
    {
        DBG_AUDIO_WEBRTC log_info("%s", "client_msg__audio__process_sdp_answer got here");

        audio_webrtc__set_remote_description(&g_clients_array[sender_client_id], cJSON_GetObjectItemCaseSensitive(json_message_value, "sdp")->valuestring, cJSON_GetObjectItemCaseSensitive(json_message_value, "type")->valuestring);
    }

    // unlock the clients
    clib__unlock(&g_clients_global_rwlock_guard);
}

/**
 * @brief adds a client ICE candidate to the WebRTC audio connection
 *
 * @param cJSON* json_root -> the parsed client request
 * @param uint64 sender_client_id -> id of the client that sent the request
 *
 * @return void
 */
void client_msg__audio__process_ice_candidate(cJSON *json_root, uint64 sender_client_id)
{
    cJSON *json_message_value = NULL_POINTER;

    // log the request
    DBG_AUDIO_WEBRTC log_info("%s", "client_msg__audio__process_ice_candidate");

    // check the candidate format
    if (_client_msg_audio_internal__is_ice_candidate_format_valid(json_root, sender_client_id, &json_message_value) == FALSE)
    {
        DBG_AUDIO_WEBRTC log_info("%s", "client_msg__audio__process_ice_candidate client_msg__is_ice_candidate_format_valid == FALSE \n");
        return;
    }

    // use the validated object with the original field casing
    clib__read_lock(&g_clients_global_rwlock_guard);
    if (base__is_current_client_request(sender_client_id) == FALSE)
    {
        clib__unlock(&g_clients_global_rwlock_guard);
        return;
    }

    // add the remote candidate
    if (g_clients_array[sender_client_id].is_authenticated == TRUE)
    {
        DBG_AUDIO_WEBRTC log_info("%s", "client_msg__audio__process_ice_candidate got here");

        audio_webrtc__add_remote_candidate(&g_clients_array[sender_client_id], cJSON_GetObjectItemCaseSensitive(json_message_value, "candidate")->valuestring);
    }

    // unlock the clients
    clib__unlock(&g_clients_global_rwlock_guard);
}

/**
 * @brief shares the client's current microphone state with its channel
 *
 * @param cJSON* json_root -> the parsed client request
 * @param uint64 sender_client_id -> id of the client that sent the request
 *
 * @return void
 */
void client_msg__audio__process_microphone_usage(cJSON *json_root, uint64 sender_client_id)
{
    boole is_audio_enabled = FALSE;
    cJSON *json_value = NULL_POINTER;
    cJSON *json_message_object = NULL_POINTER;
    boole is_message_valid = FALSE;
    boole is_permitted = FALSE;
    int64 received_microphone_usage = 0;
    client_t *client = NULL_POINTER;
    boole is_served = FALSE;

    // check the usage value
    is_message_valid = _client_msg_audio_internal__is_json_process_microphone_usage_valid(json_root);
    if (is_message_valid == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "client_msg__audio__process_microphone_usage _client_msg_audio_internal__is_json_process_microphone_usage_valid == FALSE \n");
        return;
    }

    // lock the clients
    clib__write_lock(&g_clients_global_rwlock_guard);
    if (base__is_current_client_request(sender_client_id) == FALSE)
    {
        clib__unlock(&g_clients_global_rwlock_guard);
        return;
    }

    // find the client
    client = &g_clients_array[sender_client_id];

    // client must be authenticated
    if (client->is_authenticated == FALSE)
    {
        goto label_client_msg__process_microphone_usage_end;
    }

    // read the microphone usage
    json_message_object = cJSON_GetObjectItemCaseSensitive(json_root, "message");
    json_value = cJSON_GetObjectItemCaseSensitive(json_message_object, "value");

    received_microphone_usage = json_value->valueint;

    // accept audio state only while this client owns an active audio connection
    // reattaching resets it to listening until the client reports its state
    clib__read_lock(&g_webrtc_peers_rwlock_guard);
    is_audio_enabled = g_server_settings.is_voice_chat_active || g_server_settings.is_music_bot_audio_active;
    is_served = is_audio_enabled && (client->is_audio_websocket_authenticated || (g_server_settings.is_audio_over_webrtc_allowed && audio_webrtc__is_connected(client->client_id)));
    clib__unlock(&g_webrtc_peers_rwlock_guard);

    // change the audio state
    if (is_served == TRUE)
    {
        if (received_microphone_usage == MICROPHONE_USAGE__KEEP_PUSH_TO_TALK_READY_BUT_DONT_SEND_AUDIO)
        {
            // stop sending, keep ready
            if (client->audio_state != AUDIO_STATE__PUSH_TO_TALK_ENABLED)
            {
                client->audio_state = AUDIO_STATE__PUSH_TO_TALK_ENABLED;
                audio_webrtc__set_is_client_sending_audio(client->client_id, FALSE);
                server_msg__audio__send_state_of_client_to_all_clients(client, client->audio_state);
            }
        }
        else if (received_microphone_usage == MICROPHONE_USAGE__DISABLE_PUSH_TO_TALK)
        {
            // change to listening only
            if (client->audio_state != AUDIO_STATE__PUSH_TO_TALK_DISABLED_BUT_CAN_RECEIVE_AUDIO_FROM_OTHERS)
            {
                client->audio_state = AUDIO_STATE__PUSH_TO_TALK_DISABLED_BUT_CAN_RECEIVE_AUDIO_FROM_OTHERS;

                // stop the song stream
                if (client->is_streaming_song == TRUE)
                {
                    client->is_streaming_song = FALSE;
                    server_msg__musicbot__send_stop_song_stream_message_to_clients_in_same_channel(client);
                }

                // stop audio, send state
                audio_webrtc__set_is_client_sending_audio(client->client_id, FALSE);
                server_msg__audio__send_state_of_client_to_all_clients(client, client->audio_state);
            }
        }
        else if (received_microphone_usage == MICROPHONE_USAGE__ACTIVATE_PUSH_TO_TALK_AND_SEND_AUDIO)
        {
            // check the talk power
            clib__read_lock(&g_channels_global_rwlock_guard);
            is_permitted = client->channel_id < g_server_settings.max_channel_count && permissions__can_use_channel(client, &g_channel_array[client->channel_id], PERMISSION_TALK_POWER);
            clib__unlock(&g_channels_global_rwlock_guard);
            if (is_permitted == FALSE)
            {
                server_msg__administration__send_permission_denied_to_single_client(client, permissions__power_name(PERMISSION_TALK_POWER));
                goto label_client_msg__process_microphone_usage_end;
            }

            // start sending audio
            if (client->audio_state != MICROPHONE_USAGE__ACTIVATE_PUSH_TO_TALK_AND_SEND_AUDIO)
            {
                client->audio_state = MICROPHONE_USAGE__ACTIVATE_PUSH_TO_TALK_AND_SEND_AUDIO;
                audio_webrtc__set_is_client_sending_audio(client->client_id, TRUE);
                server_msg__audio__send_state_of_client_to_all_clients(client, client->audio_state);
            }
        }
    }

label_client_msg__process_microphone_usage_end:
    // unlock the clients
    clib__unlock(&g_clients_global_rwlock_guard);
}

/**
 * @brief processes a client's request to open a new WebRTC datachannel connection for voice
 *
 * @param cJSON* json_root -> the parsed client request
 * @param uint64 sender_client_id -> id of the client that sent the request
 *
 * @return void
 */
void client_msg__audio__process_create_new_webrtc_datachannel_connection(cJSON *json_root, uint64 sender_client_id)
{
    client_t *client = NULL_POINTER;
    webrtc_peer_t *peer = NULL_POINTER;
    uint64 timestamp_now = 0;
    uint64 cooldown_seconds = 0;
    boole initialize = FALSE;

    // ignore the request body
    (void)json_root;

    // lock the clients
    clib__write_lock(&g_clients_global_rwlock_guard);
    if (base__is_current_client_request(sender_client_id) == FALSE)
    {
        clib__unlock(&g_clients_global_rwlock_guard);
        return;
    }

    // check client and settings
    client = &g_clients_array[sender_client_id];
    if (client->is_authenticated == FALSE || client->is_existing == FALSE || (g_server_settings.is_voice_chat_active == FALSE && g_server_settings.is_music_bot_audio_active == FALSE && g_server_settings.is_video_streaming_active == FALSE))
    {
        clib__unlock(&g_clients_global_rwlock_guard);
        return;
    }

    // check attempts and cooldown
    timestamp_now = util__get_timestamp_ms();
    clib__write_lock(&g_webrtc_peers_rwlock_guard);
    peer = &g_webrtc_peers_array[sender_client_id];
    if (peer->is_existing == TRUE && peer->connected == TRUE && client->audio_state != AUDIO_STATE__AUDIO_COMPLETELY_DISABLED)
    {
        initialize = FALSE;
    }
    else if (peer->cooldown_until_ms > timestamp_now)
    {
        cooldown_seconds = (peer->cooldown_until_ms - timestamp_now + 999) / 1000;
    }
    else if (peer->attempts_since_connected >= WEBRTC_DATACHANNEL_ATTEMPTS_BEFORE_COOLDOWN && g_server_settings.webrtc_datachannel_cooldown_seconds > 0)
    {
        cooldown_seconds = (uint64)g_server_settings.webrtc_datachannel_cooldown_seconds;
        peer->cooldown_until_ms = timestamp_now + cooldown_seconds * 1000;
        peer->attempts_since_connected = 0;
    }
    else
    {
        peer->attempts_since_connected++;
        initialize = TRUE;
    }
    clib__unlock(&g_webrtc_peers_rwlock_guard);

    // send the cooldown time
    if (cooldown_seconds != 0)
    {
        server_msg__audio__send_datachannel_cooldown_to_single_client(client, cooldown_seconds);
    }

    // start the datachannel connection
    if (initialize == TRUE)
    {
        // initialization takes the peers lock itself, after the snapshot above
        DBG_AUDIO_WEBRTC log_info("Opening audio data channel");
        audio_webrtc__initialize_datachannel_connection(client);
    }

    // unlock the clients
    clib__unlock(&g_clients_global_rwlock_guard);
}

/**
 * @brief checks the SDP answer fields
 *
 * @param cJSON* json_root -> the parsed client request
 * @param uint64 client_id -> id of the client
 * @param cJSON** checked_value -> receives the validated value object from json_root
 *
 * @return boole -> TRUE if the answer fields are valid
 */
static boole _client_msg_audio_internal__is_json_sdp_answer_format_valid(cJSON *json_root, uint64 client_id, cJSON **checked_value)
{
    cJSON *json_sdp_message_value = NULL_POINTER;
    cJSON *json_value_object = NULL_POINTER;
    cJSON *json_sdp_message_type = NULL_POINTER;
    cJSON *json_message_object = NULL_POINTER;

    // read the message field
    json_message_object = cJSON_GetObjectItemCaseSensitive(json_root, "message");

    // check the value object
    json_value_object = cJSON_GetObjectItemCaseSensitive(json_message_object, "value");
    if (cJSON_IsObject(json_value_object) == FALSE)
    {
        DBG_AUDIO_WEBRTC log_info("%s %llu %s", "client : ", client_id, " cJSON_IsObject(json_value_object) \n");
        return FALSE;
    }

    // check the type field
    json_sdp_message_type = cJSON_GetObjectItemCaseSensitive(json_value_object, "type");
    if (cJSON_IsString(json_sdp_message_type) == FALSE)
    {
        DBG_AUDIO_WEBRTC log_info("%s %llu %s", "client : ", client_id, " cJSON_IsString(json_sdp_message_type) \n");
        return FALSE;
    }

    // refuse a null type
    if (json_sdp_message_type->valuestring == NULL_POINTER)
    {
        DBG_AUDIO_WEBRTC log_info("%s %llu %s", "client : ", client_id, " json_sdp_message_type->valuestring == NULL \n");
        return FALSE;
    }

    // refuse an empty type
    if (clib__utf8_string_length(json_sdp_message_type->valuestring) == 0)
    {
        DBG_AUDIO_WEBRTC log_info("%s %llu %s", "client : ", client_id, " clib__utf8_string_length(json_sdp_message_type->valuestring) \n");
        return FALSE;
    }

    // check the SDP field
    json_sdp_message_value = cJSON_GetObjectItemCaseSensitive(json_value_object, "sdp");
    if (cJSON_IsString(json_sdp_message_value) == FALSE)
    {
        DBG_AUDIO_WEBRTC log_info("%s %llu %s", "client : ", client_id, " cJSON_IsString(json_sdp_message_value) \n");
        return FALSE;
    }

    // refuse a null SDP
    if (json_sdp_message_value->valuestring == NULL_POINTER)
    {
        DBG_AUDIO_WEBRTC log_info("%s %llu %s", "client : ", client_id, " json_sdp_message_value->valuestring == NULL \n");
        return FALSE;
    }

    // refuse an empty SDP
    if (clib__utf8_string_length(json_sdp_message_value->valuestring) == 0)
    {
        DBG_AUDIO_WEBRTC log_info("%s %llu %s", "client : ", client_id, " clib__utf8_string_length(json_sdp_message_value->valuestring) \n");
        return FALSE;
    }

    // store the checked object
    *checked_value = json_value_object;
    return TRUE;
}

/**
 * @brief checks the ICE candidate fields
 *
 * @param cJSON* json_root -> the parsed client request
 * @param uint64 client_id -> id of the client
 * @param cJSON** checked_value -> receives the validated value object from json_root
 *
 * @return boole -> TRUE if the candidate fields are valid
 */
static boole _client_msg_audio_internal__is_ice_candidate_format_valid(cJSON *json_root, uint64 client_id, cJSON **checked_value)
{
    cJSON *json_candidate = NULL_POINTER;
    cJSON *json_value_object = NULL_POINTER;
    cJSON *json_sdpMid = NULL_POINTER;
    cJSON *json_sdpMLineIndex = NULL_POINTER;
    cJSON *json_message_object = NULL_POINTER;

    // read the message field
    json_message_object = cJSON_GetObjectItemCaseSensitive(json_root, "message");

    // check the value object
    json_value_object = cJSON_GetObjectItemCaseSensitive(json_message_object, "value");
    if (cJSON_IsObject(json_value_object) == FALSE)
    {
        DBG_AUDIO_WEBRTC log_info("%s %llu %s", "client : ", client_id, " cJSON_IsObject(json_value_object) \n");
        return FALSE;
    }

    // check the candidate field
    json_candidate = cJSON_GetObjectItemCaseSensitive(json_value_object, "candidate");
    if (cJSON_IsString(json_candidate) == FALSE)
    {
        DBG_AUDIO_WEBRTC log_info("%s %llu %s", "client : ", client_id, " cJSON_IsString(json_candidate) \n");
        return FALSE;
    }

    // refuse a null candidate
    if (json_candidate->valuestring == NULL_POINTER)
    {
        DBG_AUDIO_WEBRTC log_info("%s %llu %s", "client : ", client_id, " json_candidate->valuestring == NULL \n");
        return FALSE;
    }

    json_sdpMid = cJSON_GetObjectItemCaseSensitive(json_value_object, "sdpMid");
    if (cJSON_IsString(json_sdpMid) == FALSE)
    {
        DBG_AUDIO_WEBRTC log_info("%s %llu %s", "client : ", client_id, " cJSON_IsString(json_sdpMid) \n");
        return FALSE;
    }

    // refuse a null sdpMid
    if (json_sdpMid->valuestring == NULL_POINTER)
    {
        DBG_AUDIO_WEBRTC log_info("%s %llu %s", "client : ", client_id, " json_sdpMid->valuestring == NULL \n");
        return FALSE;
    }

    json_sdpMLineIndex = cJSON_GetObjectItemCaseSensitive(json_value_object, "sdpMLineIndex");
    if (cJSON_IsNumber(json_sdpMLineIndex) == FALSE || json_sdpMLineIndex->valueint < 0 || json_sdpMLineIndex->valuedouble != (double)json_sdpMLineIndex->valueint)
    {
        DBG_AUDIO_WEBRTC log_info("%s %llu %s", "client : ", client_id, " cJSON_IsNumber(json_sdpMLineIndex) \n");
        return FALSE;
    }

    // store the checked object
    *checked_value = json_value_object;
    return TRUE;
}

/**
 * @brief validates a microphone usage message: the usage value is present and within the 1..3 range
 *
 * @param cJSON* json_root -> the parsed client request
 *
 * @return boole -> TRUE when the request fields are valid, otherwise FALSE
 */
static boole _client_msg_audio_internal__is_json_process_microphone_usage_valid(cJSON *json_root)
{
    cJSON *json_value = NULL_POINTER;
    cJSON *json_message_object = NULL_POINTER;

    // read the message field
    json_message_object = cJSON_GetObjectItemCaseSensitive(json_root, "message");

    // value must be number
    json_value = cJSON_GetObjectItemCaseSensitive(json_message_object, "value");
    if (cJSON_IsNumber(json_value) == FALSE)
    {
        DBG_AUDIO_WEBRTC log_info("%s", "_client_msg_audio_internal__is_json_process_microphone_usage_valid cJSON_IsNumber(json_value_object) \n");
        return FALSE;
    }

    // check the usage range
    if (json_value->valueint < 1 || json_value->valueint > 3 || json_value->valuedouble != (double)json_value->valueint)
    {
        DBG_AUDIO_WEBRTC log_info("%s", "_client_msg_audio_internal__is_json_process_microphone_usage_valid json_value->valueint < 1 || json_value->valueint > 3 \n");
        return FALSE;
    }

    return TRUE;
}
