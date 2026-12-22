// this file checks stream controls, viewer permissions and playback reports

#include "client_msg.h"
#include "../server/server_msg.h"
#include "../../core/video_channel.h"
#include "../../core/permissions.h"
#include "../../base.h"
#include "../../util.h"
#include "../../clib/clib.h"
#include "../../../third-party/rxi-log/log.h"

// local defines
#define LOCAL_DEFINE__MAX_VIEWER_FPS 240
#define LOCAL_DEFINE__MAX_VIEWER_FRAME_COUNT 1000000
#define LOCAL_DEFINE__MAX_VIEWER_STALL_MS 60000
#define LOCAL_DEFINE__MAX_VIEWER_BYTES_PER_SECOND 1000000000

// static function declarations
static boole _client_msg_video_internal__matches_viewer(const cJSON *message, const client_t *viewer);
static boole _client_msg_video_internal__is_json_video_stream_start_valid(cJSON *json_root);

/**
 * @brief a client wants to stream its screen or a video file to its channel
 *
 * @param cJSON* json_root -> the parsed client request
 * @param uint64 sender_client_id -> id of the client that sent the request
 *
 * @return void
 */
void client_msg__video__process_start(cJSON *json_root, uint64 sender_client_id)
{
    client_t *client = NULL_POINTER;
    cJSON *json_message_object = NULL_POINTER;
    cJSON *json_is_sound_included = NULL_POINTER;
    cstring refusal_reason = "";

    // check the spam protection
    if (base__is_request_allowed_based_on_spam_protection(sender_client_id) == FALSE)
    {
        return;
    }

    // check the start request
    if (_client_msg_video_internal__is_json_video_stream_start_valid(json_root) == FALSE)
    {
        DBG_VIDEO_CHANNEL log_info("%s", "client_msg__video__process_start request is not valid \n");
        return;
    }

    // read the message field
    json_message_object = cJSON_GetObjectItemCaseSensitive(json_root, "message");

    // lock clients and channels
    clib__write_lock(&g_clients_global_rwlock_guard);
    clib__write_lock(&g_channels_global_rwlock_guard);

    // find the client
    client = &g_clients_array[sender_client_id];

    // start the video stream
    if (base__is_current_client_request(sender_client_id) == TRUE && client->is_existing == TRUE && client->is_authenticated == TRUE)
    {
        json_is_sound_included = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_sound_included");

        if (video_channel__start(client, cJSON_GetObjectItemCaseSensitive(json_message_object, "source")->valuestring, cJSON_GetObjectItemCaseSensitive(json_message_object, "codec")->valuestring, (int64)cJSON_GetObjectItemCaseSensitive(json_message_object, "width")->valuedouble, (int64)cJSON_GetObjectItemCaseSensitive(json_message_object, "height")->valuedouble, (int64)cJSON_GetObjectItemCaseSensitive(json_message_object, "fps")->valuedouble, (boole)(cJSON_IsBool(json_is_sound_included) && cJSON_IsTrue(json_is_sound_included)), &refusal_reason) == FALSE)
        {
            // send the refusal reason
            if (clib__is_string_equal(refusal_reason, "insufficient_permissions") == TRUE)
            {
                server_msg__administration__send_permission_denied_to_single_client(client, permissions__power_name(PERMISSION_STREAM_POWER));
            }
            server_msg__video__send_refused_to_single_client(client, refusal_reason);
        }
    }

    // unlock channels and clients
    clib__unlock(&g_channels_global_rwlock_guard);
    clib__unlock(&g_clients_global_rwlock_guard);
}

/**
 * @brief the streamer ends its own stream
 *
 * @param cJSON* json_root -> the parsed client request
 * @param uint64 sender_client_id -> id of the client that sent the request
 *
 * @return void
 */
void client_msg__video__process_stop(cJSON *json_root, uint64 sender_client_id)
{
    client_t *client = NULL_POINTER;

    // lock clients and channels
    clib__write_lock(&g_clients_global_rwlock_guard);
    clib__write_lock(&g_channels_global_rwlock_guard);

    // find the client
    client = &g_clients_array[sender_client_id];

    // stop the client stream
    if (base__is_current_client_request(sender_client_id) == TRUE && client->is_existing == TRUE && client->is_authenticated == TRUE && client->is_streaming_video == TRUE && client->channel_id < g_server_settings.max_channel_count && g_channel_array[client->channel_id].video_streamer_client_id == sender_client_id)
    {
        DBG_VIDEO_CHANNEL log_info("Stopping channel video");
        video_channel__stop(client->channel_id, "stopped");
    }

    // unlock channels and clients
    clib__unlock(&g_channels_global_rwlock_guard);
    clib__unlock(&g_clients_global_rwlock_guard);
}

/**
 * @brief a viewer presses connect or disconnect on the stream of its channel
 *
 * @param cJSON* json_root -> the parsed client request, "is_watching" says which
 * @param uint64 sender_client_id -> id of the client that sent the request
 *
 * @return void
 */
void client_msg__video__process_watch(cJSON *json_root, uint64 sender_client_id)
{
    client_t *client = NULL_POINTER;
    cJSON *json_message_object = NULL_POINTER;
    cJSON *json_is_watching = NULL_POINTER;
    cstring refusal_reason = "";

    // check the message object
    json_message_object = cJSON_GetObjectItemCaseSensitive(json_root, "message");
    if (json_message_object == NULL_POINTER)
    {
        return;
    }

    // check the watching flag
    json_is_watching = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_watching");
    if (cJSON_IsBool(json_is_watching) == FALSE)
    {
        return;
    }

    // lock clients and channels
    clib__write_lock(&g_clients_global_rwlock_guard);
    clib__write_lock(&g_channels_global_rwlock_guard);

    // find the client
    client = &g_clients_array[sender_client_id];

    // ignore controls from a previous stream
    if (base__is_current_client_request(sender_client_id) && client->is_authenticated && _client_msg_video_internal__matches_viewer(json_message_object, client))
    {
        if (video_channel__set_viewer_watching(client, (boole)cJSON_IsTrue(json_is_watching), &refusal_reason) == FALSE)
        {
            DBG_VIDEO_CHANNEL log_info("Viewer request refused");
            server_msg__video__send_refused_to_single_client(client, refusal_reason);
        }
    }

    // unlock channels and clients
    clib__unlock(&g_channels_global_rwlock_guard);
    clib__unlock(&g_clients_global_rwlock_guard);
}

/**
 * @brief grants or revokes permission for a member to watch an active stream
 *
 * @param cJSON* json_root -> viewer slot, offer ID and decision from the streamer
 * @param uint64 sender_client_id -> id of the client that sent the request
 *
 * @return void
 */
void client_msg__video__process_allow_viewer(cJSON *json_root, uint64 sender_client_id)
{
    client_t *client = NULL_POINTER;
    cJSON *json_message_object = NULL_POINTER;
    cJSON *json_client_id = NULL_POINTER;
    cJSON *json_is_allowed = NULL_POINTER;
    uint64 viewer_client_id = 0;
    uint64 viewer_id = 0;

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

    // read the viewer fields
    json_client_id = cJSON_GetObjectItemCaseSensitive(json_message_object, "client_id");
    json_is_allowed = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_allowed");

    // check the viewer id
    if (g_server_settings.max_client_count == 0 || util__json_read_uint64(json_client_id, g_server_settings.max_client_count - 1, &viewer_client_id) == FALSE)
    {
        return;
    }

    // require the current offer
    if (!util__json_read_uint64(cJSON_GetObjectItemCaseSensitive(json_message_object, "viewer_id"), VIDEO_VIEWER_ID_MAX, &viewer_id) || viewer_id == 0)
    {
        return;
    }

    // check the allowed flag
    if (cJSON_IsBool(json_is_allowed) == FALSE)
    {
        return;
    }

    // lock clients and channels
    clib__write_lock(&g_clients_global_rwlock_guard);
    clib__write_lock(&g_channels_global_rwlock_guard);

    // find the client
    client = &g_clients_array[sender_client_id];

    // apply the current decision
    if (base__is_current_client_request(sender_client_id) && client->is_authenticated)
    {
        video_channel__allow_viewer(client, viewer_client_id, viewer_id, (boole)cJSON_IsTrue(json_is_allowed));
    }

    // unlock channels and clients
    clib__unlock(&g_channels_global_rwlock_guard);
    clib__unlock(&g_clients_global_rwlock_guard);
}

/**
 * @brief forwards a bounded playback report only to the sender's current streamer
 *
 * @param cJSON* json_root -> playback counters reported by the viewer
 * @param uint64 sender_client_id -> client slot associated with the sending socket
 *
 * @return void
 */
void client_msg__video__process_viewer_feedback(cJSON *json_root, uint64 sender_client_id)
{
    cJSON *message = NULL_POINTER;
    cJSON *json_rendered_frames = NULL_POINTER;
    client_t *viewer = NULL_POINTER;
    client_t *streamer = NULL_POINTER;
    uint64 viewer_id = 0;
    int64 fps = 0;
    int64 rendered_frames = -1;
    int64 dropped_frames = 0;
    int64 stall_ms = 0;
    int64 bytes_per_second = 0;

    // accept only bounded integers
    message = cJSON_GetObjectItemCaseSensitive(json_root, "message");
    if (!util__json_read_uint64(cJSON_GetObjectItemCaseSensitive(message, "viewer_id"), VIDEO_VIEWER_ID_MAX, &viewer_id) || !viewer_id || !util__json_read_int64(cJSON_GetObjectItemCaseSensitive(message, "fps"), 0, LOCAL_DEFINE__MAX_VIEWER_FPS, &fps) || !util__json_read_int64(cJSON_GetObjectItemCaseSensitive(message, "dropped_frames"), 0, LOCAL_DEFINE__MAX_VIEWER_FRAME_COUNT, &dropped_frames) || !util__json_read_int64(cJSON_GetObjectItemCaseSensitive(message, "stall_ms"), 0, LOCAL_DEFINE__MAX_VIEWER_STALL_MS, &stall_ms) || !util__json_read_int64(cJSON_GetObjectItemCaseSensitive(message, "bytes_per_second"), 0, LOCAL_DEFINE__MAX_VIEWER_BYTES_PER_SECOND, &bytes_per_second))
    {
        return;
    }

    // older viewers send only the frame rate
    json_rendered_frames = cJSON_GetObjectItemCaseSensitive(message, "rendered_frames");
    if (json_rendered_frames != NULL_POINTER && util__json_read_int64(json_rendered_frames, 0, LOCAL_DEFINE__MAX_VIEWER_FRAME_COUNT, &rendered_frames) == FALSE)
    {
        return;
    }

    // use the sender and channel recorded by the server
    clib__read_lock(&g_clients_global_rwlock_guard);
    if (base__is_current_client_request(sender_client_id) && base__is_client_valid_and_not_music_bot(sender_client_id))
    {
        viewer = &g_clients_array[sender_client_id];
        clib__read_lock(&g_channels_global_rwlock_guard);
        streamer = video_channel__try_accept_viewer_feedback(viewer, viewer_id);
        if (streamer)
        {
            server_msg__video__send_viewer_feedback_to_single_client(streamer, viewer, fps, rendered_frames, dropped_frames, stall_ms, bytes_per_second);
        }
        clib__unlock(&g_channels_global_rwlock_guard);
    }
    clib__unlock(&g_clients_global_rwlock_guard);
}

/**
 * @brief forwards a viewer's request for a complete frame within the streamer's rate limit
 *
 * @param cJSON* json_root -> the parsed client request
 * @param uint64 sender_client_id -> id of the client that sent the request
 *
 * @return void
 */
void client_msg__video__process_keyframe_request(cJSON *json_root, uint64 sender_client_id)
{
    client_t *client = NULL_POINTER;

    // lock clients and channels
    clib__write_lock(&g_clients_global_rwlock_guard);
    clib__write_lock(&g_channels_global_rwlock_guard);

    // find the client
    client = &g_clients_array[sender_client_id];

    // forward the keyframe request
    if (base__is_current_client_request(sender_client_id) == TRUE && client->is_existing == TRUE && client->is_authenticated == TRUE)
    {
        video_channel__forward_keyframe_request(client);
    }

    // unlock channels and clients
    clib__unlock(&g_channels_global_rwlock_guard);
    clib__unlock(&g_clients_global_rwlock_guard);
}

/**
 * @brief checks whether a watch request belongs to this stream
 *
 * @param const cJSON* message -> request that may include a viewer ID
 * @param const client_t* viewer -> current occupant of the viewer slot
 *
 * @attention the caller holds the clients lock
 *
 * @return boole -> TRUE for a matching ID or an older client without the field
 */
static boole _client_msg_video_internal__matches_viewer(const cJSON *message, const client_t *viewer)
{
    const cJSON *field = NULL_POINTER;
    uint64 viewer_id = 0;

    // older clients send only the original control fields
    field = cJSON_GetObjectItemCaseSensitive(message, "viewer_id");
    if (!field)
    {
        return TRUE;
    }

    return util__json_read_uint64(field, VIDEO_VIEWER_ID_MAX, &viewer_id) && viewer_id != 0 && viewer_id == viewer->video_viewer_id;
}

/**
 * @brief validates the video source, codec, dimensions, frame rate and optional audio flag
 *
 * @param cJSON* json_root -> the parsed client request
 *
 * @return boole -> TRUE when every field is present and sane
 */
static boole _client_msg_video_internal__is_json_video_stream_start_valid(cJSON *json_root)
{
    cJSON *json_message_object = NULL_POINTER;
    cJSON *json_source = NULL_POINTER;
    cJSON *json_codec = NULL_POINTER;
    cJSON *json_width = NULL_POINTER;
    cJSON *json_height = NULL_POINTER;
    cJSON *json_fps = NULL_POINTER;
    cJSON *json_is_sound_included = NULL_POINTER;
    uint64 codec_length = 0;
    int64 validated_dimension = 0;
    uint64 i = 0;
    char c = 0;

    // check the message object
    json_message_object = cJSON_GetObjectItemCaseSensitive(json_root, "message");
    if (json_message_object == NULL_POINTER)
    {
        return FALSE;
    }

    // check the source field
    json_source = cJSON_GetObjectItemCaseSensitive(json_message_object, "source");
    if (cJSON_IsString(json_source) == FALSE || json_source->valuestring == NULL_POINTER)
    {
        return FALSE;
    }

    // allow screen or file
    if (clib__is_string_equal(json_source->valuestring, "screen") == FALSE && clib__is_string_equal(json_source->valuestring, "file") == FALSE)
    {
        return FALSE;
    }

    // check the codec field
    json_codec = cJSON_GetObjectItemCaseSensitive(json_message_object, "codec");
    if (cJSON_IsString(json_codec) == FALSE || json_codec->valuestring == NULL_POINTER)
    {
        return FALSE;
    }

    // check the codec length
    codec_length = clib__utf8_string_length(json_codec->valuestring);
    if (codec_length == 0 || codec_length >= VIDEO_STREAM_CODEC_MAX_LENGTH)
    {
        return FALSE;
    }

    // accept only supported WebCodecs codec names
    for (i = 0; i < codec_length; i++)
    {
        c = json_codec->valuestring[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.')
        {
            continue;
        }
        return FALSE;
    }

    // read width, height, fps
    json_width = cJSON_GetObjectItemCaseSensitive(json_message_object, "width");
    json_height = cJSON_GetObjectItemCaseSensitive(json_message_object, "height");
    json_fps = cJSON_GetObjectItemCaseSensitive(json_message_object, "fps");

    // check the width
    if (util__json_read_int64(json_width, 16, VIDEO_STREAM_MAX_DIMENSION, &validated_dimension) == FALSE)
    {
        return FALSE;
    }

    // check the height
    if (util__json_read_int64(json_height, 16, VIDEO_STREAM_MAX_DIMENSION, &validated_dimension) == FALSE)
    {
        return FALSE;
    }

    // check the frame rate
    if (util__json_read_int64(json_fps, 1, VIDEO_STREAM_MAX_FPS, &validated_dimension) == FALSE)
    {
        return FALSE;
    }

    // optional: a client from before the stream sound never sends it, which means "no sound"
    json_is_sound_included = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_sound_included");
    if (json_is_sound_included != NULL_POINTER && cJSON_IsBool(json_is_sound_included) == FALSE)
    {
        return FALSE;
    }

    return TRUE;
}
