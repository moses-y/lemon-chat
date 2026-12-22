// this file checks requests to view or change server settings, server information and the server banner

#include "client_msg.h"
#include "../../crypto/ciphers.h"
#include "../../core/permissions.h"
#include <string.h>
#include "../../core/channel.h"
#include "../../core/identity_store.h"
#include "../../core/administration.h"
#include "../../core/login_admission.h"
#include "../../core/server_settings.h"
#include "../../core/musicbot_store.h"
#include "../../httpserver/http_server.h"
#include "../server/server_msg.h"
#include "../../core/server_logs.h"
#include "../../core/audio_channel.h"
#include "../../video_websocket.h"
#include "../../core/video_channel.h"
#include "../../base.h"
#include "../../util.h"
#include "../../memory_manager.h"
#include "../../clib/clib.h"
#include "../../../third-party/rxi-log/log.h"

// static function declarations
static boole _client_msg_server_settings_internal__can_save(uint64 sender_id, cJSON *message);
static boole _client_msg_server_settings_internal__is_theme_name_valid(cJSON *value);
static boole _client_msg_server_settings_internal__is_save_server_settings_request_valid(cJSON *json_root);
static void _client_msg_server_settings_internal__read_fields(cJSON *json_message_object, server_settings_t *candidate);
static void _client_msg_server_settings_internal__apply_fields(server_settings_t *candidate);
static boole _client_msg_server_settings_internal__capture(settings_save_t *save, musicbot_snapshot_t *music, server_settings_t *candidate, boole include_music);
static boole _client_msg_server_settings_internal__is_server_info_requester(uint64 sender_client_id, ws_cli_conn_t *socket);

// file globals
static pthread_mutex_t g_settings_request_mutex = PTHREAD_MUTEX_INITIALIZER;

/**
 * @brief saves the proposed settings before applying them to active connections
 *
 * @param cJSON* json_root -> Parsed settings request
 * @param uint64 sender_client_id -> administrator requesting the change
 *
 * @return void
 */
void client_msg__server_settings__process_save_request(cJSON *json_root, uint64 sender_client_id)
{
    settings_save_t save = { 0 };
    musicbot_snapshot_t music = { 0 };
    server_settings_t candidate = { 0 };
    channel_t *replacement = NULL_POINTER;
    cJSON *message = NULL_POINTER;
    cstring resize_error = NULL_POINTER;
    cJSON *new_password = NULL_POINTER;
    boole access_only = FALSE;
    boole sync_failed = FALSE;
    char sender_username[USERNAME_MAX_LENGTH] = { 0 };
    boole saved = FALSE;
    boole ready = FALSE;
    boole include_music = FALSE;
    boole http_changed = FALSE;
    boole old_http = FALSE;
    boole old_blank = FALSE;
    boole stop_video = FALSE;
    boole audio_changed = FALSE;
    boole check_connections = FALSE;
    boole banner_changed = FALSE;
    boole flags_changed = FALSE;
    uint64 now_ms = 0;
    uint64 i = 0;

    message = cJSON_GetObjectItemCaseSensitive(json_root, "message");

    new_password = cJSON_GetObjectItemCaseSensitive(message, "new_admin_password");
    access_only = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(message, "admin_access_only"));

    // serialize editor requests
    pthread_mutex_lock(&g_settings_request_mutex);
    clib__read_lock(&g_clients_global_rwlock_guard);
    if (!base__is_current_client_request(sender_client_id))
    {
        goto unlock;
    }
    if (!_client_msg_server_settings_internal__can_save(sender_client_id, message) || !_client_msg_server_settings_internal__is_save_server_settings_request_valid(json_root))
    {
        server_msg__server_settings__send_saved(&g_clients_array[sender_client_id], FALSE);
        goto unlock;
    }
    if (cJSON_HasObjectItem(message, "music_bot_snapshot_action"))
    {
        clib__unlock(&g_clients_global_rwlock_guard);
        clib__write_lock(&g_clients_global_rwlock_guard);
        if (base__is_current_client_request(sender_client_id) && base__is_client_valid_admin(sender_client_id))
        {
            saved = musicbot_store__action(message);
            server_msg__server_settings__send_saved(&g_clients_array[sender_client_id], saved);
        }
        goto unlock;
    }
    clib__string_copy(sender_username, sizeof(sender_username), g_clients_array[sender_client_id].username);
    clib__unlock(&g_clients_global_rwlock_guard);

    // record the revision first
    if (!settings__begin_save(&save))
    {
        goto done;
    }
    clib__read_lock(&g_clients_global_rwlock_guard);
    candidate = g_server_settings;
    candidate.server_banner = NULL_POINTER;
    old_http = candidate.is_client_http_enabled;
    old_blank = candidate.is_client_http_blank_when_disabled;
    clib__unlock(&g_clients_global_rwlock_guard);

    // prepare the proposed policy
    include_music = !access_only && !cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(message, "include_music_bots"));
    if (!settings__read_connection_encryption(message, &candidate))
    {
        goto done;
    }
    _client_msg_server_settings_internal__read_fields(message, &candidate);

    // stage the new hash
    if (new_password != NULL_POINTER)
    {
        util__hash_password_to_base64(new_password->valuestring, candidate.admin_password, sizeof(candidate.admin_password));
        candidate.is_admin_password_initial = FALSE;
    }

    // refresh live references
    clib__read_lock(&g_clients_global_rwlock_guard);
    if (_client_msg_server_settings_internal__can_save(sender_client_id, message))
    {
        candidate.server_banner = g_server_settings.server_banner;
        if (new_password == NULL_POINTER)
        {
            candidate.is_admin_password_initial = g_server_settings.is_admin_password_initial;
            clib__memcpy(candidate.admin_password, g_server_settings.admin_password, sizeof(candidate.admin_password));
        }
        ready = _client_msg_server_settings_internal__capture(&save, &music, &candidate, include_music);
        candidate.server_banner = NULL_POINTER;
    }
    clib__unlock(&g_clients_global_rwlock_guard);

    // encrypt and flush unlocked
    if (!ready || !musicbot_store__stage(&music, &candidate) || !settings__stage_save(&save))
    {
        goto done;
    }

    // prepare the listener
    if (old_http != candidate.is_client_http_enabled || old_blank != candidate.is_client_http_blank_when_disabled)
    {
        http_changed = http_server__set_mode(candidate.is_client_http_enabled, candidate.is_client_http_blank_when_disabled);
        if (!http_changed)
        {
            goto done;
        }
    }

    // revalidate before publication
    clib__write_lock(&g_clients_global_rwlock_guard);
    clib__write_lock(&g_channels_global_rwlock_guard);
    if (_client_msg_server_settings_internal__can_save(sender_client_id, message))
    {
        resize_error = channel__prepare_resize(candidate.channel_count_limit, &replacement);
        if (resize_error == NULL_POINTER)
        {
            saved = settings__publish_save(&save);
        }
        else
        {
            server_msg__moderation__send_result(&g_clients_array[sender_client_id], resize_error, FALSE);
        }
    }
    if (saved)
    {
        // remember policy transitions
        stop_video = g_server_settings.is_video_streaming_active && !candidate.is_video_streaming_active;
        audio_changed = g_server_settings.is_audio_over_websocket_allowed != candidate.is_audio_over_websocket_allowed || g_server_settings.is_audio_over_webrtc_allowed != candidate.is_audio_over_webrtc_allowed || g_server_settings.is_voice_chat_active != candidate.is_voice_chat_active || g_server_settings.is_music_bot_audio_active != candidate.is_music_bot_audio_active;
        check_connections = !g_server_settings.is_connection_check_enforced && candidate.is_connection_check_enforced;
        banner_changed = g_server_settings.is_server_banner_published != candidate.is_server_banner_published;
        flags_changed = g_server_settings.is_admin_country_flag_hidden != candidate.is_admin_country_flag_hidden;

        if (new_password != NULL_POINTER)
        {
            clib__memcpy(g_server_settings.admin_password, candidate.admin_password, sizeof(candidate.admin_password));
            g_server_settings.is_admin_password_initial = FALSE;
        }
        _client_msg_server_settings_internal__apply_fields(&candidate);
        channel__commit_resize(replacement, candidate.channel_count_limit);
        replacement = NULL_POINTER;
        if (include_music)
        {
            musicbot_store__commit();
        }
        if (stop_video)
        {
            video_channel__stop_all("disabled");
            video_websocket__disconnect_all();
        }
        if (audio_changed)
        {
            audio_channel__apply_policy_change();
        }
        settings__refresh_client_config();
        login_admission__set_limit((uint64)candidate.max_concurrent_logins);
        if (check_connections)
        {
            now_ms = util__get_timestamp_ms();
            for (i = 0; i < g_server_settings.max_client_count; i++)
            {
                if (g_clients_array[i].is_authenticated)
                {
                    g_clients_array[i].timestamp_last_maintain_connection_message_received = now_ms;
                }
            }
        }

        // announce the committed policy
        server_msg__server_settings__send_policy_update_to_all_clients();
        server_msg__server_settings__send_info_to_all_clients(banner_changed);
        if (flags_changed)
        {
            server_msg__profile__send_admin_country_codes_to_all_clients();
        }
    }
    clib__unlock(&g_channels_global_rwlock_guard);
    clib__unlock(&g_clients_global_rwlock_guard);

done:
    // release private copies
    memorymanager__free((nuint)replacement);
    musicbot_store__release(&music);
    settings__discard_save(&save);
    sync_failed = saved && settings__last_save_directory_sync_failed();
    if (!saved && http_changed)
    {
        http_server__set_mode(old_http, old_blank);
    }

    // remove obsolete snapshots unlocked
    if (saved && !sync_failed && include_music && candidate.music_bot_snapshot_previous[0] != 0 && musicbot_store__remove_file(candidate.music_bot_snapshot_previous))
    {
        clib__write_lock(&g_clients_global_rwlock_guard);
        g_server_settings.music_bot_snapshot_previous[0] = 0;
        clib__unlock(&g_clients_global_rwlock_guard);
    }
    if (!saved && music.created && !musicbot_store__remove_file(music.filename))
    {
        clib__write_lock(&g_clients_global_rwlock_guard);
        clib__string_copy(g_server_settings.music_bot_snapshot_previous, sizeof(g_server_settings.music_bot_snapshot_previous), music.filename);
        clib__unlock(&g_clients_global_rwlock_guard);
    }

    // reply to the requester
    clib__read_lock(&g_clients_global_rwlock_guard);
    if (base__is_current_client_request(sender_client_id) && base__is_client_valid(sender_client_id))
    {
        server_msg__server_settings__send_save_result(&g_clients_array[sender_client_id], saved, sync_failed);
    }
    server_logs__server_settings_updated(sender_username, saved);
unlock:
    clib__unlock(&g_clients_global_rwlock_guard);
    ciphers__clear(&candidate, sizeof(candidate));
    pthread_mutex_unlock(&g_settings_request_mutex);
    DBG_SETTINGS log_info("settings request from client %llu saved %d", sender_client_id, saved);
}

/**
 * @brief replies with public server information, including for users in idle mode
 *
 * @param cJSON* json_root -> request with an optional include_banner boolean
 * @param uint64 sender_client_id -> client that requested the information
 * @param ws_cli_conn_t* socket -> socket that delivered the request
 *
 * @return void
 */
void client_msg__server_settings__process_info_request(cJSON *json_root, uint64 sender_client_id, ws_cli_conn_t *socket)
{
    cJSON *message = NULL_POINTER;
    cJSON *json_include_banner = NULL_POINTER;
    boole include_banner = TRUE;

    // read the banner flag
    message = cJSON_GetObjectItemCaseSensitive(json_root, "message");
    json_include_banner = cJSON_GetObjectItemCaseSensitive(message, "include_banner");
    if (json_include_banner != NULL_POINTER)
    {
        if (cJSON_IsBool(json_include_banner) == FALSE)
        {
            return;
        }
        include_banner = (boole)cJSON_IsTrue(json_include_banner);
    }

    // lock the clients
    clib__read_lock(&g_clients_global_rwlock_guard);

    // send info when allowed
    if (_client_msg_server_settings_internal__is_server_info_requester(sender_client_id, socket) == TRUE)
    {
        if (permissions__is_allowed(&g_clients_array[sender_client_id], PERMISSION_VIEW_SERVER_INFO) == TRUE)
        {
            server_msg__server_settings__send_info_to_single_client(&g_clients_array[sender_client_id], include_banner, FALSE);
        }
        else
        {
            server_msg__administration__send_permission_denied_to_single_client(&g_clients_array[sender_client_id], permissions__name(PERMISSION_VIEW_SERVER_INFO));
        }
    }
    clib__unlock(&g_clients_global_rwlock_guard);
}

/**
 * @brief saves an administrator's banner change and tells clients when it succeeds
 *
 * @param cJSON* json_root -> request containing a data URL, or an empty banner to remove it
 * @param uint64 sender_client_id -> administrator that sent the request
 * @param ws_cli_conn_t* socket -> socket that delivered the request
 *
 * @return void
 */
void client_msg__server_settings__process_set_banner_request(cJSON *json_root, uint64 sender_client_id, ws_cli_conn_t *socket)
{
    cJSON *message = NULL_POINTER;
    cJSON *banner = NULL_POINTER;
    cstring error = "";
    char *replacement = NULL_POINTER;
    char *previous = NULL_POINTER;
    uint64 banner_length = 0;
    boole allowed = FALSE;
    boole saved = FALSE;

    // read the banner field
    message = cJSON_GetObjectItemCaseSensitive(json_root, "message");
    banner = cJSON_GetObjectItemCaseSensitive(message, "banner");

    // lock the clients
    clib__read_lock(&g_clients_global_rwlock_guard);

    // check admin and RAM
    if (_client_msg_server_settings_internal__is_server_info_requester(sender_client_id, socket) == TRUE)
    {
        allowed = g_clients_array[sender_client_id].is_admin;
        if (allowed == FALSE)
        {
            server_msg__administration__send_access_denied_to_single_client(&g_clients_array[sender_client_id], NULL_POINTER);
            server_msg__server_settings__send_banner_result_to_single_client(&g_clients_array[sender_client_id], FALSE, "not_admin");
        }
        else if (cJSON_IsString(banner) && banner->valuestring[0] != 0 && base__is_server_ram_budget_reached())
        {
            allowed = FALSE;
            server_msg__server_settings__send_banner_result_to_single_client(&g_clients_array[sender_client_id], FALSE, "server_ram_budget_reached");
        }
    }

    // unlock the clients
    clib__unlock(&g_clients_global_rwlock_guard);

    // stop after a refusal
    if (allowed == FALSE)
    {
        return;
    }

    // check and copy banner
    if (cJSON_IsString(banner) == FALSE || server_admin__is_server_banner_valid(banner->valuestring) == FALSE)
    {
        error = "invalid_banner";
    }
    else if (banner->valuestring[0] != 0)
    {
        banner_length = clib__strlen(banner->valuestring);
        replacement = (char *)memorymanager__allocate(banner_length + 1, MEMALLOC_SERVER_BANNER);
        if (replacement == NULL_POINTER)
        {
            error = "out_of_memory";
        }
        else
        {
            clib__memcpy(replacement, banner->valuestring, banner_length + 1);
        }
    }

    // lock the clients
    clib__write_lock(&g_clients_global_rwlock_guard);

    // check the sender state
    if (_client_msg_server_settings_internal__is_server_info_requester(sender_client_id, socket) == TRUE)
    {
        // check sender is admin
        if (g_clients_array[sender_client_id].is_admin == FALSE)
        {
            error = "not_admin";
            server_msg__administration__send_access_denied_to_single_client(&g_clients_array[sender_client_id], NULL_POINTER);
        }

        // replace the banner
        if (error[0] == 0)
        {
            previous = g_server_settings.server_banner;
            g_server_settings.server_banner = replacement;

            // save the settings
            clib__read_lock(&g_channels_global_rwlock_guard);
            clib__read_lock(&g_icons_global_rwlock_guard);
            clib__read_lock(&g_groups_global_rwlock_guard);
            clib__read_lock(&g_bans_global_rwlock_guard);
            saved = settings__save_server_settings_to_file();

            // unlock the saved data
            clib__unlock(&g_bans_global_rwlock_guard);
            clib__unlock(&g_groups_global_rwlock_guard);
            clib__unlock(&g_icons_global_rwlock_guard);
            clib__unlock(&g_channels_global_rwlock_guard);

            // restore banner on failure
            if (saved == TRUE)
            {
                replacement = previous;
            }
            else
            {
                g_server_settings.server_banner = previous;
                error = "save_failed";
            }
        }

        // send the banner result
        server_msg__server_settings__send_banner_result_to_single_client(&g_clients_array[sender_client_id], saved, error);

        // send the change event
        if (saved == TRUE)
        {
            DBG_SETTINGS log_info("Server banner saved");
            server_msg__server_settings__send_banner_changed_to_all_clients();
        }
    }

    // unlock the clients
    clib__unlock(&g_clients_global_rwlock_guard);

    // free the unused banner
    if (replacement != NULL_POINTER)
    {
        memorymanager__free((nuint)replacement);
    }
}

/**
 * @brief returns the current server settings to an authenticated admin
 *
 * @param cJSON* json_root -> the parsed client request
 * @param uint64 sender_client_id -> id of the client that sent the request
 *
 * @return void
 */
void client_msg__server_settings__process_load_request(cJSON *json_root, uint64 sender_client_id)
{
    boole does_sender_have_permission_to_read_settings = FALSE;

    // check the setting fields
    if (_client_msg_server_settings_internal__is_save_server_settings_request_valid(json_root) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "client_msg__server_settings__process_load_request is not valid");
        return;
    }

    // the reply is sent under the clients read lock, which also covers reading the sender's slot
    clib__read_lock(&g_clients_global_rwlock_guard);

    // check the sender connection
    if (base__is_current_client_request(sender_client_id) == FALSE)
    {
        clib__unlock(&g_clients_global_rwlock_guard);
        return;
    }

    // check sender is admin
    does_sender_have_permission_to_read_settings = base__is_client_valid_admin(sender_client_id) || permissions__is_allowed(&g_clients_array[sender_client_id], PERMISSION_CHANGE_ADMIN_PASSWORD) || permissions__is_allowed(&g_clients_array[sender_client_id], PERMISSION_MANAGE_ADMIN_PASSWORD_LOGIN);

    // send the settings
    if (does_sender_have_permission_to_read_settings == TRUE)
    {
        server_msg__server_settings__send_to_single_client(&g_clients_array[sender_client_id], (boole)cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(json_root, "message"), "memory_only")));
    }
    else
    {
        server_msg__administration__send_access_denied_to_single_client(&g_clients_array[sender_client_id], NULL_POINTER);
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client_msg__server_settings__process_load_request sender with sender_client_id", sender_client_id, "does not have permission to read server settings");
    }

    // unlock the clients
    clib__unlock(&g_clients_global_rwlock_guard);
}

/**
 * @brief checks each password action separately from general settings access
 *
 * @param uint64 sender_id -> client requesting the save
 * @param cJSON* message -> borrowed settings request
 *
 * @attention hold the clients lock and check again before publishing
 *
 * @return boole -> TRUE when every requested change is allowed
 */
static boole _client_msg_server_settings_internal__can_save(uint64 sender_id, cJSON *message)
{
    client_t *sender = NULL_POINTER;
    cJSON *password = NULL_POINTER;
    cJSON *login = NULL_POINTER;
    cJSON *field = NULL_POINTER;
    boole access_only = FALSE;

    // check the session
    if (!base__is_current_client_request(sender_id) || !base__is_client_valid(sender_id) || !cJSON_IsObject(message))
    {
        return FALSE;
    }
    sender = &g_clients_array[sender_id];
    access_only = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(message, "admin_access_only"));
    if (!sender->is_admin && !access_only)
    {
        return FALSE;
    }

    // limit delegated changes
    password = cJSON_GetObjectItemCaseSensitive(message, "new_admin_password");
    login = cJSON_GetObjectItemCaseSensitive(message, "is_admin_password_login_enabled");
    if (access_only)
    {
        if (password == NULL_POINTER && login == NULL_POINTER)
        {
            return FALSE;
        }
        cJSON_ArrayForEach(field, message)
        {
            if (!clib__is_string_equal(field->string, "type") && !clib__is_string_equal(field->string, "admin_access_only") && !clib__is_string_equal(field->string, "new_admin_password") && !clib__is_string_equal(field->string, "is_admin_password_login_enabled") && !clib__is_string_equal(field->string, "confirm_disable_admin_password_login"))
            {
                return FALSE;
            }
        }
    }

    // check login policy
    if (login != NULL_POINTER && (!cJSON_IsBool(login) || !permissions__is_allowed(sender, PERMISSION_MANAGE_ADMIN_PASSWORD_LOGIN)))
    {
        return FALSE;
    }

    // check password replacement
    if (password != NULL_POINTER && (!g_server_settings.is_admin_password_login_enabled || cJSON_IsFalse(login) || !permissions__is_allowed(sender, PERMISSION_CHANGE_ADMIN_PASSWORD) || !util__is_valid_new_admin_password(cJSON_GetStringValue(password))))
    {
        return FALSE;
    }
    return TRUE;
}

/**
 * @brief checks the default theme name for the browser page
 *
 * @param cJSON* value -> the field of the request, or NULL_POINTER when the request does not contain it
 *
 * @return boole -> TRUE for a missing field, an empty name (the page keeps its own default) and a name of up to 31 lowercase letters, digits and hyphens
 */
static boole _client_msg_server_settings_internal__is_theme_name_valid(cJSON *value)
{
    uint64 i = 0;

    // check the value
    if (value == NULL_POINTER)
    {
        return TRUE;
    }

    // must be text
    if (cJSON_IsString(value) == FALSE || value->valuestring == NULL_POINTER)
    {
        return FALSE;
    }

    // check each character
    for (i = 0; value->valuestring[i] != 0; i++)
    {
        if (i >= 31 || !((value->valuestring[i] >= 'a' && value->valuestring[i] <= 'z') || (value->valuestring[i] >= '0' && value->valuestring[i] <= '9') || value->valuestring[i] == '-'))
        {
            return FALSE;
        }
    }
    return TRUE;
}

/**
 * @brief validates the requested settings before applying any changes
 *
 * @param cJSON* json_root -> the parsed client request
 *
 * @return boole -> TRUE when every supplied setting has a supported type and value
 */
static boole _client_msg_server_settings_internal__is_save_server_settings_request_valid(cJSON *json_root)
{
    static const char *boolean_fields[] = {
        "is_client_http_enabled", "is_client_http_blank_when_disabled", "is_client_config_embedded", "is_start_page_connect_button_enabled", "is_start_page_import_identity_button_enabled", "include_music_bots", "is_server_uptime_published", "is_server_slots_published", "is_server_banner_published", "is_server_features_published", "is_display_country_flags_active", "is_voice_chat_active", "is_music_bot_audio_active", "is_video_streaming_active", "is_hide_clients_in_password_protected_channels_active", "is_typing_indicator_allowed", "is_client_rename_allowed", "is_link_preview_allowed", "is_sending_text_to_idle_clients_allowed", "is_private_messaging_allowed", "is_temp_channel_creation_allowed", "is_file_upload_allowed", "is_chat_picture_allowed", "is_same_ip_address_allowed", "is_admin_country_flag_hidden", "is_fast_reconnect_allowed", "is_identity_takeover_allowed", "is_admin_password_login_enabled", "confirm_disable_admin_password_login", "is_websocket_ping_active", "is_channel_key_reuse_enabled", "is_channel_key_reuse_on_join_allowed", "is_channel_key_reuse_on_leave_allowed", "is_connection_check_enforced", "is_music_bot_marquee_visible_to_everyone", "is_minimum_rsa_key_bits_announced", "is_country_blocking_active", "is_logging_client_joins_enabled", "is_logging_username_changes_enabled", "is_logging_group_changes_enabled", "is_logging_server_settings_updates_enabled", "is_logging_kicks_and_bans_enabled", "is_logging_client_disconnects_enabled", "is_logging_socket_opens_and_closes_enabled", "is_logging_failed_attempts_enabled", "is_blocking_direct_chat_pictures_active", "is_blocking_direct_chat_files_active", "is_blocking_channel_chat_pictures_active", "is_blocking_channel_chat_files_active",
    };
    cJSON *message = NULL_POINTER;
    cJSON *value = NULL_POINTER;
    cJSON *country = NULL_POINTER;
    int64 number = 0;
    uint64 index = 0;
    uint64 reserved_slots = 0;

    message = cJSON_GetObjectItemCaseSensitive(json_root, "message");
    char country_code[COUNTRY_ISO_CODE_LENGTH] = { 0 };

    // check message and encryption
    if (cJSON_IsObject(message) == FALSE || !settings__read_connection_encryption(message, NULL_POINTER))
    {
        return FALSE;
    }

    // check the boolean fields
    for (index = 0; index < sizeof(boolean_fields) / sizeof(boolean_fields[0]); index++)
    {
        value = cJSON_GetObjectItemCaseSensitive(message, boolean_fields[index]);
        if (value != NULL_POINTER && cJSON_IsBool(value) == FALSE)
        {
            return FALSE;
        }
    }

    // require explicit confirmation
    if (cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(message, "is_admin_password_login_enabled")) && !cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(message, "confirm_disable_admin_password_login")))
    {
        return FALSE;
    }

    // check both theme names
    if (_client_msg_server_settings_internal__is_theme_name_valid(cJSON_GetObjectItemCaseSensitive(message, "default_theme")) == FALSE || _client_msg_server_settings_internal__is_theme_name_valid(cJSON_GetObjectItemCaseSensitive(message, "default_mobile_theme")) == FALSE)
    {
        return FALSE;
    }

    // check the avatar size
    value = cJSON_GetObjectItemCaseSensitive(message, "avatar_max_size_kb");
    if (value != NULL_POINTER && util__json_read_int64(value, 1, 90, &number) == FALSE)
    {
        return FALSE;
    }

    // check the file size
    value = cJSON_GetObjectItemCaseSensitive(message, "file_upload_max_size_mb");
    if (value != NULL_POINTER && util__json_read_int64(value, 1, FILE_UPLOAD_MAX_SIZE_BYTES / (1024 * 1024), &number) == FALSE)
    {
        return FALSE;
    }

    // check the picture size
    value = cJSON_GetObjectItemCaseSensitive(message, "chat_picture_max_size_mb");
    if (value != NULL_POINTER && util__json_read_int64(value, 1, PICTURE_MAX_SIZE_BYTES / (1024 * 1024), &number) == FALSE)
    {
        return FALSE;
    }

    // check key reuse counts
    value = cJSON_GetObjectItemCaseSensitive(message, "channel_key_reuse_join_min_clients");
    if (value != NULL_POINTER && util__json_read_int64(value, 30, 1000000, &number) == FALSE)
    {
        return FALSE;
    }
    value = cJSON_GetObjectItemCaseSensitive(message, "channel_key_reuse_leave_min_clients");
    if (value != NULL_POINTER && util__json_read_int64(value, 30, 1000000, &number) == FALSE)
    {
        return FALSE;
    }

    // check the channel count
    value = cJSON_GetObjectItemCaseSensitive(message, "max_channel_count");
    if (value != NULL_POINTER && util__json_read_int64(value, 1, MAX_CHANNEL_COUNT, &number) == FALSE)
    {
        return FALSE;
    }

    // check the login limit
    value = cJSON_GetObjectItemCaseSensitive(message, "max_concurrent_logins");
    if (value != NULL_POINTER && util__json_read_int64(value, 1, 64, &number) == FALSE)
    {
        return FALSE;
    }

    // check the cooldown time
    value = cJSON_GetObjectItemCaseSensitive(message, "webrtc_datachannel_cooldown_seconds");
    if (value != NULL_POINTER && util__json_read_int64(value, 0, 86400, &number) == FALSE)
    {
        return FALSE;
    }

    // check the icon size
    value = cJSON_GetObjectItemCaseSensitive(message, "icon_max_size_bytes");
    if (value != NULL_POINTER && util__json_read_int64(value, 1000, 30000, &number) == FALSE)
    {
        return FALSE;
    }

    // check RSA key bits
    value = cJSON_GetObjectItemCaseSensitive(message, "minimum_rsa_key_bits");
    if (value != NULL_POINTER && util__json_read_int64(value, 2048, 8192, &number) == FALSE)
    {
        return FALSE;
    }

    // check the log size
    value = cJSON_GetObjectItemCaseSensitive(message, "admin_log_max_size_mb");
    if (value != NULL_POINTER && util__json_read_int64(value, 1, ADMIN_LOG_MAX_SIZE_BYTES / (1024 * 1024), &number) == FALSE)
    {
        return FALSE;
    }

    // check log retention days
    value = cJSON_GetObjectItemCaseSensitive(message, "admin_log_retention_days");
    if (value != NULL_POINTER && util__json_read_int64(value, 1, ADMIN_LOG_MAX_RETENTION_DAYS, &number) == FALSE)
    {
        return FALSE;
    }

    // check the reserved slots
    value = cJSON_GetObjectItemCaseSensitive(message, "reserved_slots");
    if (value != NULL_POINTER && (g_server_settings.max_client_count == 0 || util__json_read_uint64(value, g_server_settings.max_client_count - 1, &reserved_slots) == FALSE))
    {
        return FALSE;
    }

    // check the picture scope
    value = cJSON_GetObjectItemCaseSensitive(message, "chat_picture_scope");
    if (value != NULL_POINTER && !settings__is_picture_scope_valid(value))
    {
        return FALSE;
    }

    // check the audio connections
    value = cJSON_GetObjectItemCaseSensitive(message, "audio_connections");
    if (value != NULL_POINTER && (cJSON_IsString(value) == FALSE || value->valuestring == NULL_POINTER || strcmp(value->valuestring, "both") != 0 && strcmp(value->valuestring, "websocket") != 0 && strcmp(value->valuestring, "webrtc") != 0))
    {
        return FALSE;
    }

    // check the blocked countries
    value = cJSON_GetObjectItemCaseSensitive(message, "blocked_countries");
    if (value != NULL_POINTER)
    {
        if (cJSON_IsArray(value) == FALSE || cJSON_GetArraySize(value) > MAX_BLOCKED_COUNTRIES)
        {
            return FALSE;
        }
        cJSON_ArrayForEach(country, value)
        {
            if (util__normalize_country_code(country, country_code) == FALSE)
            {
                return FALSE;
            }
        }
    }
    return TRUE;
}

/**
 * @brief reads the changes into a private copy of the current settings
 *
 * @param cJSON* json_message_object -> Validated settings message
 * @param server_settings_t* candidate -> Proposed settings
 *
 * @return void
 */
static void _client_msg_server_settings_internal__read_fields(cJSON *json_message_object, server_settings_t *candidate)
{
    cJSON *http_value = NULL_POINTER;
    cJSON *json_field = NULL_POINTER;
    cJSON *json_country_entry = NULL_POINTER;

    // apply the HTTP flags
    http_value = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_client_http_enabled");
    if (http_value != NULL_POINTER)
    {
        candidate->is_client_http_enabled = cJSON_IsTrue(http_value);
    }
    http_value = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_client_http_blank_when_disabled");
    if (http_value != NULL_POINTER)
    {
        candidate->is_client_http_blank_when_disabled = cJSON_IsTrue(http_value);
    }
    http_value = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_client_config_embedded");
    if (http_value != NULL_POINTER)
    {
        candidate->is_client_config_embedded = cJSON_IsTrue(http_value);
    }

    // apply start page flags
    http_value = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_start_page_connect_button_enabled");
    if (http_value != NULL_POINTER)
    {
        candidate->is_start_page_connect_button_enabled = cJSON_IsTrue(http_value);
    }
    http_value = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_start_page_import_identity_button_enabled");
    if (http_value != NULL_POINTER)
    {
        candidate->is_start_page_import_identity_button_enabled = cJSON_IsTrue(http_value);
    }

    // use the page default when the theme name is empty
    http_value = cJSON_GetObjectItemCaseSensitive(json_message_object, "default_theme");
    if (http_value != NULL_POINTER)
    {
        clib__null_memory(candidate->default_theme, sizeof(candidate->default_theme));
        clib__string_copy(candidate->default_theme, sizeof(candidate->default_theme), http_value->valuestring);
    }
    http_value = cJSON_GetObjectItemCaseSensitive(json_message_object, "default_mobile_theme");
    if (http_value != NULL_POINTER)
    {
        clib__null_memory(candidate->default_mobile_theme, sizeof(candidate->default_mobile_theme));
        clib__string_copy(candidate->default_mobile_theme, sizeof(candidate->default_mobile_theme), http_value->valuestring);
    }

    // apply the channel count
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "max_channel_count");
    if (json_field != NULL_POINTER)
    {
        candidate->channel_count_limit = (uint64)json_field->valuedouble;
    }

    // apply the reserved slots
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "reserved_slots");
    if ((cJSON_IsNumber(json_field)) != FALSE && json_field->valuedouble >= 0 && json_field->valuedouble < candidate->max_client_count && json_field->valuedouble == (double)(uint64)json_field->valuedouble)
    {
        candidate->reserved_slots = (uint64)json_field->valuedouble;
    }

    // apply only the supplied boolean settings

    // apply the blocking settings
    settings__read_attachment_receive_policy(json_message_object, candidate);

    // apply the publish settings
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_server_uptime_published");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_server_uptime_published = cJSON_IsTrue(json_field);
    }
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_server_slots_published");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_server_slots_published = cJSON_IsTrue(json_field);
    }
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_server_banner_published");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_server_banner_published = cJSON_IsTrue(json_field);
    }
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_server_features_published");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_server_features_published = cJSON_IsTrue(json_field);
    }

    // apply country flag display
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_display_country_flags_active");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_display_country_flags_active = cJSON_IsTrue(json_field);
    }

    // apply voice chat setting
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_voice_chat_active");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_voice_chat_active = cJSON_IsTrue(json_field);
    }

    // the audio connections the admin allows (the select under the audio switch): both, websocket or webrtc
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "audio_connections");
    if (cJSON_IsString(json_field) && json_field->valuestring != NULL_POINTER)
    {
        if (clib__is_string_equal(json_field->valuestring, "both") == TRUE)
        {
            candidate->is_audio_over_websocket_allowed = TRUE;
            candidate->is_audio_over_webrtc_allowed = TRUE;
        }
        else if (clib__is_string_equal(json_field->valuestring, "websocket") == TRUE)
        {
            candidate->is_audio_over_websocket_allowed = TRUE;
            candidate->is_audio_over_webrtc_allowed = FALSE;
        }
        else if (clib__is_string_equal(json_field->valuestring, "webrtc") == TRUE)
        {
            candidate->is_audio_over_websocket_allowed = FALSE;
            candidate->is_audio_over_webrtc_allowed = TRUE;
        }
    }

    // apply music bot audio
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_music_bot_audio_active");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_music_bot_audio_active = cJSON_IsTrue(json_field);
    }

    // apply video streaming setting
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_video_streaming_active");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_video_streaming_active = cJSON_IsTrue(json_field);
    }

    // apply client hiding setting
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_hide_clients_in_password_protected_channels_active");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_hide_clients_in_password_protected_channels_active = cJSON_IsTrue(json_field);
    }

    // apply typing indicator setting
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_typing_indicator_allowed");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_typing_indicator_allowed = cJSON_IsTrue(json_field);
    }

    // apply the rename setting
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_client_rename_allowed");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_client_rename_allowed = cJSON_IsTrue(json_field);
    }

    // apply link preview setting
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_link_preview_allowed");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_link_preview_allowed = cJSON_IsTrue(json_field);
    }

    // apply idle text setting
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_sending_text_to_idle_clients_allowed");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_sending_text_to_idle_clients_allowed = cJSON_IsTrue(json_field);
    }

    // apply private message setting
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_private_messaging_allowed");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_private_messaging_allowed = cJSON_IsTrue(json_field);
    }

    // apply temp channel setting
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_temp_channel_creation_allowed");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_temp_channel_creation_allowed = cJSON_IsTrue(json_field);
    }

    // apply file upload setting
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_file_upload_allowed");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_file_upload_allowed = cJSON_IsTrue(json_field);
    }

    // apply the avatar size
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "avatar_max_size_kb");
    if ((cJSON_IsNumber(json_field)) != FALSE && json_field->valueint >= 1 && json_field->valueint <= 90)
    {
        candidate->avatar_max_size_bytes = (int64)json_field->valueint * 1024;
    }

    // check the size in whole megabytes
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "file_upload_max_size_mb");
    if (cJSON_IsNumber(json_field) && json_field->valueint > 0)
    {
        candidate->file_upload_max_size_bytes = (int64)json_field->valueint * 1024 * 1024;

        if (candidate->file_upload_max_size_bytes < FILE_UPLOAD_MIN_SIZE_BYTES)
        {
            candidate->file_upload_max_size_bytes = FILE_UPLOAD_MIN_SIZE_BYTES;
        }
        else if (candidate->file_upload_max_size_bytes > FILE_UPLOAD_MAX_SIZE_BYTES)
        {
            candidate->file_upload_max_size_bytes = FILE_UPLOAD_MAX_SIZE_BYTES;
        }
    }

    // apply chat picture setting
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_chat_picture_allowed");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_chat_picture_allowed = cJSON_IsTrue(json_field);
    }
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "chat_picture_scope");
    if (settings__is_picture_scope_valid(json_field))
    {
        clib__string_copy(candidate->chat_picture_scope, sizeof(candidate->chat_picture_scope), json_field->valuestring);
    }

    // sent in whole megabytes, same as the file limit
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "chat_picture_max_size_mb");
    if (cJSON_IsNumber(json_field) && json_field->valueint > 0)
    {
        candidate->chat_picture_max_size_bytes = (int64)json_field->valueint * 1024 * 1024;

        if (candidate->chat_picture_max_size_bytes < PICTURE_MIN_SIZE_BYTES)
        {
            candidate->chat_picture_max_size_bytes = PICTURE_MIN_SIZE_BYTES;
        }
        else if (candidate->chat_picture_max_size_bytes > PICTURE_MAX_SIZE_BYTES)
        {
            candidate->chat_picture_max_size_bytes = PICTURE_MAX_SIZE_BYTES;
        }
    }

    // apply same address setting
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_same_ip_address_allowed");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_same_ip_address_allowed = cJSON_IsTrue(json_field);
    }

    // apply admin flag setting
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_admin_country_flag_hidden");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_admin_country_flag_hidden = cJSON_IsTrue(json_field);
    }

    // apply fast reconnect setting
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_fast_reconnect_allowed");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_fast_reconnect_allowed = cJSON_IsTrue(json_field);
    }

    // read password login
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_admin_password_login_enabled");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_admin_password_login_enabled = cJSON_IsTrue(json_field);
    }

    // apply identity takeover setting
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_identity_takeover_allowed");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_identity_takeover_allowed = cJSON_IsTrue(json_field);
    }

    // apply websocket ping setting
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_websocket_ping_active");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_websocket_ping_active = cJSON_IsTrue(json_field);
    }

    // apply key reuse flags
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_channel_key_reuse_enabled");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_channel_key_reuse_enabled = cJSON_IsTrue(json_field);
    }
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_channel_key_reuse_on_join_allowed");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_channel_key_reuse_on_join_allowed = cJSON_IsTrue(json_field);
    }
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_channel_key_reuse_on_leave_allowed");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_channel_key_reuse_on_leave_allowed = cJSON_IsTrue(json_field);
    }

    // apply key reuse counts
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "channel_key_reuse_join_min_clients");
    if ((cJSON_IsNumber(json_field)) != FALSE && json_field->valuedouble >= 30 && json_field->valuedouble <= 1000000)
    {
        candidate->channel_key_reuse_join_min_clients = (int64)json_field->valuedouble;
    }
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "channel_key_reuse_leave_min_clients");
    if ((cJSON_IsNumber(json_field)) != FALSE && json_field->valuedouble >= 30 && json_field->valuedouble <= 1000000)
    {
        candidate->channel_key_reuse_leave_min_clients = (int64)json_field->valuedouble;
    }

    // apply connection check setting
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_connection_check_enforced");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_connection_check_enforced = cJSON_IsTrue(json_field);
    }

    // apply the login limit
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "max_concurrent_logins");
    if (cJSON_IsNumber(json_field))
    {
        candidate->max_concurrent_logins = json_field->valueint;
        if (candidate->max_concurrent_logins < 1)
        {
            candidate->max_concurrent_logins = 1;
        }
        if (candidate->max_concurrent_logins > 64)
        {
            candidate->max_concurrent_logins = 64;
        }
    }

    // apply the cooldown time
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "webrtc_datachannel_cooldown_seconds");
    if (cJSON_IsNumber(json_field))
    {
        candidate->webrtc_datachannel_cooldown_seconds = (int64)json_field->valuedouble;
        if (candidate->webrtc_datachannel_cooldown_seconds < 0)
        {
            candidate->webrtc_datachannel_cooldown_seconds = 0;
        }
        if (candidate->webrtc_datachannel_cooldown_seconds > 86400)
        {
            candidate->webrtc_datachannel_cooldown_seconds = 86400;
        }
    }

    // apply the icon size
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "icon_max_size_bytes");
    if (cJSON_IsNumber(json_field))
    {
        candidate->icon_max_size_bytes = (int64)json_field->valuedouble;
        if (candidate->icon_max_size_bytes < 1000)
        {
            candidate->icon_max_size_bytes = 1000;
        }
        if (candidate->icon_max_size_bytes > 30000)
        {
            candidate->icon_max_size_bytes = 30000;
        }
    }

    // apply bot marquee setting
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_music_bot_marquee_visible_to_everyone");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_music_bot_marquee_visible_to_everyone = cJSON_IsTrue(json_field);
    }

    // apply RSA key bits
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "minimum_rsa_key_bits");
    if (cJSON_IsNumber(json_field))
    {
        candidate->minimum_rsa_key_bits = (int64)json_field->valuedouble;
        if (candidate->minimum_rsa_key_bits < 2048)
        {
            candidate->minimum_rsa_key_bits = 2048;
        }
        if (candidate->minimum_rsa_key_bits > 8192)
        {
            candidate->minimum_rsa_key_bits = 8192;
        }
    }

    // apply key bits announcement
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_minimum_rsa_key_bits_announced");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_minimum_rsa_key_bits_announced = cJSON_IsTrue(json_field);
    }

    // apply country blocking setting
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_country_blocking_active");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_country_blocking_active = cJSON_IsTrue(json_field);
    }

    // validate each country code before replacing the list
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "blocked_countries");
    if (cJSON_IsArray(json_field))
    {
        candidate->blocked_countries_count = 0;

        // copy each country code
        cJSON_ArrayForEach(json_country_entry, json_field)
        {
            if (candidate->blocked_countries_count >= MAX_BLOCKED_COUNTRIES)
            {
                break;
            }

            if (util__normalize_country_code(json_country_entry, &candidate->blocked_countries[candidate->blocked_countries_count][0]) == TRUE)
            {
                candidate->blocked_countries_count++;
            }
        }
    }

    // apply join logging
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_logging_client_joins_enabled");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_logging_client_joins_enabled = cJSON_IsTrue(json_field);
    }

    // apply rename logging
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_logging_username_changes_enabled");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_logging_username_changes_enabled = cJSON_IsTrue(json_field);
    }

    // apply group logging
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_logging_group_changes_enabled");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_logging_group_changes_enabled = cJSON_IsTrue(json_field);
    }

    // apply settings logging
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_logging_server_settings_updates_enabled");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_logging_server_settings_updates_enabled = cJSON_IsTrue(json_field);
    }

    // apply kick, ban logging
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_logging_kicks_and_bans_enabled");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_logging_kicks_and_bans_enabled = cJSON_IsTrue(json_field);
    }

    // apply disconnect logging
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_logging_client_disconnects_enabled");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_logging_client_disconnects_enabled = cJSON_IsTrue(json_field);
    }

    // apply socket logging
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_logging_socket_opens_and_closes_enabled");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_logging_socket_opens_and_closes_enabled = cJSON_IsTrue(json_field);
    }

    // apply failed attempt logging
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_logging_failed_attempts_enabled");
    if (cJSON_IsBool(json_field))
    {
        candidate->is_logging_failed_attempts_enabled = cJSON_IsTrue(json_field);
    }

    // sent in whole megabytes
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "admin_log_max_size_mb");
    if (cJSON_IsNumber(json_field) && json_field->valueint > 0)
    {
        candidate->admin_log_max_size_bytes = (int64)json_field->valueint * 1024 * 1024;

        if (candidate->admin_log_max_size_bytes < ADMIN_LOG_MIN_SIZE_BYTES)
        {
            candidate->admin_log_max_size_bytes = ADMIN_LOG_MIN_SIZE_BYTES;
        }
        else if (candidate->admin_log_max_size_bytes > ADMIN_LOG_MAX_SIZE_BYTES)
        {
            candidate->admin_log_max_size_bytes = ADMIN_LOG_MAX_SIZE_BYTES;
        }
    }

    // apply log retention days
    json_field = cJSON_GetObjectItemCaseSensitive(json_message_object, "admin_log_retention_days");
    if (cJSON_IsNumber(json_field) && json_field->valueint > 0)
    {
        candidate->admin_log_retention_days = json_field->valueint;

        if (candidate->admin_log_retention_days > ADMIN_LOG_MAX_RETENTION_DAYS)
        {
            candidate->admin_log_retention_days = ADMIN_LOG_MAX_RETENTION_DAYS;
        }
    }
}

/**
 * @brief publishes only editor fields so live counts and pointers stay current
 *
 * @param server_settings_t* candidate -> Published settings
 *
 * @attention hold the clients and channels write locks
 *
 * @return void
 */
static void _client_msg_server_settings_internal__apply_fields(server_settings_t *candidate)
{
    g_server_settings.is_client_http_enabled = candidate->is_client_http_enabled;
    g_server_settings.is_client_http_blank_when_disabled = candidate->is_client_http_blank_when_disabled;
    g_server_settings.is_client_config_embedded = candidate->is_client_config_embedded;
    g_server_settings.is_start_page_connect_button_enabled = candidate->is_start_page_connect_button_enabled;
    g_server_settings.is_start_page_import_identity_button_enabled = candidate->is_start_page_import_identity_button_enabled;
    clib__memcpy(g_server_settings.default_theme, candidate->default_theme, sizeof(candidate->default_theme));
    clib__memcpy(g_server_settings.default_mobile_theme, candidate->default_mobile_theme, sizeof(candidate->default_mobile_theme));
    g_server_settings.channel_count_limit = candidate->channel_count_limit;
    g_server_settings.reserved_slots = candidate->reserved_slots;
    g_server_settings.is_server_uptime_published = candidate->is_server_uptime_published;
    g_server_settings.is_server_slots_published = candidate->is_server_slots_published;
    g_server_settings.is_server_banner_published = candidate->is_server_banner_published;
    g_server_settings.is_server_features_published = candidate->is_server_features_published;
    g_server_settings.is_display_country_flags_active = candidate->is_display_country_flags_active;
    g_server_settings.is_voice_chat_active = candidate->is_voice_chat_active;
    g_server_settings.is_audio_over_websocket_allowed = candidate->is_audio_over_websocket_allowed;
    g_server_settings.is_audio_over_webrtc_allowed = candidate->is_audio_over_webrtc_allowed;
    g_server_settings.is_music_bot_audio_active = candidate->is_music_bot_audio_active;
    g_server_settings.is_video_streaming_active = candidate->is_video_streaming_active;
    g_server_settings.is_hide_clients_in_password_protected_channels_active = candidate->is_hide_clients_in_password_protected_channels_active;
    g_server_settings.is_typing_indicator_allowed = candidate->is_typing_indicator_allowed;
    g_server_settings.is_client_rename_allowed = candidate->is_client_rename_allowed;
    g_server_settings.is_link_preview_allowed = candidate->is_link_preview_allowed;
    g_server_settings.is_sending_text_to_idle_clients_allowed = candidate->is_sending_text_to_idle_clients_allowed;
    g_server_settings.is_private_messaging_allowed = candidate->is_private_messaging_allowed;
    g_server_settings.is_temp_channel_creation_allowed = candidate->is_temp_channel_creation_allowed;
    g_server_settings.is_file_upload_allowed = candidate->is_file_upload_allowed;
    g_server_settings.avatar_max_size_bytes = candidate->avatar_max_size_bytes;
    g_server_settings.file_upload_max_size_bytes = candidate->file_upload_max_size_bytes;
    g_server_settings.is_chat_picture_allowed = candidate->is_chat_picture_allowed;
    clib__string_copy(g_server_settings.chat_picture_scope, sizeof(g_server_settings.chat_picture_scope), candidate->chat_picture_scope);
    g_server_settings.chat_picture_max_size_bytes = candidate->chat_picture_max_size_bytes;
    g_server_settings.is_same_ip_address_allowed = candidate->is_same_ip_address_allowed;
    g_server_settings.is_admin_country_flag_hidden = candidate->is_admin_country_flag_hidden;
    g_server_settings.is_fast_reconnect_allowed = candidate->is_fast_reconnect_allowed;
    g_server_settings.is_admin_password_login_enabled = candidate->is_admin_password_login_enabled;
    g_server_settings.is_identity_takeover_allowed = candidate->is_identity_takeover_allowed;
    g_server_settings.is_websocket_ping_active = candidate->is_websocket_ping_active;
    g_server_settings.is_channel_key_reuse_enabled = candidate->is_channel_key_reuse_enabled;
    g_server_settings.is_channel_key_reuse_on_join_allowed = candidate->is_channel_key_reuse_on_join_allowed;
    g_server_settings.is_channel_key_reuse_on_leave_allowed = candidate->is_channel_key_reuse_on_leave_allowed;
    g_server_settings.channel_key_reuse_join_min_clients = candidate->channel_key_reuse_join_min_clients;
    g_server_settings.channel_key_reuse_leave_min_clients = candidate->channel_key_reuse_leave_min_clients;
    g_server_settings.is_connection_check_enforced = candidate->is_connection_check_enforced;
    g_server_settings.max_concurrent_logins = candidate->max_concurrent_logins;
    g_server_settings.webrtc_datachannel_cooldown_seconds = candidate->webrtc_datachannel_cooldown_seconds;
    g_server_settings.icon_max_size_bytes = candidate->icon_max_size_bytes;
    g_server_settings.is_music_bot_marquee_visible_to_everyone = candidate->is_music_bot_marquee_visible_to_everyone;
    g_server_settings.minimum_rsa_key_bits = candidate->minimum_rsa_key_bits;
    g_server_settings.is_minimum_rsa_key_bits_announced = candidate->is_minimum_rsa_key_bits_announced;
    g_server_settings.is_country_blocking_active = candidate->is_country_blocking_active;
    g_server_settings.blocked_countries_count = candidate->blocked_countries_count;
    clib__memcpy(g_server_settings.blocked_countries, candidate->blocked_countries, sizeof(candidate->blocked_countries));
    g_server_settings.is_logging_client_joins_enabled = candidate->is_logging_client_joins_enabled;
    g_server_settings.is_logging_username_changes_enabled = candidate->is_logging_username_changes_enabled;
    g_server_settings.is_logging_group_changes_enabled = candidate->is_logging_group_changes_enabled;
    g_server_settings.is_logging_server_settings_updates_enabled = candidate->is_logging_server_settings_updates_enabled;
    g_server_settings.is_logging_kicks_and_bans_enabled = candidate->is_logging_kicks_and_bans_enabled;
    g_server_settings.is_logging_client_disconnects_enabled = candidate->is_logging_client_disconnects_enabled;
    g_server_settings.is_logging_socket_opens_and_closes_enabled = candidate->is_logging_socket_opens_and_closes_enabled;
    g_server_settings.is_logging_failed_attempts_enabled = candidate->is_logging_failed_attempts_enabled;
    g_server_settings.admin_log_max_size_bytes = candidate->admin_log_max_size_bytes;
    g_server_settings.admin_log_retention_days = candidate->admin_log_retention_days;
    g_server_settings.is_blocking_channel_chat_files_active = candidate->is_blocking_channel_chat_files_active;
    g_server_settings.is_blocking_channel_chat_pictures_active = candidate->is_blocking_channel_chat_pictures_active;
    g_server_settings.is_blocking_direct_chat_files_active = candidate->is_blocking_direct_chat_files_active;
    g_server_settings.is_blocking_direct_chat_pictures_active = candidate->is_blocking_direct_chat_pictures_active;
    g_server_settings.dh_exchange_count = candidate->dh_exchange_count;
    g_server_settings.session_encryption_layer_count = candidate->session_encryption_layer_count;
    g_server_settings.session_cipher = candidate->session_cipher;
    g_server_settings.is_random_cipher_layer_enabled = candidate->is_random_cipher_layer_enabled;
    g_server_settings.keys_count = candidate->keys_count;
    clib__memcpy(g_server_settings.keys, candidate->keys, sizeof(candidate->keys));
    clib__memcpy(g_server_settings.plaintext_keys, candidate->plaintext_keys, sizeof(candidate->plaintext_keys));
    clib__memcpy(g_server_settings.music_bot_snapshot, candidate->music_bot_snapshot, sizeof(candidate->music_bot_snapshot));
    clib__memcpy(g_server_settings.music_bot_snapshot_previous, candidate->music_bot_snapshot_previous, sizeof(candidate->music_bot_snapshot_previous));
}

/**
 * @brief captures one consistent copy of the data being saved
 *
 * @param settings_save_t* save -> Previous settings document
 * @param musicbot_snapshot_t* music -> owned playlist copy
 * @param server_settings_t* candidate -> Proposed settings
 * @param boole include_music -> whether to replace the saved playlist
 *
 * @attention hold the clients read lock
 *
 * @return boole -> TRUE when both copies are complete
 */
static boole _client_msg_server_settings_internal__capture(settings_save_t *save, musicbot_snapshot_t *music, server_settings_t *candidate, boole include_music)
{
    boole captured = FALSE;

    if (include_music)
    {
        if (!musicbot_store__capture(music))
        {
            return FALSE;
        }
        clib__string_copy(candidate->music_bot_snapshot_previous, sizeof(candidate->music_bot_snapshot_previous), candidate->music_bot_snapshot);
        clib__string_copy(candidate->music_bot_snapshot, sizeof(candidate->music_bot_snapshot), music->filename);
    }

    // snapshot in lock order
    clib__read_lock(&g_channels_global_rwlock_guard);
    clib__read_lock(&g_icons_global_rwlock_guard);
    clib__read_lock(&g_groups_global_rwlock_guard);
    clib__read_lock(&g_bans_global_rwlock_guard);
    identity_store__snapshot_connected_clients_into_identity_store();
    captured = settings__capture_save(save, candidate);
    clib__unlock(&g_bans_global_rwlock_guard);
    clib__unlock(&g_groups_global_rwlock_guard);
    clib__unlock(&g_icons_global_rwlock_guard);
    clib__unlock(&g_channels_global_rwlock_guard);
    return captured;
}

/**
 * @brief checks that an information request still belongs to this authenticated connection
 *
 * @param uint64 sender_client_id -> client slot that sent the request
 * @param ws_cli_conn_t* socket -> socket that delivered the request
 *
 * @attention the caller holds the clients lock
 *
 * @return boole -> TRUE for the same authenticated human client
 */
static boole _client_msg_server_settings_internal__is_server_info_requester(uint64 sender_client_id, ws_cli_conn_t *socket)
{
    return ((base__is_current_client_request(sender_client_id) == TRUE) && (sender_client_id < (uint64)g_server_settings.max_client_count)) && (g_clients_array[sender_client_id].is_existing == TRUE && g_clients_array[sender_client_id].is_authenticated == TRUE && g_clients_array[sender_client_id].is_music_bot == FALSE && g_clients_array[sender_client_id].p_ws_connection == socket);
}
