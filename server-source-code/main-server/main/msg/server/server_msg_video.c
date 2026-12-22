// this file sends stream offers, viewer updates, playback reports and keyframe requests

#include "../../util.h"
#include "../../clib/clib.h"
#include "server_msg.h"
#include "../../base.h"
#include "../../../third-party/rxi-log/log.h"

/**
 * @brief announces a video stream starting or ending to channel members, including its streamer
 *
 * @param uint64 channel_id -> the channel
 * @param boole is_active -> TRUE for a start, FALSE for an end
 * @param uint64 streamer_client_id -> the streamer (still valid on an end, its fields are already cleared then)
 * @param cstring reason -> reason code for starting or ending the stream
 *
 * @return void
 */
void server_msg__video__send_state_to_clients_in_same_channel(uint64 channel_id, boole is_active, uint64 streamer_client_id, cstring reason)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;
    client_t *streamer = NULL_POINTER;

    // write the debug log
    DBG_SERVER_MESSAGE_HIGH_LVL_PERSPECTIVE log_info("%s", __func__);

    // create stream state message
    root = server_msg__delivery__new_message("video_stream_state", &message);

    // add channel, streamer, state
    cJSON_AddNumberToObject(message, "channel_id", (double)channel_id);
    cJSON_AddNumberToObject(message, "streamer_client_id", (double)streamer_client_id);
    cJSON_AddBoolToObject(message, "is_active", is_active);
    cJSON_AddStringToObject(message, "reason", reason);

    // add the stream details
    if (is_active == TRUE && streamer_client_id < g_server_settings.max_client_count)
    {
        streamer = &g_clients_array[streamer_client_id];
        cJSON_AddStringToObject(message, "source", streamer->video_stream_source);
        cJSON_AddStringToObject(message, "codec", streamer->video_stream_codec);
        cJSON_AddNumberToObject(message, "width", (double)streamer->video_stream_width);
        cJSON_AddNumberToObject(message, "height", (double)streamer->video_stream_height);
        cJSON_AddNumberToObject(message, "fps", (double)streamer->video_stream_fps);
        cJSON_AddBoolToObject(message, "is_sound_included", streamer->is_video_stream_sound_included);
    }

    // send to channel members
    server_msg__delivery__send_json_to_channel(root, channel_id, NULL_POINTER);

    // free the message
    cJSON_Delete(root);
}

/**
 * @brief sends stream details to a member who may start watching
 *
 * @param client_t* receiver -> the member
 * @param client_t* streamer -> streamer whose source, codec, frame size, audio flag and viewer list are sent
 *
 * @return void
 */
void server_msg__video__send_offer_to_single_client(client_t *receiver, client_t *streamer)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;
    cJSON *watching_client_ids = NULL_POINTER;
    client_t *member = NULL_POINTER;
    uint64 i = 0;

    // write the debug log
    DBG_SERVER_MESSAGE_HIGH_LVL_PERSPECTIVE log_info("%s", __func__);

    // create stream offer message
    root = server_msg__delivery__new_message("video_stream_offer", &message);

    // add the stream details
    cJSON_AddNumberToObject(message, "streamer_client_id", (double)streamer->client_id);
    cJSON_AddNumberToObject(message, "viewer_id", (double)receiver->video_viewer_id);
    cJSON_AddStringToObject(message, "source", streamer->video_stream_source);
    cJSON_AddStringToObject(message, "codec", streamer->video_stream_codec);
    cJSON_AddNumberToObject(message, "width", (double)streamer->video_stream_width);
    cJSON_AddNumberToObject(message, "height", (double)streamer->video_stream_height);
    cJSON_AddNumberToObject(message, "fps", (double)streamer->video_stream_fps);
    cJSON_AddBoolToObject(message, "is_sound_included", streamer->is_video_stream_sound_included);

    // send the current viewer list before reporting individual changes
    watching_client_ids = cJSON_AddArrayToObject(message, "watching_client_ids");
    for (i = 0; i < g_server_settings.max_client_count; i++)
    {
        member = &g_clients_array[i];
        if (member->is_existing == TRUE && member->channel_id == streamer->channel_id && member->is_video_viewer_watching == TRUE)
        {
            util__json_add_owned_array(watching_client_ids, cJSON_CreateNumber((double)member->client_id));
        }
    }

    // send to the receiver
    server_msg__delivery__send_json_to_client(receiver, root);
    cJSON_Delete(root);
}

/**
 * @brief asks the streamer whether a member that joined the channel after the start may watch
 *
 * @param client_t* receiver -> the streamer
 * @param client_t* newcomer -> the member that just arrived
 *
 * @return void
 */
void server_msg__video__send_viewer_request_to_single_client(client_t *receiver, client_t *newcomer)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;

    // write the debug log
    DBG_SERVER_MESSAGE_HIGH_LVL_PERSPECTIVE log_info("%s", __func__);

    // create viewer request message
    root = server_msg__delivery__new_message("video_stream_viewer_request", &message);

    // add id and username
    cJSON_AddNumberToObject(message, "client_id", (double)newcomer->client_id);
    cJSON_AddNumberToObject(message, "viewer_id", (double)newcomer->video_viewer_id);
    cJSON_AddStringToObject(message, "username", newcomer->username);

    // send to the streamer
    server_msg__delivery__send_json_to_client(receiver, root);
    cJSON_Delete(root);
}

/**
 * @brief reports a viewer joining or leaving to the streamer or an authorized member
 *
 * @param client_t* receiver -> the streamer, or a member the streamer allowed
 * @param uint64 viewer_client_id -> client slot of the viewer
 * @param uint64 viewer_id -> viewing permission associated with the change
 * @param boole is_watching -> TRUE when it connected, FALSE when it dropped out
 *
 * @attention the caller must check that the receiver may see the viewer list
 *
 * @return void
 */
void server_msg__video__send_viewer_state_to_single_client(client_t *receiver, uint64 viewer_client_id, uint64 viewer_id, boole is_watching)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;

    // write the debug log
    DBG_SERVER_MESSAGE_HIGH_LVL_PERSPECTIVE log_info("%s", __func__);

    // create viewer state message
    root = server_msg__delivery__new_message("video_stream_viewer_state", &message);

    // add viewer and state
    cJSON_AddNumberToObject(message, "client_id", (double)viewer_client_id);
    cJSON_AddNumberToObject(message, "viewer_id", (double)viewer_id);
    cJSON_AddBoolToObject(message, "is_watching", is_watching);

    // send to the receiver
    server_msg__delivery__send_json_to_client(receiver, root);
    cJSON_Delete(root);
}

/**
 * @brief queues one viewer's playback report without waiting for a busy streamer
 *
 * @param client_t* streamer -> current owner of the stream
 * @param const client_t* viewer -> authenticated viewer who reported the measurements
 * @param int64 fps -> frames displayed per second
 * @param int64 rendered_frames -> displayed frames in this sample or a negative value if omitted
 * @param int64 dropped_frames -> frames dropped during this sample
 * @param int64 stall_ms -> milliseconds since the last frame was displayed
 * @param int64 bytes_per_second -> received video bytes per second
 *
 * @attention the caller holds the clients and channels read locks
 *
 * @return void
 */
void server_msg__video__send_viewer_feedback_to_single_client(client_t *streamer, const client_t *viewer, int64 fps, int64 rendered_frames, int64 dropped_frames, int64 stall_ms, int64 bytes_per_second)
{
    char text[256] = { 0 };
    char rendered_field[48] = { 0 };
    int64 length = 0;

    // omit unavailable frame counts
    if (rendered_frames >= 0)
    {
        length = clib__string_format(rendered_field, sizeof(rendered_field), "\"rendered_frames\":%lld,", rendered_frames);
        if (length <= 0 || length >= (int64)sizeof(rendered_field))
        {
            DBG_VIDEO_CHANNEL log_info("Could not format the displayed frame count");
            return;
        }
    }

    // include only the server IDs and validated measurements
    length = clib__string_format(text, sizeof(text),
                                 "{\"message\":{\"type\":\"video_stream_viewer_feedback\",\"client_id\":%llu,\"viewer_id\":%llu,"
                                 "\"fps\":%lld,%s\"dropped_frames\":%lld,\"stall_ms\":%lld,\"bytes_per_second\":%lld}}",
                                 viewer->client_id, viewer->video_viewer_id, fps, rendered_field, dropped_frames, stall_ms, bytes_per_second);
    if (length <= 0 || length >= (int64)sizeof(text))
    {
        DBG_VIDEO_CHANNEL log_info("Could not format the playback report");
        return;
    }

    // drop late samples instead of retrying them
    server_msg__delivery__queue_text(streamer->p_ws_connection, &streamer->session_keys, streamer->password_keys, text, TRUE, FALSE);
}

/**
 * @brief asks the streamer for a keyframe on behalf of a viewer that lost frames
 *
 * @param client_t* receiver -> the streamer
 *
 * @return void
 */
void server_msg__video__send_keyframe_request_to_single_client(client_t *receiver)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;

    // write the debug log
    DBG_SERVER_MESSAGE_HIGH_LVL_PERSPECTIVE log_info("%s", __func__);

    // create keyframe request message
    root = server_msg__delivery__new_message("video_stream_keyframe_request", &message);

    // send to the streamer
    server_msg__delivery__send_json_to_client(receiver, root);
    cJSON_Delete(root);
}

/**
 * @brief tells the requesting client why the stream request was refused
 *
 * @param client_t* receiver -> the client that asked
 * @param cstring reason -> the short reason code sent to the clients
 *
 * @return void
 */
void server_msg__video__send_refused_to_single_client(client_t *receiver, cstring reason)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;

    // write the debug log
    DBG_SERVER_MESSAGE_HIGH_LVL_PERSPECTIVE log_info("%s", __func__);

    // create stream refused message
    root = server_msg__delivery__new_message("video_stream_refused", &message);

    // add the reason
    cJSON_AddStringToObject(message, "reason", reason);

    // send to the receiver
    server_msg__delivery__send_json_to_client(receiver, root);
    cJSON_Delete(root);
}
