// this file manages channel streams and their viewers

#include "../definitions.h"
#include "../../third-party/dave-g-json/cJSON.h"
#include "../base.h"
#include "../../third-party/rxi-log/log.h"
#include "../clib/clib.h"
#include "../memory_manager.h"
#include "../msg/server/server_msg.h"
#include "audio_channel.h"
#include "../video_webrtc.h"
#include "../util.h"
#include "video_channel.h"
#include "permissions.h"
#include "../video_websocket.h"
#include "../crypto/crypto_media.h"

// local defines
#define LOCAL_DEFINE__VIEWER_FEEDBACK_INTERVAL_MS 2000

// hold the clients and channels write locks when changing a stream or viewer
// the relay locks clients, channels and WebRTC peers in that order

// static function declarations
static void _video_channel_internal__announce_viewer_state(channel_t *channel, uint64 viewer_client_id, uint64 viewer_id, boole is_watching);
static void _video_channel_internal__reset_viewer_state(client_t *viewer);
static void _video_channel_internal__revoke_viewer(client_t *client, client_t *streamer);
static void _video_channel_internal__assign_viewer_id(client_t *viewer);

// file globals
static uint64 g_video_viewer_id = 0;

/**
 * @brief starts a stream and offers it to current channel members
 *
 * @param client_t* streamer -> client starting the stream
 * @param cstring source -> screen or file source
 * @param cstring codec -> announced WebCodecs codec string
 * @param int64 width -> encoded frame width
 * @param int64 height -> encoded frame height
 * @param int64 fps -> target frame rate
 * @param boole is_sound_included -> whether audio accompanies the video
 * @param cstring* out_refusal_reason -> receives a reason code on refusal
 *
 * @attention the caller checks server and channel switches and channel availability
 *
 * @return boole -> TRUE if the stream started, otherwise FALSE
 */
boole video_channel__start(client_t *streamer, cstring source, cstring codec, int64 width, int64 height, int64 fps, boole is_sound_included, cstring *out_refusal_reason)
{
    channel_t *channel = NULL_POINTER;
    client_t *member = NULL_POINTER;
    uint64 i = 0;

    // clear the refusal reason
    *out_refusal_reason = "";

    // check the streamer
    if (streamer == NULL_POINTER || streamer->is_existing == FALSE || streamer->is_authenticated == FALSE || streamer->is_music_bot == TRUE || streamer->is_idle == TRUE)
    {
        *out_refusal_reason = "not_allowed";
        return FALSE;
    }

    // check the channel id
    if (streamer->channel_id >= g_server_settings.max_channel_count)
    {
        *out_refusal_reason = "not_allowed";
        return FALSE;
    }

    // find the channel
    channel = &g_channel_array[streamer->channel_id];

    // check the channel
    if (channel->is_existing == FALSE)
    {
        *out_refusal_reason = "not_allowed";
        return FALSE;
    }

    // check the server setting
    if (g_server_settings.is_video_streaming_active == FALSE)
    {
        *out_refusal_reason = "disabled";
        return FALSE;
    }

    // check the channel setting
    if (channel->is_video_stream_enabled == FALSE)
    {
        *out_refusal_reason = "channel_disabled";
        return FALSE;
    }

    // check the stream power
    if (permissions__can_use_channel(streamer, channel, PERMISSION_STREAM_POWER) == FALSE)
    {
        *out_refusal_reason = "insufficient_permissions";
        return FALSE;
    }

    // only the current streamer may replace the active stream
    if (channel->is_video_stream_active == TRUE)
    {
        if (channel->video_streamer_client_id == streamer->client_id)
        {
            video_channel__stop(channel->channel_id, "restarted");
        }
        else
        {
            *out_refusal_reason = "busy";
            return FALSE;
        }
    }

    // store the stream data
    streamer->is_streaming_video = TRUE;
    clib__null_memory(streamer->video_stream_source, VIDEO_STREAM_SOURCE_MAX_LENGTH);
    clib__string_copy(streamer->video_stream_source, sizeof(streamer->video_stream_source), source);
    clib__null_memory(streamer->video_stream_codec, VIDEO_STREAM_CODEC_MAX_LENGTH);
    clib__string_copy(streamer->video_stream_codec, sizeof(streamer->video_stream_codec), codec);
    streamer->video_stream_width = width;
    streamer->video_stream_height = height;
    streamer->video_stream_fps = fps;
    streamer->is_video_stream_sound_included = is_sound_included;
    streamer->timestamp_last_video_keyframe_request_forwarded_ms = 0;
    _video_channel_internal__reset_viewer_state(streamer);

    // set the channel stream
    channel->is_video_stream_active = TRUE;
    channel->video_streamer_client_id = streamer->client_id;

    DBG_VIDEO_CHANNEL log_info("%s", "channel stream started");

    // allow current members but wait for each one to accept the stream
    server_msg__video__send_state_to_clients_in_same_channel(channel->channel_id, TRUE, streamer->client_id, "started");

    // send offers to members
    for (i = 0; i < g_server_settings.max_client_count; i++)
    {
        member = &g_clients_array[i];

        // check the client state
        if (member->is_existing == FALSE || member->is_authenticated == FALSE || member->is_music_bot == TRUE || member->is_idle == TRUE)
        {
            continue;
        }

        // skip streamer, other channels
        if (member->channel_id != channel->channel_id || member->client_id == streamer->client_id)
        {
            continue;
        }

        // allow the member
        _video_channel_internal__assign_viewer_id(member);
        member->is_video_viewer_allowed = TRUE;
        member->is_video_viewer_watching = FALSE;

        // send the offer
        server_msg__video__send_offer_to_single_client(member, streamer);
    }

    return TRUE;
}

/**
 * @brief ends the channel stream, clears viewer permissions and announces the reason
 *
 * @param uint64 channel_id -> the channel
 * @param cstring reason -> a short reason code for the viewers' popups ("stopped", "streamer_left", "disabled", ...)
 *
 * @return void
 */
void video_channel__stop(uint64 channel_id, cstring reason)
{
    channel_t *channel = NULL_POINTER;
    client_t *member = NULL_POINTER;
    uint64 streamer_client_id = 0;
    uint64 i = 0;

    // check the channel id
    if (channel_id >= g_server_settings.max_channel_count)
    {
        return;
    }

    // find the channel
    channel = &g_channel_array[channel_id];

    // nothing to stop
    if (channel->is_video_stream_active == FALSE)
    {
        return;
    }

    // copy the streamer id
    streamer_client_id = channel->video_streamer_client_id;

    DBG_VIDEO_CHANNEL log_info("%s", "channel stream stopped");

    // reset the channel members
    for (i = 0; i < g_server_settings.max_client_count; i++)
    {
        member = &g_clients_array[i];

        // skip other clients
        if (member->is_existing == FALSE || member->channel_id != channel_id)
        {
            continue;
        }

        // clear the video queue
        video_websocket__clear_queue(member);

        // the stream update already tells the sender
        _video_channel_internal__reset_viewer_state(member);

        // clear the stream data
        if (member->client_id == streamer_client_id)
        {
            member->is_streaming_video = FALSE;
            clib__null_memory(member->video_stream_source, VIDEO_STREAM_SOURCE_MAX_LENGTH);
            clib__null_memory(member->video_stream_codec, VIDEO_STREAM_CODEC_MAX_LENGTH);
            member->video_stream_width = 0;
            member->video_stream_height = 0;
            member->video_stream_fps = 0;
            member->is_video_stream_sound_included = FALSE;
        }
    }

    // clear the channel stream
    channel->is_video_stream_active = FALSE;
    channel->video_streamer_client_id = 0;

    // send the stream state
    server_msg__video__send_state_to_clients_in_same_channel(channel_id, FALSE, streamer_client_id, reason);
}

/**
 * @brief stops streams whose sender no longer meets the channel's required stream power
 *
 * @attention the caller holds only the clients write lock
 *
 * @return void
 */
void video_channel__apply_permission_changes(void)
{
    uint64 i = 0;
    channel_t *channel = NULL_POINTER;
    client_t *streamer = NULL_POINTER;

    // permission system is off
    if (g_server_settings.is_permission_system_enabled == FALSE)
    {
        return;
    }

    // lock the channels
    clib__write_lock(&g_channels_global_rwlock_guard);

    // check every streamer
    for (i = 0; i < g_server_settings.max_client_count; i++)
    {
        // skip clients not streaming
        streamer = &g_clients_array[i];
        if (streamer->is_existing == FALSE || streamer->is_authenticated == FALSE || streamer->is_streaming_video == FALSE || streamer->channel_id >= g_server_settings.max_channel_count)
        {
            continue;
        }

        // check the channel stream
        channel = &g_channel_array[streamer->channel_id];
        if (channel->is_existing == FALSE || channel->is_video_stream_active == FALSE || channel->video_streamer_client_id != streamer->client_id)
        {
            continue;
        }

        // power is still enough
        if (permissions__can_use_channel(streamer, channel, PERMISSION_STREAM_POWER) == TRUE)
        {
            continue;
        }

        // stop the stream
        server_msg__administration__send_permission_denied_to_single_client(streamer, permissions__power_name(PERMISSION_STREAM_POWER));
        video_channel__stop(channel->channel_id, "insufficient_permissions");
    }

    // unlock the channels
    clib__unlock(&g_channels_global_rwlock_guard);
}

/**
 * @brief ends every running stream, used when the admin switches video streaming off server wide
 *
 * @param cstring reason -> the reason code sent to every channel
 *
 * @return void
 */
void video_channel__stop_all(cstring reason)
{
    uint64 i = 0;

    // stop every active stream
    for (i = 0; i < g_server_settings.max_channel_count; i++)
    {
        if (g_channel_array[i].is_existing == TRUE && g_channel_array[i].is_video_stream_active == TRUE)
        {
            video_channel__stop(i, reason);
        }
    }
}

/**
 * @brief stops an active stream when the channel disables video
 *
 * @param uint64 channel_id -> the edited channel
 *
 * @return void
 */
void video_channel__process_channel_toggle_changed(uint64 channel_id)
{
    // check the channel id
    if (channel_id >= g_server_settings.max_channel_count)
    {
        return;
    }

    // stop the disabled stream
    if (g_channel_array[channel_id].is_video_stream_enabled == FALSE && g_channel_array[channel_id].is_video_stream_active == TRUE)
    {
        video_channel__stop(channel_id, "channel_disabled");
    }
}

/**
 * @brief ends a departing client's stream or updates the viewer count
 *
 * @param client_t* client -> the leaving client
 * @param uint64 old_channel_id -> the channel it leaves, anything out of range (idle's -2) is ignored
 *
 * @attention hold the clients and channels write locks and call before changing the channel ID
 *
 * @return void
 */
void video_channel__process_client_leaving_channel(client_t *client, uint64 old_channel_id)
{
    channel_t *channel = NULL_POINTER;

    // check arguments
    if (client == NULL_POINTER || old_channel_id >= g_server_settings.max_channel_count)
    {
        return;
    }

    // no packet of the old channel follows the client over its video socket
    video_websocket__clear_queue(client);

    // find the channel
    channel = &g_channel_array[old_channel_id];

    // no stream is active
    if (channel->is_video_stream_active == FALSE)
    {
        _video_channel_internal__reset_viewer_state(client);
        return;
    }

    // stop when streamer leaves
    if (channel->video_streamer_client_id == client->client_id)
    {
        video_channel__stop(old_channel_id, "streamer_left");
        return;
    }

    // remove the viewer
    _video_channel_internal__revoke_viewer(client, base__is_client_valid(channel->video_streamer_client_id) ? &g_clients_array[channel->video_streamer_client_id] : NULL_POINTER);
}

/**
 * @brief asks the streamer whether a new channel member may watch
 *
 * @param client_t* client -> the arriving client
 *
 * @attention call after changing the client channel ID
 *
 * @return void
 */
void video_channel__process_client_joined_channel(client_t *client)
{
    channel_t *channel = NULL_POINTER;

    // check the client
    if (client == NULL_POINTER || client->is_music_bot == TRUE || client->channel_id >= g_server_settings.max_channel_count)
    {
        return;
    }

    // discard previous permission
    _video_channel_internal__reset_viewer_state(client);

    // find the channel
    channel = &g_channel_array[client->channel_id];

    // check the stream
    if (channel->is_existing == FALSE || channel->is_video_stream_active == FALSE || channel->video_streamer_client_id == client->client_id)
    {
        return;
    }

    // check the streamer
    if (base__is_client_valid(channel->video_streamer_client_id) == FALSE)
    {
        return;
    }

    // send the viewer request
    _video_channel_internal__assign_viewer_id(client);
    server_msg__video__send_viewer_request_to_single_client(&g_clients_array[channel->video_streamer_client_id], client);
}

/**
 * @brief updates a permitted viewer's connection and notifies the streamer and allowed members
 *
 * @param client_t* viewer -> the client asking
 * @param boole is_watching -> TRUE to start receiving frames, FALSE to stop
 * @param cstring* out_refusal_reason -> set to a short reason code for the clients when FALSE comes back
 *
 * @attention the caller holds the clients and channels write locks
 *
 * @return boole -> TRUE when the request was applied
 */
boole video_channel__set_viewer_watching(client_t *viewer, boole is_watching, cstring *out_refusal_reason)
{
    channel_t *channel = NULL_POINTER;

    // clear the refusal reason
    *out_refusal_reason = "";

    // check the viewer
    if (viewer == NULL_POINTER || viewer->is_authenticated == FALSE || viewer->is_music_bot == TRUE || viewer->channel_id >= g_server_settings.max_channel_count)
    {
        *out_refusal_reason = "not_allowed";
        return FALSE;
    }

    // find the channel
    channel = &g_channel_array[viewer->channel_id];

    // check the stream
    if (channel->is_existing == FALSE || channel->is_video_stream_active == FALSE || channel->video_streamer_client_id == viewer->client_id)
    {
        *out_refusal_reason = "no_stream";
        return FALSE;
    }

    // check the streamer
    if (base__is_client_valid(channel->video_streamer_client_id) == FALSE)
    {
        *out_refusal_reason = "no_stream";
        return FALSE;
    }

    // refuse viewers not allowed
    if (is_watching == TRUE && viewer->is_video_viewer_allowed == FALSE)
    {
        *out_refusal_reason = "not_allowed";
        return FALSE;
    }

    // nothing to change
    if (viewer->is_video_viewer_watching == is_watching)
    {
        return TRUE;
    }

    // store the new state
    viewer->is_video_viewer_watching = is_watching;

    DBG_VIDEO_CHANNEL log_info("%s", "updated a viewer connection");

    // report the viewer state
    _video_channel_internal__announce_viewer_state(channel, viewer->client_id, viewer->video_viewer_id, is_watching);

    return TRUE;
}

/**
 * @brief sends a viewing offer or revokes the viewer's access
 *
 * @param client_t* streamer -> the client answering, it must be the streamer of its channel
 * @param uint64 viewer_client_id -> the member the answer is about
 * @param uint64 viewer_id -> current request or offer for that member
 * @param boole is_allowed -> the answer
 *
 * @attention the caller holds the clients and channels write locks
 *
 * @return boole -> TRUE when the answer was applied
 */
boole video_channel__allow_viewer(client_t *streamer, uint64 viewer_client_id, uint64 viewer_id, boole is_allowed)
{
    channel_t *channel = NULL_POINTER;
    client_t *viewer = NULL_POINTER;

    // check the streamer
    if (streamer == NULL_POINTER || streamer->is_streaming_video == FALSE || streamer->channel_id >= g_server_settings.max_channel_count)
    {
        return FALSE;
    }

    // find the channel
    channel = &g_channel_array[streamer->channel_id];

    // check the stream
    if (channel->is_video_stream_active == FALSE || channel->video_streamer_client_id != streamer->client_id)
    {
        return FALSE;
    }

    // check the viewer id
    if (viewer_client_id == streamer->client_id || base__is_client_valid_and_not_music_bot(viewer_client_id) == FALSE)
    {
        return FALSE;
    }

    // find the viewer
    viewer = &g_clients_array[viewer_client_id];

    // match the current offer
    if (viewer_id == 0 || viewer->video_viewer_id != viewer_id)
    {
        return FALSE;
    }

    // check the viewer channel
    if (viewer->channel_id != streamer->channel_id || viewer->is_idle == TRUE)
    {
        return FALSE;
    }

    DBG_VIDEO_CHANNEL log_info("%s", "received a viewer access decision");

    // allow or remove viewer
    if (is_allowed == TRUE)
    {
        // ignore repeated approvals
        if (viewer->is_video_viewer_allowed)
        {
            return TRUE;
        }

        viewer->is_video_viewer_allowed = TRUE;
        viewer->is_video_viewer_watching = FALSE;
        server_msg__video__send_offer_to_single_client(viewer, streamer);
    }
    else
    {
        // discard video waiting for this viewer
        video_websocket__clear_queue(viewer);

        // tell the viewer why the stream stopped
        _video_channel_internal__revoke_viewer(viewer, streamer);
        server_msg__video__send_refused_to_single_client(viewer, "revoked");
    }

    return TRUE;
}

/**
 * @brief accepts a current playback report and records its arrival time
 *
 * @param client_t* viewer -> authenticated sender of the report
 * @param uint64 viewer_id -> viewing permission issued for this stream
 *
 * @attention hold the clients and channels read locks through delivery
 *
 * @return client_t* -> borrowed streamer while both locks are held or NULL_POINTER if rejected
 */
client_t *video_channel__try_accept_viewer_feedback(client_t *viewer, uint64 viewer_id)
{
    channel_t *channel = NULL_POINTER;
    client_t *streamer = NULL_POINTER;
    uint64 now_ms = 0;
    uint64 previous_ms = 0;

    // check the viewer slot
    if (viewer == NULL_POINTER || viewer_id == 0 || viewer->video_viewer_id != viewer_id)
    {
        return NULL_POINTER;
    }

    // require active playback
    if (!viewer->is_video_viewer_allowed || !viewer->is_video_viewer_watching || viewer->is_idle || viewer->channel_id >= g_server_settings.max_channel_count)
    {
        return NULL_POINTER;
    }

    // resolve the streamer from the channel
    channel = &g_channel_array[viewer->channel_id];
    if (!channel->is_existing || !channel->is_video_stream_active || !base__is_client_valid_and_not_music_bot(channel->video_streamer_client_id))
    {
        return NULL_POINTER;
    }

    streamer = &g_clients_array[channel->video_streamer_client_id];
    if (streamer == viewer || !streamer->is_streaming_video || streamer->is_idle || streamer->channel_id != viewer->channel_id)
    {
        return NULL_POINTER;
    }

    // keep feedback independent of the chat action cooldown
    previous_ms = atomic_load_explicit(&viewer->timestamp_last_video_feedback_ms, memory_order_relaxed);
    if (!util__get_monotonic_ms(&now_ms))
    {
        return NULL_POINTER;
    }
    if (previous_ms && (now_ms < previous_ms || now_ms - previous_ms < LOCAL_DEFINE__VIEWER_FEEDBACK_INTERVAL_MS))
    {
        return NULL_POINTER;
    }

    // claim one interval without a global write lock
    if (!atomic_compare_exchange_strong_explicit(&viewer->timestamp_last_video_feedback_ms, &previous_ms, now_ms, memory_order_relaxed, memory_order_relaxed))
    {
        return NULL_POINTER;
    }

    // log only the first sample for this permission
    if (!previous_ms)
    {
        DBG_VIDEO_CHANNEL log_info("Viewer playback reports started");
    }

    return streamer;
}

/**
 * @brief limits keyframe requests from all viewers to one per configured interval
 *
 * @param client_t* viewer -> the client asking
 *
 * @return void
 */
void video_channel__forward_keyframe_request(client_t *viewer)
{
    channel_t *channel = NULL_POINTER;
    client_t *streamer = NULL_POINTER;
    uint64 now_ms = 0;

    // check the viewer
    if (viewer == NULL_POINTER || viewer->is_video_viewer_watching == FALSE || viewer->channel_id >= g_server_settings.max_channel_count)
    {
        return;
    }

    // find the channel
    channel = &g_channel_array[viewer->channel_id];

    // check the stream
    if (channel->is_video_stream_active == FALSE || base__is_client_valid(channel->video_streamer_client_id) == FALSE)
    {
        return;
    }

    // read streamer and time
    streamer = &g_clients_array[channel->video_streamer_client_id];
    now_ms = util__get_timestamp_ms();

    // limit the request rate
    if (now_ms - streamer->timestamp_last_video_keyframe_request_forwarded_ms < VIDEO_KEYFRAME_REQUEST_MIN_INTERVAL_MS)
    {
        return;
    }

    // send to the streamer
    streamer->timestamp_last_video_keyframe_request_forwarded_ms = now_ms;
    server_msg__video__send_keyframe_request_to_single_client(streamer);
}

/**
 * @brief stops streaming or watching after transport loss unless a video WebSocket remains
 *
 * @param uint64 client_id -> client whose transport was lost
 *
 * @note viewer permission remains available for reconnection
 *
 * @attention the caller holds the clients and channels write locks
 *
 * @return void
 */
void video_channel__process_transport_lost(uint64 client_id)
{
    client_t *client = NULL_POINTER;
    channel_t *channel = NULL_POINTER;

    // check the client id
    if (base__is_client_valid(client_id) == FALSE)
    {
        return;
    }

    // find the client
    client = &g_clients_array[client_id];

    // the video websocket still carries this stream
    if (client->is_video_websocket_authenticated == TRUE)
    {
        return;
    }

    // client has no channel
    if (client->channel_id >= g_server_settings.max_channel_count)
    {
        client->is_video_viewer_watching = FALSE;
        return;
    }

    // find the channel
    channel = &g_channel_array[client->channel_id];

    // stop the stream
    if (channel->is_video_stream_active == TRUE && channel->video_streamer_client_id == client_id)
    {
        video_channel__stop(client->channel_id, "streamer_transport_lost");
        return;
    }

    // report the stopped viewer
    if (client->is_video_viewer_watching == TRUE)
    {
        client->is_video_viewer_watching = FALSE;
        _video_channel_internal__announce_viewer_state(channel, client_id, client->video_viewer_id, FALSE);
    }
}

/**
 * @brief relays a video packet to authorized viewers while preserving channel encryption
 *
 * @param uint64 sender_id -> sending client's slot
 * @param ws_cli_conn_t* socket -> incoming video WebSocket, or NULL for a data channel
 * @param int32 data_channel -> incoming data channel handle, or zero for a WebSocket
 * @param const uint8* data -> received packet
 * @param uint64 size -> packet length in bytes
 *
 * @attention holds the clients, channels and peers read locks during relay
 *
 * @return void
 */
void video_channel__relay_packet(uint64 sender_id, ws_cli_conn_t *socket, int32 data_channel, const uint8 *data, uint64 size)
{
    uint8 body[WS_VIDEO_FRAME_MAX] = { 0 };
    uint8 frame[WS_VIDEO_FRAME_MAX] = { 0 };
    uint64 body_size = 0;
    uint64 frame_size = 0;
    client_t *sender = NULL_POINTER;
    client_t *receiver = NULL_POINTER;
    channel_t *channel = NULL_POINTER;
    uint64 channel_id = 0;
    uint64 i = 0;

    // check id and size
    if (sender_id >= g_server_settings.max_client_count || size <= MEDIA_FRAME_OVERHEAD || size > WS_VIDEO_FRAME_MAX)
    {
        return;
    }

    // lock clients, channels and peers
    clib__read_lock(&g_clients_global_rwlock_guard);
    clib__read_lock(&g_channels_global_rwlock_guard);
    clib__read_lock(&g_webrtc_peers_rwlock_guard);

    // check the sender
    sender = &g_clients_array[sender_id];
    channel_id = sender->channel_id;
    if (sender->is_existing == FALSE || sender->is_authenticated == FALSE || sender->is_idle == TRUE || sender->is_streaming_video == FALSE || channel_id >= g_server_settings.max_channel_count)
    {
        goto done;
    }

    // find the channel
    channel = &g_channel_array[channel_id];

    // check both server and channel settings for this stream
    if (g_server_settings.is_video_streaming_active == FALSE || channel->is_existing == FALSE || channel->is_video_stream_enabled == FALSE || channel->is_video_stream_active == FALSE || channel->video_streamer_client_id != sender_id)
    {
        goto done;
    }

    // check the stream power
    if (permissions__can_use_channel(sender, channel, PERMISSION_STREAM_POWER) == FALSE)
    {
        goto done;
    }

    // a packet from a replaced socket or data channel of a reused slot is dropped
    if (socket != NULL_POINTER)
    {
        if (g_server_settings.is_audio_over_websocket_allowed == FALSE || video_websocket__owns_socket(sender, socket) == FALSE)
        {
            goto done;
        }
    }
    else if (video_webrtc__is_data_channel_current(sender_id, data_channel) == FALSE)
    {
        goto done;
    }

    // decrypt the packet
    body_size = crypto_media__decrypt_from_client(sender, MEDIA_STREAM_VIDEO, data, size, body, sizeof(body));
    if (body_size == 0)
    {
        goto done;
    }

    // send to every viewer
    for (i = 0; i < g_server_settings.max_client_count; i++)
    {
        // skip clients not watching
        receiver = &g_clients_array[i];
        if (i == sender_id || receiver->is_existing == FALSE || receiver->is_authenticated == FALSE || receiver->is_idle == TRUE || receiver->is_music_bot == TRUE || receiver->channel_id != channel_id || receiver->is_video_viewer_allowed == FALSE || receiver->is_video_viewer_watching == FALSE)
        {
            continue;
        }

        // use the video websocket
        if (receiver->is_video_websocket_authenticated == TRUE)
        {
            frame_size = crypto_media__encrypt_for_client(receiver, MEDIA_STREAM_VIDEO, body, body_size, frame, sizeof(frame));
            if (frame_size > 0)
            {
                video_websocket__send(receiver, frame, frame_size);
            }
            continue;
        }

        // check the data channel
        if (video_webrtc__can_send(i) == FALSE)
        {
            continue;
        }

        // send over data channel
        frame_size = crypto_media__encrypt_for_client(receiver, MEDIA_STREAM_VIDEO, body, body_size, frame, sizeof(frame));
        if (frame_size > 0)
        {
            video_webrtc__send(i, frame, frame_size);
        }
    }
done:
    // unlock peers, channels and clients
    clib__unlock(&g_webrtc_peers_rwlock_guard);
    clib__unlock(&g_channels_global_rwlock_guard);
    clib__unlock(&g_clients_global_rwlock_guard);
}

/**
 * @brief reports a viewer joining or leaving to the streamer and allowed members
 *
 * @param channel_t* channel -> the channel of the stream
 * @param uint64 viewer_client_id -> client slot of the viewer
 * @param uint64 viewer_id -> viewing permission associated with this change
 * @param boole is_watching -> TRUE when it started watching, FALSE when it stopped
 *
 * @attention the caller holds the clients and channels write locks
 *
 * @return void
 */
static void _video_channel_internal__announce_viewer_state(channel_t *channel, uint64 viewer_client_id, uint64 viewer_id, boole is_watching)
{
    client_t *member = NULL_POINTER;
    uint64 i = 0;

    // check the stream
    if (channel == NULL_POINTER || channel->is_video_stream_active == FALSE || base__is_client_valid(channel->video_streamer_client_id) == FALSE)
    {
        return;
    }

    // send to allowed members
    for (i = 0; i < g_server_settings.max_client_count; i++)
    {
        member = &g_clients_array[i];

        // skip other clients
        if (member->is_existing == FALSE || member->is_authenticated == FALSE || member->is_music_bot == TRUE || member->channel_id != channel->channel_id)
        {
            continue;
        }

        // skip members not allowed
        if (member->client_id != channel->video_streamer_client_id && member->is_video_viewer_allowed == FALSE)
        {
            continue;
        }

        // send the viewer state
        server_msg__video__send_viewer_state_to_single_client(member, viewer_client_id, viewer_id, is_watching);
    }
}

/**
 * @brief clears viewing permission and playback state without sending messages
 *
 * @param client_t* viewer -> borrowed client slot
 *
 * @attention the caller holds the clients write lock
 *
 * @return void
 */
static void _video_channel_internal__reset_viewer_state(client_t *viewer)
{
    viewer->is_video_viewer_allowed = FALSE;
    viewer->is_video_viewer_watching = FALSE;
    viewer->video_viewer_id = 0;
    atomic_store_explicit(&viewer->timestamp_last_video_feedback_ms, 0, memory_order_relaxed);
}

/**
 * @brief withdraws a pending request or announces a viewer leaving
 *
 * @param client_t* client -> borrowed viewer slot
 * @param client_t* streamer -> borrowed streamer slot or NULL_POINTER when no announcement is needed
 *
 * @attention the caller holds the clients and channels write locks
 *
 * @return void
 */
static void _video_channel_internal__revoke_viewer(client_t *client, client_t *streamer)
{
    boole was_watching = FALSE;
    boole was_pending = FALSE;
    uint64 viewer_id = 0;

    // retain the departing ID
    was_watching = client->is_video_viewer_watching;
    viewer_id = client->video_viewer_id;
    was_pending = viewer_id != 0 && !client->is_video_viewer_allowed;
    _video_channel_internal__reset_viewer_state(client);

    // withdraw pending requests
    if (was_pending && streamer != NULL_POINTER)
    {
        server_msg__video__send_viewer_state_to_single_client(streamer, client->client_id, viewer_id, FALSE);
    }

    // notify remaining viewers
    if (was_watching && streamer != NULL_POINTER && streamer->channel_id < g_server_settings.max_channel_count)
    {
        _video_channel_internal__announce_viewer_state(&g_channel_array[streamer->channel_id], client->client_id, viewer_id, FALSE);
    }
}

/**
 * @brief assigns a fresh viewing permission when a stream starts or a member joins
 *
 * @param client_t* viewer -> member receiving the offer or awaiting approval
 *
 * @attention the caller holds the clients write lock
 *
 * @return void
 */
static void _video_channel_internal__assign_viewer_id(client_t *viewer)
{
    // reserve zero for clients without a current offer
    if (g_video_viewer_id == VIDEO_VIEWER_ID_MAX)
    {
        g_video_viewer_id = 0;
    }
    viewer->video_viewer_id = ++g_video_viewer_id;
    atomic_store_explicit(&viewer->timestamp_last_video_feedback_ms, 0, memory_order_relaxed);
}
