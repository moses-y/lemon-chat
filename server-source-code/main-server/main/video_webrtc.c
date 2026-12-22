// this file manages video connections over WebRTC

#include "definitions.h"
#include "../third-party/dave-g-json/cJSON.h"
#include "base.h"
#include "../third-party/libdatachannel-0.25.0/include/rtc/rtc.h"
#include "../third-party/rxi-log/log.h"
#include "clib/clib.h"
#include "audio_webrtc.h"
#include "video_webrtc.h"
#include "core/video_channel.h"
#include "util.h"

// static function declarations
static void RTC_API _video_webrtc_internal__datachannel_on_open_callback(int32 id, void *ptr);
static void RTC_API _video_webrtc_internal__datachannel_on_closed_callback(int32 id, void *ptr);
static void RTC_API _video_webrtc_internal__datachannel_on_message_callback(int32 id, const char *message, int32 size, void *ptr);
static void RTC_API _video_webrtc_internal__datachannel_on_error_callback(int32 id, const char *error, void *ptr);

/**
 * @brief creates an ordered video channel that stops retrying packets after 250 milliseconds
 *
 * @param webrtc_peer_t* peer -> peer that receives the new video handle and callbacks
 *
 * @attention the caller holds the WebRTC peers write lock. Failure leaves the video handle empty. The audio channel remains usable
 *
 * @return void
 */
void video_webrtc__create_data_channel(webrtc_peer_t *peer)
{
    rtcDataChannelInit video_init;

    // set the channel options
    clib__null_memory(&video_init, sizeof(rtcDataChannelInit));
    video_init.reliability.unreliable = TRUE;
    video_init.reliability.unordered = FALSE;
    video_init.reliability.maxPacketLifeTime = 250;

    // create the data channel
    peer->video_data_channel_handle = rtcCreateDataChannelEx(peer->peer_connection_handle, VIDEO_DATACHANNEL_LABEL, &video_init);
    peer->is_video_channel_connected = FALSE;

    // set callbacks on success
    if (peer->video_data_channel_handle <= 0)
    {
        log_info("%s %d %s", "rtcCreateDataChannelEx for the video channel failed with", peer->video_data_channel_handle, "\n");
        peer->video_data_channel_handle = 0;
    }
    else
    {
        rtcSetOpenCallback(peer->video_data_channel_handle, _video_webrtc_internal__datachannel_on_open_callback);
        rtcSetClosedCallback(peer->video_data_channel_handle, _video_webrtc_internal__datachannel_on_closed_callback);
        rtcSetMessageCallback(peer->video_data_channel_handle, _video_webrtc_internal__datachannel_on_message_callback);
        rtcSetErrorCallback(peer->video_data_channel_handle, _video_webrtc_internal__datachannel_on_error_callback);
    }
}

/**
 * @brief checks whether the client has an open video data channel
 *
 * @param uint64 client_id -> valid index of the client's WebRTC peer
 *
 * @attention the caller holds the WebRTC peers read lock
 *
 * @return boole -> TRUE when the peer exists and its video channel is open. Otherwise FALSE
 */
boole video_webrtc__is_connected(uint64 client_id)
{
    webrtc_peer_t *peer = NULL_POINTER;

    peer = &g_webrtc_peers_array[client_id];

    return peer->is_existing == TRUE && peer->is_video_channel_connected == TRUE;
}

/**
 * @brief checks whether a packet came from the client's current open video channel
 *
 * @param uint64 client_id -> valid index of the client's WebRTC peer
 * @param int32 data_channel -> channel handle the packet arrived on
 *
 * @attention the caller holds the WebRTC peers read lock. Channels replaced during reconnect must not send packets
 *
 * @return boole -> TRUE when the handle matches the open channel. Otherwise FALSE
 */
boole video_webrtc__is_data_channel_current(uint64 client_id, int32 data_channel)
{
    webrtc_peer_t *peer = NULL_POINTER;

    peer = &g_webrtc_peers_array[client_id];

    return video_webrtc__is_connected(client_id) == TRUE && peer->video_data_channel_handle == data_channel;
}

/**
 * @brief checks whether the viewer's open video channel has room for another packet
 *
 * @param uint64 client_id -> valid index of the receiving client's WebRTC peer
 *
 * @attention the caller holds the WebRTC peers read lock
 *
 * @return boole -> TRUE when the channel is open and its queued data is within the limit. Otherwise FALSE
 */
boole video_webrtc__can_send(uint64 client_id)
{
    webrtc_peer_t *peer = NULL_POINTER;
    int64 buffered = 0;

    peer = &g_webrtc_peers_array[client_id];

    // refuse closed channel
    if (video_webrtc__is_connected(client_id) == FALSE || peer->video_data_channel_handle == 0)
    {
        return FALSE;
    }

    // check the buffered amount
    buffered = rtcGetBufferedAmount(peer->video_data_channel_handle);
    return buffered >= 0 && buffered <= VIDEO_RELAY_MAX_BUFFERED_BYTES;
}

/**
 * @brief sends one encrypted video packet through the viewer's data channel
 *
 * @param uint64 client_id -> valid index of the receiving client's WebRTC peer
 * @param const uint8* packet -> encrypted packet. The caller keeps this buffer
 * @param uint64 size -> packet length in bytes
 *
 * @attention the caller holds the WebRTC peers read lock and checks video_webrtc__can_send before preparing the packet
 *
 * @return boole -> TRUE when libdatachannel accepted the packet; FALSE if disconnected or sending fails
 */
boole video_webrtc__send(uint64 client_id, const uint8 *packet, uint64 size)
{
    webrtc_peer_t *peer = NULL_POINTER;

    peer = &g_webrtc_peers_array[client_id];

    // refuse closed channel
    if (video_webrtc__is_connected(client_id) == FALSE || peer->video_data_channel_handle == 0)
    {
        return FALSE;
    }

    // send the packet
    if (rtcSendMessage(peer->video_data_channel_handle, (const char *)packet, (int32)size) < 0)
    {
        return FALSE;
    }

    // count the sent bytes
    base__count_webrtc_bytes(0, size);
    return TRUE;
}

/**
 * @brief the client's video data channel opened, so the server can send video to it
 *
 * @param int32 id -> data channel handle
 * @param void* ptr -> the webrtc_peer_t this data channel belongs to
 *
 * @return void
 */
static void RTC_API _video_webrtc_internal__datachannel_on_open_callback(int32 id, void *ptr)
{
    webrtc_peer_t *peer = NULL_POINTER;
    boole is_current_channel = FALSE;

    peer = (webrtc_peer_t *)ptr;

    DBG_VIDEO_WEBRTC log_info("%s", "_video_webrtc_internal__datachannel_on_open_callback");

    // lock the peers
    clib__write_lock(&g_webrtc_peers_rwlock_guard);

    // a callback from a channel replaced during reconnect must not change the new channel's state
    if (peer != NULL_POINTER)
    {
        is_current_channel = peer->video_data_channel_handle == id;
    }
    if (is_current_channel == TRUE)
    {
        peer->is_video_channel_connected = TRUE;
    }

    // unlock the peers
    clib__unlock(&g_webrtc_peers_rwlock_guard);
}

/**
 * @brief stops using the client's closed video data channel
 *
 * @param int32 id -> data channel handle
 * @param void* ptr -> the webrtc_peer_t this data channel belongs to
 *
 * @return void
 */
static void RTC_API _video_webrtc_internal__datachannel_on_closed_callback(int32 id, void *ptr)
{
    webrtc_peer_t *peer = NULL_POINTER;
    uint64 client_id = 0;
    boole is_current = FALSE;

    peer = (webrtc_peer_t *)ptr;

    DBG_VIDEO_WEBRTC log_info("%s", "_video_webrtc_internal__datachannel_on_closed_callback");

    // check the peer
    if (peer == NULL_POINTER)
    {
        return;
    }

    // lock clients, channels and peers
    clib__write_lock(&g_clients_global_rwlock_guard);
    clib__write_lock(&g_channels_global_rwlock_guard);
    clib__write_lock(&g_webrtc_peers_rwlock_guard);

    // mark current channel closed
    if (peer->is_existing == TRUE && peer->video_data_channel_handle == id)
    {
        is_current = TRUE;
        client_id = peer->client_id;
        peer->is_video_channel_connected = FALSE;
    }

    // report the lost connection
    if (is_current == TRUE)
    {
        video_channel__process_transport_lost(client_id);
    }

    // unlock peers, channels and clients
    clib__unlock(&g_webrtc_peers_rwlock_guard);
    clib__unlock(&g_channels_global_rwlock_guard);
    clib__unlock(&g_clients_global_rwlock_guard);
}

/**
 * @brief pass a video packet to video_channel.c, which checks the sender and forwards it to viewers
 *
 * @param int32 id -> data channel handle the packet arrived on
 * @param const char* message -> the packet
 * @param int32 size -> its length in bytes
 * @param void* ptr -> the webrtc_peer_t of the sending client
 *
 * @return void
 */
static void RTC_API _video_webrtc_internal__datachannel_on_message_callback(int32 id, const char *message, int32 size, void *ptr)
{
    webrtc_peer_t *peer_sender = NULL_POINTER;

    peer_sender = (webrtc_peer_t *)ptr;

    // check arguments
    if (size <= 0 || peer_sender == NULL_POINTER)
    {
        return;
    }

    // peer slots never move: the index comes from the pointer, not from fields another callback can reset
    base__count_webrtc_bytes((uint64)size, 0);
    video_channel__relay_packet((uint64)(peer_sender - g_webrtc_peers_array), NULL_POINTER, id, (const uint8 *)message, (uint64)size);
}

/**
 * @brief error callback of the video data channel, logged only
 *
 * @param int32 id -> data channel handle
 * @param const char* error -> the error description string
 * @param void* ptr -> the webrtc_peer_t this data channel belongs to
 *
 * @return void
 */
static void RTC_API _video_webrtc_internal__datachannel_on_error_callback(int32 id, const char *error, void *ptr)
{
    DBG_VIDEO_WEBRTC log_info("%s %s", "_video_webrtc_internal__datachannel_on_error_callback", error);
}
