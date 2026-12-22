// this file manages WebSocket connections, frames and outgoing queues

#include "ws_platform.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/time.h>
#include <sys/types.h>

#ifdef __APPLE__
#include <sys/sysctl.h>
#include <mach/mach.h>
#endif

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <unistd.h>
#endif

#include "utf8.h"
#include "ws.h"
#include "../../main/clib/clib.h"
#include "../../main/memory_manager.h"

/*
 * Copyright (C) 2016-2022  Davidson Francis <davidsondfgl@gmail.com>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>
 */

// local defines

// receive buffer sizes
#define LOCAL_DEFINE__INPUT_BYTES (32 * 1024)
#define LOCAL_DEFINE__MAX_FRAME_BYTES (64 * 1024 * 1024)
#define LOCAL_DEFINE__INCOMING_TOTAL_BYTES (256ULL * 1024 * 1024)
#define LOCAL_DEFINE__PRELOGIN_MESSAGE_BYTES (256U * 1024U)

// incoming message limits
#define LOCAL_DEFINE__MESSAGE_DEADLINE_MS 30000
#define LOCAL_DEFINE__MESSAGE_PROGRESS_MS 10000
#define LOCAL_DEFINE__CLOSE_TIMEOUT_MS 500

// chat socket identifier
#define LOCAL_DEFINE__MEDIA_PURPOSE_NONE 0

// media queue layout
#define LOCAL_DEFINE__AUDIO_QUEUE_BYTES (64 * 1024)
#define LOCAL_DEFINE__VIDEO_QUEUE_BYTES (512 * 1024)
#define LOCAL_DEFINE__MEDIA_HEADER_BYTES (8 + 2 + 1) // timestamp, length and kind

// media expiration times
#define LOCAL_DEFINE__STALE_VOICE_MS 150
#define LOCAL_DEFINE__STALE_MUSIC_MS 2500
#define LOCAL_DEFINE__STALE_VIDEO_MS 250

// audio connection limits
#define LOCAL_DEFINE__AUDIO_KEEPALIVE_MS 5000
#define LOCAL_DEFINE__AUDIO_HELLO_TIMEOUT_MS 5000
#define LOCAL_DEFINE__AUDIO_IDLE_TIMEOUT_MS 15000

// outgoing chat queues
#define LOCAL_DEFINE__MIB (1024ULL * 1024ULL)
#define LOCAL_DEFINE__CHAT_FALLBACK_BYTES (64 * LOCAL_DEFINE__MIB)

// chat writer limits
#define LOCAL_DEFINE__CHAT_WRITE_BYTES (16U * 1024U)
#define LOCAL_DEFINE__CHAT_POLL_TIMEOUT_MS 1000
#define LOCAL_DEFINE__CHAT_CLOSE_DRAIN_MS 2000U

// existing build options
#ifdef MAX_CLIENTS
#define LOCAL_DEFINE__MAX_CLIENTS MAX_CLIENTS
#else
#define LOCAL_DEFINE__MAX_CLIENTS 500
#endif

#ifdef WS_HANDSHAKE_TIMEOUT_MS
#define LOCAL_DEFINE__HANDSHAKE_TIMEOUT_MS WS_HANDSHAKE_TIMEOUT_MS
#else
#define LOCAL_DEFINE__HANDSHAKE_TIMEOUT_MS 10000
#endif

#ifdef WS_CHAT_TOTAL_BYTES
#define LOCAL_DEFINE__INITIAL_CHAT_BYTES WS_CHAT_TOTAL_BYTES
#else
#define LOCAL_DEFINE__INITIAL_CHAT_BYTES LOCAL_DEFINE__CHAT_FALLBACK_BYTES
#endif

#ifdef WS_CHAT_STALL_TIMEOUT_MS
#define LOCAL_DEFINE__CHAT_STALL_TIMEOUT_MS WS_CHAT_STALL_TIMEOUT_MS
#else
#define LOCAL_DEFINE__CHAT_STALL_TIMEOUT_MS 120000U
#endif

// file input skips socket setup
#ifdef AFL_FUZZ
#define LOCAL_DEFINE__SOCKET_INPUT 0
#else
#define LOCAL_DEFINE__SOCKET_INPUT 1
#endif

// socket operations
#ifdef _WIN32
#define LOCAL_DEFINE__INVALID_SOCKET INVALID_SOCKET
#define LOCAL_DEFINE__SHUTDOWN_BOTH SD_BOTH
#else
#define LOCAL_DEFINE__INVALID_SOCKET (-1)
#define LOCAL_DEFINE__SHUTDOWN_BOTH SHUT_RDWR
#endif

// platform fallbacks
#ifdef _WIN32
#ifndef SOMAXCONN_HINT
#define SOMAXCONN_HINT(count) (-(count))
#endif
#endif

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#ifndef INET6_ADDRSTRLEN
#define INET6_ADDRSTRLEN 1025
#endif

#ifdef _WIN32
typedef int32 socklen_t;
typedef SOCKET ws_socket_handle_t;
#else
typedef int32 ws_socket_handle_t;
#endif

#ifdef _WIN32
typedef WSAPOLLFD ws_pollfd_t;
#else
typedef struct pollfd ws_pollfd_t;
#endif

// frame header fields
enum ws_frame_code
{
    WS_FR_OP_CONT = 0x00,
    WS_FR_OP_CLSE = 0x08,
    WS_FR_OP_PING = 0x09,
    WS_FR_OP_PONG = 0x0A,
    WS_FIN = 0x80
};

enum ws_close_code
{
    WS_CLSE_NORMAL = 1000,
    WS_CLSE_PROTERR = 1002,
    WS_CLSE_INVUTF8 = 1007
};

enum ws_connection_state
{
    WS_STATE_CONNECTING = 0,
    WS_STATE_CLOSING = 2,
    WS_STATE_CLOSED = 3
};

struct ws_chat_queue;

// local structs
struct ws_media_buffer
{
    pthread_mutex_t mutex;
    pthread_cond_t ready;
    pthread_t writer;
    boole stopping;
    boole is_bound; // socket bound to client
    uint64 next_keepalive_at; // mutex protects this deadline, which sends never postpone
    uint64 head; // oldest record offset
    uint64 used; // occupied ring bytes
    uint64 ring_bytes; // ring capacity in bytes
    uint64 frame_max; // maximum media frame size
    uint8 *received;
    uint8 *ring;
};

// per connection state
struct ws_connection
{
    // reset these fields atomically
    _Atomic(uint64) incoming_limit;
    _Atomic(const char *) close_reason;
    _Atomic(ws_socket_handle_t) client_sock;

    struct ws_chat_queue *chat;
    boole chat_mode;
    uint64 incoming_deadline;
    uint64 incoming_progress_deadline;
    uint64 media_hello_deadline;

    int64 media_purpose; // zero for chat
    uint64 media_client_id;
    struct ws_media_buffer *media;
    int64 state; // current connection state

    // close timeout synchronization
    pthread_mutex_t mtx_state;
    pthread_cond_t cnd_state_close;
    pthread_t thrd_tout;
    boole close_thrd;

    // serialize socket writes
    pthread_mutex_t mtx_snd;

    // peer IP address
    char ip[INET6_ADDRSTRLEN];

    boole is_using_forwarded_ip_address;

    // address from trusted proxy
    char forwarded_ip_address[INET6_ADDRSTRLEN];

    // ping IDs occupy four wire bytes
    int32 last_pong_id;
    int32 current_ping_id;
    pthread_mutex_t mtx_ping;
};

// incoming frame state
struct ws_frame_data
{
    // socket read buffer
    uint8 frm[LOCAL_DEFINE__INPUT_BYTES];

    // assembled message payload
    uint8 *msg;

    // control frame payload
    uint8 msg_ctrl[126];

    // next unread byte
    uint64 cur_pos;

    // buffered byte count
    uint64 amt_read;

    // current message opcode
    int64 frame_type;

    // assembled payload length
    uint64 frame_size;
    uint64 reserved_bytes;

    // frame processing failed
    int64 error;

    // owning client connection
    ws_cli_conn_t *client;
};

struct ws_chat_job
{
    struct ws_chat_job *next;
    struct ws_chat_queue *queue;
    void *context;
    char *(*encode)(void *context, uint64 *size);
    void (*release_context)(void *context);
    void (*release_encoded)(char *encoded);
    char *encoded;
    uint64 size;
    uint64 charge;
    uint64 written;
    uint8 header[10];
    uint64 header_size;
    int64 type;
    boole encoding;
    boole ready;
    boole bulk;
    enum ws_chat_order order;
    uint64 last_progress;
    char payload[];
};

struct ws_chat_request
{
    struct ws_chat_request *next;
    ws_request_fn dispatch;
    uint64 id;
    uint64 received_ms;
    uint64 charge;
    boole broadcast;
    char text[];
};

struct ws_chat_writer
{
    pthread_t thread;
    pthread_cond_t ready;
    struct ws_chat_queue *first;
    ws_pollfd_t *pollfds;
    struct ws_chat_queue **queues;
};

struct ws_chat_queue
{
    struct ws_chat_writer *writer;
    struct ws_chat_queue *request_next;
    struct ws_chat_request *request_first;
    struct ws_chat_request *request_last;
    boole dispatching;
    boole leaving;

    // queues with pending messages
    struct ws_chat_queue *next;
    struct ws_chat_queue *previous;

    // queues waiting for encoding
    struct ws_chat_queue *encode_next;
    struct ws_chat_queue *encode_previous;
    ws_cli_conn_t *client;
    struct ws_chat_job *first;
    struct ws_chat_job *last;
    struct ws_chat_job *last_ordered;
    uint64 bytes;
    uint64 messages;
    boole stopped;
    boole writer_active;
    boole close_requested;
    uint64 close_deadline;
};

// static function declarations
static boole _ws_internal__client_valid(ws_cli_conn_t *client);
static void _ws_internal__panic(const char *message);
static void _ws_internal__record_close_reason(ws_cli_conn_t *client, const char *reason);
static uint64 _ws_internal__audio_clock_ms(void);
static void _ws_internal__media_ring_write(struct ws_media_buffer *media, uint64 offset, const uint8 *source, uint64 size);
static void _ws_internal__media_ring_read(struct ws_media_buffer *media, uint64 offset, uint8 *destination, uint64 size);
static void _ws_internal__media_ring_header(struct ws_media_buffer *media, uint64 offset, uint64 *queued_at, uint64 *size, int64 *kind);
static int32 _ws_internal__set_socket_timeout(ws_socket_handle_t sock, int32 option, uint32 milliseconds);
static boole _ws_internal__reserve_incoming(struct ws_frame_data *frame, uint64 needed);
static boole _ws_internal__grow_message(struct ws_frame_data *frame, uint64 needed, uint64 limit, boole final);
static void _ws_internal__release_incoming(struct ws_frame_data *frame);
static void _ws_internal__close_socket(ws_socket_handle_t fd);
static void _ws_internal__shutdown_socket(ws_socket_handle_t fd);
static int32 _ws_internal__chat_poll(ws_pollfd_t *descriptors, uint64 count, int32 milliseconds);
static boole _ws_internal__socket_would_block(void);
static ssize_t _ws_internal__receive_bytes(ws_cli_conn_t *client, void *buffer, uint64 length);
static uint64 _ws_internal__available_memory(void);
static uint64 _ws_internal__chat_budget(uint64 available);
static boole _ws_internal__chat_has_room(void);
static void _ws_internal__chat_schedule_requests(struct ws_chat_queue *queue);
static void *_ws_internal__chat_dispatch_requests(void *unused);
static void _ws_internal__chat_finish_requests(ws_cli_conn_t *client);
static void _ws_internal__chat_wait_briefly(pthread_cond_t *condition);
static boole _ws_internal__chat_make_header(struct ws_chat_job *job);
static void _ws_internal__chat_release_job(struct ws_chat_job *job);
static void _ws_internal__chat_release_list(struct ws_chat_job *jobs);
static void _ws_internal__chat_defer_release(struct ws_chat_job *jobs);
static struct ws_chat_job *_ws_internal__chat_take_cancelled_locked(void);
static void _ws_internal__chat_collect(struct ws_chat_job **collected, struct ws_chat_job *jobs);
static void _ws_internal__chat_unlink_locked(struct ws_chat_queue *queue);
static void _ws_internal__chat_schedule_locked(struct ws_chat_queue *queue);
static void _ws_internal__chat_unschedule_locked(struct ws_chat_queue *queue);
static struct ws_chat_job *_ws_internal__chat_remove_first(struct ws_chat_queue *queue);
static struct ws_chat_job *_ws_internal__chat_abort_locked(struct ws_chat_queue *queue);
static void _ws_internal__chat_abort(ws_cli_conn_t *client);
static int64 _ws_internal__chat_add_job(ws_cli_conn_t *client, struct ws_chat_job *job);
static int64 _ws_internal__chat_queue_frame(ws_cli_conn_t *client, const char *data, uint64 size, int64 type);
static void *_ws_internal__chat_encode_worker(void *unused);
static boole _ws_internal__chat_write_piece(struct ws_chat_queue *queue);
static void *_ws_internal__chat_socket_writer(void *argument);
static uint64 _ws_internal__chat_cpu_count(void);
static void _ws_internal__chat_initialize_workers(void);
static int64 _ws_internal__chat_start(ws_cli_conn_t *client);
static void _ws_internal__chat_stop(ws_cli_conn_t *client);
static int64 _ws_internal__get_client_state(ws_cli_conn_t *client);
static int64 _ws_internal__set_client_state(ws_cli_conn_t *client, int64 state);
static int64 _ws_internal__send_bytes(ws_cli_conn_t *client, const void *buf, uint64 len);
static void *_ws_internal__media_writer(void *argument);
static int64 _ws_internal__media_start(ws_cli_conn_t *client);
static void _ws_internal__media_stop(ws_cli_conn_t *client);
static void _ws_internal__clear_client_slot(ws_cli_conn_t *client);
static void _ws_internal__close_client(ws_cli_conn_t *client, int64 lock);
static void *_ws_internal__close_timeout(void *p);
static int64 _ws_internal__start_close_timeout(ws_cli_conn_t *client);
static void _ws_internal__set_client_address(ws_cli_conn_t *client);
static inline int32 _ws_internal__pong_msg_to_int32(uint8 *msg);
static inline void _ws_internal__int32_to_ping_msg(int32 ping_id, uint8 *msg);
static void _ws_internal__send_ping_close(ws_cli_conn_t *cli, int64 threshold, int64 lock);
static inline boole _ws_internal__is_control_frame(int64 frame);
static int64 _ws_internal__read_handshake(struct ws_frame_data *wfd);
static int64 _ws_internal__do_handshake(struct ws_frame_data *wfd);
static boole _ws_internal__valid_close_code(uint64 code);
static int64 _ws_internal__do_close(struct ws_frame_data *wfd, int64 close_code);
static int64 _ws_internal__do_pong(struct ws_frame_data *wfd, uint64 frame_size);
static boole _ws_internal__refill_input(struct ws_frame_data *wfd);
static inline int64 _ws_internal__next_byte(struct ws_frame_data *wfd);
static int64 _ws_internal__read_frame(struct ws_frame_data *wfd, uint64 length, boole control, boole final);
static int64 _ws_internal__next_frame(struct ws_frame_data *wfd);
static void *_ws_internal__ws_establishconnection(void *vclient);
static boole _ws_internal__initialize_client_locks(ws_cli_conn_t *client);
static void *_ws_internal__ws_accept(void *data);

// file globals
// server event callbacks
struct ws_events cli_events;
_Atomic(uint64) ws_received_bytes;
_Atomic(uint64) ws_sent_bytes;
_Atomic(uint64) ws_incoming_bytes;

int64 forwarded_ip_mode = WS_FORWARDED_IP_NONE;

// client connection slots
struct ws_connection *client_socks = NULL_POINTER;
uint64 client_capacity = 0;

// timeout per socket send
uint32 g_ws_send_timeout_ms;

pthread_mutex_t g_ws_client_slots_mutex = PTHREAD_MUTEX_INITIALIZER;

pthread_mutex_t chat_mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t chat_encode_ready = PTHREAD_COND_INITIALIZER;
pthread_cond_t chat_cleanup_changed = PTHREAD_COND_INITIALIZER;
static pthread_cond_t chat_broadcast_ready = PTHREAD_COND_INITIALIZER;
static uint64 chat_budget = LOCAL_DEFINE__INITIAL_CHAT_BYTES;
static uint64 chat_client_budget = LOCAL_DEFINE__INITIAL_CHAT_BYTES == SIZE_MAX ? SIZE_MAX : 16 * LOCAL_DEFINE__MIB;
static uint64 chat_deliveries_per_second = 2048;
static uint64 chat_connections = 0;
static uint64 chat_active_broadcasts = 0;
static pthread_t chat_dispatcher;
static pthread_cond_t chat_request_space = PTHREAD_COND_INITIALIZER;
static struct ws_chat_queue *chat_request_first = NULL_POINTER;
static struct ws_chat_queue *chat_request_last = NULL_POINTER;
static uint64 chat_request_bytes = 0;
static uint64 chat_waiting_readers = 0;
pthread_once_t chat_once = PTHREAD_ONCE_INIT;
struct ws_chat_queue *chat_encode_first = NULL_POINTER;
struct ws_chat_queue *chat_encode_last = NULL_POINTER;
struct ws_chat_job *chat_cancelled_first = NULL_POINTER;
struct ws_chat_job *chat_cancelled_last = NULL_POINTER;
uint64 chat_bytes = 0;
uint64 chat_messages = 0;
#ifdef WS_CHAT_TEST_COUNTERS
// queue failure counters for tests
volatile uint64 chat_failures_client_bytes = 0;
volatile uint64 chat_failures_total_bytes = 0;
volatile uint64 chat_failures_encoding = 0;
volatile uint64 chat_failures_stall = 0;
#endif
boole chat_workers_running = FALSE;
boole chat_workers_stopping = FALSE;
pthread_t *chat_workers = NULL_POINTER;
uint64 chat_worker_count = 0;
static uint64 chat_writer_count = 0;
static struct ws_chat_writer *chat_writers = NULL_POINTER;
static uint64 chat_sample_start = 0;
static uint64 chat_completed = 0;

/**
 * @brief selects the header a local proxy may use for the client address
 *
 * @param int64 mode -> forwarded address mode to use
 *
 * @return void
 *
 * @attention set the mode before starting the listener
 */
void ws_set_forwarded_ip_mode(int64 mode)
{
    if (mode == WS_FORWARDED_IP_STUNNEL || mode == WS_FORWARDED_IP_FUNNEL)
    {
        forwarded_ip_mode = mode;
    }
    else
    {
        forwarded_ip_mode = WS_FORWARDED_IP_NONE;
    }
}

/**
 * @brief reads the number of bytes received on WebSocket connections
 *
 * @return uint64 -> received bytes since startup, including handshake and frame headers
 */
uint64 ws_get_received_bytes(void)
{
    return atomic_load_explicit(&ws_received_bytes, memory_order_relaxed);
}

/**
 * @brief reads the number of bytes written to WebSocket connections
 *
 * @return uint64 -> sent bytes since startup, including handshake and frame headers
 */
uint64 ws_get_sent_bytes(void)
{
    return atomic_load_explicit(&ws_sent_bytes, memory_order_relaxed);
}

/**
 * @brief sets the maximum size of a complete incoming chat message
 *
 * @param ws_cli_conn_t* client -> connection being processed
 * @param uint64 limit -> maximum permitted size in bytes
 *
 * @return void
 */
void ws_set_incoming_limit(ws_cli_conn_t *client, uint64 limit)
{
    if (client != NULL && limit > 0 && limit <= LOCAL_DEFINE__MAX_FRAME_BYTES)
    {
        atomic_store(&client->incoming_limit, limit);
    }
}

/**
 * @brief reads the first recorded cause of a connection closing
 *
 * @param ws_cli_conn_t* client -> connection being processed
 *
 * @return const char* -> A static reason string, or a fallback description when no cause was recorded
 */
const char *ws_get_close_reason(ws_cli_conn_t *client)
{
    const char *reason = NULL_POINTER;

    reason = client != NULL_POINTER ? atomic_load(&client->close_reason) : NULL_POINTER;
    return reason != NULL ? reason : "connection closed without transport detail";
}

/**
 * @brief reports the size of one connection slot
 *
 * @return uint64 -> bytes occupied by one slot
 */
uint64 ws_client_slot_size(void)
{
    return sizeof(struct ws_connection);
}

/**
 * @brief allocates the connection slots before the listener starts
 *
 * @param uint64 capacity -> maximum number of simultaneous sockets
 *
 * @return int64 -> zero on success, or -1 for an invalid capacity or allocation failure
 *
 * @attention call once at startup. Connection threads retain pointers into this array
 */
int64 ws_init_client_slots(uint64 capacity)
{
    uint64 i = 0;

    // keep slot addresses stable
    if (client_socks != NULL || capacity == 0 || capacity > INT_MAX || capacity > SIZE_MAX / sizeof(*client_socks))
    {
        return -1;
    }
    client_socks = (struct ws_connection *)memorymanager__allocate(capacity * sizeof(*client_socks), MEMALLOC_TYPE_WEBSOCKET);
    if (client_socks == NULL)
    {
        return -1;
    }
    client_capacity = capacity;
    for (i = 0; i < capacity; i++)
    {
        atomic_init(&client_socks[i].incoming_limit, 0);
        atomic_init(&client_socks[i].close_reason, NULL_POINTER);
        atomic_init(&client_socks[i].client_sock, LOCAL_DEFINE__INVALID_SOCKET);
    }
    return 0;
}

/**
 * @brief returns the purpose assigned to the socket at upgrade
 *
 * @param ws_cli_conn_t* client -> connection being processed
 *
 * @return int64 -> the chat, audio or video purpose
 */
int64 ws_media_purpose(ws_cli_conn_t *client)
{
    return client->media_purpose;
}

/**
 * @brief reads the client ID attached to a media socket
 *
 * @param ws_cli_conn_t* client -> connection being processed
 *
 * @return uint64 -> the bound client ID, or UINT64_MAX before binding
 */
uint64 ws_media_client_id(ws_cli_conn_t *client)
{
    return _ws_internal__client_valid(client) ? client->media_client_id : UINT64_MAX;
}

/**
 * @brief associates a media socket with its client and starts its idle timeout
 *
 * @param ws_cli_conn_t* client -> connection being processed
 * @param uint64 id -> client ID to bind to the socket
 *
 * @return void
 */
void ws_media_bind(ws_cli_conn_t *client, uint64 id)
{
    client->media_client_id = id;
    client->media_hello_deadline = 0;
    _ws_internal__set_socket_timeout(client->client_sock, SO_RCVTIMEO, LOCAL_DEFINE__AUDIO_IDLE_TIMEOUT_MS);
    // mark media socket bound
    if (client->media != NULL)
    {
        pthread_mutex_lock(&client->media->mutex);
        client->media->next_keepalive_at = _ws_internal__audio_clock_ms() + LOCAL_DEFINE__AUDIO_KEEPALIVE_MS;
        client->media->is_bound = TRUE;
        pthread_mutex_unlock(&client->media->mutex);
    }
}

/**
 * @brief interrupts the connection so its reader can clean up
 *
 * @param ws_cli_conn_t* client -> connection being processed
 *
 * @return void
 *
 * @attention the connection reader owns final socket cleanup
 */
void ws_abort_client(ws_cli_conn_t *client)
{
    _ws_internal__record_close_reason(client, "application aborted connection");
    if (client != NULL && client->chat_mode)
    {
        _ws_internal__chat_abort(client);
        return;
    }
    // wake the connection reader
    if (client != NULL && client->client_sock != LOCAL_DEFINE__INVALID_SOCKET)
    {
        shutdown(client->client_sock, 2);
    }
}

/**
 * @brief removes queued media and keeps pending control records
 *
 * @param ws_cli_conn_t* client -> connection being processed
 *
 * @return void
 */
void ws_media_clear_queue(ws_cli_conn_t *client)
{
    struct ws_media_buffer *media = NULL_POINTER;
    uint8 kept[WS_VIDEO_FRAME_MAX + LOCAL_DEFINE__MEDIA_HEADER_BYTES]; // filled by media_ring_read
    uint64 kept_size = 0;
    uint64 offset = 0;
    uint64 walked = 0;
    uint64 queued_at = 0;
    uint64 size = 0;
    int64 kind = 0;

    media = client->media;
    if (media == NULL)
    {
        return;
    }
    pthread_mutex_lock(&media->mutex);
    offset = media->head;
    while (walked < media->used)
    {
        _ws_internal__media_ring_header(media, offset, &queued_at, &size, &kind);
        if (kind == WS_MEDIA_KIND_CONTROL)
        {
            // copy before overlapping writes
            _ws_internal__media_ring_read(media, offset, kept, LOCAL_DEFINE__MEDIA_HEADER_BYTES + size);
            _ws_internal__media_ring_write(media, media->head + kept_size, kept, LOCAL_DEFINE__MEDIA_HEADER_BYTES + size);
            kept_size += LOCAL_DEFINE__MEDIA_HEADER_BYTES + size;
        }
        offset += LOCAL_DEFINE__MEDIA_HEADER_BYTES + size;
        walked += LOCAL_DEFINE__MEDIA_HEADER_BYTES + size;
    }
    media->used = kept_size;
    pthread_mutex_unlock(&media->mutex);
}

/**
 * @brief queues a frame for the media writer
 *
 * @param ws_cli_conn_t* client -> media socket that owns the queue
 * @param const uint8* data -> payload to copy into the queue
 * @param uint64 size -> number of payload bytes
 * @param int64 kind -> media record kind
 *
 * @return int64 -> zero when handled, or -1 when the frame cannot be queued
 */
int64 ws_media_queue_frame(ws_cli_conn_t *client, const uint8 *data, uint64 size, int64 kind)
{
    struct ws_media_buffer *media = NULL_POINTER;
    uint8 header[LOCAL_DEFINE__MEDIA_HEADER_BYTES] = { 0 };
    uint64 record_size = 0;
    uint64 now = 0;
    uint64 oldest_queued_at = 0;
    uint64 oldest_size = 0;
    int64 oldest_kind = 0;
    int64 i = 0;

    media = client->media;
    now = _ws_internal__audio_clock_ms();
    if (media == NULL || size > media->frame_max || (size != 0 && data == NULL))
    {
        return -1;
    }
    record_size = LOCAL_DEFINE__MEDIA_HEADER_BYTES + size;
    if (record_size > media->ring_bytes)
    {
        return -1;
    }
    pthread_mutex_lock(&media->mutex);
    if (media->stopping)
    {
        pthread_mutex_unlock(&media->mutex);
        return -1;
    }
    // discard oldest media first
    while (media->used + record_size > media->ring_bytes)
    {
        _ws_internal__media_ring_header(media, media->head, &oldest_queued_at, &oldest_size, &oldest_kind);
        // preserve queued control frames
        if (oldest_kind == WS_MEDIA_KIND_CONTROL)
        {
            pthread_mutex_unlock(&media->mutex);
            return 0;
        }
        media->head = (media->head + LOCAL_DEFINE__MEDIA_HEADER_BYTES + oldest_size) % media->ring_bytes;
        media->used -= LOCAL_DEFINE__MEDIA_HEADER_BYTES + oldest_size;
    }
    for (i = 0; i < 8; i++)
    {
        header[i] = (uint8)(now >> (56 - i * 8));
    }
    header[8] = (uint8)(size >> 8);
    header[9] = (uint8)size;
    header[10] = (uint8)kind;
    _ws_internal__media_ring_write(media, media->head + media->used, header, sizeof(header));
    if (size > 0)
    {
        _ws_internal__media_ring_write(media, media->head + media->used + LOCAL_DEFINE__MEDIA_HEADER_BYTES, data, size);
    }
    media->used += record_size;
    pthread_cond_signal(&media->ready);
    pthread_mutex_unlock(&media->mutex);
    return 0;
}

/**
 * @brief sets the outgoing queue budget before opening the listener
 *
 * @param uint64 bytes -> byte budget or zero for automatic sizing
 *
 * @return void
 */
void ws_set_chat_queue_budget(uint64 bytes)
{
    if (!bytes)
    {
        bytes = _ws_internal__chat_budget(_ws_internal__available_memory());
    }
#ifdef WS_CHAT_TOTAL_BYTES
    bytes = WS_CHAT_TOTAL_BYTES;
#endif

    // leave room for peers
    pthread_mutex_lock(&chat_mutex);
    chat_budget = bytes;
    chat_client_budget = bytes / 8;
    if (chat_client_budget < 16 * LOCAL_DEFINE__MIB)
    {
        chat_client_budget = 16 * LOCAL_DEFINE__MIB;
    }
    if (chat_client_budget > bytes || bytes == SIZE_MAX)
    {
        chat_client_budget = bytes;
    }
    pthread_mutex_unlock(&chat_mutex);
    DBG_THELDUS_WEBSOCKET printf("[theldus-websocket] Outgoing budget %llu MiB, per client %llu MiB\n", bytes / LOCAL_DEFINE__MIB, chat_client_budget / LOCAL_DEFINE__MIB);
}

/**
 * @brief starts an ordered request or queues it until broadcasts can resume
 *
 * @param ws_cli_conn_t* client -> live reader connection
 * @param uint64 id -> authenticated client slot
 * @param uint64 received_ms -> arrival time for request cooldowns
 * @param char* text -> validated request to copy if delayed
 * @param bool broadcast -> request can send to multiple peers
 * @param ws_request_fn dispatch -> handler for delayed requests
 *
 * @return bool -> true when the reader should process this request now
 *
 * @attention the reader must hold no application locks
 */
bool ws_chat_begin_request(ws_cli_conn_t *client, uint64 id, uint64 received_ms, char *text, bool broadcast, ws_request_fn dispatch)
{
    struct ws_chat_queue *queue = NULL_POINTER;
    struct ws_chat_request *request = NULL_POINTER;
    uint64 length = 0;
    uint64 charge = 0;
    uint64 limit = 0;

    // keep the normal path synchronous
    pthread_mutex_lock(&chat_mutex);
    queue = client->chat;
    if (!queue || queue->stopped || queue->close_requested)
    {
        pthread_mutex_unlock(&chat_mutex);
        return false;
    }
    if (!queue->request_first && !queue->dispatching && (!broadcast || (!chat_request_first && _ws_internal__chat_has_room())))
    {
        if (broadcast)
        {
            chat_active_broadcasts++;
        }
        pthread_mutex_unlock(&chat_mutex);
        return true;
    }

    // measure outside the mutex
    pthread_mutex_unlock(&chat_mutex);
    length = clib__strlen(text) + 1;
    pthread_mutex_lock(&chat_mutex);

    // pause at capacity
    charge = sizeof(*request) + length;
    limit = chat_budget / 4;
    while (!queue->stopped && !queue->close_requested && !chat_workers_stopping && chat_request_bytes && (charge > limit || chat_request_bytes > limit - charge))
    {
        chat_waiting_readers++;
        pthread_cond_wait(&chat_request_space, &chat_mutex);
        chat_waiting_readers--;
    }
    if (queue->stopped || queue->close_requested || chat_workers_stopping)
    {
        pthread_mutex_unlock(&chat_mutex);
        return false;
    }
    chat_request_bytes += charge;
    pthread_mutex_unlock(&chat_mutex);

    // copy before returning
    request = (struct ws_chat_request *)memorymanager__allocate(charge, MEMALLOC_TYPE_WEBSOCKET);
    if (request != NULL_POINTER)
    {
        request->next = NULL_POINTER;
        request->dispatch = dispatch;
        request->id = id;
        request->received_ms = received_ms;
        request->charge = charge;
        request->broadcast = broadcast;
        clib__memcpy(request->text, text, length);
    }

    pthread_mutex_lock(&chat_mutex);
    if (!request || queue->stopped || queue->close_requested)
    {
        chat_request_bytes -= charge;
        pthread_cond_broadcast(&chat_request_space);
        pthread_mutex_unlock(&chat_mutex);
        if (!request)
        {
            ws_abort_client(client);
        }
        memorymanager__free((nuint)request);
        return false;
    }

    // preserve each sender's order
    if (queue->request_last)
    {
        queue->request_last->next = request;
    }
    else
    {
        queue->request_first = request;
        if (!queue->dispatching)
        {
            _ws_internal__chat_schedule_requests(queue);
        }
    }
    queue->request_last = request;
    pthread_mutex_unlock(&chat_mutex);
    return false;
}

/**
 * @brief ends a broadcast processed by its own reader
 *
 * @return void
 */
void ws_chat_end_broadcast(void)
{
    pthread_mutex_lock(&chat_mutex);
    chat_active_broadcasts--;
    if (chat_request_first)
    {
        pthread_cond_signal(&chat_broadcast_ready);
    }
    pthread_mutex_unlock(&chat_mutex);
}

/**
 * @brief queues text for an encoder worker
 *
 * @param ws_cli_conn_t* client -> connection being processed
 * @param void* context -> owned data passed to the encoder
 * @param uint64 charged_bytes -> bytes reserved for the message and encoding
 * @param char* (*encode)(void*, uint64*) -> creates the encoded bytes and writes their length
 * @param void (*release_context)(void*) -> releases the original context
 * @param void (*release_encoded)(char*) -> releases the bytes returned by the encoder
 * @param bool bulk -> true when queue pressure should return a busy result
 * @param enum ws_chat_order order -> outgoing message ordering rules
 *
 * @return int64 -> zero when queued, one when bulk delivery should retry, or -1 on failure
 *
 * @attention the queue takes ownership of the context even if the request fails
 */
int64 ws_queue_ordered_text(ws_cli_conn_t *client, void *context, uint64 charged_bytes, char *(*encode)(void *context, uint64 *encoded_size), void (*release_context)(void *context), void (*release_encoded)(char *encoded), bool bulk, enum ws_chat_order order)
{
    struct ws_chat_job *job = NULL_POINTER;

    if (encode != NULL && release_context != NULL && release_encoded != NULL && charged_bytes <= SIZE_MAX - sizeof(*job))
    {
        job = (struct ws_chat_job *)memorymanager__allocate(sizeof(*job), MEMALLOC_TYPE_WEBSOCKET);
    }
    if (job == NULL)
    {
        // release rejected message context
        if (release_context != NULL)
        {
            release_context(context);
        }
        if (!bulk)
        {
            ws_abort_client(client);
        }
        return -1;
    }
    job->context = context;
    job->encode = encode;
    job->release_context = release_context;
    job->release_encoded = release_encoded;
    job->charge = charged_bytes + sizeof(*job);
    job->type = WS_FR_OP_TXT;
    job->bulk = bulk;
    job->order = order;
    return _ws_internal__chat_add_job(client, job);
}

/**
 * @brief tries to queue text for bulk delivery
 *
 * @param ws_cli_conn_t* client -> connection being processed
 * @param void* context -> owned data passed to the encoder
 * @param uint64 charged_bytes -> bytes reserved for the message and encoding
 * @param char* (*encode)(void*, uint64*) -> creates the encoded bytes and writes their length
 * @param void (*release_context)(void*) -> releases the original context
 * @param void (*release_encoded)(char*) -> releases the bytes returned by the encoder
 *
 * @return int64 -> zero when queued, one when busy, or -1 on failure
 *
 * @attention retry a busy request with a new context
 */
int64 ws_try_queue_text(ws_cli_conn_t *client, void *context, uint64 charged_bytes, char *(*encode)(void *context, uint64 *encoded_size), void (*release_context)(void *context), void (*release_encoded)(char *encoded))
{
    return ws_queue_ordered_text(client, context, charged_bytes, encode, release_context, release_encoded, true, WS_CHAT_PAYLOAD);
}

/**
 * @brief queues normal text in connection order
 *
 * @param ws_cli_conn_t* client -> connection being processed
 * @param void* context -> owned data passed to the encoder
 * @param uint64 charged_bytes -> bytes reserved for the message and encoding
 * @param char* (*encode)(void*, uint64*) -> creates the encoded bytes and writes their length
 * @param void (*release_context)(void*) -> releases the original context
 * @param void (*release_encoded)(char*) -> releases the bytes returned by the encoder
 *
 * @return int64 -> zero when queued, or -1 on failure
 *
 * @attention the queue takes ownership of the context even if the request fails
 */
int64 ws_queue_text(ws_cli_conn_t *client, void *context, uint64 charged_bytes, char *(*encode)(void *context, uint64 *encoded_size), void (*release_context)(void *context), void (*release_encoded)(char *encoded))
{
    return ws_queue_ordered_text(client, context, charged_bytes, encode, release_context, release_encoded, false, WS_CHAT_ORDERED);
}

/**
 * @brief queues a keepalive ahead of waiting normal messages
 *
 * @param ws_cli_conn_t* client -> connection being processed
 * @param void* context -> owned data passed to the encoder
 * @param uint64 charged_bytes -> bytes reserved for the message and encoding
 * @param char* (*encode)(void*, uint64*) -> creates the encoded bytes and writes their length
 * @param void (*release_context)(void*) -> releases the original context
 * @param void (*release_encoded)(char*) -> releases the bytes returned by the encoder
 *
 * @return int64 -> zero when queued, or -1 on failure
 *
 * @attention A keepalive cannot interrupt a frame already being encoded or written
 */
int64 ws_queue_keepalive(ws_cli_conn_t *client, void *context, uint64 charged_bytes, char *(*encode)(void *context, uint64 *encoded_size), void (*release_context)(void *context), void (*release_encoded)(char *encoded))
{
    return ws_queue_ordered_text(client, context, charged_bytes, encode, release_context, release_encoded, false, WS_CHAT_CONTROL);
}

/**
 * @brief reads the forwarded address when available, otherwise the peer address
 *
 * @param ws_cli_conn_t* client -> connection being processed
 *
 * @return char* -> the connection's address string, or NULL for an invalid slot
 *
 * @attention the returned address belongs to the connection
 */
char *ws_getaddress(ws_cli_conn_t *client)
{
    if (!_ws_internal__client_valid(client))
    {
        DBG_THELDUS_WEBSOCKET printf("%s", "[theldus-websocket] ws_getaddress invalid client \n");

        return (NULL);
    }

    // prefer trusted proxy address
    if (client->is_using_forwarded_ip_address)
    {
        DBG_THELDUS_WEBSOCKET printf("%s", "[theldus-websocket] ws_getaddress returning forwarded address \n");
        return client->forwarded_ip_address;
    }
    else
    {
        DBG_THELDUS_WEBSOCKET printf("%s", "[theldus-websocket] ws_getaddress returning real address \n");
        return client->ip;
    }
}

/**
 * @brief sends a frame to one connection or broadcasts it to open connections
 *
 * @param ws_cli_conn_t* client -> target connection, or NULL to broadcast
 * @param const char* msg -> frame payload
 * @param uint64 size -> number of payload bytes
 * @param int64 type -> webSocket frame opcode
 *
 * @return int64 -> bytes written directly, zero for queued delivery, or -1 on error
 */
int64 ws_sendframe(ws_cli_conn_t *client, const char *msg, uint64 size, int64 type)
{
    uint8 *response = NULL_POINTER; // outgoing frame buffer
    uint8 frame[10] = { 0 }; // encoded frame header
    uint8 idx_first_rData = 0; // payload offset in frame
    uint64 length = 0; // payload length in bytes
    uint64 wire_size = 0;
    int64 output = 0; // total bytes sent
    int64 send_ret = 0; // current send result
    uint64 i = 0;
    ws_cli_conn_t *cli = NULL_POINTER;

    if (client != NULL && client->chat_mode)
    {
        if (size > SIZE_MAX)
        {
            ws_abort_client(client);
            return -1;
        }
        return _ws_internal__chat_queue_frame(client, msg, size, type);
    }

    frame[0] = (WS_FIN | type);
    length = (uint64)size;

    // encode short payload length
    if (length <= 125)
    {
        frame[1] = length & 0x7F;
        idx_first_rData = 2;
    }

    // encode 16 bit length
    else if (length >= 126 && length <= 65535)
    {
        frame[1] = 126;
        frame[2] = (length >> 8) & 255;
        frame[3] = length & 255;
        idx_first_rData = 4;
    }

    // encode 64 bit length
    else
    {
        frame[1] = 127;
        frame[2] = (uint8)((length >> 56) & 255);
        frame[3] = (uint8)((length >> 48) & 255);
        frame[4] = (uint8)((length >> 40) & 255);
        frame[5] = (uint8)((length >> 32) & 255);
        frame[6] = (uint8)((length >> 24) & 255);
        frame[7] = (uint8)((length >> 16) & 255);
        frame[8] = (uint8)((length >> 8) & 255);
        frame[9] = (uint8)(length & 255);
        idx_first_rData = 10;
    }

    if (length > INT64_MAX - (uint64)idx_first_rData || (length != 0 && msg == NULL))
    {
        return -1;
    }

    wire_size = idx_first_rData + length;
    response = (uint8 *)memorymanager__allocate(wire_size, MEMALLOC_TYPE_WEBSOCKET);
    if (response == NULL)
    {
        return -1;
    }

    // assemble the wire frame
    memcpy(response, frame, idx_first_rData);
    if (length != 0)
    {
        memcpy(response + idx_first_rData, msg, length);
    }

    // send to one client
    output = 0;
    if (client)
    {
        output = _ws_internal__send_bytes(client, response, wire_size);
    }

    // broadcast to connected clients
    if (!client)
    {
        pthread_mutex_lock(&g_ws_client_slots_mutex);

        for (i = 0; i < client_capacity; i++)
        {
            cli = &client_socks[i];
            if ((cli->client_sock != LOCAL_DEFINE__INVALID_SOCKET) && _ws_internal__get_client_state(cli) == WS_STATE_OPEN)
            {
                if ((send_ret = cli->chat_mode ? _ws_internal__chat_queue_frame(cli, msg, size, type) : _ws_internal__send_bytes(cli, response, wire_size)) != -1)
                {
                    if (send_ret > INT64_MAX - output)
                    {
                        output = -1;
                        break;
                    }
                    output += send_ret;
                }
                else
                {
                    output = -1;
                    break;
                }
            }
        }
        pthread_mutex_unlock(&g_ws_client_slots_mutex);
    }

    memorymanager__free((nuint)response);
    return output;
}

/**
 * @brief sends a ping to one open connection or to every open connection
 *
 * @param ws_cli_conn_t* cli -> connection to ping. NULL selects all open connections
 * @param int64 threshold -> maximum unanswered ping count
 *
 * @return void
 */
void ws_ping(ws_cli_conn_t *cli, int64 threshold)
{
    int64 i = 0;

    if (threshold <= 0)
    {
        return;
    }

    // ping one client
    if (cli)
    {
        pthread_mutex_lock(&g_ws_client_slots_mutex);
        _ws_internal__send_ping_close(cli, threshold, 0);
        pthread_mutex_unlock(&g_ws_client_slots_mutex);
    }

    // ping all connected clients
    else
    {
        /* clang-format off */
		pthread_mutex_lock(&g_ws_client_slots_mutex);
			for (i = 0; i < client_capacity; i++)
				_ws_internal__send_ping_close(&client_socks[i], threshold, 0
);
		pthread_mutex_unlock(&g_ws_client_slots_mutex);

        /* clang-format on */
    }
}

/**
 * @brief sends a zero terminated string as a text frame
 *
 * @param ws_cli_conn_t* client -> target connection, or NULL to broadcast
 * @param const char* msg -> zero terminated text to send
 *
 * @return int64 -> bytes written directly, zero for queued delivery, or -1 on error
 */
int64 ws_sendframe_txt(ws_cli_conn_t *client, const char *msg)
{
    return ws_sendframe(client, msg, (uint64)strlen(msg), WS_FR_OP_TXT);
}

/**
 * @brief sends a binary frame
 *
 * @param ws_cli_conn_t* client -> target connection, or NULL to broadcast
 * @param const char* msg -> frame payload
 * @param uint64 size -> number of payload bytes
 *
 * @return int64 -> bytes written directly, zero for queued delivery, or -1 on error
 */
int64 ws_sendframe_bin(ws_cli_conn_t *client, const char *msg, uint64 size)
{
    return ws_sendframe(client, msg, size, WS_FR_OP_BIN);
}

/**
 * @brief reads the current connection state
 *
 * @param ws_cli_conn_t* client -> connection being processed
 *
 * @return int64 -> the connection state, or -1 for an invalid slot
 */
int64 ws_get_state(ws_cli_conn_t *client)
{
    return (_ws_internal__get_client_state(client));
}

/**
 * @brief starts a normal WebSocket close
 *
 * @param ws_cli_conn_t* client -> connection being processed
 *
 * @return int64 -> zero when handled, or -1 on failure
 */
int64 ws_close_client(ws_cli_conn_t *client)
{
    return ws_close_client_with_code(client, WS_CLSE_NORMAL);
}

/**
 * @brief sends the given close code and starts the close timeout
 *
 * @param ws_cli_conn_t* client -> connection being processed
 * @param uint16 code -> webSocket close code
 *
 * @return int64 -> zero when handled, or -1 on failure
 */
int64 ws_close_client_with_code(ws_cli_conn_t *client, uint16 code)
{
    uint8 clse_code[2] = { 0 };

    if (code != WS_CLSE_NORMAL && (code < 3000 || code > 4999))
    {
        return -1;
    }
    _ws_internal__record_close_reason(client, "application requested websocket close");

    // require valid client socket
    if (!_ws_internal__client_valid(client) || client->client_sock == LOCAL_DEFINE__INVALID_SOCKET)
    {
        return (-1);
    }

    // preserve reader's control buffer
    clse_code[0] = (code >> 8);
    clse_code[1] = (code & 0xFF);
    if (ws_sendframe(client, (const char *)clse_code, sizeof(char) * 2, WS_FR_OP_CLSE) < 0)
    {
        DBG_THELDUS_WEBSOCKET printf("[theldus-websocket] An error has occurred while sending closing frame!\n");
        return (-1);
    }

    if (client->chat_mode)
    {
        // start the reply timeout after the writer sends the close frame
        _ws_internal__set_client_state(client, WS_STATE_CLOSING);
        return 0;
    }

    // await peer's close reply
    _ws_internal__start_close_timeout(client);
    return (0);
}

/**
 * @brief creates the listener and starts accepting connections
 *
 * @param struct ws_events* evs -> callbacks to invoke for this listener
 * @param uint16 port -> TCP port to listen on
 * @param int64 thread_loop -> nonzero to run the accept loop on a separate thread
 * @param uint32 timeout_ms -> send timeout for accepted sockets in milliseconds
 *
 * @return int64 -> zero after starting the background listener
 *
 * @attention with thread_loop set to zero the caller runs the accept loop
 */
int64 ws_socket(struct ws_events *evs, uint16 port, int64 thread_loop, uint32 timeout_ms)
{
#ifdef _WIN32
    WSADATA wsaData = { 0 };
#endif

    struct sockaddr_in server = { 0 }; // listening socket address
    pthread_t accept_thread = { 0 };
    int32 reuse = 0; // address reuse option
    ws_socket_handle_t *sock = NULL_POINTER; // listening socket handle

    if (client_socks == NULL && ws_init_client_slots(LOCAL_DEFINE__MAX_CLIENTS) != 0)
    {
        _ws_internal__panic("Unable to allocate websocket slots");
    }

    g_ws_send_timeout_ms = timeout_ms;

    // require event callbacks
    if (evs == NULL)
    {
        _ws_internal__panic("Invalid event list!");
    }

    // allocate listening socket handle
    sock = (ws_socket_handle_t *)memorymanager__allocate(sizeof(*sock), MEMALLOC_TYPE_WEBSOCKET);
    if (!sock)
    {
        _ws_internal__panic("Unable to allocate sock, out of memory!\n");
    }

    // copy server callbacks
    memcpy(&cli_events, evs, sizeof(struct ws_events));

#ifdef _WIN32
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0)
    {
        _ws_internal__panic("WSAStartup failed!");
    }

    // disable Windows stdout buffering
    setvbuf(stdout, NULL, _IONBF, 0);
#endif

    // create the listening socket
    *sock = socket(AF_INET, SOCK_STREAM, 0);
    if (*sock == LOCAL_DEFINE__INVALID_SOCKET)
    {
        _ws_internal__panic("[theldus-websocket] Could not create socket");
    }

    // allow local address reuse
    reuse = 1;
    if (setsockopt(*sock, SOL_SOCKET, SO_REUSEADDR, (const char *)&reuse, sizeof(reuse)) < 0)
    {
        _ws_internal__panic("[theldus-websocket] setsockopt(SO_REUSEADDR) failed");
    }

    // set the listening address
    server.sin_family = AF_INET;
    server.sin_addr.s_addr = INADDR_ANY;
    server.sin_port = htons(port);

    // bind the listening socket
    if (bind(*sock, (struct sockaddr *)&server, sizeof(server)) < 0)
    {
        _ws_internal__panic("[theldus-websocket] Bind failed");
    }

    // allow queued connection bursts
#ifdef _WIN32
    if (listen(*sock, SOMAXCONN_HINT(client_capacity < 65535 ? (int32)client_capacity : 65535)) < 0)
#else
    if (listen(*sock, (int32)client_capacity > SOMAXCONN ? (int32)client_capacity : SOMAXCONN) < 0)
#endif
    {
        _ws_internal__panic("[theldus-websocket] Listen failed");
    }

    DBG_THELDUS_WEBSOCKET printf("[theldus-websocket] Waiting for incoming connections..!.\n");

    // start the accept loop
    if (!thread_loop)
    {
        _ws_internal__ws_accept((void *)sock);
    }
    else
    {
        if (pthread_create(&accept_thread, NULL, _ws_internal__ws_accept, (void *)sock))
        {
            _ws_internal__panic("[theldus-websocket] Could not create the client thread!");
        }
        pthread_detach(accept_thread);
    }

    DBG_THELDUS_WEBSOCKET printf("[theldus-websocket] websocket started \n");

    return (0);
}

#ifdef AFL_FUZZ
/**
 * @brief processes input from a file using the frame reader
 *
 * @param struct ws_events* evs -> callbacks to invoke while reading the file
 * @param const char* file -> path to the input file
 *
 * @return int64 -> zero after processing the file, or -1 if slot initialization fails
 */
int64 ws_file(struct ws_events *evs, const char *file)
{
    int32 sock = 0;

    sock = open(file, O_RDONLY);
    if (sock < 0)
    {
        _ws_internal__panic("Invalid file\n");
    }

    // copy server callbacks
    memcpy(&cli_events, evs, sizeof(struct ws_events));

    // initialize one client slot
    if (client_socks == NULL && ws_init_client_slots(1) != 0)
    {
        return -1;
    }

    // initialize file input slot
    client_socks[0].client_sock = sock;
    client_socks[0].state = WS_STATE_CONNECTING;
    client_socks[0].close_thrd = FALSE;
    atomic_store(&client_socks[0].close_reason, NULL);

    // initialize slot synchronization
    if (pthread_mutex_init(&client_socks[0].mtx_state, NULL))
    {
        _ws_internal__panic("Error on allocating close mutex");
    }
    if (pthread_cond_init(&client_socks[0].cnd_state_close, NULL))
    {
        _ws_internal__panic("Error on allocating condition var\n");
    }
    if (pthread_mutex_init(&client_socks[0].mtx_snd, NULL))
    {
        _ws_internal__panic("Error on allocating send mutex");
    }
    if (pthread_mutex_init(&client_socks[0].mtx_ping, NULL))
    {
        _ws_internal__panic("Error on allocating ping/pong mutex");
    }

    _ws_internal__ws_establishconnection(&client_socks[0]);
    return (0);
}
#endif

/**
 * @brief checks whether the client has an active socket slot
 *
 * @param ws_cli_conn_t* client -> client slot to check
 *
 * @return boole -> TRUE if the slot belongs to the table and has a socket
 */
static boole _ws_internal__client_valid(ws_cli_conn_t *client)
{
    if (client_socks == NULL_POINTER || client == NULL_POINTER || client_capacity == 0)
    {
        return FALSE;
    }

    // check slot bounds
    if (client < client_socks || client >= client_socks + client_capacity)
    {
        return FALSE;
    }
    return (boole)(client->client_sock != LOCAL_DEFINE__INVALID_SOCKET);
}

/**
 * @brief prints the system error and stops the server
 *
 * @param const char* message -> operation that failed
 *
 * @return void
 */
static void _ws_internal__panic(const char *message)
{
    perror(message);
    exit(-1);
}

/**
 * @brief records the first reason a connection closed
 *
 * @param ws_cli_conn_t* client -> connection whose first close reason is recorded
 * @param const char* reason -> static text describing the close
 *
 * @return void
 *
 * @attention the reason must remain valid for the lifetime of the connection
 */
static void _ws_internal__record_close_reason(ws_cli_conn_t *client, const char *reason)
{
    const char *expected = NULL_POINTER;

    if (client != NULL)
    {
        atomic_compare_exchange_strong(&client->close_reason, &expected, reason);
    }
}

/**
 * @brief reads the monotonic clock used for media and socket deadlines
 *
 * @return uint64 -> monotonic time in milliseconds
 */
static uint64 _ws_internal__audio_clock_ms(void)
{
    struct timespec now = { 0 };

    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

/**
 * @brief copies bytes into the media ring and wraps at its end
 *
 * @param struct ws_media_buffer* media -> media buffer owned by this connection
 * @param uint64 offset -> offset of the record or bytes in the ring
 * @param const uint8* source -> bytes to copy into the ring
 * @param uint64 size -> number of payload bytes
 *
 * @return void
 *
 * @attention the caller must hold the media mutex
 */
static void _ws_internal__media_ring_write(struct ws_media_buffer *media, uint64 offset, const uint8 *source, uint64 size)
{
    uint64 first = 0;

    offset = offset % media->ring_bytes;
    first = media->ring_bytes - offset;
    if (first > size)
    {
        first = size;
    }
    memcpy(media->ring + offset, source, first);
    // wrap the remaining bytes
    if (size > first)
    {
        memcpy(media->ring, source + first, size - first);
    }
}

/**
 * @brief copies bytes from the media ring and wraps at its end
 *
 * @param struct ws_media_buffer* media -> media buffer owned by this connection
 * @param uint64 offset -> offset of the record or bytes in the ring
 * @param uint8* destination -> buffer that receives the bytes
 * @param uint64 size -> number of payload bytes
 *
 * @return void
 *
 * @attention the caller must hold the media mutex
 */
static void _ws_internal__media_ring_read(struct ws_media_buffer *media, uint64 offset, uint8 *destination, uint64 size)
{
    uint64 first = 0;

    offset = offset % media->ring_bytes;
    first = media->ring_bytes - offset;
    if (first > size)
    {
        first = size;
    }
    memcpy(destination, media->ring + offset, first);
    // read across ring boundary
    if (size > first)
    {
        memcpy(destination + first, media->ring, size - first);
    }
}

/**
 * @brief reads the timestamp, size and kind of a queued media record
 *
 * @param struct ws_media_buffer* media -> media buffer owned by this connection
 * @param uint64 offset -> offset of the record or bytes in the ring
 * @param uint64* queued_at -> receives the monotonic time recorded when the frame was queued
 * @param uint64* size -> receives the payload length
 * @param int64* kind -> receives the record kind
 *
 * @return void
 *
 * @attention the caller must hold the media mutex
 */
static void _ws_internal__media_ring_header(struct ws_media_buffer *media, uint64 offset, uint64 *queued_at, uint64 *size, int64 *kind)
{
    uint8 header[LOCAL_DEFINE__MEDIA_HEADER_BYTES] = { 0 };
    int64 i = 0;

    _ws_internal__media_ring_read(media, offset, header, sizeof(header));
    *queued_at = 0;
    // decode the record timestamp
    for (i = 0; i < 8; i++)
    {
        *queued_at = (*queued_at << 8) | header[i];
    }
    *size = ((uint64)header[8] << 8) | header[9];
    *kind = header[10];
}

/**
 * @brief sets the send or receive timeout in the format the platform expects
 *
 * @param ws_socket_handle_t sock -> open socket handle
 * @param int32 option -> send or receive timeout option
 * @param uint32 milliseconds -> timeout in milliseconds
 *
 * @return int32 -> the result of setsockopt
 */
static int32 _ws_internal__set_socket_timeout(ws_socket_handle_t sock, int32 option, uint32 milliseconds)
{
#ifdef _WIN32
    DWORD value = 0;

    value = milliseconds;
#else
    struct timeval value = { 0 };

    value.tv_sec = milliseconds / 1000;
    value.tv_usec = (milliseconds % 1000) * 1000;
#endif
    return setsockopt(sock, SOL_SOCKET, option, (const char *)&value, sizeof(value));
}

/**
 * @brief reserves additional space against the shared incoming message budget
 *
 * @param struct ws_frame_data* frame -> receive state for the current message
 * @param uint64 needed -> total capacity to reserve
 *
 * @return boole -> TRUE when the reservation succeeds
 */
static boole _ws_internal__reserve_incoming(struct ws_frame_data *frame, uint64 needed)
{
    uint64 used = 0;
    uint64 extra = 0;

    used = atomic_load(&ws_incoming_bytes);
    extra = needed - frame->reserved_bytes;
    // reserve shared receive capacity
    do
    {
        if (extra > LOCAL_DEFINE__INCOMING_TOTAL_BYTES || used > LOCAL_DEFINE__INCOMING_TOTAL_BYTES - extra)
        {
            return FALSE;
        }
    } while (!atomic_compare_exchange_weak(&ws_incoming_bytes, &used, used + extra));
    frame->reserved_bytes = needed;
    return TRUE;
}

/**
 * @brief grows the receive buffer when a fragment needs more space
 *
 * @param struct ws_frame_data* frame -> receive state for the current message
 * @param uint64 needed -> required buffer capacity including the terminator
 * @param uint64 limit -> largest permitted capacity including the terminator
 * @param boole final -> TRUE for the last fragment
 *
 * @return boole -> TRUE when the buffer can hold the requested bytes
 *
 * @attention on failure the caller retains the old buffer and its reservation
 */
static boole _ws_internal__grow_message(struct ws_frame_data *frame, uint64 needed, uint64 limit, boole final)
{
    uint64 old_capacity = 0;
    uint64 capacity = 0;
    uint8 *replacement = NULL_POINTER;

    old_capacity = frame->reserved_bytes;
    capacity = needed;
    if (needed <= old_capacity)
    {
        return TRUE;
    }
    if (!final && old_capacity > needed / 2)
    {
        capacity = old_capacity > limit / 2 ? limit : old_capacity * 2;
    }

    // reserve both buffer sizes
    if (!_ws_internal__reserve_incoming(frame, old_capacity + capacity))
    {
        if (capacity == needed || !_ws_internal__reserve_incoming(frame, old_capacity + needed))
        {
            return FALSE;
        }
        capacity = needed;
    }
    if (frame->msg == NULL_POINTER)
    {
        replacement = (uint8 *)memorymanager__allocate(capacity, MEMALLOC_TYPE_WEBSOCKET);
    }
    else
    {
        replacement = (uint8 *)memorymanager__realloc((nuint)frame->msg, capacity);
    }
    if (replacement == NULL)
    {
        atomic_fetch_sub(&ws_incoming_bytes, capacity);
        frame->reserved_bytes = old_capacity;
        return FALSE;
    }
    if (old_capacity != 0)
    {
        atomic_fetch_sub(&ws_incoming_bytes, old_capacity);
    }
    frame->reserved_bytes = capacity;
    frame->msg = replacement;
    return TRUE;
}

/**
 * @brief releases the incoming message and resets its deadlines
 *
 * @param struct ws_frame_data* frame -> receive state for the current message
 *
 * @return void
 */
static void _ws_internal__release_incoming(struct ws_frame_data *frame)
{
    // media buffers are borrowed
    if (frame->reserved_bytes != 0)
    {
        memorymanager__free((nuint)frame->msg);
        atomic_fetch_sub(&ws_incoming_bytes, frame->reserved_bytes);
        frame->reserved_bytes = 0;
    }
    frame->msg = NULL_POINTER;
    frame->client->incoming_deadline = 0;
    frame->client->incoming_progress_deadline = 0;
}

/**
 * @brief closes the socket handle
 *
 * @param ws_socket_handle_t fd -> open socket handle
 *
 * @return void
 */
static void _ws_internal__close_socket(ws_socket_handle_t fd)
{
#ifndef _WIN32
    shutdown(fd, SHUT_RDWR);
    close(fd);
#else
    closesocket(fd);
#endif
}

/**
 * @brief interrupts socket I/O while leaving the handle open
 *
 * @param ws_socket_handle_t fd -> open socket handle
 *
 * @return void
 *
 * @attention the reader closes the socket after it finishes using the handle
 */
static void _ws_internal__shutdown_socket(ws_socket_handle_t fd)
{
    shutdown(fd, LOCAL_DEFINE__SHUTDOWN_BOTH);
}

/**
 * @brief waits until one of the supplied sockets is ready for reading or writing
 *
 * @param ws_pollfd_t* descriptors -> socket entries with the events to wait for. The operating system writes the events that occurred into these same entries
 * @param uint64 count -> number of socket entries in descriptors
 * @param int32 milliseconds -> maximum time to wait, or -1 to wait without a time limit
 *
 * @return int32 -> number of sockets with events, 0 when the wait expires, or -1 on error
 */
static int32 _ws_internal__chat_poll(ws_pollfd_t *descriptors, uint64 count, int32 milliseconds)
{
#ifdef _WIN32
    return WSAPoll(descriptors, (ULONG)count, milliseconds);
#else
    return poll(descriptors, (nfds_t)count, milliseconds);
#endif
}

/**
 * @brief checks whether the last socket operation can be tried again
 *
 * @return boole -> TRUE when the socket could not accept the operation yet or the operation was interrupted. FALSE for other errors
 *
 * @attention call this immediately after a failed socket operation on the same thread, before another operation can replace the operating system error
 */
static boole _ws_internal__socket_would_block(void)
{
#ifdef _WIN32
    int32 error = 0;

    error = WSAGetLastError();

    return error == WSAEWOULDBLOCK || error == WSAEINTR;
#else
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
#endif
}

/**
 * @brief reads bytes from a socket and waits for more data when a chat socket cannot provide any bytes yet
 *
 * @param ws_cli_conn_t* client -> connection whose socket supplies the incoming bytes
 * @param void* buffer -> destination buffer for the bytes that were received
 * @param uint64 length -> maximum number of bytes that fit in buffer
 *
 * @return ssize_t -> number of bytes received, 0 when the peer closes its connection, or -1 on error. Audio and video sockets keep their existing receive behavior
 *
 * @attention the connection's reader owns this call. Do not hold application locks while waiting for incoming bytes
 */
static ssize_t _ws_internal__receive_bytes(ws_cli_conn_t *client, void *buffer, uint64 length)
{
#ifdef AFL_FUZZ
    return read(client->client_sock, buffer, length);
#else
    uint64 now = 0;
    uint64 wait = 0;
    ssize_t received = 0;
    ws_pollfd_t descriptor = { 0 };
    boole stopped = FALSE;

    for (;;)
    {
        now = _ws_internal__audio_clock_ms();
        if (client->media_hello_deadline != 0 && now >= client->media_hello_deadline)
        {
            _ws_internal__record_close_reason(client, "media attachment deadline exceeded");
            return -1;
        }
        if (client->incoming_deadline != 0 && (now >= client->incoming_deadline || now >= client->incoming_progress_deadline))
        {
            _ws_internal__record_close_reason(client, "incoming message deadline exceeded");
            return -1;
        }
        if (client->media_purpose != LOCAL_DEFINE__MEDIA_PURPOSE_NONE)
        {
            wait = LOCAL_DEFINE__AUDIO_IDLE_TIMEOUT_MS;
            if (client->media_hello_deadline != 0 && client->media_hello_deadline - now < wait)
            {
                wait = client->media_hello_deadline - now;
            }
            if (client->incoming_deadline != 0)
            {
                if (client->incoming_deadline - now < wait)
                {
                    wait = client->incoming_deadline - now;
                }
                if (client->incoming_progress_deadline - now < wait)
                {
                    wait = client->incoming_progress_deadline - now;
                }
            }
            if (_ws_internal__set_socket_timeout(client->client_sock, SO_RCVTIMEO, (uint32)wait) != 0)
            {
                return -1;
            }
        }
        received = recv(client->client_sock, buffer, (int32)(length > INT_MAX ? INT_MAX : length), 0);
        now = _ws_internal__audio_clock_ms();
        if ((client->media_hello_deadline != 0 && now >= client->media_hello_deadline) || (client->incoming_deadline != 0 && (now >= client->incoming_deadline || now >= client->incoming_progress_deadline)))
        {
            _ws_internal__record_close_reason(client, "incoming message or attachment deadline exceeded");
            return -1;
        }
        if (received > 0)
        {
            atomic_fetch_add_explicit(&ws_received_bytes, (uint64)received, memory_order_relaxed);
            if (client->incoming_deadline != 0)
            {
                client->incoming_progress_deadline = _ws_internal__audio_clock_ms() + LOCAL_DEFINE__MESSAGE_PROGRESS_MS;
            }
        }
        if (received >= 0 || !client->chat_mode || !_ws_internal__socket_would_block())
        {
            if (received <= 0)
            {
                _ws_internal__record_close_reason(client, received == 0 ? "peer closed TCP connection" : "socket receive failed");
            }
            return received;
        }
        descriptor.revents = 0;
        descriptor.fd = client->client_sock;
        descriptor.events = POLLIN;
        if (_ws_internal__chat_poll(&descriptor, 1, LOCAL_DEFINE__CHAT_POLL_TIMEOUT_MS) < 0 && !_ws_internal__socket_would_block())
        {
            _ws_internal__record_close_reason(client, "socket receive poll failed");
            return -1;
        }

        // recheck cancellation after WSAPoll
        RUNTIME_WINDOWS
        {
            pthread_mutex_lock(&chat_mutex);
            stopped = client->chat != NULL && client->chat->stopped;
            pthread_mutex_unlock(&chat_mutex);
            if (stopped)
            {
                return -1;
            }
        }
    }
#endif
}

/**
 * @brief waits up to ten milliseconds for a change in the outgoing chat queues
 *
 * @param pthread_cond_t* condition -> condition to wait on while temporarily releasing chat_mutex
 *
 * @return void
 *
 * @attention the caller must hold chat_mutex. The mutex is held again when this function returns, including when the wait ends without a notification
 */
static void _ws_internal__chat_wait_briefly(pthread_cond_t *condition)
{
    struct timespec until = { 0 };

    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_nsec += 10000000;
    // carry nanoseconds into seconds
    if (until.tv_nsec >= 1000000000)
    {
        until.tv_nsec -= 1000000000;
        until.tv_sec++;
    }
    pthread_cond_timedwait(condition, &chat_mutex, &until);
}

/**
 * @brief estimates memory available when the server starts
 *
 * @return uint64 -> available bytes or zero when detection fails
 */
static uint64 _ws_internal__available_memory(void)
{
#ifdef _WIN32
    MEMORYSTATUSEX status = { 0 };

    status.dwLength = sizeof(status);
    if (!GlobalMemoryStatusEx(&status))
    {
        return 0;
    }
    return status.ullAvailPhys < status.ullAvailPageFile ? status.ullAvailPhys : status.ullAvailPageFile;
#elif defined(__APPLE__)
    mach_port_t host = MACH_PORT_NULL;
    vm_statistics64_data_t stats = { 0 };
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    vm_size_t page_size = 0;
    uint64 bytes = 0;

    host = mach_host_self();
    if (host_page_size(host, &page_size) == KERN_SUCCESS && host_statistics64(host, HOST_VM_INFO64, (host_info64_t)&stats, &count) == KERN_SUCCESS)
    {
        bytes = ((uint64)stats.free_count + stats.inactive_count) * page_size;
    }
    mach_port_deallocate(mach_task_self(), host);
    return bytes;
#elif defined(__linux__)
    FILE *file = NULL_POINTER;
    char line[256] = { 0 };
    uint64 available = 0;
    uint64 limit = 0;
    uint64 used = 0;

    // include reclaimable memory
    file = fopen("/proc/meminfo", "r");
    if (file != NULL_POINTER)
    {
        while (fgets(line, sizeof(line), file))
        {
            if (sscanf(line, "MemAvailable: %llu kB", &available) == 1)
            {
                available *= 1024;
                break;
            }
        }
        fclose(file);
    }

    // respect container limits
    file = fopen("/sys/fs/cgroup/memory.max", "r");
    if (file != NULL_POINTER)
    {
        if (fscanf(file, "%llu", &limit) != 1)
        {
            limit = 0;
        }
        fclose(file);
    }
    if (limit != 0)
    {
        file = fopen("/sys/fs/cgroup/memory.current", "r");
        if (file != NULL_POINTER)
        {
            if (fscanf(file, "%llu", &used) == 1)
            {
                limit = used < limit ? limit - used : 1;
            }
            fclose(file);
        }
        if (!available || limit < available)
        {
            available = limit;
        }
    }
    return available;
#else
    return 0;
#endif
}

/**
 * @brief sizes outgoing queues without allocating their budget
 *
 * @param uint64 available -> available system memory in bytes
 *
 * @return uint64 -> automatic queue budget in bytes
 */
static uint64 _ws_internal__chat_budget(uint64 available)
{
    uint64 bytes = 0;

    if (!available)
    {
        return LOCAL_DEFINE__CHAT_FALLBACK_BYTES;
    }
    bytes = available / 8;
    if (bytes > SIZE_MAX / 4)
    {
        bytes = SIZE_MAX / 4;
    }
    if (bytes < LOCAL_DEFINE__MIB)
    {
        bytes = LOCAL_DEFINE__MIB;
    }
    return bytes;
}

/**
 * @brief counts queued deliveries and broadcasts still being submitted
 *
 * @return boole -> TRUE when there is room for another broadcast
 *
 * @attention the caller holds chat_mutex
 */
static boole _ws_internal__chat_has_room(void)
{
    uint64 window = 0;

    if (chat_budget == SIZE_MAX)
    {
        return TRUE;
    }

    // estimate two seconds of work
    window = chat_deliveries_per_second * 2;
    if (window < chat_connections * 2)
    {
        window = chat_connections * 2;
    }
    return chat_messages + chat_active_broadcasts * chat_connections < window && chat_bytes < chat_budget / 2;
}

/**
 * @brief gives one sender a turn after the other waiting senders
 *
 * @param struct ws_chat_queue* queue -> connection with pending requests
 *
 * @attention the caller holds chat_mutex
 *
 * @return void
 */
static void _ws_internal__chat_schedule_requests(struct ws_chat_queue *queue)
{
    queue->request_next = NULL_POINTER;
    if (chat_request_last)
    {
        chat_request_last->request_next = queue;
    }
    else
    {
        chat_request_first = queue;
        pthread_cond_signal(&chat_broadcast_ready);
    }
    chat_request_last = queue;
}

/**
 * @brief dispatches queued requests when the writers have space
 *
 * @param void* unused -> unused worker argument
 *
 * @return void* -> NULL when stopping
 */
static void *_ws_internal__chat_dispatch_requests(void *unused)
{
    struct ws_chat_queue *queue = NULL_POINTER;
    struct ws_chat_request *request = NULL_POINTER;
    uint64 charge = 0;
    boole dispatch = FALSE;

    (void)unused;
    pthread_mutex_lock(&chat_mutex);
    for (;;)
    {
        // wait for outgoing space
        while (!chat_workers_stopping && (!chat_request_first || (chat_request_first->request_first->broadcast && !_ws_internal__chat_has_room())))
        {
            pthread_cond_wait(&chat_broadcast_ready, &chat_mutex);
        }
        if (chat_workers_stopping)
        {
            pthread_mutex_unlock(&chat_mutex);
            return NULL_POINTER;
        }

        // take one request
        queue = chat_request_first;
        chat_request_first = queue->request_next;
        if (!chat_request_first)
        {
            chat_request_last = NULL_POINTER;
        }
        queue->request_next = NULL_POINTER;
        request = queue->request_first;
        queue->request_first = request->next;
        if (!queue->request_first)
        {
            queue->request_last = NULL_POINTER;
        }
        charge = request->charge;
        queue->dispatching = TRUE;

        // never call handlers under chat_mutex
        dispatch = !queue->stopped && !queue->close_requested && !queue->leaving;
        pthread_mutex_unlock(&chat_mutex);
        if (dispatch)
        {
            request->dispatch(queue->client, request->id, request->received_ms, request->text);
        }
        memorymanager__free((nuint)request);
        pthread_mutex_lock(&chat_mutex);

        // rotate to the next sender
        chat_request_bytes -= charge;
        queue->dispatching = FALSE;
        if (queue->request_first)
        {
            _ws_internal__chat_schedule_requests(queue);
        }
        if (chat_waiting_readers)
        {
            pthread_cond_broadcast(&chat_request_space);
        }
        if (queue->leaving)
        {
            pthread_cond_broadcast(&chat_cleanup_changed);
        }
    }
}

/**
 * @brief finishes any active handler before the connection slot can be reused
 *
 * @param ws_cli_conn_t* client -> departing connection
 *
 * @return void
 */
static void _ws_internal__chat_finish_requests(ws_cli_conn_t *client)
{
    struct ws_chat_queue *queue = NULL_POINTER;
    struct ws_chat_queue *previous = NULL_POINTER;
    struct ws_chat_queue *cursor = NULL_POINTER;
    struct ws_chat_request *request = NULL_POINTER;
    struct ws_chat_request *next = NULL_POINTER;

    pthread_mutex_lock(&chat_mutex);
    queue = client->chat;
    if (!queue)
    {
        pthread_mutex_unlock(&chat_mutex);
        return;
    }
    queue->leaving = TRUE;
    while (queue->dispatching)
    {
        pthread_cond_wait(&chat_cleanup_changed, &chat_mutex);
    }

    // unlink this sender
    if (queue->request_first)
    {
        for (cursor = chat_request_first; cursor && cursor != queue; cursor = cursor->request_next)
        {
            previous = cursor;
        }
        if (previous)
        {
            previous->request_next = queue->request_next;
        }
        else
        {
            chat_request_first = queue->request_next;
        }
        if (chat_request_last == queue)
        {
            chat_request_last = previous;
        }
        queue->request_next = NULL_POINTER;
        pthread_cond_signal(&chat_broadcast_ready);
    }

    // release unprocessed requests
    request = queue->request_first;
    queue->request_first = NULL_POINTER;
    queue->request_last = NULL_POINTER;
    for (next = request; next; next = next->next)
    {
        chat_request_bytes -= next->charge;
    }
    if (chat_waiting_readers)
    {
        pthread_cond_broadcast(&chat_request_space);
    }
    pthread_mutex_unlock(&chat_mutex);

    while (request)
    {
        next = request->next;
        memorymanager__free((nuint)request);
        request = next;
    }
}

/**
 * @brief builds the WebSocket frame header for an outgoing message
 *
 * @param struct ws_chat_job* job -> message containing the frame type, encoded bytes and byte count. The generated header and its length are stored in this same message
 *
 * @return boole -> TRUE when the message can be framed. FALSE when its length or data is invalid
 *
 * @attention the caller must own this message while changing its header
 */
static boole _ws_internal__chat_make_header(struct ws_chat_job *job)
{
    uint64 i = 0;

    if (job->size > LOCAL_DEFINE__MAX_FRAME_BYTES || (job->size > 0 && job->encoded == NULL_POINTER) || (job->type >= WS_FR_OP_CLSE && job->size > 125))
    {
        return FALSE;
    }
    job->header[0] = WS_FIN | job->type;
    // encode the payload length
    if (job->size <= 125)
    {
        job->header[1] = (uint8)job->size;
        job->header_size = 2;
    }
    else if (job->size <= 65535)
    {
        job->header[1] = 126;
        job->header[2] = (uint8)(job->size >> 8);
        job->header[3] = (uint8)job->size;
        job->header_size = 4;
    }
    else
    {
        job->header[1] = 127;
        for (i = 0; i < 8; i++)
        {
            job->header[2 + i] = (uint8)((uint64)job->size >> (56 - 8 * i));
        }
        job->header_size = 10;
    }
    return TRUE;
}

/**
 * @brief frees one outgoing message and removes its reserved memory from the queue's totals after all of its buffers have been released
 *
 * @param struct ws_chat_job* job -> detached message to release, including its callback data and any encoded bytes. The message must no longer be in use by an encoder or writer
 *
 * @return void
 *
 * @attention do not hold chat_mutex when calling this function. Release callbacks run before that mutex is acquired to update the queue's totals
 */
static void _ws_internal__chat_release_job(struct ws_chat_job *job)
{
    struct ws_chat_queue *queue = NULL_POINTER;
    uint64 charge = 0;

    queue = job->queue;
    charge = job->charge;
    if (job->release_context != NULL)
    {
        job->release_context(job->context);
    }
    if (job->encoded != NULL && job->release_encoded != NULL)
    {
        job->release_encoded(job->encoded);
    }
    memorymanager__free((nuint)job);
    // release the queue reservation
    if (queue != NULL)
    {
        pthread_mutex_lock(&chat_mutex);
        queue->bytes -= charge;
        queue->messages--;
        chat_bytes -= charge;
        chat_messages--;
        if (chat_request_first && _ws_internal__chat_has_room())
        {
            pthread_cond_signal(&chat_broadcast_ready);
        }
        if (queue->stopped && queue->messages == 0)
        {
            pthread_cond_broadcast(&chat_cleanup_changed);
        }
        pthread_mutex_unlock(&chat_mutex);
    }
}

/**
 * @brief frees a detached list of outgoing messages and their buffers
 *
 * @param struct ws_chat_job* jobs -> first message to release, or NULL when there are no messages
 *
 * @return void
 *
 * @attention do not hold chat_mutex. No encoder or writer may still be using any message in this list
 */
static void _ws_internal__chat_release_list(struct ws_chat_job *jobs)
{
    struct ws_chat_job *next = NULL_POINTER;

    // save next before release
    while (jobs != NULL)
    {
        next = jobs->next;
        _ws_internal__chat_release_job(jobs);
        jobs = next;
    }
}

/**
 * @brief lets outgoing workers free cancelled messages after the caller returns
 *
 * @param struct ws_chat_job* jobs -> detached messages that are no longer in use by an encoder or writer
 *
 * @return void
 */
static void _ws_internal__chat_defer_release(struct ws_chat_job *jobs)
{
    struct ws_chat_job *last = NULL_POINTER;

    last = jobs;
    if (jobs == NULL)
    {
        return;
    }
    while (last->next != NULL)
    {
        last = last->next;
    }
    pthread_mutex_lock(&chat_mutex);
    if (!chat_workers_running || chat_workers_stopping)
    {
        pthread_mutex_unlock(&chat_mutex);
        _ws_internal__chat_release_list(jobs);
        return;
    }
    // append cancelled jobs
    if (chat_cancelled_last != NULL)
    {
        chat_cancelled_last->next = jobs;
    }
    else
    {
        chat_cancelled_first = jobs;
    }
    chat_cancelled_last = last;
    pthread_cond_broadcast(&chat_encode_ready);
    pthread_mutex_unlock(&chat_mutex);
}

/**
 * @brief takes at most 64 cancelled messages so cleanup also leaves time for sending
 *
 * @return struct ws_chat_job* -> detached messages. Their counts keep the connections alive until release
 *
 * @attention the caller holds chat_mutex and frees the messages after unlocking
 */
static struct ws_chat_job *_ws_internal__chat_take_cancelled_locked(void)
{
    struct ws_chat_job *first = NULL_POINTER;
    struct ws_chat_job *last = NULL_POINTER;
    uint64 count = 1;

    first = chat_cancelled_first;
    last = first;
    if (first == NULL)
    {
        return NULL;
    }
    // limit one cleanup batch
    while (last->next != NULL && count < 64)
    {
        last = last->next;
        count++;
    }
    chat_cancelled_first = last->next;
    if (chat_cancelled_first == NULL)
    {
        chat_cancelled_last = NULL;
    }
    last->next = NULL;
    return first;
}

/**
 * @brief adds a detached list of messages to another list awaiting cleanup
 *
 * @param struct ws_chat_job** collected -> address of the list that will receive the messages
 * @param struct ws_chat_job* jobs -> first message to add, or NULL when there are no messages to add
 *
 * @return void
 *
 * @attention the caller must own both lists. This function only links the lists together. Their messages and buffers are freed separately
 */
static void _ws_internal__chat_collect(struct ws_chat_job **collected, struct ws_chat_job *jobs)
{
    struct ws_chat_job *last = NULL_POINTER;

    if (jobs == NULL)
    {
        return;
    }
    last = jobs;
    while (last->next != NULL)
    {
        last = last->next;
    }
    // join detached job lists
    last->next = *collected;
    *collected = jobs;
}

/**
 * @brief removes a connection from the writer's list
 *
 * @param struct ws_chat_queue* queue -> idle or stopped connection
 *
 * @return void
 *
 * @attention the caller holds chat_mutex
 */
static void _ws_internal__chat_unlink_locked(struct ws_chat_queue *queue)
{
    if (queue->previous != NULL_POINTER)
    {
        queue->previous->next = queue->next;
    }
    else if (queue->writer->first == queue)
    {
        queue->writer->first = queue->next;
    }
    if (queue->next != NULL_POINTER)
    {
        queue->next->previous = queue->previous;
    }
    queue->previous = NULL_POINTER;
    queue->next = NULL_POINTER;
}

/**
 * @brief queues one connection for encoding
 *
 * @param struct ws_chat_queue* queue -> connection with a new first message
 *
 * @return void
 *
 * @attention the caller holds chat_mutex. Priority traffic may move ahead of waiting messages
 */
static void _ws_internal__chat_schedule_locked(struct ws_chat_queue *queue)
{
    if (queue == chat_encode_first || queue->encode_previous != NULL_POINTER)
    {
        return;
    }

    // append once per connection
    queue->encode_previous = chat_encode_last;
    if (chat_encode_last != NULL_POINTER)
    {
        chat_encode_last->encode_next = queue;
    }
    else
    {
        chat_encode_first = queue;
    }
    chat_encode_last = queue;
    pthread_cond_signal(&chat_encode_ready);
}

/**
 * @brief removes a connection from the list awaiting encoding
 *
 * @param struct ws_chat_queue* queue -> connection claimed by a worker or stopped
 *
 * @return void
 *
 * @attention the caller holds chat_mutex
 */
static void _ws_internal__chat_unschedule_locked(struct ws_chat_queue *queue)
{
    if (queue->encode_previous != NULL_POINTER)
    {
        queue->encode_previous->encode_next = queue->encode_next;
    }
    else if (chat_encode_first == queue)
    {
        chat_encode_first = queue->encode_next;
    }
    if (queue->encode_next != NULL_POINTER)
    {
        queue->encode_next->encode_previous = queue->encode_previous;
    }
    else if (chat_encode_last == queue)
    {
        chat_encode_last = queue->encode_previous;
    }
    queue->encode_previous = NULL_POINTER;
    queue->encode_next = NULL_POINTER;
}

/**
 * @brief removes the first message from a connection's outgoing queue
 *
 * @param struct ws_chat_queue* queue -> connection queue whose first message will be removed
 *
 * @return struct ws_chat_job* -> removed message, or NULL when the queue was empty. The caller must release the returned message when it is no longer needed
 *
 * @attention the caller must hold chat_mutex. The removed message remains counted in the queue's reserved memory until its buffers have been released
 */
static struct ws_chat_job *_ws_internal__chat_remove_first(struct ws_chat_queue *queue)
{
    struct ws_chat_job *job = NULL_POINTER;

    job = queue->first;
    if (job != NULL)
    {
        queue->first = job->next;
        if (queue->last_ordered == job)
        {
            queue->last_ordered = NULL_POINTER;
        }
        // reset empty queue tail
        if (queue->first == NULL)
        {
            queue->last = NULL_POINTER;
            // keep close deadlines visible
            if (!queue->close_requested)
            {
                _ws_internal__chat_unlink_locked(queue);
            }
        }
        job->next = NULL_POINTER;
    }
    return job;
}

/**
 * @brief stops a connection and detaches the queued messages that can be freed immediately
 *
 * @param struct ws_chat_queue* queue -> connection queue to stop and cancel
 *
 * @return struct ws_chat_job* -> detached messages for the caller to release after unlocking chat_mutex, or NULL when no messages can be released immediately
 *
 * @attention the caller must hold chat_mutex. A message still being encoded or written stays in the queue until its worker has finished using it
 */
static struct ws_chat_job *_ws_internal__chat_abort_locked(struct ws_chat_queue *queue)
{
    struct ws_chat_job *cancelled = NULL_POINTER;

    if (!queue->stopped)
    {
        queue->stopped = TRUE;
        pthread_cond_broadcast(&chat_request_space);
        _ws_internal__chat_unschedule_locked(queue);
        _ws_internal__shutdown_socket(queue->client->client_sock);
    }
    queue->last_ordered = NULL_POINTER;
    cancelled = queue->first;

    // preserve the active job
    if (cancelled != NULL && (cancelled->encoding || queue->writer_active))
    {
        cancelled = queue->first->next;
        queue->first->next = NULL;
        queue->last = queue->first;
    }
    else
    {
        queue->first = NULL;
        queue->last = NULL;
    }
    pthread_cond_broadcast(&chat_cleanup_changed);
    return cancelled;
}

/**
 * @brief stops a chat connection and releases messages that are no longer in use
 *
 * @param ws_cli_conn_t* client -> connection whose outgoing queue and socket should be stopped
 *
 * @return void
 *
 * @attention the caller must keep client alive and must not hold chat_mutex. This function leaves final connection cleanup to the connection's reader
 */
static void _ws_internal__chat_abort(ws_cli_conn_t *client)
{
    struct ws_chat_job *cancelled = NULL_POINTER;

    pthread_mutex_lock(&chat_mutex);
    if (client->chat != NULL)
    {
        cancelled = _ws_internal__chat_abort_locked(client->chat);
    }
    pthread_mutex_unlock(&chat_mutex);
    // defer detached job cleanup
    _ws_internal__chat_defer_release(cancelled);
}

/**
 * @brief queues a message within the connection and server byte limits
 *
 * @param ws_cli_conn_t* client -> connection that should receive the message
 * @param struct ws_chat_job* job -> message whose ownership transfers to this function on every return
 *
 * @return int64 -> 0 when the message was queued or a duplicate close was handled. -1 when the message could not be queued
 *
 * @attention the caller must keep client alive and must not hold chat_mutex. Exceeding a queue limit stops that connection and cancels its waiting messages
 */
static int64 _ws_internal__chat_add_job(ws_cli_conn_t *client, struct ws_chat_job *job)
{
    struct ws_chat_queue *queue = NULL_POINTER;
    struct ws_chat_job *cancelled = NULL_POINTER;
    struct ws_chat_job *previous = NULL_POINTER;
    struct ws_chat_job *next = NULL_POINTER;
    uint64 byte_limit = 0;
    uint64 client_byte_limit = 0;
    boole client_bytes_full = FALSE;
    boole total_bytes_full = FALSE;
    int64 result = -1;

    pthread_mutex_lock(&chat_mutex);
    queue = client != NULL ? client->chat : NULL;
    byte_limit = chat_budget;
    client_byte_limit = chat_client_budget;

    // reserve space for controls and keys
    if (job->order != WS_CHAT_CONTROL && job->order != WS_CHAT_KEY && chat_budget != SIZE_MAX)
    {
        byte_limit -= byte_limit / 64;
        client_byte_limit -= client_byte_limit / 64;
    }
    if (queue != NULL && !queue->stopped && !queue->close_requested)
    {
        // include every job header
        client_bytes_full = job->charge > client_byte_limit || queue->bytes > client_byte_limit - job->charge;
        total_bytes_full = job->charge > byte_limit || chat_bytes > byte_limit - job->charge;

        // retry busy attachment queues
        if (job->bulk && (queue->messages >= 4 || client_bytes_full || total_bytes_full || job->charge > chat_budget / 4 || chat_bytes > chat_budget / 4 - job->charge))
        {
            result = 2;
        }
        else if (client_bytes_full || total_bytes_full)
        {
#ifdef WS_CHAT_TEST_COUNTERS
            chat_failures_client_bytes += client_bytes_full;
            chat_failures_total_bytes += total_bytes_full;
#endif
            if (client_bytes_full)
            {
                _ws_internal__record_close_reason(client, "client outgoing byte limit exceeded");
            }
            else
            {
                _ws_internal__record_close_reason(client, "server outgoing byte limit exceeded");
            }
            cancelled = _ws_internal__chat_abort_locked(queue);
        }
        else
        {
            // track only active connections
            if (queue->first == NULL_POINTER)
            {
                queue->next = queue->writer->first;
                if (queue->next != NULL_POINTER)
                {
                    queue->next->previous = queue;
                }
                queue->writer->first = queue;
            }
            job->queue = queue;
            if (job->order == WS_CHAT_CONTROL || job->order == WS_CHAT_KEY)
            {
                next = queue->first;

                // preserve membership before keys
                if (job->order == WS_CHAT_KEY && queue->last_ordered)
                {
                    previous = queue->last_ordered;
                    next = previous->next;
                }
                else if (next && (next->encoding || queue->writer_active || next->written != 0))
                {
                    previous = next;
                    next = next->next;
                }

                // preserve equal priority order
                while (next && (next->order == WS_CHAT_CONTROL || (job->order == WS_CHAT_KEY && next->order == WS_CHAT_KEY)))
                {
                    previous = next;
                    next = next->next;
                }
                job->next = next;
                if (previous != NULL)
                {
                    previous->next = job;
                }
                else
                {
                    queue->first = job;
                }
                if (next == NULL)
                {
                    queue->last = job;
                }
            }
            else
            {
                if (queue->last != NULL)
                {
                    queue->last->next = job;
                }
                else
                {
                    queue->first = job;
                }
                queue->last = job;
                if (job->order == WS_CHAT_ORDERED)
                {
                    queue->last_ordered = job;
                }
            }
            queue->bytes += job->charge;
            queue->messages++;
            chat_bytes += job->charge;
            chat_messages++;
            if (job->type == WS_FR_OP_CLSE)
            {
                queue->close_requested = TRUE;
                pthread_cond_broadcast(&chat_request_space);
                queue->close_deadline = _ws_internal__audio_clock_ms() + LOCAL_DEFINE__CHAT_CLOSE_DRAIN_MS;
            }
            if (queue->first == job)
            {
                if (job->ready)
                {
                    pthread_cond_signal(&queue->writer->ready);
                }
                else
                {
                    _ws_internal__chat_schedule_locked(queue);
                }
            }
            result = 0;
        }
    }
    else if (queue != NULL && !queue->stopped && queue->close_requested && job->type == WS_FR_OP_CLSE)
    {
        result = 1;
    }
    pthread_mutex_unlock(&chat_mutex);
    _ws_internal__chat_defer_release(cancelled);
    if (result != 0)
    {
        _ws_internal__chat_release_job(job);
    }
    return result == 2 ? 1 : result < 0 ? -1 : 0;
}

/**
 * @brief copies a complete frame's contents into the outgoing chat queue
 *
 * @param ws_cli_conn_t* client -> connection that should receive the frame
 * @param const char* data -> frame contents to copy. May be NULL for an empty frame
 * @param uint64 size -> number of bytes to copy from data
 * @param int64 type -> webSocket frame type, such as text, ping, pong or close
 *
 * @return int64 -> 0 when the frame was accepted, or -1 when it could not be queued
 *
 * @attention the caller keeps ownership of data and must keep client alive. Do not hold chat_mutex. Allocation or frame validation failure aborts the connection instead of leaving its outgoing message sequence incomplete
 */
static int64 _ws_internal__chat_queue_frame(ws_cli_conn_t *client, const char *data, uint64 size, int64 type)
{
    struct ws_chat_job *job = NULL_POINTER;

    if (size > LOCAL_DEFINE__MAX_FRAME_BYTES || size > SIZE_MAX - sizeof(*job) || (size != 0 && data == NULL))
    {
        ws_abort_client(client);
        return -1;
    }
    job = (struct ws_chat_job *)memorymanager__allocate(sizeof(*job) + size, MEMALLOC_TYPE_WEBSOCKET);
    if (job == NULL)
    {
        ws_abort_client(client);
        return -1;
    }
    if (size != 0)
    {
        // store payload with job
        job->encoded = job->payload;
        memcpy(job->encoded, data, size);
    }
    job->size = size;
    job->charge = size + sizeof(*job);
    job->type = type;
    job->ready = TRUE;
    if (!_ws_internal__chat_make_header(job))
    {
        _ws_internal__chat_release_job(job);
        ws_abort_client(client);
        return -1;
    }
    return _ws_internal__chat_add_job(client, job);
}

/**
 * @brief converts queued messages into outgoing bytes without holding the chat queue mutex or waiting for sockets to accept data
 *
 * @param void* unused -> unused thread argument, passed as NULL when the worker starts
 *
 * @return void* -> NULL when the shared workers are asked to stop
 *
 * @attention each connection has at most one message being encoded at a time. The message count keeps its queue alive until encoding and cleanup finish
 */
static void *_ws_internal__chat_encode_worker(void *unused)
{
    struct ws_chat_queue *queue = NULL_POINTER;
    struct ws_chat_job *job = NULL_POINTER;
    struct ws_chat_job *cancelled = NULL_POINTER;
    char *encoded = NULL_POINTER;
    uint64 encoded_size = 0;
    boole valid = FALSE;
    boole cleanup_turn = TRUE;

    (void)unused;
    for (;;)
    {
        pthread_mutex_lock(&chat_mutex);
        cancelled = NULL;
        for (;;)
        {
            // alternate cleanup with encoding
            if (chat_cancelled_first != NULL && cleanup_turn)
            {
                cancelled = _ws_internal__chat_take_cancelled_locked();
                break;
            }
            if (chat_workers_stopping)
            {
                pthread_mutex_unlock(&chat_mutex);
                return NULL;
            }
            queue = chat_encode_first;
            if (queue != NULL_POINTER)
            {
                _ws_internal__chat_unschedule_locked(queue);
                break;
            }
            if (chat_cancelled_first != NULL)
            {
                cancelled = _ws_internal__chat_take_cancelled_locked();
                break;
            }
            pthread_cond_wait(&chat_encode_ready, &chat_mutex);
        }
        // release outside the mutex
        if (cancelled != NULL)
        {
            pthread_mutex_unlock(&chat_mutex);
            _ws_internal__chat_release_list(cancelled);
            cleanup_turn = FALSE;
            continue;
        }
        cleanup_turn = TRUE;
        job = queue->first;
        job->encoding = TRUE;

        pthread_mutex_unlock(&chat_mutex);

        encoded_size = 0;
        // encode outside the mutex
        encoded = job->encode(job->context, &encoded_size);
        job->release_context(job->context);
        job->context = NULL;
        job->release_context = NULL;
        job->encoded = encoded;
        job->size = encoded_size;
        valid = encoded != NULL && encoded_size <= job->charge - sizeof(*job) && _ws_internal__chat_make_header(job);

        pthread_mutex_lock(&chat_mutex);
        job->encoding = FALSE;
        cancelled = NULL;
        if (!valid || queue->stopped)
        {
#ifdef WS_CHAT_TEST_COUNTERS
            chat_failures_encoding += !valid;
#endif
            // abort on encoding failure
            if (!valid)
            {
                _ws_internal__record_close_reason(queue->client, "outgoing message encoding failed");
            }
            cancelled = _ws_internal__chat_abort_locked(queue);
        }
        else
        {
            job->ready = TRUE;
            pthread_cond_signal(&queue->writer->ready);
        }
        pthread_mutex_unlock(&chat_mutex);
        _ws_internal__chat_release_list(cancelled);
    }
}

/**
 * @brief sends one small part of the first queued frame without waiting for the socket to accept more bytes
 *
 * @param struct ws_chat_queue* queue -> connection queue whose first frame is ready to be written
 *
 * @return boole -> TRUE when sending can continue, including when the socket must wait until a later attempt. FALSE when the connection can no longer be written
 *
 * @attention the writer must mark the queue as writer_active before releasing chat_mutex and calling this function. That mark keeps the socket and first message alive until the writer finishes using them
 */
static boole _ws_internal__chat_write_piece(struct ws_chat_queue *queue)
{
    struct ws_chat_job *job = NULL_POINTER;
    uint8 first_piece[LOCAL_DEFINE__CHAT_WRITE_BYTES]; // filled before sending
    const char *bytes = NULL_POINTER;
    uint64 remaining = 0;
    uint64 header_bytes = 0;
    ssize_t written = 0;

    job = queue->first;
    remaining = job->header_size + job->size - job->written;
    if (remaining > LOCAL_DEFINE__CHAT_WRITE_BYTES)
    {
        remaining = LOCAL_DEFINE__CHAT_WRITE_BYTES;
    }
    if (job->written < job->header_size)
    {
        // send header with payload
        header_bytes = job->header_size - job->written;
        memcpy(first_piece, job->header + job->written, header_bytes);
        if (remaining > header_bytes)
        {
            memcpy(first_piece + header_bytes, job->encoded, remaining - header_bytes);
        }
        bytes = (const char *)first_piece;
    }
    else
    {
        bytes = job->encoded + (job->written - job->header_size);
    }
    written = send(queue->client->client_sock, bytes, (int32)remaining, MSG_NOSIGNAL);
    if (written < 0 && _ws_internal__socket_would_block())
    {
        return TRUE;
    }
    if (written <= 0)
    {
        return FALSE;
    }
    job->written += (uint64)written;
    atomic_fetch_add_explicit(&ws_sent_bytes, (uint64)written, memory_order_relaxed);
    job->last_progress = _ws_internal__audio_clock_ms();
    return TRUE;
}

/**
 * @brief sends queued frames to sockets that are ready and checks for connections that have stopped accepting data or have exceeded their closing deadline
 *
 * @param void* argument -> writer responsible for these sockets
 *
 * @return void* -> NULL when the shared workers are asked to stop
 *
 * @attention each socket belongs to one writer until the reader frees the queue
 */
static void *_ws_internal__chat_socket_writer(void *argument)
{
    struct ws_chat_writer *writer = NULL_POINTER;
    ws_pollfd_t *chat_pollfds = NULL_POINTER;
    struct ws_chat_queue **chat_polled_queues = NULL_POINTER;
    struct ws_chat_queue *queue = NULL_POINTER;
    struct ws_chat_job *retired = NULL_POINTER;
    struct ws_chat_job *job = NULL_POINTER;
    uint64 now = 0;
    uint64 count = 0;
    uint64 i = 0;
    int32 poll_result = 0;
    boole write_ok = FALSE;

    writer = (struct ws_chat_writer *)argument;
    chat_pollfds = writer->pollfds;
    chat_polled_queues = writer->queues;
    for (;;)
    {
        pthread_mutex_lock(&chat_mutex);
        if (chat_workers_stopping)
        {
            pthread_mutex_unlock(&chat_mutex);
            return NULL;
        }
        count = 0;
        retired = NULL;
        now = _ws_internal__audio_clock_ms();
        // count deliveries across writers
        if (!chat_sample_start || now - chat_sample_start >= 1000)
        {
            if (chat_sample_start && chat_completed)
            {
                chat_deliveries_per_second = chat_completed * 1000 / (now - chat_sample_start);
            }
            else if (chat_sample_start && chat_messages)
            {
                chat_deliveries_per_second = 1;
            }
            chat_sample_start = now;
            chat_completed = 0;
        }
        for (queue = writer->first; queue != NULL; queue = queue->next)
        {
            if (!queue->stopped && queue->close_requested && now >= queue->close_deadline)
            {
                _ws_internal__record_close_reason(queue->client, "close handshake timed out");
                _ws_internal__chat_collect(&retired, _ws_internal__chat_abort_locked(queue));
            }
            job = queue->first;
            if (queue->stopped || job == NULL || !job->ready || job->encoding)
            {
                continue;
            }
            if (job->last_progress == 0)
            {
                job->last_progress = now;
            }
            if (now - job->last_progress >= LOCAL_DEFINE__CHAT_STALL_TIMEOUT_MS)
            {
#ifdef WS_CHAT_TEST_COUNTERS
                chat_failures_stall++;
#endif
                _ws_internal__record_close_reason(queue->client, "outgoing socket stalled (no send progress)");
                _ws_internal__chat_collect(&retired, _ws_internal__chat_abort_locked(queue));
                continue;
            }
            queue->writer_active = TRUE;
            chat_pollfds[count].revents = 0;
            chat_pollfds[count].fd = queue->client->client_sock;
            chat_pollfds[count].events = POLLOUT;
            chat_polled_queues[count] = queue;
            count++;
        }
        if (count == 0 && retired == NULL)
        {
            _ws_internal__chat_wait_briefly(&writer->ready);
        }
        pthread_mutex_unlock(&chat_mutex);
        _ws_internal__chat_release_list(retired);
        if (count == 0)
        {
            continue;
        }

        // writer_active prevents socket reuse during polling
        poll_result = _ws_internal__chat_poll(chat_pollfds, count, 10);
        retired = NULL;
        pthread_mutex_lock(&chat_mutex);
        for (i = 0; i < count; i++)
        {
            queue = chat_polled_queues[i];
            job = queue->first;
            if (!queue->stopped && poll_result > 0 && (chat_pollfds[i].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
            {
                _ws_internal__record_close_reason(queue->client, "outgoing socket poll reported error or hangup");
                _ws_internal__chat_collect(&retired, _ws_internal__chat_abort_locked(queue));
            }
            else if (!queue->stopped && poll_result > 0 && (chat_pollfds[i].revents & POLLOUT) != 0)
            {
                // writer_active protects the job and socket while unlocked
                pthread_mutex_unlock(&chat_mutex);
                write_ok = _ws_internal__chat_write_piece(queue);
                pthread_mutex_lock(&chat_mutex);
                if (!write_ok)
                {
                    _ws_internal__record_close_reason(queue->client, "socket send failed");
                    _ws_internal__chat_collect(&retired, _ws_internal__chat_abort_locked(queue));
                }
            }
            queue->writer_active = FALSE;
            if (queue->stopped)
            {
                _ws_internal__chat_collect(&retired, _ws_internal__chat_abort_locked(queue));
                continue;
            }
            if (job->written == job->header_size + job->size)
            {
                chat_completed++;
                if (job->type == WS_FR_OP_CLSE)
                {
                    queue->close_deadline = _ws_internal__audio_clock_ms() + LOCAL_DEFINE__CLOSE_TIMEOUT_MS;
                    pthread_cond_broadcast(&chat_cleanup_changed);
                }
                _ws_internal__chat_collect(&retired, _ws_internal__chat_remove_first(queue));
                if (queue->first != NULL && !queue->first->ready && !queue->first->encoding)
                {
                    _ws_internal__chat_schedule_locked(queue);
                }
            }
        }
        if (poll_result < 0)
        {
            _ws_internal__chat_wait_briefly(&writer->ready);
        }
        pthread_mutex_unlock(&chat_mutex);
        _ws_internal__chat_release_list(retired);
    }
}

/**
 * @brief counts the system's active logical CPUs, using one if detection fails
 *
 * @return uint64 -> number of outgoing encryption threads to start
 */
static uint64 _ws_internal__chat_cpu_count(void)
{
#ifdef _WIN32
    SYSTEM_INFO info = { 0 };
#if _WIN32_WINNT >= 0x0601
    DWORD count = 0;

    // include processor groups
    count = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);

    if (count != 0)
    {
        return (uint64)count;
    }
#endif
    GetSystemInfo(&info);
    return info.dwNumberOfProcessors > 0 ? (uint64)info.dwNumberOfProcessors : 1;
#else
    long count = 0;

    count = sysconf(_SC_NPROCESSORS_ONLN);

    return count > 0 ? (uint64)count : 1;
#endif
}

/**
 * @brief starts the shared encoders and assigns socket slots to writers
 *
 * @return void
 *
 * @attention call only through chat_once so concurrent connections cannot start duplicate workers or observe partially initialized shared resources
 */
static void _ws_internal__chat_initialize_workers(void)
{
    uint64 created = 0;
    uint64 initialized = 0;
    uint64 started = 0;
    uint64 slots = 0;
    struct ws_chat_writer *writer = NULL_POINTER;

    chat_worker_count = _ws_internal__chat_cpu_count();
    chat_writer_count = chat_worker_count / 2;
    if (chat_writer_count < 1)
    {
        chat_writer_count = 1;
    }
    if (chat_writer_count > client_capacity)
    {
        chat_writer_count = client_capacity;
    }
    if (!chat_writer_count || chat_worker_count > SIZE_MAX / sizeof(*chat_workers) || chat_writer_count > SIZE_MAX / sizeof(*chat_writers))
    {
        return;
    }

    // partition the socket slots
    slots = client_capacity / chat_writer_count + (client_capacity % chat_writer_count != 0);
    chat_workers = (pthread_t *)memorymanager__allocate(chat_worker_count * sizeof(*chat_workers), MEMALLOC_TYPE_WEBSOCKET);
    chat_writers = (struct ws_chat_writer *)memorymanager__allocate(chat_writer_count * sizeof(*chat_writers), MEMALLOC_TYPE_WEBSOCKET);
    if (!chat_workers || !chat_writers)
    {
        goto failed;
    }
    while (initialized < chat_writer_count)
    {
        writer = &chat_writers[initialized];
        if (pthread_cond_init(&writer->ready, NULL_POINTER) != 0)
        {
            goto failed;
        }
        initialized++;
        writer->pollfds = (ws_pollfd_t *)memorymanager__allocate(slots * sizeof(*writer->pollfds), MEMALLOC_TYPE_WEBSOCKET);
        writer->queues = (struct ws_chat_queue **)memorymanager__allocate(slots * sizeof(*writer->queues), MEMALLOC_TYPE_WEBSOCKET);
        if (!writer->pollfds || !writer->queues)
        {
            goto failed;
        }
    }

    // start encoders and writers
    for (created = 0; created < chat_worker_count; created++)
    {
        if (pthread_create(&chat_workers[created], NULL, _ws_internal__chat_encode_worker, NULL) != 0)
        {
            goto failed;
        }
    }
    for (started = 0; started < chat_writer_count; started++)
    {
        writer = &chat_writers[started];
        if (pthread_create(&writer->thread, NULL, _ws_internal__chat_socket_writer, writer) != 0)
        {
            goto failed;
        }
    }
    if (pthread_create(&chat_dispatcher, NULL, _ws_internal__chat_dispatch_requests, NULL_POINTER) != 0)
    {
        goto failed;
    }
    DBG_THELDUS_WEBSOCKET printf("[theldus-websocket] %llu encoders and %llu writers\n", chat_worker_count, chat_writer_count);
    chat_workers_running = TRUE;
    return;

failed:
    // stop all workers
    pthread_mutex_lock(&chat_mutex);
    chat_workers_stopping = TRUE;
    pthread_cond_broadcast(&chat_encode_ready);
    pthread_cond_broadcast(&chat_cleanup_changed);
    for (slots = 0; slots < started; slots++)
    {
        pthread_cond_signal(&chat_writers[slots].ready);
    }
    pthread_mutex_unlock(&chat_mutex);

    // join before releasing storage
    while (created > 0)
    {
        pthread_join(chat_workers[--created], NULL);
    }
    while (started > 0)
    {
        pthread_join(chat_writers[--started].thread, NULL);
    }
    while (initialized > 0)
    {
        writer = &chat_writers[--initialized];
        pthread_cond_destroy(&writer->ready);
        memorymanager__free((nuint)writer->pollfds);
        memorymanager__free((nuint)writer->queues);
    }
    memorymanager__free((nuint)chat_writers);
    memorymanager__free((nuint)chat_workers);
    chat_writers = NULL_POINTER;
    chat_workers = NULL_POINTER;
    chat_writer_count = 0;
    chat_worker_count = 0;
}

/**
 * @brief creates an outgoing queue for a chat connection and configures its socket so writes never wait for the receiver
 *
 * @param ws_cli_conn_t* client -> connection whose WebSocket handshake has completed
 *
 * @return int64 -> 0 when the queue and socket are ready, or -1 on startup failure
 *
 * @attention the connection's reader calls this before publishing the open connection to the application. Audio and video connections use their own path
 */
static int64 _ws_internal__chat_start(ws_cli_conn_t *client)
{
    struct ws_chat_queue *queue = NULL_POINTER;
    int32 enabled = 1;
#ifdef _WIN32
    u_long nonblocking = 1;
#else
    int32 flags = 0;
#endif

    // start shared workers once
    pthread_once(&chat_once, _ws_internal__chat_initialize_workers);
    if (!chat_workers_running)
    {
        return -1;
    }
    queue = (struct ws_chat_queue *)memorymanager__allocate(sizeof(*queue), MEMALLOC_TYPE_WEBSOCKET);
    if (queue == NULL)
    {
        return -1;
    }
#ifdef _WIN32
    if (ioctlsocket(client->client_sock, FIONBIO, &nonblocking) != 0)
#else
    flags = fcntl(client->client_sock, F_GETFL, 0);
    if (flags < 0 || fcntl(client->client_sock, F_SETFL, flags | O_NONBLOCK) != 0)
#endif
    {
        memorymanager__free((nuint)queue);
        return -1;
    }
    setsockopt(client->client_sock, IPPROTO_TCP, TCP_NODELAY, (const char *)&enabled, sizeof(enabled));
    queue->client = client;
    queue->writer = &chat_writers[(uint64)(client - client_socks) % chat_writer_count];
    pthread_mutex_lock(&chat_mutex);
    client->chat_mode = TRUE;
    client->chat = queue;
    chat_connections++;
    pthread_mutex_unlock(&chat_mutex);
    return 0;
}

/**
 * @brief stops a connection's outgoing queue and waits until no worker can still use its messages or socket before freeing the queue
 *
 * @param ws_cli_conn_t* client -> connection whose reader has finished processing incoming data
 *
 * @return void
 *
 * @attention only the connection's reader performs this cleanup, outside all application locks. A queued close is allowed a bounded time to be sent before the remaining work is cancelled and the socket slot can be reused safely
 */
static void _ws_internal__chat_stop(ws_cli_conn_t *client)
{
    struct ws_chat_queue *queue = NULL_POINTER;
    struct ws_chat_job *cancelled = NULL_POINTER;

    pthread_mutex_lock(&chat_mutex);
    queue = client->chat;
    if (queue == NULL)
    {
        pthread_mutex_unlock(&chat_mutex);
        return;
    }

    // drain before closing
    while (!queue->stopped && queue->close_requested && queue->first != NULL && _ws_internal__audio_clock_ms() < queue->close_deadline)
    {
        _ws_internal__chat_wait_briefly(&chat_cleanup_changed);
    }
    cancelled = _ws_internal__chat_abort_locked(queue);
    pthread_mutex_unlock(&chat_mutex);
    _ws_internal__chat_release_list(cancelled);

    pthread_mutex_lock(&chat_mutex);
    while (queue->messages != 0 || queue->writer_active)
    {
        pthread_cond_wait(&chat_cleanup_changed, &chat_mutex);
    }
    _ws_internal__chat_unlink_locked(queue);
    client->chat = NULL;
    if (chat_connections > 0)
    {
        chat_connections--;
    }
    pthread_mutex_unlock(&chat_mutex);
    memorymanager__free((nuint)queue);
}

/**
 * @brief reads the connection state under its mutex
 *
 * @param ws_cli_conn_t* client -> connection being processed
 *
 * @return int64 -> the connection state, or -1 for an invalid slot
 */
static int64 _ws_internal__get_client_state(ws_cli_conn_t *client)
{
    int64 state = 0;

    if (!_ws_internal__client_valid(client))
    {
        return (-1);
    }

    pthread_mutex_lock(&client->mtx_state);
    state = client->state;
    pthread_mutex_unlock(&client->mtx_state);
    if (state == WS_STATE_OPEN && client->chat_mode)
    {
        // report aborts before recv()
        pthread_mutex_lock(&chat_mutex);
        if (client->chat == NULL || client->chat->stopped)
        {
            state = WS_STATE_CLOSING;
        }
        pthread_mutex_unlock(&chat_mutex);
    }
    return (state);
}

/**
 * @brief updates the connection state under its mutex
 *
 * @param ws_cli_conn_t* client -> connection being processed
 * @param int64 state -> new WebSocket connection state
 *
 * @return int64 -> zero on success, or -1 for an invalid connection or state
 */
static int64 _ws_internal__set_client_state(ws_cli_conn_t *client, int64 state)
{
    if (!_ws_internal__client_valid(client))
    {
        return (-1);
    }

    if (state < 0 || state > 3)
    {
        return (-1);
    }

    pthread_mutex_lock(&client->mtx_state);
    client->state = state;
    pthread_mutex_unlock(&client->mtx_state);
    return (0);
}

/**
 * @brief writes the complete buffer while holding the socket send lock
 *
 * @param ws_cli_conn_t* client -> connection being processed
 * @param const void* buf -> bytes to write
 * @param uint64 len -> number of bytes to send
 *
 * @return int64 -> number of bytes sent or a negative value on failure
 */
static int64 _ws_internal__send_bytes(ws_cli_conn_t *client, const void *buf, uint64 len)
{
#ifdef AFL_FUZZ
    return write(fileno(stdout), buf, len);
#else
    const char *p = NULL_POINTER;
    int64 ret = 0;
    ssize_t r = 0;

    // check the socket
    if (!_ws_internal__client_valid(client))
    {
        return -1;
    }

    // serialize socket writes
    p = buf;
    pthread_mutex_lock(&client->mtx_snd);
    while (len)
    {
        r = send(client->client_sock, p, (int32)(len > INT_MAX ? INT_MAX : len), MSG_NOSIGNAL);
        if (r <= 0)
        {
            ws_abort_client(client);
            pthread_mutex_unlock(&client->mtx_snd);
            return -1;
        }
        p += r;
        atomic_fetch_add_explicit(&ws_sent_bytes, (uint64)r, memory_order_relaxed);
        len -= r;
        ret += r;
    }
    pthread_mutex_unlock(&client->mtx_snd);
    return ret;
#endif
}

/**
 * @brief writes queued media and sends keepalives for an attached socket
 *
 * @param void* argument -> connection owned by the media writer
 *
 * @return void* -> NULL when the writer stops
 */
static void *_ws_internal__media_writer(void *argument)
{
    ws_cli_conn_t *client = NULL_POINTER;
    struct ws_media_buffer *media = NULL_POINTER;
    uint8 frame[WS_VIDEO_FRAME_MAX + 4] = { 0 };
    uint8 keepalive[2] = { 0 };
    struct timespec deadline = { 0 };
    uint64 header_size = 0;
    uint64 queued_at = 0;
    uint64 size = 0;
    int64 kind = 0;
    uint64 stale_after_ms = 0;
    uint64 now = 0;
    uint64 wait_ms = 0;

    client = argument;
    media = client->media;

    for (;;)
    {
        pthread_mutex_lock(&media->mutex);
        // wait for queued media
        while (media->used == 0 && !media->stopping)
        {
            wait_ms = LOCAL_DEFINE__AUDIO_KEEPALIVE_MS;
            if (media->is_bound)
            {
                now = _ws_internal__audio_clock_ms();
                if (now >= media->next_keepalive_at)
                {
                    break;
                }
                wait_ms = media->next_keepalive_at - now;
            }
            clock_gettime(CLOCK_REALTIME, &deadline);
            deadline.tv_sec += wait_ms / 1000;
            deadline.tv_nsec += (wait_ms % 1000) * 1000000;
            if (deadline.tv_nsec >= 1000000000)
            {
                deadline.tv_sec++;
                deadline.tv_nsec -= 1000000000;
            }
            pthread_cond_timedwait(&media->ready, &media->mutex, &deadline);
        }
        if (media->stopping)
        {
            pthread_mutex_unlock(&media->mutex);
            break;
        }
        now = _ws_internal__audio_clock_ms();
        if (media->is_bound && now >= media->next_keepalive_at)
        {
            // send keepalives during playback
            media->next_keepalive_at = now + LOCAL_DEFINE__AUDIO_KEEPALIVE_MS;
            pthread_mutex_unlock(&media->mutex);
            keepalive[0] = WS_FIN | WS_FR_OP_BIN;
            keepalive[1] = 0;
            if (_ws_internal__send_bytes(client, keepalive, 2) < 0)
            {
                ws_abort_client(client);
                break;
            }
            continue;
        }

        // copy before releasing space
        _ws_internal__media_ring_header(media, media->head, &queued_at, &size, &kind);
        header_size = size < 126 ? 2 : 4;
        _ws_internal__media_ring_read(media, media->head + LOCAL_DEFINE__MEDIA_HEADER_BYTES, frame + header_size, size);
        media->head = (media->head + LOCAL_DEFINE__MEDIA_HEADER_BYTES + size) % media->ring_bytes;
        media->used -= LOCAL_DEFINE__MEDIA_HEADER_BYTES + size;
        pthread_mutex_unlock(&media->mutex);
        stale_after_ms = 0;
        if (kind == WS_MEDIA_KIND_VOICE)
        {
            stale_after_ms = LOCAL_DEFINE__STALE_VOICE_MS;
        }
        else if (kind == WS_MEDIA_KIND_MUSIC)
        {
            stale_after_ms = LOCAL_DEFINE__STALE_MUSIC_MS;
        }
        else if (kind == WS_MEDIA_KIND_VIDEO)
        {
            stale_after_ms = LOCAL_DEFINE__STALE_VIDEO_MS;
        }
        if (stale_after_ms > 0 && _ws_internal__audio_clock_ms() - queued_at > stale_after_ms)
        {
            continue;
        }
        frame[0] = WS_FIN | WS_FR_OP_BIN;
        frame[1] = size < 126 ? (uint8)size : 126;
        if (header_size == 4)
        {
            frame[2] = (uint8)(size >> 8);
            frame[3] = (uint8)size;
        }
        if (_ws_internal__send_bytes(client, frame, header_size + size) < 0)
        {
            // abort on incomplete sends
            ws_abort_client(client);
            break;
        }
    }
    // wipe outgoing media bytes
    clib__null_memory(frame, sizeof(frame));
    return NULL;
}

/**
 * @brief allocates the media buffers and starts the socket writer
 *
 * @param ws_cli_conn_t* client -> connection being processed
 *
 * @return int64 -> zero on success, or -1 if initialization failed
 */
static int64 _ws_internal__media_start(ws_cli_conn_t *client)
{
    struct ws_media_buffer *media = NULL_POINTER;

    media = (struct ws_media_buffer *)memorymanager__allocate(sizeof(*media), MEMALLOC_TYPE_WEBSOCKET);
    if (media == NULL)
    {
        return -1;
    }
    media->ring_bytes = client->media_purpose == WS_MEDIA_PURPOSE_VIDEO ? LOCAL_DEFINE__VIDEO_QUEUE_BYTES : LOCAL_DEFINE__AUDIO_QUEUE_BYTES;
    media->frame_max = client->media_purpose == WS_MEDIA_PURPOSE_VIDEO ? WS_VIDEO_FRAME_MAX : WS_AUDIO_FRAME_MAX;
    // allocate reusable media buffers
    media->ring = (uint8 *)memorymanager__allocate(media->ring_bytes, MEMALLOC_TYPE_WEBSOCKET);
    media->received = (uint8 *)memorymanager__allocate(media->frame_max + 1, MEMALLOC_TYPE_WEBSOCKET);
    if (media->ring == NULL || media->received == NULL)
    {
        memorymanager__free((nuint)media->ring);
        memorymanager__free((nuint)media->received);
        memorymanager__free((nuint)media);
        return -1;
    }
    if (pthread_mutex_init(&media->mutex, NULL) != 0)
    {
        memorymanager__free((nuint)media->ring);
        memorymanager__free((nuint)media->received);
        memorymanager__free((nuint)media);
        return -1;
    }
    if (pthread_cond_init(&media->ready, NULL) != 0)
    {
        pthread_mutex_destroy(&media->mutex);
        memorymanager__free((nuint)media->ring);
        memorymanager__free((nuint)media->received);
        memorymanager__free((nuint)media);
        return -1;
    }
    client->media = media;
    if (pthread_create(&media->writer, NULL, _ws_internal__media_writer, client) != 0)
    {
        client->media = NULL;
        pthread_cond_destroy(&media->ready);
        pthread_mutex_destroy(&media->mutex);
        memorymanager__free((nuint)media->ring);
        memorymanager__free((nuint)media->received);
        memorymanager__free((nuint)media);
        return -1;
    }
    return 0;
}

/**
 * @brief stops the media writer and releases the per-connection buffers
 *
 * @param ws_cli_conn_t* client -> connection being processed
 *
 * @return void
 */
static void _ws_internal__media_stop(ws_cli_conn_t *client)
{
    struct ws_media_buffer *media = NULL_POINTER;

    media = client->media;
    if (media == NULL)
    {
        return;
    }
    ws_abort_client(client);
    pthread_mutex_lock(&media->mutex);
    media->stopping = TRUE;
    pthread_cond_signal(&media->ready);
    pthread_mutex_unlock(&media->mutex);
    // join before freeing buffers
    pthread_join(media->writer, NULL);
    pthread_cond_destroy(&media->ready);
    pthread_mutex_destroy(&media->mutex);
    memorymanager__free((nuint)media->ring);
    memorymanager__free((nuint)media->received);
    memorymanager__free((nuint)media);
    client->media = NULL;
}

/**
 * @brief wipes a disconnected WebSocket connection before slot reuse
 *
 * @param ws_cli_conn_t* client -> inactive connection with an invalid socket handle
 *
 * @return void
 *
 * @attention hold the slot mutex and destroy any initialized connection locks first
 */
static void _ws_internal__clear_client_slot(ws_cli_conn_t *client)
{
    uint64 socket_end = 0;

    socket_end = offsetof(struct ws_connection, client_sock) + sizeof(client->client_sock);

    atomic_store(&client->incoming_limit, 0);
    atomic_store(&client->close_reason, NULL_POINTER);

    // preserve invalid socket handle
    clib__null_memory((uint8 *)client + socket_end, sizeof(*client) - socket_end);
}

/**
 * @brief closes the socket and destroys the connection locks
 *
 * @param ws_cli_conn_t* client -> connection being processed
 * @param int64 lock -> whether to take the connection table mutex
 *
 * @return void
 */
static void _ws_internal__close_client(ws_cli_conn_t *client, int64 lock)
{
    ws_socket_handle_t descriptor = LOCAL_DEFINE__INVALID_SOCKET;

    if (lock)
    {
        pthread_mutex_lock(&g_ws_client_slots_mutex);
    }
    if (_ws_internal__client_valid(client))
    {
        _ws_internal__set_client_state(client, WS_STATE_CLOSED);
        pthread_mutex_lock(&client->mtx_snd);
        descriptor = atomic_exchange(&client->client_sock, LOCAL_DEFINE__INVALID_SOCKET);
        _ws_internal__close_socket(descriptor);
        pthread_mutex_unlock(&client->mtx_snd);
        pthread_cond_destroy(&client->cnd_state_close);
        pthread_mutex_destroy(&client->mtx_state);
        pthread_mutex_destroy(&client->mtx_snd);
        pthread_mutex_destroy(&client->mtx_ping);

        // wipe the connection slot
        _ws_internal__clear_client_slot(client);
    }
    if (lock)
    {
        pthread_mutex_unlock(&g_ws_client_slots_mutex);
    }
}

/**
 * @brief waits for the peer to close and interrupts the socket on timeout
 *
 * @param void* p -> connection waiting for the peer to close
 *
 * @return void* -> NULL when the wait ends
 */
static void *_ws_internal__close_timeout(void *p)
{
    ws_cli_conn_t *conn = NULL_POINTER;
    struct timespec ts = { 0 };
    int64 state = 0;

    conn = p;
    pthread_mutex_lock(&conn->mtx_state);

    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += LOCAL_DEFINE__CLOSE_TIMEOUT_MS * 1000000L;

    // normalize the nanosecond field
    while (ts.tv_nsec >= 1000000000)
    {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000;
    }

    while (conn->state != WS_STATE_CLOSED && pthread_cond_timedwait(&conn->cnd_state_close, &conn->mtx_state, &ts) != ETIMEDOUT)
        ;

    state = conn->state;
    pthread_mutex_unlock(&conn->mtx_state);

    if (state == WS_STATE_CLOSED)
    {
        goto quit;
    }

    DBG_THELDUS_WEBSOCKET printf("%s", "[theldus-websocket] Timer expired, closing client \n");

    ws_abort_client(conn);
quit:
    return (NULL);
}

/**
 * @brief starts the close timeout for an open connection
 *
 * @param ws_cli_conn_t* client -> connection being processed
 *
 * @return int64 -> zero when handled, or -1 on failure
 */
static int64 _ws_internal__start_close_timeout(ws_cli_conn_t *client)
{
    if (!_ws_internal__client_valid(client))
    {
        return (-1);
    }

    pthread_mutex_lock(&client->mtx_state);

    if (client->state != WS_STATE_OPEN)
    {
        goto out;
    }

    client->state = WS_STATE_CLOSING;

    // start close reply timer
    if (pthread_create(&client->thrd_tout, NULL, _ws_internal__close_timeout, client))
    {
        pthread_mutex_unlock(&client->mtx_state);
        ws_abort_client(client);
        return -1;
    }
    client->close_thrd = TRUE;
out:
    pthread_mutex_unlock(&client->mtx_state);
    return (0);
}

/**
 * @brief stores the peer address reported by the socket
 *
 * @param ws_cli_conn_t* client -> connection being processed
 *
 * @return void
 */
static void _ws_internal__set_client_address(ws_cli_conn_t *client)
{
    struct sockaddr_in addr = { 0 };
    socklen_t addr_size = 0;

    if (!_ws_internal__client_valid(client))
    {
        return;
    }

    clib__set_memory(client->ip, sizeof(client->ip), 0);
    addr_size = sizeof(struct sockaddr_in);

    // read the peer address
    if (getpeername(client->client_sock, (struct sockaddr *)&addr, &addr_size) < 0)
    {
        return;
    }

    if (inet_ntop(AF_INET, &addr.sin_addr, client->ip, sizeof(client->ip)) == NULL)
    {
        client->ip[0] = '\0';
    }

    DBG_THELDUS_WEBSOCKET printf("%s", "[theldus-websocket] using socket address\n");
}

/**
 * @brief reads the four byte ping ID from a pong payload
 *
 * @param uint8* msg -> four received bytes in network byte order
 *
 * @return int32 -> the ping ID, or -1 for an out of range value
 */
static inline int32 _ws_internal__pong_msg_to_int32(uint8 *msg)
{
    int32 pong_id = 0;
    uint32 value = 0;

    // decode the identifier
    value = (uint32)msg[3] | ((uint32)msg[2] << 8) | ((uint32)msg[1] << 16) | ((uint32)msg[0] << 24);

    pong_id = value <= INT32_MAX ? (int32)value : -1;
    return (pong_id);
}

/**
 * @brief writes a ping ID in network byte order
 *
 * @param int32 ping_id -> ID to write to the ping payload
 * @param uint8* msg -> destination for the four encoded bytes
 *
 * @return void
 */
static inline void _ws_internal__int32_to_ping_msg(int32 ping_id, uint8 *msg)
{
    // encode network byte order
    msg[0] = (ping_id >> 24);
    msg[1] = (ping_id >> 16);
    msg[2] = (ping_id >> 8);
    msg[3] = (ping_id >> 0);
}

/**
 * @brief sends a ping and interrupts a connection that exceeds its missed pong threshold
 *
 * @param ws_cli_conn_t* cli -> open connection to ping
 * @param int64 threshold -> maximum unanswered ping count
 * @param int64 lock -> retained for compatibility with the existing callers
 *
 * @return void
 */
static void _ws_internal__send_ping_close(ws_cli_conn_t *cli, int64 threshold, int64 lock)
{
    uint8 ping_msg[4] = { 0 };

    // reader owns socket cleanup
    (void)lock;

    if (!_ws_internal__client_valid(cli) || _ws_internal__get_client_state(cli) != WS_STATE_OPEN)
    {
        return;
    }

    /* clang-format off */
	pthread_mutex_lock(&cli->mtx_ping);

		cli->current_ping_id++;
		_ws_internal__int32_to_ping_msg(cli->current_ping_id, ping_msg);

		// send the ping
		ws_sendframe(cli, (const char*)ping_msg, sizeof(ping_msg), WS_FR_OP_PING);

		// wake reader on timeout
		if ((cli->current_ping_id - cli->last_pong_id) > threshold)
        {
            _ws_internal__record_close_reason(cli, "websocket pong timeout");
            ws_abort_client(cli);
        }

	pthread_mutex_unlock(&cli->mtx_ping);

    /* clang-format on */
}

/**
 * @brief checks whether an opcode identifies a close, ping or pong frame
 *
 * @param int64 frame -> webSocket opcode to check
 *
 * @return boole -> TRUE for a control frame
 */
static inline boole _ws_internal__is_control_frame(int64 frame)
{
    return (frame == WS_FR_OP_CLSE || frame == WS_FR_OP_PING || frame == WS_FR_OP_PONG);
}

/**
 * @brief reads the HTTP upgrade header and preserves any frame bytes that follow it
 *
 * @param struct ws_frame_data* wfd -> reader state for this connection
 *
 * @return int64 -> zero for a complete header, or -1 on failure
 */
static int64 _ws_internal__read_handshake(struct ws_frame_data *wfd)
{
    uint64 now = 0;
    ssize_t count = 0;
    uint64 search_from = 0;
    uint64 index = 0;
    uint64 header_size = 0;
    uint64 received = 0;
    uint64 deadline = 0;

    // start handshake timer
    deadline = _ws_internal__audio_clock_ms() + LOCAL_DEFINE__HANDSHAKE_TIMEOUT_MS;

    // reserve the terminating byte
    while (received < sizeof(wfd->frm) - 1)
    {
        // share deadline across reads
        now = _ws_internal__audio_clock_ms();
        if (now >= deadline)
        {
            return -1;
        }
        if (LOCAL_DEFINE__SOCKET_INPUT && _ws_internal__set_socket_timeout(wfd->client->client_sock, SO_RCVTIMEO, (uint32)(deadline - now)) != 0)
        {
            return -1;
        }
        count = _ws_internal__receive_bytes(wfd->client, wfd->frm + received, sizeof(wfd->frm) - 1 - received);
        if (count <= 0)
        {
            return -1;
        }

        // detect split header terminators
        search_from = received > 3 ? received - 3 : 0;
        received += (uint64)count;
        wfd->frm[received] = '\0';
        for (index = search_from; index + 4 <= received; index++)
        {
            if (memcmp(wfd->frm + index, "\r\n\r\n", 4) == 0)
            {
                header_size = index + 4;
                if (memchr(wfd->frm, '\0', header_size) != NULL || _ws_internal__audio_clock_ms() >= deadline)
                {
                    return -1;
                }
                if (LOCAL_DEFINE__SOCKET_INPUT && _ws_internal__set_socket_timeout(wfd->client->client_sock, SO_RCVTIMEO, 0) != 0)
                {
                    return -1;
                }

                // keep any bytes received after the header for the first WebSocket frame
                wfd->amt_read = received;
                wfd->cur_pos = header_size;
                return 0;
            }
        }
    }
    return -1;
}

/**
 * @brief completes the upgrade and starts the queue for the socket's purpose
 *
 * @param struct ws_frame_data* wfd -> reader state for this connection
 *
 * @return int64 -> zero on success, or -1 on failure
 */
static int64 _ws_internal__do_handshake(struct ws_frame_data *wfd)
{
    uint8 first_frame_byte = 0;
    int64 response_status = 0;
    int32 enabled = 0;
    char *response = NULL_POINTER; // handshake response buffer
    const char *forwarded_header = NULL_POINTER;
    int64 forwarded_status = 0;

    // enforce HTTP upgrade timeout
    if (_ws_internal__read_handshake(wfd) < 0)
    {
        return (-1);
    }

    wfd->client->is_using_forwarded_ip_address = FALSE;
    clib__set_memory(wfd->client->forwarded_ip_address, sizeof(wfd->client->forwarded_ip_address), 0);

    // trust configured local proxy only
    if (strcmp(wfd->client->ip, "127.0.0.1") == 0)
    {
        if (forwarded_ip_mode == WS_FORWARDED_IP_FUNNEL)
        {
            forwarded_header = "X-Forwarded-For";
        }
        else if (forwarded_ip_mode == WS_FORWARDED_IP_STUNNEL)
        {
            forwarded_header = "X-Stunnel-Client-IP";
        }
    }
    if (forwarded_header != NULL)
    {
        forwarded_status = get_forwarded_ip_address((const char *)wfd->frm, wfd->cur_pos, forwarded_header, wfd->client->forwarded_ip_address, sizeof(wfd->client->forwarded_ip_address));
        if (forwarded_status < 0)
        {
            fprintf(stderr, "[websocket] Rejected local connection with an invalid or duplicate %s header.\n", forwarded_header);
            return -1;
        }
        wfd->client->is_using_forwarded_ip_address = (forwarded_status == 1);
    }

    // select the socket purpose
    wfd->client->media_purpose = LOCAL_DEFINE__MEDIA_PURPOSE_NONE;
    if (strncmp((char *)wfd->frm, "GET /audio HTTP/1.1\r\n", 21) == 0)
    {
        wfd->client->media_purpose = WS_MEDIA_PURPOSE_AUDIO;
    }
    else if (strncmp((char *)wfd->frm, "GET /video HTTP/1.1\r\n", 21) == 0)
    {
        wfd->client->media_purpose = WS_MEDIA_PURPOSE_VIDEO;
    }

    // preserve first frame byte
    first_frame_byte = wfd->frm[wfd->cur_pos];
    wfd->frm[wfd->cur_pos] = '\0';
    response_status = get_handshake_response((char *)wfd->frm, &response);
    wfd->frm[wfd->cur_pos] = first_frame_byte;
    if (response_status < 0)
    {
        DBG_THELDUS_WEBSOCKET printf("%s", "[theldus-websocket] handshake rejected\n");
        return (-1);
    }

    DBG_THELDUS_WEBSOCKET printf("%s", "[theldus-websocket] handshake accepted\n");

    // send the handshake response
    if (_ws_internal__send_bytes(wfd->client, response, strlen(response)) < 0)
    {
        memorymanager__free((nuint)response);
        DBG_THELDUS_WEBSOCKET printf("[theldus-websocket] As error has occurred while handshaking!\n");
        return (-1);
    }

    // configure media socket timeouts
    if (wfd->client->media_purpose != LOCAL_DEFINE__MEDIA_PURPOSE_NONE)
    {
        wfd->client->media_hello_deadline = _ws_internal__audio_clock_ms() + LOCAL_DEFINE__AUDIO_HELLO_TIMEOUT_MS;
        enabled = 1;
        setsockopt(wfd->client->client_sock, IPPROTO_TCP, TCP_NODELAY, (const char *)&enabled, sizeof(enabled));
        if (_ws_internal__set_socket_timeout(wfd->client->client_sock, SO_RCVTIMEO, LOCAL_DEFINE__AUDIO_HELLO_TIMEOUT_MS) != 0 || _ws_internal__set_socket_timeout(wfd->client->client_sock, SO_SNDTIMEO, 100) != 0 || _ws_internal__media_start(wfd->client) != 0)
        {
            memorymanager__free((nuint)response);
            return -1;
        }
    }
    else if (LOCAL_DEFINE__SOCKET_INPUT)
    {
        if (_ws_internal__chat_start(wfd->client) != 0)
        {
            memorymanager__free((nuint)response);
            return -1;
        }
    }
    _ws_internal__set_client_state(wfd->client, WS_STATE_OPEN);
    cli_events.onopen(wfd->client);
    memorymanager__free((nuint)response);
    return (0);
}

/**
 * @brief checks that a close code may be received on the wire
 *
 * @param uint64 code -> webSocket close code
 *
 * @return boole -> TRUE when the code is accepted
 */
static boole _ws_internal__valid_close_code(uint64 code)
{
    return (code >= 1000 && code <= 1014 && code != 1004 && code != 1005 && code != 1006) || (code >= 3000 && code <= 4999);
}

/**
 * @brief sends a close reply using the peer's payload or the supplied code
 *
 * @param struct ws_frame_data* wfd -> reader state for this connection
 * @param int64 close_code -> close code to send, or -1 to use the received payload
 *
 * @return int64 -> zero on success, or -1 when the write fails
 */
static int64 _ws_internal__do_close(struct ws_frame_data *wfd, int64 close_code)
{
    int64 cc = 0; // close status code

    // use supplied close code
    if (close_code != -1)
    {
        cc = close_code;
        goto custom_close;
    }

    // empty close omits status
    if (wfd->frame_size == 0)
    {
        goto send;
    }

    // decode peer's close code
    if (wfd->frame_size == 1)
    {
        cc = wfd->msg_ctrl[0];
    }
    else
    {
        cc = ((int64)wfd->msg_ctrl[0]) << 8 | wfd->msg_ctrl[1];
    }

    // replace invalid close code
    if (!_ws_internal__valid_close_code((uint64)cc))
    {
        cc = WS_CLSE_PROTERR;

custom_close:
        wfd->msg_ctrl[0] = (cc >> 8);
        wfd->msg_ctrl[1] = (cc & 0xFF);

        if (ws_sendframe(wfd->client, (const char *)wfd->msg_ctrl, sizeof(char) * 2, WS_FR_OP_CLSE) < 0)
        {
            DBG_THELDUS_WEBSOCKET printf("[theldus-websocket] An error has occurred while sending closing frame!\n");
            return (-1);
        }
        return (0);
    }

    // echo peer's close payload
send:
    if (ws_sendframe(wfd->client, (const char *)wfd->msg_ctrl, wfd->frame_size, WS_FR_OP_CLSE) < 0)
    {
        DBG_THELDUS_WEBSOCKET printf("[theldus-websocket] An error has occurred while sending closing frame!\n");
        return (-1);
    }
    return (0);
}

/**
 * @brief replies to a ping with the same payload
 *
 * @param struct ws_frame_data* wfd -> reader state for this connection
 * @param uint64 frame_size -> number of bytes in the frame payload
 *
 * @return int64 -> zero on success, or -1 when the write fails
 */
static int64 _ws_internal__do_pong(struct ws_frame_data *wfd, uint64 frame_size)
{
    if (ws_sendframe(wfd->client, (const char *)wfd->msg_ctrl, frame_size, WS_FR_OP_PONG) < 0)
    {
        wfd->error = 1;
        DBG_THELDUS_WEBSOCKET printf("[theldus-websocket] An error has occurred while ponging!\n");
        return (-1);
    }
    return (0);
}

/**
 * @brief refills the frame reader from its socket
 *
 * @param struct ws_frame_data* wfd -> reader whose input buffer is exhausted
 *
 * @return boole -> TRUE when at least one byte is available
 */
static boole _ws_internal__refill_input(struct ws_frame_data *wfd)
{
    ssize_t received = 0;

    // read more bytes
    received = _ws_internal__receive_bytes(wfd->client, wfd->frm, sizeof(wfd->frm));

    if (received <= 0)
    {
        wfd->error = 1;
        DBG_THELDUS_WEBSOCKET printf("[theldus-websocket] Unable to read frame bytes.\n");
        return FALSE;
    }
    // reset the input cursor
    wfd->amt_read = (uint64)received;
    wfd->cur_pos = 0;
    return TRUE;
}

/**
 * @brief reads the next frame byte, refilling the receive buffer as needed
 *
 * @param struct ws_frame_data* wfd -> reader state for this connection
 *
 * @return int64 -> A byte in the range 0 to 255, or -1 on error
 */
static inline int64 _ws_internal__next_byte(struct ws_frame_data *wfd)
{
    if (wfd->cur_pos == wfd->amt_read && !_ws_internal__refill_input(wfd))
    {
        return -1;
    }
    return (wfd->frm[wfd->cur_pos++]);
}

/**
 * @brief reads one frame and appends its unmasked payload
 *
 * @param struct ws_frame_data* wfd -> reader state for this connection
 * @param uint64 length -> length field from the frame header
 * @param boole control -> TRUE for a ping, pong or close frame
 * @param boole final -> TRUE for the last fragment
 *
 * @return int64 -> zero on success, or -1 on a read error
 */
static int64 _ws_internal__read_frame(struct ws_frame_data *wfd, uint64 length, boole control, boole final)
{
    uint64 start = 0;
    uint64 limit = 0;
    uint64 octets = 0;
    uint64 offset = 0;
    uint64 count = 0;
    uint64 i = 0;
    int64 octet = 0;
    uint8 masks[8] = { 0 };
    uint32 mask = 0;
    uint32 word = 0;
    uint8 *source = NULL_POINTER;
    uint8 *destination = NULL_POINTER;
    uint8 *chunk = NULL_POINTER;
    boole media = FALSE;

    start = control ? 0 : wfd->frame_size;
    media = wfd->client->media_purpose != LOCAL_DEFINE__MEDIA_PURPOSE_NONE;

    // decode extended lengths
    if (length >= 126)
    {
        octets = length == 126 ? 2 : 8;
        length = 0;
        for (i = 0; i < octets; i++)
        {
            octet = _ws_internal__next_byte(wfd);
            if (octet < 0 || (octets == 8 && i == 0 && (octet & 0x80) != 0))
            {
                return -1;
            }
            length = (length << 8) | (uint64)octet;
        }
        if ((octets == 2 && length < 126) || (octets == 8 && length <= 65535))
        {
            return -1;
        }
    }

    // check message capacity
    limit = media ? wfd->client->media->frame_max : atomic_load(&wfd->client->incoming_limit);
    if (limit == 0)
    {
        limit = LOCAL_DEFINE__PRELOGIN_MESSAGE_BYTES;
    }
    if (start > limit || length > limit - start)
    {
        DBG_THELDUS_WEBSOCKET printf("[theldus-websocket] Frame exceeds the message limit of %llu bytes.\n", limit);
        return -1;
    }

    // read the mask
    for (i = 0; i < 4; i++)
    {
        octet = _ws_internal__next_byte(wfd);
        if (octet < 0)
        {
            return -1;
        }
        masks[i] = (uint8)octet;
        masks[i + 4] = masks[i];
    }

    if (control)
    {
        destination = wfd->msg_ctrl;
    }
    else
    {
        // reuse the media buffer
        wfd->frame_size = start + length;
        if (media)
        {
            wfd->msg = wfd->client->media->received;
        }
        else if (length != 0 && !_ws_internal__grow_message(wfd, wfd->frame_size + 1, limit + 1, final))
        {
            return -1;
        }
        destination = wfd->msg;
    }

    // resume across socket reads
    while (offset < length)
    {
        if (wfd->cur_pos == wfd->amt_read && !_ws_internal__refill_input(wfd))
        {
            return -1;
        }
        count = wfd->amt_read - wfd->cur_pos;
        if (count > length - offset)
        {
            count = length - offset;
        }
        source = wfd->frm + wfd->cur_pos;
        chunk = destination + start + offset;

        // align the mask phase
        memcpy(&mask, masks + offset % 4, sizeof(mask));
        for (i = 0; i + sizeof(word) <= count; i += sizeof(word))
        {
            memcpy(&word, source + i, sizeof(word));
            word ^= mask;
            memcpy(chunk + i, &word, sizeof(word));
        }
        for (; i < count; i++)
        {
            chunk[i] = source[i] ^ masks[(offset + i) % 4];
        }
        wfd->cur_pos += count;
        offset += count;
    }

    // terminate completed messages
    if (final && start + length != 0)
    {
        destination[start + length] = '\0';
    }
    return 0;
}

/**
 * @brief reads the next complete message and handles interleaved control frames
 *
 * @param struct ws_frame_data* wfd -> reader state for this connection
 *
 * @return int64 -> zero for a complete message or close, or -1 on failure
 */
static int64 _ws_internal__next_frame(struct ws_frame_data *wfd)
{
    uint8 *msg_ctrl = NULL_POINTER;
    uint64 length = 0;
    int64 octet = 0;
    int32 pong_id = 0;
    uint8 opcode = 0;
    boole final = FALSE;
    boole control = FALSE;
#ifdef VALIDATE_UTF8
    uint64 start = 0;
    uint32 utf8_state = UTF8_ACCEPT;
#endif

    msg_ctrl = wfd->msg_ctrl;
    wfd->frame_size = 0;
    wfd->frame_type = -1;
    wfd->msg = NULL_POINTER;

    for (;;)
    {
        // read the opcode
        octet = _ws_internal__next_byte(wfd);
        if (octet < 0)
        {
            break;
        }
        if ((octet & 0x70) != 0)
        {
            DBG_THELDUS_WEBSOCKET printf("[theldus-websocket] Unexpected reserved bits.\n");
            break;
        }
        if (wfd->client->incoming_deadline == 0)
        {
            wfd->client->incoming_deadline = _ws_internal__audio_clock_ms() + LOCAL_DEFINE__MESSAGE_DEADLINE_MS;
            wfd->client->incoming_progress_deadline = _ws_internal__audio_clock_ms() + LOCAL_DEFINE__MESSAGE_PROGRESS_MS;
        }
        final = (octet & WS_FIN) != 0;
        opcode = (uint8)(octet & 0x0F);
        control = _ws_internal__is_control_frame(opcode);

        // check fragment order
        if (!control)
        {
            if (opcode != WS_FR_OP_TXT && opcode != WS_FR_OP_BIN && opcode != WS_FR_OP_CONT)
            {
                DBG_THELDUS_WEBSOCKET printf("[theldus-websocket] Unsupported frame opcode: %d\n", opcode);
                break;
            }
            if ((opcode == WS_FR_OP_CONT && wfd->frame_type == -1) || (opcode != WS_FR_OP_CONT && wfd->frame_type != -1))
            {
                DBG_THELDUS_WEBSOCKET printf("[theldus-websocket] Unexpected fragment opcode: %d\n", opcode);
                break;
            }
            if (opcode != WS_FR_OP_CONT)
            {
                wfd->frame_type = opcode;
            }
        }
        if (_ws_internal__get_client_state(wfd->client) == WS_STATE_CLOSING && opcode != WS_FR_OP_CLSE)
        {
            DBG_THELDUS_WEBSOCKET printf("[theldus-websocket] Expected a close frame.\n");
            break;
        }

        // require masked frames
        octet = _ws_internal__next_byte(wfd);
        if (octet < 0 || (octet & 0x80) == 0)
        {
            break;
        }
        length = (uint64)octet & 0x7F;
        if (control && (!final || length > 125))
        {
            DBG_THELDUS_WEBSOCKET printf("[theldus-websocket] Invalid control frame.\n");
            break;
        }

#ifdef VALIDATE_UTF8
        start = wfd->frame_size;
#endif
        if (_ws_internal__read_frame(wfd, length, control, final) < 0)
        {
            break;
        }
        if (!control)
        {
#ifdef VALIDATE_UTF8
            // validate only new bytes
            if (wfd->frame_type == WS_FR_OP_TXT)
            {
                if (wfd->frame_size > start)
                {
                    utf8_state = is_utf8_len_state(wfd->msg + start, wfd->frame_size - start, utf8_state);
                }
                if (utf8_state == UTF8_REJECT || (final && utf8_state != UTF8_ACCEPT))
                {
                    DBG_THELDUS_WEBSOCKET printf("[theldus-websocket] Invalid text encoding.\n");
                    _ws_internal__do_close(wfd, WS_CLSE_INVUTF8);
                    break;
                }
            }
#endif
            if (final)
            {
                return 0;
            }
            continue;
        }

        // process peer's close frame
        if (opcode == WS_FR_OP_CLSE)
        {
            if (length == 1 || (length >= 2 && !_ws_internal__valid_close_code(((uint64)msg_ctrl[0] << 8) | msg_ctrl[1])))
            {
                _ws_internal__do_close(wfd, WS_CLSE_PROTERR);
                break;
            }
            if (length > 2 && !is_utf8_len(msg_ctrl + 2, length - 2))
            {
                DBG_THELDUS_WEBSOCKET printf("[theldus-websocket] Invalid close reason encoding.\n");
                _ws_internal__do_close(wfd, WS_CLSE_INVUTF8);
                break;
            }
            wfd->frame_size = length;
            wfd->frame_type = WS_FR_OP_CLSE;
            _ws_internal__release_incoming(wfd);
            return 0;
        }

        // preserve unfinished messages
        if (wfd->frame_type == -1)
        {
            _ws_internal__release_incoming(wfd);
        }
        if (opcode == WS_FR_OP_PING)
        {
            if (_ws_internal__do_pong(wfd, length) < 0)
            {
                break;
            }
        }
        else if (length == sizeof(wfd->client->last_pong_id))
        {
            // ignore unsent ping IDs
            pong_id = _ws_internal__pong_msg_to_int32(msg_ctrl);
            pthread_mutex_lock(&wfd->client->mtx_ping);
            if (pong_id >= 0 && pong_id <= wfd->client->current_ping_id)
            {
                wfd->client->last_pong_id = pong_id;
            }
            pthread_mutex_unlock(&wfd->client->mtx_ping);
        }
    }

    // release incomplete messages
    wfd->error = 1;
    _ws_internal__release_incoming(wfd);
    return -1;
}

/**
 * @brief runs the handshake, message loop and cleanup for one connection
 *
 * @param void* vclient -> connection passed to the reader thread
 *
 * @return void* -> the connection passed to the reader thread
 */
static void *_ws_internal__ws_establishconnection(void *vclient)
{
    struct ws_frame_data wfd; // cleared before the handshake
    ws_cli_conn_t *client = NULL_POINTER;
    int64 clse_thrd = 0; // close timer thread flag

    client = vclient;

    // initialize frame state
    clib__set_memory(&wfd, sizeof(wfd), 0);
    wfd.client = client;

    // perform the opening handshake
    if (_ws_internal__do_handshake(&wfd) < 0)
    {
        goto closed;
    }

    // dispatch incoming messages
    while (_ws_internal__next_frame(&wfd) >= 0)
    {
        if (wfd.frame_type == WS_FR_OP_CLSE)
        {
            _ws_internal__record_close_reason(client, "peer sent websocket close");
            if (_ws_internal__get_client_state(client) != WS_STATE_CLOSING)
            {
                _ws_internal__set_client_state(client, WS_STATE_CLOSING);
                _ws_internal__do_close(&wfd, -1);
            }
            break;
        }

        cli_events.onmessage(client, wfd.msg, wfd.frame_size, wfd.frame_type);
        _ws_internal__release_incoming(&wfd);
    }

    // notify before releasing connection
    if (wfd.error)
    {
        _ws_internal__record_close_reason(client, "websocket frame rejected");
    }
    _ws_internal__chat_finish_requests(client);
    cli_events.onclose(client);

closed:
    // wipe received frame bytes
    clib__null_memory(&wfd, sizeof(wfd));
    _ws_internal__chat_stop(client);
    _ws_internal__media_stop(client);
    clse_thrd = client->close_thrd;

    // join active timeout thread
    if (clse_thrd)
    {
        pthread_cond_signal(&client->cnd_state_close);
        pthread_join(client->thrd_tout, NULL);
    }

    // close any remaining socket
    if (_ws_internal__get_client_state(client) != WS_STATE_CLOSED)
    {
        _ws_internal__close_client(client, 1);
    }

    return (vclient);
}

/**
 * @brief initializes the mutexes and close condition for a new connection
 *
 * @param ws_cli_conn_t* client -> connection being processed
 *
 * @return boole -> TRUE when all locks are ready
 */
static boole _ws_internal__initialize_client_locks(ws_cli_conn_t *client)
{
    if (pthread_mutex_init(&client->mtx_state, NULL) != 0)
    {
        return FALSE;
    }
    // initialize close notification
    if (pthread_cond_init(&client->cnd_state_close, NULL) != 0)
    {
        pthread_mutex_destroy(&client->mtx_state);
        return FALSE;
    }
    if (pthread_mutex_init(&client->mtx_snd, NULL) != 0)
    {
        pthread_cond_destroy(&client->cnd_state_close);
        pthread_mutex_destroy(&client->mtx_state);
        return FALSE;
    }
    if (pthread_mutex_init(&client->mtx_ping, NULL) != 0)
    {
        pthread_mutex_destroy(&client->mtx_snd);
        pthread_cond_destroy(&client->cnd_state_close);
        pthread_mutex_destroy(&client->mtx_state);
        return FALSE;
    }
    return TRUE;
}

/**
 * @brief accepts connections and starts their reader threads
 *
 * @param void* data -> owned listener handle passed by ws_socket
 *
 * @return void* -> NULL if the accept loop exits
 */
static void *_ws_internal__ws_accept(void *data)
{
#ifndef _WIN32
    struct timespec delay = { 0, 100000000 };
#endif

    struct sockaddr_in client = { 0 }; // peer socket address
    pthread_t client_thread = { 0 };
    ws_socket_handle_t new_sock = LOCAL_DEFINE__INVALID_SOCKET; // accepted client socket
    ws_socket_handle_t sock = LOCAL_DEFINE__INVALID_SOCKET; // listening socket handle
    socklen_t len = 0; // peer address length
    int64 i = 0;

#ifdef SO_NOSIGPIPE
    int32 no_sigpipe = 0;
#endif

    sock = *(ws_socket_handle_t *)data;
    memorymanager__free((nuint)data);

    while (1)
    {
        DBG_THELDUS_WEBSOCKET printf("%s", "[theldus-websocket] ws_accept \n");

        // accept incoming connection
        len = sizeof(client);
        new_sock = accept(sock, (struct sockaddr *)&client, &len);
        if (new_sock == LOCAL_DEFINE__INVALID_SOCKET)
        {
#ifdef _WIN32
            Sleep(100);
#else
            if (errno != EINTR && errno != ECONNABORTED)
            {
                nanosleep(&delay, NULL);
            }
#endif
            continue;
        }

#ifdef SO_NOSIGPIPE
        // suppress SIGPIPE on disconnect
        no_sigpipe = 1;
        if (setsockopt(new_sock, SOL_SOCKET, SO_NOSIGPIPE, (const char *)&no_sigpipe, sizeof(no_sigpipe)) != 0)
        {
            _ws_internal__close_socket(new_sock);
            continue;
        }
#endif

        if (g_ws_send_timeout_ms)
        {
            if (_ws_internal__set_socket_timeout(new_sock, SO_SNDTIMEO, g_ws_send_timeout_ms) != 0)
            {
                _ws_internal__close_socket(new_sock);
                continue;
            }
        }

        // claim a client slot
        pthread_mutex_lock(&g_ws_client_slots_mutex);
        for (i = 0; i < client_capacity; i++)
        {
            if (client_socks[i].client_sock == LOCAL_DEFINE__INVALID_SOCKET)
            {
                if (!_ws_internal__initialize_client_locks(&client_socks[i]))
                {
                    _ws_internal__clear_client_slot(&client_socks[i]);
                    i = client_capacity;
                    break;
                }
                client_socks[i].client_sock = new_sock;
                atomic_store(&client_socks[i].incoming_limit, LOCAL_DEFINE__PRELOGIN_MESSAGE_BYTES);
                client_socks[i].incoming_deadline = 0;
                client_socks[i].incoming_progress_deadline = 0;
                client_socks[i].media_hello_deadline = 0;
                client_socks[i].state = WS_STATE_CONNECTING;
                client_socks[i].chat_mode = FALSE;
                client_socks[i].media_purpose = LOCAL_DEFINE__MEDIA_PURPOSE_NONE;
                client_socks[i].media = NULL;
                client_socks[i].media_client_id = UINT64_MAX;
                client_socks[i].close_thrd = FALSE;
                atomic_store(&client_socks[i].close_reason, NULL);
                client_socks[i].last_pong_id = -1;
                client_socks[i].current_ping_id = -1;
                _ws_internal__set_client_address(&client_socks[i]);

                break;
            }
        }
        pthread_mutex_unlock(&g_ws_client_slots_mutex);

        if (i != client_capacity)
        {
            if (pthread_create(&client_thread, NULL, _ws_internal__ws_establishconnection, &client_socks[i]))
            {
                _ws_internal__close_client(&client_socks[i], 1);
                continue;
            }

            pthread_detach(client_thread);
        }
        else
        {
            _ws_internal__close_socket(new_sock);
        }
    }
    return NULL;
}
