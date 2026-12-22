// this file records server events for the administration log

#include "../util.h"
#include "../definitions.h"
#include "../clib/clib.h"
#include "../../third-party/dave-g-json/cJSON.h"
#include "../base.h"
#include "../memory_manager.h"
#include "server_logs.h"
#include "../../third-party/rxi-log/log.h"
#include <time.h> // the log lines are stamped with local date and time

// local defines
// two names and identity hashes
#define LOCAL_DEFINE__GROUP_EVENT_BYTES (ADMIN_LOG_ENTRY_MAX_LENGTH + 2 * IDENTITY_HASH_MAX_LENGTH)

#ifdef ADMIN_LOG_TEST_FAST
#define LOCAL_DEFINE__ADMIN_LOG_RETENTION_UNIT_SECONDS 1
#define LOCAL_DEFINE__ADMIN_LOG_PURGE_INTERVAL_MS 5000
#define LOCAL_DEFINE__ADMIN_LOG_SIZE_DIVISOR 1024
#else
#define LOCAL_DEFINE__ADMIN_LOG_RETENTION_UNIT_SECONDS 86400
#define LOCAL_DEFINE__ADMIN_LOG_PURGE_INTERVAL_MS 86400000
#define LOCAL_DEFINE__ADMIN_LOG_SIZE_DIVISOR 1
#endif

// local structs
// keep log entries in memory because they contain IP addresses
// discard the oldest entries first when the size or age limit is reached
typedef struct admin_log_entry_s
{
    struct admin_log_entry_s *next;
    time_t created;
    char text[LOCAL_DEFINE__GROUP_EVENT_BYTES + 32];
    char ip_address[INET6_ADDRSTRLEN];
} admin_log_entry_t;

// static function declarations
static boole _server_logs_internal__enabled(const boole *setting);
static uint64 _server_logs_internal__limits(int64 *retention);
static void _server_logs_internal__pop_oldest_locked(void);
static void _server_logs_internal__purge_over_cap_locked(uint64 cap);
static void _server_logs_internal__append(cstring text, cstring ip_address);

// file globals
static admin_log_entry_t *g_admin_log_head = NULL_POINTER; // oldest
static admin_log_entry_t *g_admin_log_tail = NULL_POINTER; // newest
static uint64 g_admin_log_total_bytes = 0;
static uint64 g_admin_log_count = 0;
static uint64 g_admin_log_last_purge_ms = 0;
static pthread_mutex_t g_admin_log_mutex = PTHREAD_MUTEX_INITIALIZER;

/**
 * @brief removes expired entries and reapplies the log size limit at most once a day
 *
 * @return void
 */
void server_logs__purge_tick(void)
{
    uint64 now_ms = 0;
    time_t cutoff = 0;
    uint64 removed_count = 0;
    int64 retention = 0;
    uint64 cap = 0;

    now_ms = util__get_timestamp_ms();
    cap = _server_logs_internal__limits(&retention);

    // lock the log
    pthread_mutex_lock(&g_admin_log_mutex);

    // check the purge interval
    if (g_admin_log_last_purge_ms != 0 && now_ms - g_admin_log_last_purge_ms < LOCAL_DEFINE__ADMIN_LOG_PURGE_INTERVAL_MS)
    {
        pthread_mutex_unlock(&g_admin_log_mutex);
        return;
    }

    // store the purge time
    g_admin_log_last_purge_ms = now_ms;

    // calculate the cutoff time
    cutoff = time(NULL_POINTER) - (time_t)(retention * LOCAL_DEFINE__ADMIN_LOG_RETENTION_UNIT_SECONDS);

    // remove old entries
    while (g_admin_log_head != NULL_POINTER && g_admin_log_head->created < cutoff)
    {
        _server_logs_internal__pop_oldest_locked();
        removed_count++;
    }

    DBG_SERVER_LOGS log_info("%s %llu %s", "admin log: purge removed", (uint64)removed_count, "entries older than the retention period");

    // apply the size limit
    _server_logs_internal__purge_over_cap_locked(cap);

    // unlock the log
    pthread_mutex_unlock(&g_admin_log_mutex);
}

/**
 * @brief records a completed join (username and ip address), if join logging is on
 *
 * @param client_t* client -> the client that finished joining, its username must be final
 *
 * @return void
 */
void server_logs__client_joined(client_t *client)
{
    char text[ADMIN_LOG_ENTRY_MAX_LENGTH] = { 0 };

    // check setting and client
    if (_server_logs_internal__enabled(&g_server_settings.is_logging_client_joins_enabled) == FALSE || client == NULL_POINTER)
    {
        return;
    }

    // add the log entry
    clib__string_format(text, sizeof(text), "join: %s", client->username);
    _server_logs_internal__append(text, client->ip_address);
}

/**
 * @brief records a successful reconnect to an existing session
 *
 * @param client_t* client -> the resumed session, already carrying the new socket's ip
 *
 * @return void
 */
void server_logs__fast_reconnect(client_t *client)
{
    char text[ADMIN_LOG_ENTRY_MAX_LENGTH] = { 0 };

    // check the client
    if (client == NULL_POINTER)
    {
        return;
    }

    // add the log entry
    clib__string_format(text, sizeof(text), "fast reconnect: %s", client->username);
    _server_logs_internal__append(text, client->ip_address);
}

/**
 * @brief records why the server is closing a session before the disconnect entry
 *
 * @param client_t* client -> the client being dropped, still intact
 * @param char* reason -> short reason, becomes the line's prefix
 *
 * @return void
 */
void server_logs__client_disconnect_reason(client_t *client, char *reason)
{
    char text[ADMIN_LOG_ENTRY_MAX_LENGTH] = { 0 };

    // check setting and client
    if (_server_logs_internal__enabled(&g_server_settings.is_logging_client_disconnects_enabled) == FALSE || client == NULL_POINTER || client->is_authenticated == FALSE || client->username[0] == 0)
    {
        return;
    }

    // add the log entry
    clib__string_format(text, sizeof(text), "%s: %s", reason, client->username);
    _server_logs_internal__append(text, client->ip_address);
}

/**
 * @brief records a username change (old -> new)
 *
 * @param char* old_username -> the name being replaced
 * @param char* new_username -> the name it becomes
 *
 * @return void
 */
void server_logs__username_changed(char *old_username, char *new_username)
{
    char text[ADMIN_LOG_ENTRY_MAX_LENGTH] = { 0 };

    // check the setting
    if (_server_logs_internal__enabled(&g_server_settings.is_logging_username_changes_enabled) == FALSE)
    {
        return;
    }

    // add the log entry
    clib__string_format(text, sizeof(text), "rename: %s -> %s", old_username, new_username);
    _server_logs_internal__append(text, NULL_POINTER);
}

/**
 * @brief records one successful grant or removal with both identities
 *
 * @param uint64 group_id -> affected server group
 * @param client_t* target -> borrowed client or stored member
 * @param cstring identity -> borrowed identity hash or NULL_POINTER for a live client
 * @param client_t* actor -> borrowed client who changed the assignment
 * @param boole added -> TRUE for a grant and FALSE for a removal
 *
 * @attention the caller holds the clients lock
 *
 * @return void
 */
void server_logs__group_membership_changed(uint64 group_id, client_t *target, cstring identity, client_t *actor, boole added)
{
    char text[LOCAL_DEFINE__GROUP_EVENT_BYTES] = { 0 };
    char actor_hash[IDENTITY_HASH_MAX_LENGTH] = { 0 };
    char target_hash[IDENTITY_HASH_MAX_LENGTH] = { 0 };

    // check the setting
    if (!g_server_settings.is_logging_group_changes_enabled)
    {
        return;
    }

    // distinguish matching names
    util__hash_password_to_base64(actor->public_key, actor_hash, sizeof(actor_hash));
    if (identity == NULL_POINTER)
    {
        util__hash_password_to_base64(target->public_key, target_hash, sizeof(target_hash));
        identity = target_hash;
    }

    // record the change
    clib__string_format(text, sizeof(text), "group %llu %s %s [%s] by %s [%s]", group_id, added ? "added to" : "removed from", target->username, identity, actor->username, actor_hash);
    _server_logs_internal__append(text, NULL_POINTER);
    clib__null_memory(actor_hash, sizeof(actor_hash));
    clib__null_memory(target_hash, sizeof(target_hash));
    clib__null_memory(text, sizeof(text));
}

/**
 * @brief records a client being kicked
 *
 * @param char* target_username -> who got kicked
 * @param char* admin_username -> the admin who kicked the client
 *
 * @return void
 */
void server_logs__client_kicked(char *target_username, char *admin_username)
{
    char text[ADMIN_LOG_ENTRY_MAX_LENGTH] = { 0 };

    // check the setting
    if (_server_logs_internal__enabled(&g_server_settings.is_logging_kicks_and_bans_enabled) == FALSE)
    {
        return;
    }

    // add the log entry
    clib__string_format(text, sizeof(text), "kick: %s by %s", target_username, admin_username);
    _server_logs_internal__append(text, NULL_POINTER);
}

/**
 * @brief records a client being banned
 *
 * @param char* target_username -> who got banned
 * @param char* target_ip -> the ip address the ban is placed on
 * @param char* admin_username -> the admin who banned the client
 *
 * @return void
 */
void server_logs__client_banned(char *target_username, char *target_ip, char *admin_username)
{
    char text[ADMIN_LOG_ENTRY_MAX_LENGTH] = { 0 };

    // check the setting
    if (_server_logs_internal__enabled(&g_server_settings.is_logging_kicks_and_bans_enabled) == FALSE)
    {
        return;
    }

    // add the log entry
    clib__string_format(text, sizeof(text), "ban: %s by %s", target_username, admin_username);
    _server_logs_internal__append(text, target_ip);
}

/**
 * @brief records a disconnect only if the client finished joining
 *
 * @param client_t* client -> the disconnecting client, still intact
 *
 * @return void
 */
void server_logs__client_disconnected(client_t *client)
{
    char text[ADMIN_LOG_ENTRY_MAX_LENGTH] = { 0 };

    // check setting and client
    if (_server_logs_internal__enabled(&g_server_settings.is_logging_client_disconnects_enabled) == FALSE || client == NULL_POINTER || client->is_authenticated == FALSE || client->username[0] == 0)
    {
        return;
    }

    // add the log entry
    clib__string_format(text, sizeof(text), "disconnect: %s", client->username);
    _server_logs_internal__append(text, client->ip_address);
}

/**
 * @brief records a refused join attempt (wrong key, banned ip, same ip, ...)
 *
 * @param char* reason -> short reason text
 * @param char* ip_address -> where the attempt came from
 *
 * @return void
 */
void server_logs__join_refused(char *reason, char *ip_address)
{
    char text[ADMIN_LOG_ENTRY_MAX_LENGTH] = { 0 };

    // check the setting
    if (_server_logs_internal__enabled(&g_server_settings.is_logging_failed_attempts_enabled) == FALSE)
    {
        return;
    }

    // add the log entry
    clib__string_format(text, sizeof(text), "join refused: %s", reason);
    _server_logs_internal__append(text, ip_address);
}

/**
 * @brief records the socket opening before login checks begin
 *
 * @param char* ip_address -> where the socket came from
 *
 * @return void
 */
void server_logs__socket_opened(char *ip_address)
{
    // check setting and address
    if (_server_logs_internal__enabled(&g_server_settings.is_logging_socket_opens_and_closes_enabled) == FALSE || ip_address == NULL_POINTER)
    {
        return;
    }

    // add the log entry
    _server_logs_internal__append("socket opened", ip_address);
}

/**
 * @brief records a socket closing and the user name when login succeeded
 *
 * @param char* ip_address -> where the socket came from, NULL when the library no longer knows
 * @param char* username -> the logged in name, NULL or empty when the socket never got past the handshake
 *
 * @return void
 */
void server_logs__socket_closed(char *ip_address, char *username)
{
    char text[ADMIN_LOG_ENTRY_MAX_LENGTH] = { 0 };

    // check the setting
    if (_server_logs_internal__enabled(&g_server_settings.is_logging_socket_opens_and_closes_enabled) == FALSE)
    {
        return;
    }

    // build the log text
    if (username != NULL_POINTER && username[0] != 0)
    {
        clib__string_format(text, sizeof(text), "socket closed: %s", username);
    }
    else
    {
        clib__string_copy(text, sizeof(text), "socket closed before login");
    }

    // add the log entry
    _server_logs_internal__append(text, ip_address);
}

/**
 * @brief records a join refused because the ip resolved to a blocked country
 *
 * @param char* country_iso_code -> the blocked country
 * @param char* ip_address -> where the attempt came from
 *
 * @return void
 */
void server_logs__join_refused_country(char *country_iso_code, char *ip_address)
{
    char text[ADMIN_LOG_ENTRY_MAX_LENGTH] = { 0 };

    // check the setting
    if (_server_logs_internal__enabled(&g_server_settings.is_logging_failed_attempts_enabled) == FALSE)
    {
        return;
    }

    // add the log entry
    clib__string_format(text, sizeof(text), "join refused: country %s is blocked", country_iso_code);
    _server_logs_internal__append(text, ip_address);
}

/**
 * @brief records a wrong admin password attempt
 *
 * @param char* username -> who tried
 * @param char* ip_address -> from where
 *
 * @return void
 */
void server_logs__admin_password_failed(char *username, char *ip_address)
{
    char text[ADMIN_LOG_ENTRY_MAX_LENGTH] = { 0 };

    // check the setting
    if (_server_logs_internal__enabled(&g_server_settings.is_logging_failed_attempts_enabled) == FALSE)
    {
        return;
    }

    // add the log entry
    clib__string_format(text, sizeof(text), "wrong admin password from %s", username);
    _server_logs_internal__append(text, ip_address);
}

/**
 * @brief records who saved the server settings
 *
 * @param char* admin_username -> who saved
 * @param boole save_succeeded -> outcome of the save
 *
 * @return void
 */
void server_logs__server_settings_updated(char *admin_username, boole save_succeeded)
{
    char text[ADMIN_LOG_ENTRY_MAX_LENGTH] = { 0 };

    // check result and setting
    if (save_succeeded == FALSE || _server_logs_internal__enabled(&g_server_settings.is_logging_server_settings_updates_enabled) == FALSE)
    {
        return;
    }

    // add the log entry
    clib__string_format(text, sizeof(text), "server settings updated by %s", admin_username);
    _server_logs_internal__append(text, NULL_POINTER);
}

/**
 * @brief empties the admin log and stamps who did it
 *
 * @param char* admin_username -> who cleared the log
 *
 * @return void
 */
void server_logs__cleared_by(char *admin_username)
{
    char text[ADMIN_LOG_ENTRY_MAX_LENGTH] = { 0 };

    // lock the log
    pthread_mutex_lock(&g_admin_log_mutex);

    // remove every entry
    while (g_admin_log_head != NULL_POINTER)
    {
        _server_logs_internal__pop_oldest_locked();
    }

    // unlock the log
    pthread_mutex_unlock(&g_admin_log_mutex);

    DBG_SERVER_LOGS log_info("%s", "cleared the admin log");

    // add the log entry
    clib__string_format(text, sizeof(text), "log cleared by %s", admin_username);
    _server_logs_internal__append(text, NULL_POINTER);
}

/**
 * @brief copies the complete admin log in chronological order
 *
 * @param boole show_addresses -> TRUE when the reader may view IP addresses
 *
 * @return cJSON* -> owned array to release with util__json_delete_secure or NULL_POINTER on failure
 */
cJSON *server_logs__build_json_array(boole show_addresses)
{
    cJSON *json_lines = NULL_POINTER;
    admin_log_entry_t *entry = NULL_POINTER;
    char line[sizeof(entry->text) + sizeof(entry->ip_address) + 8] = { 0 };
    cstring text = NULL_POINTER;
    boole complete = TRUE;

    // prepare the array
    json_lines = cJSON_CreateArray();
    if (json_lines == NULL_POINTER)
    {
        return NULL_POINTER;
    }

    // copy permitted fields
    pthread_mutex_lock(&g_admin_log_mutex);
    for (entry = g_admin_log_head; entry != NULL_POINTER; entry = entry->next)
    {
        text = entry->text;
        if (show_addresses && entry->ip_address[0] != 0)
        {
            clib__string_format(line, sizeof(line), "%s (ip %s)", entry->text, entry->ip_address);
            text = line;
        }
        if (!util__json_add_owned_array(json_lines, cJSON_CreateString(text)))
        {
            complete = FALSE;
            break;
        }
    }
    pthread_mutex_unlock(&g_admin_log_mutex);
    clib__null_memory(line, sizeof(line));

    // discard incomplete copies
    if (!complete)
    {
        DBG_SERVER_LOGS log_error("Unable to copy the complete server log");
        util__json_delete_secure(json_lines);
        return NULL_POINTER;
    }
    return json_lines;
}

/**
 * @brief reads a logging switch under the clients lock
 *
 * @param const boole* setting -> logging switch to read
 *
 * @return boole -> current value of the switch
 */
static boole _server_logs_internal__enabled(const boole *setting)
{
    boole enabled = FALSE;

    // read the setting
    clib__read_lock(&g_clients_global_rwlock_guard);
    enabled = *setting;
    clib__unlock(&g_clients_global_rwlock_guard);
    return enabled;
}

/**
 * @brief reads log limits before taking the log mutex
 *
 * @param int64* retention -> receives retention days, or may be NULL
 *
 * @return uint64 -> per log size cap in bytes
 */
static uint64 _server_logs_internal__limits(int64 *retention)
{
    uint64 cap = 0;

    // read both limits
    clib__read_lock(&g_clients_global_rwlock_guard);
    cap = (uint64)g_server_settings.admin_log_max_size_bytes / LOCAL_DEFINE__ADMIN_LOG_SIZE_DIVISOR;
    if (retention != NULL_POINTER)
    {
        *retention = g_server_settings.admin_log_retention_days;
    }
    clib__unlock(&g_clients_global_rwlock_guard);
    return cap;
}

/**
 * @brief removes and frees the oldest admin log entry, if one exists
 *
 * @attention the caller holds g_admin_log_mutex
 *
 * @return void
 */
static void _server_logs_internal__pop_oldest_locked(void)
{
    admin_log_entry_t *entry = NULL_POINTER;

    entry = g_admin_log_head;

    // nothing to remove
    if (entry == NULL_POINTER)
    {
        return;
    }

    // move the list head
    g_admin_log_head = entry->next;

    // clear the list tail
    if (g_admin_log_head == NULL_POINTER)
    {
        g_admin_log_tail = NULL_POINTER;
    }

    // update the counters
    g_admin_log_total_bytes -= sizeof(admin_log_entry_t);
    g_admin_log_count--;

    // free the entry
    memorymanager__free((nuint)entry);
}

/**
 * @brief removes old entries until the log fits its size cap, keeping at least the newest entry
 *
 * @param uint64 cap -> maximum retained bytes, unless keeping the newest entry exceeds it
 *
 * @attention the caller holds g_admin_log_mutex
 *
 * @return void
 */
static void _server_logs_internal__purge_over_cap_locked(uint64 cap)
{
    // remove the oldest entries
    while (g_admin_log_total_bytes > cap && g_admin_log_count > 1)
    {
        _server_logs_internal__pop_oldest_locked();
    }
}

/**
 * @brief timestamps the entry and drops the oldest entries when the log exceeds its limit
 *
 * @param cstring text -> borrowed event text without the address
 * @param cstring ip_address -> borrowed address to copy separately or NULL_POINTER
 *
 * @return void
 */
static void _server_logs_internal__append(cstring text, cstring ip_address)
{
    time_t now = 0;
    struct tm local_parts = { 0 };
    struct tm *time_parts = NULL_POINTER;
    uint64 cap = 0;
    admin_log_entry_t *entry = NULL_POINTER;

    cap = _server_logs_internal__limits(NULL_POINTER);

    // check the text
    if (text == NULL_POINTER || text[0] == 0)
    {
        return;
    }

    // allocate the entry
    entry = (admin_log_entry_t *)memorymanager__allocate(sizeof(admin_log_entry_t), MEMALLOC_ADMIN_LOG);

    // check the allocation
    if (entry == NULL_POINTER)
    {
        return;
    }

    // clear the entry
    clib__null_memory(entry, sizeof(admin_log_entry_t));
    if (ip_address != NULL_POINTER)
    {
        clib__string_copy(entry->ip_address, sizeof(entry->ip_address), ip_address);
    }

    // read the local time
    now = time(NULL_POINTER);
    entry->created = now;
#ifdef _WIN32
    if (localtime_s(&local_parts, &now) == 0)
    {
        time_parts = &local_parts;
    }
#else
    time_parts = localtime_r(&now, &local_parts);
#endif

    // build the entry text
    if (time_parts != NULL_POINTER)
    {
        clib__string_format(entry->text, sizeof(entry->text), "%04d-%02d-%02d %02d:%02d:%02d | %s", time_parts->tm_year + 1900, time_parts->tm_mon + 1, time_parts->tm_mday, time_parts->tm_hour, time_parts->tm_min, time_parts->tm_sec, text);
    }
    else
    {
        clib__string_format(entry->text, sizeof(entry->text), "%s", text);
    }

    // lock the log
    pthread_mutex_lock(&g_admin_log_mutex);

    // add to the list
    if (g_admin_log_tail == NULL_POINTER)
    {
        g_admin_log_head = entry;
    }
    else
    {
        g_admin_log_tail->next = entry;
    }

    // update tail and counters
    g_admin_log_tail = entry;
    g_admin_log_total_bytes += sizeof(admin_log_entry_t);
    g_admin_log_count++;

    DBG_SERVER_LOGS log_info("%s %llu %s %llu %s", "admin log: entry appended, now", (uint64)g_admin_log_count, "entries,", (uint64)g_admin_log_total_bytes, "bytes");

    // apply the size limit
    _server_logs_internal__purge_over_cap_locked(cap);

    // unlock the log
    pthread_mutex_unlock(&g_admin_log_mutex);
}
