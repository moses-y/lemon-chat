// this file checks requests to create, edit, join or leave channels and to choose a new channel maintainer

#include "../../clib/clib_vector.h"
#include "client_msg.h"
#include "../../core/permissions.h"
#include "../../core/channel.h"
#include "../../core/attachments.h"
#include "../../core/channel_groups.h"
#include "../server/server_msg.h"
#include "../../core/audio_channel.h"
#include "../../video_websocket.h"
#include "../../core/video_channel.h"
#include "../../base.h"
#include "../../util.h"
#include "../../memory_manager.h"
#include "../../clib/clib.h"
#include "../../../third-party/rxi-log/log.h"
#include "../../../third-party/eteran-cvector/cvector.h"

// static function declarations
static boole _client_msg_channel_internal__is_channel_id_valid(cJSON *value);
static boole _client_msg_channel_internal__read_optional_options(cJSON *message, channel_t *channel);
static boole _client_msg_channel_internal__can_edit(client_t *sender, channel_t *channel, cJSON *message);
static boole _client_msg_channel_internal__is_json_create_channel_request_valid(cJSON *json_root, uint64 client_id);
static boole _client_msg_channel_internal__is_json_edit_channel_request_valid(cJSON *json_root, uint64 client_id);
static boole _client_msg_channel_internal__is_json_join_channel_request_format_valid(cJSON *json_root, uint64 client_id);
static boole _client_msg_channel_internal__is_json_delete_request_format_valid(cJSON *json_root, uint64 client_id);
static boole _client_msg_channel_internal__is_go_to_idle_mode_request_valid(cJSON *json_root);
static boole _client_msg_channel_internal__is_process_come_back_from_idle_mode_request_valid(cJSON *json_root);

/**
 * @brief checks channel permissions and broadcasts the selected icon or clears it
 *
 * @param cJSON* json_root -> the parsed client request
 * @param uint64 sender_client_id -> id of the client that sent the request
 *
 * @return void
 */
void client_msg__channel__process_set_icon(cJSON *json_root, uint64 sender_client_id)
{
    client_t *sender_client = NULL_POINTER;
    cJSON *json_message_object = NULL_POINTER;
    cJSON *json_channel_id = NULL_POINTER;
    cJSON *json_icon_id = NULL_POINTER;
    uint64 channel_id = 0;
    uint64 icon_id = 0;
    boole wants_icon = FALSE;

    // read channel, icon ids
    json_message_object = cJSON_GetObjectItemCaseSensitive(json_root, "message");
    json_channel_id = cJSON_GetObjectItemCaseSensitive(json_message_object, "channel_id");
    json_icon_id = cJSON_GetObjectItemCaseSensitive(json_message_object, "icon_id");

    // check the channel id
    if (g_server_settings.max_channel_count == 0 || util__json_read_uint64(json_channel_id, g_server_settings.max_channel_count - 1, &channel_id) == FALSE)
    {
        return;
    }

    // clear the icon only when the field is omitted
    wants_icon = (boole)(json_icon_id != NULL_POINTER);
    if (wants_icon == TRUE && util__json_read_uint64(json_icon_id, MAX_ICONS - 1, &icon_id) == FALSE)
    {
        return;
    }

    // lock clients first, then channels and icons
    clib__write_lock(&g_clients_global_rwlock_guard);
    if (base__is_current_client_request(sender_client_id) == FALSE)
    {
        clib__unlock(&g_clients_global_rwlock_guard);
        return;
    }

    // refuse without permission system
    if (g_server_settings.is_permission_system_enabled == FALSE)
    {
        server_msg__administration__send_access_denied_to_single_client(&g_clients_array[sender_client_id], "Server groups and icons are disabled.");
        clib__unlock(&g_clients_global_rwlock_guard);
        return;
    }

    // lock channels and icons
    clib__write_lock(&g_channels_global_rwlock_guard);
    clib__read_lock(&g_icons_global_rwlock_guard);

    // find the sender
    sender_client = &g_clients_array[sender_client_id];

    // check the id again
    if (channel_id >= g_server_settings.max_channel_count)
    {
        goto label_client_msg__process_set_channel_icon_end;
    }

    // check the edit permission
    if (channel_groups__is_allowed(sender_client, &g_channel_array[channel_id], PERMISSION_EDIT_CHANNEL_OPTIONS) == FALSE)
    {
        server_msg__administration__send_permission_denied_to_single_client(sender_client, permissions__name(PERMISSION_EDIT_CHANNEL_OPTIONS));
        goto label_client_msg__process_set_channel_icon_end;
    }

    // channel must exist
    if (g_channel_array[channel_id].is_existing == FALSE)
    {
        goto label_client_msg__process_set_channel_icon_end;
    }

    // set or clear icon
    if (wants_icon == TRUE)
    {
        // the assigned icon must exist (an icon id equals its index)
        if (icon_id >= MAX_ICONS || g_icons_array[icon_id].is_existing == FALSE)
        {
            goto label_client_msg__process_set_channel_icon_end;
        }

        g_channel_array[channel_id].has_channel_icon = TRUE;
        g_channel_array[channel_id].icon_id = icon_id;
    }
    else
    {
        // clear the omitted icon
        g_channel_array[channel_id].has_channel_icon = FALSE;
        g_channel_array[channel_id].icon_id = 0;
    }

    // send the icon change
    DBG_CLIENT_MESSAGE log_info("Channel icon changed");
    server_msg__channel__send_icon_changed_event_to_all_clients(channel_id, g_channel_array[channel_id].has_channel_icon, g_channel_array[channel_id].icon_id);

label_client_msg__process_set_channel_icon_end:
    // unlock all three locks
    clib__unlock(&g_icons_global_rwlock_guard);
    clib__unlock(&g_channels_global_rwlock_guard);
    clib__unlock(&g_clients_global_rwlock_guard);
}

/**
 * @brief creates a channel after checking the parent and the sender's permissions
 *
 * @param cJSON* json_root -> the parsed client request
 * @param uint64 sender_client_id -> id of the client that sent the request
 *
 * @attention this function takes the clients and channels locks
 *
 * @return void
 */
void client_msg__channel__process_create_request(cJSON *json_root, uint64 sender_client_id)
{
    boole is_channel_create_allowed = FALSE;
    boole is_parent_channel_id_existing = FALSE;
    boole creating_temp_channel = FALSE;
    boole parent_is_temp_channel = FALSE;
    boole is_create_power_sufficient = TRUE;
    cJSON *json_parent_channel_id = NULL_POINTER;
    cJSON *json_channel_description = NULL_POINTER;
    cJSON *json_channel_password = NULL_POINTER;
    cJSON *json_channel_name = NULL_POINTER;
    cJSON *json_is_audio_enabled = NULL_POINTER;
    cJSON *json_is_video_stream_enabled = NULL_POINTER;
    boole is_password_used = FALSE;
    boole is_channel_created_successfully = FALSE;
    cJSON *json_message_object = NULL_POINTER;
    uint64 i = 0;
    uint64 created_channel_index = 0;
    uint64 existing_channel_count = 0;
    uint64 channel_creator_client_id = 0;
    char creator_identity[IDENTITY_HASH_MAX_LENGTH] = { 0 };
    channel_t *channel = NULL_POINTER;

    // check the request rate before validating the channel
    if (base__is_request_allowed_based_on_spam_protection(sender_client_id) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "client_msg__channel__process_create_request base__is_request_allowed_based_on_spam_protection == FALSE \n");
        return;
    }

    // check the create request
    if (_client_msg_channel_internal__is_json_create_channel_request_valid(json_root, sender_client_id) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "client_msg__channel__process_create_request client_msg__is_json_create_channel_request_valid == FALSE \n");
        return;
    }

    // keep the clients lock until creation finishes so group changes cannot alter this decision
    is_channel_create_allowed = FALSE;
    clib__write_lock(&g_clients_global_rwlock_guard);
    if (base__is_current_client_request(sender_client_id) == FALSE)
    {
        clib__unlock(&g_clients_global_rwlock_guard);
        return;
    }

    // check the create permission
    if (g_clients_array[sender_client_id].is_authenticated == TRUE && g_clients_array[sender_client_id].is_existing == TRUE)
    {
        if (permissions__is_allowed(&g_clients_array[sender_client_id], PERMISSION_CREATE_CHANNEL) == TRUE)
        {
            is_channel_create_allowed = TRUE;
        }
        else if ((g_server_settings.is_permission_system_enabled == TRUE || g_server_settings.is_temp_channel_creation_allowed == TRUE) && g_clients_array[sender_client_id].is_temp_admin_channel == FALSE && permissions__is_allowed(&g_clients_array[sender_client_id], PERMISSION_CREATE_TEMP_CHANNEL) == TRUE)
        {
            is_channel_create_allowed = TRUE;
            creating_temp_channel = TRUE;
        }
    }

    // create the channel
    if (is_channel_create_allowed == TRUE)
    {
        // what is done here:
        // check the parent and create its child under the same lock
        clib__write_lock(&g_channels_global_rwlock_guard);

        // count occupied channels because deleted IDs can be reused
        for (i = 0; i < g_server_settings.max_channel_count; i++)
        {
            if (g_channel_array[i].is_existing == TRUE)
            {
                existing_channel_count++;
            }
        }

        // check the channel limit
        if (existing_channel_count >= g_server_settings.channel_count_limit)
        {
            clib__unlock(&g_channels_global_rwlock_guard);
            server_msg__administration__send_access_denied_to_single_client(&g_clients_array[sender_client_id], "The server's maximum channel count has been reached.");
            clib__unlock(&g_clients_global_rwlock_guard);
            return;
        }

        // read the channel fields
        json_message_object = cJSON_GetObjectItemCaseSensitive(json_root, "message");
        json_parent_channel_id = cJSON_GetObjectItemCaseSensitive(json_message_object, "parent_channel_id");
        json_channel_password = cJSON_GetObjectItemCaseSensitive(json_message_object, "channel_password");
        json_channel_description = cJSON_GetObjectItemCaseSensitive(json_message_object, "channel_description");
        json_channel_name = cJSON_GetObjectItemCaseSensitive(json_message_object, "channel_name");
        json_is_audio_enabled = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_audio_enabled");

        // find the parent channel
        for (i = 0; i < g_server_settings.max_channel_count; i++)
        {
            if (g_channel_array[i].is_existing == FALSE)
            {
                continue;
            }

            if (g_channel_array[i].channel_id == (int64)json_parent_channel_id->valuedouble)
            {
                is_parent_channel_id_existing = TRUE;
                parent_is_temp_channel = g_channel_array[i].is_temp_channel;
                is_create_power_sufficient = permissions__can_create_channel_in(&g_clients_array[sender_client_id], &g_channel_array[i]);
                break;
            }
        }

        // check the parent channel
        if (is_parent_channel_id_existing == TRUE && parent_is_temp_channel == TRUE)
        {
            // no channel (not even an admin's) may be created under a temp channel
            DBG_CLIENT_MESSAGE log_info("%s", "client_msg__channel__process_create_request parent is a temp channel, refusing to create a child under it \n");
        }
        else if (is_parent_channel_id_existing == TRUE && is_create_power_sufficient == FALSE)
        {
            // the parent channel requires more channel create power than this client has
            server_msg__administration__send_permission_denied_to_single_client(&g_clients_array[sender_client_id], permissions__power_name(PERMISSION_CHANNEL_CREATE_POWER));
        }
        else if (is_parent_channel_id_existing == TRUE)
        {
            DBG_CLIENT_MESSAGE log_info("%s", "client_msg__channel__process_create_request is_parent_channel_id_existing == TRUE \n");

            // find an unused slot
            for (i = 0; i < g_server_settings.max_channel_count; i++)
            {
                channel = &g_channel_array[i];

                if (channel->is_existing == FALSE)
                {
                    // create the channel and mark it for the later broadcast
                    channel->is_existing = TRUE;
                    // a channel's id is its index in the channel array
                    channel->channel_id = i;
                    channel->parent_channel_id = (int64)json_parent_channel_id->valuedouble;
                    channel->is_root_channel = FALSE;
                    clib__string_copy(channel->name, sizeof(channel->name), json_channel_name->valuestring);
                    clib__null_memory(channel->password, CHANNEL_PASSWORD_MAX_LENGTH);

                    // store the password hash
                    if (clib__utf8_string_length(json_channel_password->valuestring) > 0)
                    {
                        util__hash_password_to_base64(json_channel_password->valuestring, channel->password, CHANNEL_PASSWORD_MAX_LENGTH);
                    }

                    // copy the description
                    clib__string_copy(channel->description, sizeof(channel->description), json_channel_description->valuestring);

                    // clear the maintainer
                    channel->maintainer_id = -1;
                    channel->is_channel_maintainer_present = FALSE;
                    channel->maintainer_generation++;

                    // set password, audio flags
                    is_password_used = (boole)(clib__utf8_string_length(json_channel_password->valuestring) > 0);
                    channel->is_using_password = is_password_used;
                    channel->is_audio_enabled = (boole)cJSON_IsTrue(json_is_audio_enabled);

                    // read the required powers
                    channel__clear_required_powers(channel);
                    channel__read_required_powers(json_message_object, channel);

                    // optional in the message (older clients never send it): a new channel streams unless told otherwise
                    json_is_video_stream_enabled = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_video_stream_enabled");
                    channel->is_video_stream_enabled = (boole)(cJSON_IsBool(json_is_video_stream_enabled) ? cJSON_IsTrue(json_is_video_stream_enabled) : TRUE);
                    channel->is_video_stream_active = FALSE;
                    channel->video_streamer_client_id = 0;
                    channel->is_temp_channel = creating_temp_channel;
                    channel->is_client_limit_active = FALSE;
                    channel->max_client_count = 0;
                    _client_msg_channel_internal__read_optional_options(json_message_object, channel);

                    // store index and creator
                    DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client_msg__channel__process_create_request is_parent_channel_id_existing ", i, "\n");
                    is_channel_created_successfully = TRUE;
                    created_channel_index = i;
                    channel_creator_client_id = sender_client_id;

                    // add creator as admin
                    if (g_server_settings.is_permission_system_enabled)
                    {
                        util__hash_password_to_base64(g_clients_array[sender_client_id].public_key, creator_identity, sizeof(creator_identity));
                        channel_groups__set(channel, creator_identity, CHANNEL_GROUP_ADMIN);
                    }

                    break;
                }
            }
        }
        else
        {
            DBG_CLIENT_MESSAGE log_info("%s", "client_msg__channel__process_create_request is_parent_channel_id_existing == FALSE \n");
        }

        // unlock the channels
        clib__unlock(&g_channels_global_rwlock_guard);

        // okay, channel created successfully, acquire read lock for channels and clients
        if (is_channel_created_successfully == TRUE)
        {
            // announce the channel before moving its creator
            clib__read_lock(&g_channels_global_rwlock_guard);

            server_msg__channel__send_create_message_to_all_clients(&g_channel_array[created_channel_index], &g_clients_array[channel_creator_client_id]);

            clib__unlock(&g_channels_global_rwlock_guard);

            // record the temporary channel owner and move them into it
            // their departure will delete the channel
            if (creating_temp_channel == TRUE)
            {
                clib__write_lock(&g_channels_global_rwlock_guard);

                g_clients_array[channel_creator_client_id].is_temp_admin_channel = TRUE;
                g_clients_array[channel_creator_client_id].temp_channel_id = created_channel_index;
                channel__move_client_into_channel(channel_creator_client_id, created_channel_index, NULL_POINTER);

                clib__unlock(&g_channels_global_rwlock_guard);
                server_msg__administration__send_permission_update_to_single_client(&g_clients_array[channel_creator_client_id]);
            }
        }
    }
    else
    {
        // send permission denied
        if (g_clients_array[sender_client_id].is_authenticated == TRUE && g_clients_array[sender_client_id].is_existing == TRUE)
        {
            server_msg__administration__send_permission_denied_to_single_client(&g_clients_array[sender_client_id], permissions__name(PERMISSION_CREATE_CHANNEL));
        }
    }

    // unlock the clients
    clib__unlock(&g_clients_global_rwlock_guard);
}

/**
 * @brief checks the requested changes and updates a channel
 *
 * @param cJSON* json_root -> the parsed client request
 * @param uint64 sender_client_id -> id of the client that sent the request
 *
 * @attention this function takes the clients and channels locks
 *
 * @return void
 */
void client_msg__channel__process_edit_request(cJSON *json_root, uint64 sender_client_id)
{
    boole is_channel_edit_allowed = FALSE;
    cJSON *json_channel_id = NULL_POINTER;
    cJSON *json_channel_description = NULL_POINTER;
    cJSON *json_channel_password = NULL_POINTER;
    cJSON *json_channel_name = NULL_POINTER;
    boole is_password_used = FALSE;
    boole is_channel_edited_successfully = FALSE;
    cJSON *json_message_object = NULL_POINTER;
    cJSON *json_is_audio_enabled = NULL_POINTER;
    cJSON *json_is_video_stream_enabled = NULL_POINTER;
    boole should_stop_video_stream = FALSE;
    uint64 channel_index_to_edit = 0;
    channel_t *channel = NULL_POINTER;
    cJSON *json_type = NULL_POINTER;
    cstring type_error = NULL_POINTER;
    boole type_changed = FALSE;
    uint64 member_id = 0;
    channel_t channel_before_edit;

    // check the spam protection
    if (base__is_request_allowed_based_on_spam_protection(sender_client_id) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "client_msg__channel__process_edit_request base__is_request_allowed_based_on_spam_protection == FALSE \n");
        return;
    }

    // check the edit request
    if (_client_msg_channel_internal__is_json_edit_channel_request_valid(json_root, sender_client_id) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "client_msg__channel__process_edit_request client_msg__is_json_edit_channel_request_valid == FALSE \n");
        return;
    }

    // read the channel id
    json_message_object = cJSON_GetObjectItemCaseSensitive(json_root, "message");
    json_channel_id = cJSON_GetObjectItemCaseSensitive(json_message_object, "channel_id");

    // lock the clients
    clib__write_lock(&g_clients_global_rwlock_guard);
    if (base__is_current_client_request(sender_client_id) == FALSE)
    {
        clib__unlock(&g_clients_global_rwlock_guard);
        return;
    }

    // lock the channels
    clib__write_lock(&g_channels_global_rwlock_guard);

    // check the channel id
    if (_client_msg_channel_internal__is_channel_id_valid(json_channel_id) == FALSE)
    {
        clib__unlock(&g_channels_global_rwlock_guard);
        clib__unlock(&g_clients_global_rwlock_guard);
        return;
    }

    // check the edit permission
    channel = &g_channel_array[json_channel_id->valueint];
    is_channel_edit_allowed = (boole)(base__is_client_valid(sender_client_id) && channel->is_existing && _client_msg_channel_internal__can_edit(&g_clients_array[sender_client_id], channel, json_message_object));

    // check the type change
    json_type = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_temp_channel");
    if (is_channel_edit_allowed && json_type != NULL_POINTER)
    {
        type_error = channel__type_change_error(&g_clients_array[sender_client_id], channel, (boole)cJSON_IsTrue(json_type));
        is_channel_edit_allowed = type_error == NULL_POINTER;
    }

    // edit the channel
    if (is_channel_edit_allowed == TRUE)
    {
        // read the channel fields
        json_message_object = cJSON_GetObjectItemCaseSensitive(json_root, "message");
        json_channel_id = cJSON_GetObjectItemCaseSensitive(json_message_object, "channel_id");
        json_channel_password = cJSON_GetObjectItemCaseSensitive(json_message_object, "channel_password");
        json_channel_description = cJSON_GetObjectItemCaseSensitive(json_message_object, "channel_description");
        json_channel_name = cJSON_GetObjectItemCaseSensitive(json_message_object, "channel_name");
        json_is_audio_enabled = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_audio_enabled");

        DBG_CLIENT_MESSAGE log_info("%s", "client_msg__channel__process_edit_request got here \n");

        // find the channel
        channel_index_to_edit = json_channel_id->valueint;

        channel = &g_channel_array[channel_index_to_edit];

        // write the new values
        if (channel->is_existing == TRUE)
        {
            // kept to find out, after the edit, for which clients the members or the description became visible or hidden
            channel_before_edit = *channel;

            // change the channel type
            type_changed = json_type != NULL_POINTER && channel->is_temp_channel != (boole)cJSON_IsTrue(json_type);
            if (type_changed)
            {
                channel__set_temporary(&g_clients_array[sender_client_id], channel, (boole)cJSON_IsTrue(json_type));
            }

            // clear name and description
            clib__null_memory(channel->name, CHANNEL_NAME_MAX_LENGTH);
            clib__null_memory(channel->description, CHANNEL_DESCRIPTION_MAX_LENGTH);

            // copy the new name
            clib__string_copy(channel->name, sizeof(channel->name), json_channel_name->valuestring);

            // keep the password when the edit request does not include a replacement
            if (json_channel_password != NULL_POINTER || channel->is_root_channel == TRUE)
            {
                clib__null_memory(channel->password, CHANNEL_PASSWORD_MAX_LENGTH);
                is_password_used = (boole)(channel->is_root_channel == FALSE && json_channel_password != NULL_POINTER && clib__utf8_string_length(json_channel_password->valuestring) > 0);
                if (is_password_used == TRUE)
                {
                    util__hash_password_to_base64(json_channel_password->valuestring, channel->password, CHANNEL_PASSWORD_MAX_LENGTH);
                }
                channel->is_using_password = is_password_used;
            }

            // copy the new description
            clib__string_copy(channel->description, sizeof(channel->description), json_channel_description->valuestring);

            // store audio and powers
            channel->is_audio_enabled = (boole)cJSON_IsTrue(json_is_audio_enabled);
            channel__read_required_powers(json_message_object, channel);

            // preserve the video setting when omitted and stop active streams after disabling it
            json_is_video_stream_enabled = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_video_stream_enabled");
            if (cJSON_IsBool(json_is_video_stream_enabled))
            {
                channel->is_video_stream_enabled = (boole)cJSON_IsTrue(json_is_video_stream_enabled);
                should_stop_video_stream = (boole)(channel->is_video_stream_enabled == FALSE && channel->is_video_stream_active == TRUE);
            }

            // keep the root channel open to every new login
            if (channel->is_root_channel == TRUE)
            {
                channel->is_client_limit_active = FALSE;
                channel->max_client_count = 0;
            }
            else
            {
                _client_msg_channel_internal__read_optional_options(json_message_object, channel);
            }

            // set the success flag
            DBG_CLIENT_MESSAGE log_info("%s", "client_msg__channel__process_edit_request channel is_existing TRUE \n");
            is_channel_edited_successfully = TRUE;

            // a changed required view power or password changes who may see the members and the description
            channel__send_view_changes_for_channel(&channel_before_edit, channel);
        }

        // unlock the channels
        clib__unlock(&g_channels_global_rwlock_guard);

        // apply permission changes
        audio_channel__apply_permission_changes();
        video_channel__apply_permission_changes();
        channel__apply_permission_changes();

        // the toggle went off under a running stream: end it, with the write locks in lock order
        if (should_stop_video_stream == TRUE)
        {
            clib__write_lock(&g_channels_global_rwlock_guard);
            video_channel__process_channel_toggle_changed(channel_index_to_edit);
            clib__unlock(&g_channels_global_rwlock_guard);
        }

        // channel edited successfully, acquire read lock for channels and clients
        if (is_channel_edited_successfully == TRUE)
        {
            // lock the channels
            clib__read_lock(&g_channels_global_rwlock_guard);

            // send the edit message
            server_msg__channel__send_edit_message_to_all_clients(&g_channel_array[channel_index_to_edit], &g_clients_array[sender_client_id]);

            // send access to members
            if (type_changed)
            {
                for (member_id = 0; member_id < g_server_settings.max_client_count; member_id++)
                {
                    if (base__is_client_valid(member_id) && g_clients_array[member_id].channel_id == channel_index_to_edit)
                    {
                        server_msg__moderation__send_channel_access(&g_clients_array[member_id], channel);
                        server_msg__moderation__send_channel_group_changed(&g_clients_array[member_id]);
                    }
                }
            }

            // unlock the channels
            clib__unlock(&g_channels_global_rwlock_guard);

            // send the permission updates
            if (type_changed)
            {
                server_msg__administration__send_permission_updates_to_all_clients();
            }
        }
    }
    else
    {
        // unlock, send access denied
        clib__unlock(&g_channels_global_rwlock_guard);
        if (g_clients_array[sender_client_id].is_authenticated == TRUE && g_clients_array[sender_client_id].is_existing == TRUE)
        {
            server_msg__administration__send_access_denied_to_single_client(&g_clients_array[sender_client_id], type_error);
        }
    }

    // unlock the clients
    clib__unlock(&g_clients_global_rwlock_guard);
}

/**
 * @brief processes join channel request
 *
 * @param cJSON* json_root -> the parsed client request
 * @param uint64 sender_client_id -> id of the client that sent the request
 *
 * @return void
 */
void client_msg__channel__process_join_request(cJSON *json_root, uint64 sender_client_id)
{
    cJSON *json_channel_password = NULL_POINTER;
    cJSON *json_channel_id = NULL_POINTER;
    cJSON *json_message_object = NULL_POINTER;
    channel_t *new_channel = NULL_POINTER;
    channel_t *old_channel = NULL_POINTER;
    client_t *client_that_is_joining_channel = NULL_POINTER;
    boole is_maintainer_found = FALSE;
    boole is_authenticated = FALSE;
    boole is_existing = FALSE;
    boole channel_join_announced = FALSE;
    boole ownership_changed = FALSE;

    // check the spam protection
    if (base__is_request_allowed_based_on_spam_protection(sender_client_id) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "client_msg__channel__process_join_request base__is_request_allowed_based_on_spam_protection == FALSE \n");
        return;
    }

    // check the join request
    if (_client_msg_channel_internal__is_json_join_channel_request_format_valid(json_root, sender_client_id) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "client_msg__channel__process_join_request client_msg__is_json_join_channel_request_format_valid == FALSE \n");
        return;
    }

    // keep membership changes and their announcements in the same order for every client
    clib__write_lock(&g_clients_global_rwlock_guard);
    if (base__is_current_client_request(sender_client_id) == FALSE)
    {
        clib__unlock(&g_clients_global_rwlock_guard);
        return;
    }

    // lock the channels
    clib__write_lock(&g_channels_global_rwlock_guard);

    // sender must be authenticated
    is_authenticated = g_clients_array[sender_client_id].is_authenticated;
    is_existing = g_clients_array[sender_client_id].is_existing;

    if (is_existing == FALSE || is_authenticated == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "client_msg__channel__process_join_request is_existing == FALSE || is_authenticated == FALSE \n");
        goto client_msg__process_join_channel_request_end;
    }

    // read id and password
    DBG_CLIENT_MESSAGE log_info("%s", "client_msg__channel__process_join_request got here \n");
    json_message_object = cJSON_GetObjectItemCaseSensitive(json_root, "message");
    json_channel_id = cJSON_GetObjectItemCaseSensitive(json_message_object, "channel_id");
    json_channel_password = cJSON_GetObjectItemCaseSensitive(json_message_object, "channel_password");

    // check the channel id
    if (_client_msg_channel_internal__is_channel_id_valid(json_channel_id) == FALSE)
    {
        goto client_msg__process_join_channel_request_end;
    }
    new_channel = &g_channel_array[json_channel_id->valueint];

    // channel must exist
    if (new_channel->is_existing == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "client_msg__channel__process_join_request channel not is_existing \n");
        goto client_msg__process_join_channel_request_end;
    }

    // find the old channel
    client_that_is_joining_channel = &g_clients_array[sender_client_id];
    old_channel = &g_channel_array[client_that_is_joining_channel->channel_id];

    // already in this channel
    if (client_that_is_joining_channel->channel_id == json_channel_id->valueint)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "client_msg__channel__process_join_request client is already in that channel \n");
        goto client_msg__process_join_channel_request_end;
    }

    // check the channel access
    if (channel__check_channel_access(client_that_is_joining_channel, new_channel, json_channel_password->valuestring, FALSE) == FALSE)
    {
        goto client_msg__process_join_channel_request_end;
    }

    // log the join
    DBG_CLIENT_MESSAGE log_info("%s", "client_msg__process_join_channel_request_continue  \n");

    // a streamer leaving ends its stream in the old channel, a viewer leaving drops off the streamer's count
    file_transfer__cancel_channel_upload(client_that_is_joining_channel);
    video_channel__process_client_leaving_channel(client_that_is_joining_channel, old_channel->channel_id);

    // change channel in client struct
    client_that_is_joining_channel->channel_id = json_channel_id->valueint;
    // discard votes tied to the previous channel
    client_that_is_joining_channel->has_pending_maintainer_reset_vote = FALSE;

    // delete the owner's temporary channel and move remaining members to root
    // clear old_channel so the maintainer code does not reuse the deleted channel
    if (old_channel->is_temp_channel == TRUE && client_that_is_joining_channel->is_temp_admin_channel == TRUE && client_that_is_joining_channel->temp_channel_id == old_channel->channel_id)
    {
        client_that_is_joining_channel->is_temp_admin_channel = FALSE;
        client_that_is_joining_channel->temp_channel_id = 0;
        ownership_changed = TRUE;

        // this client may become root's maintainer when the temporary channel closes
        server_msg__channel__send_join_message_to_all_clients(client_that_is_joining_channel, new_channel, NULL_POINTER);
        channel_join_announced = TRUE;
        channel__destroy_temp_channel(old_channel->channel_id);
    }

    // replace the departed maintainer
    is_maintainer_found = channel__replace_departed_maintainer(old_channel, sender_client_id);

    // send the join message
    if (channel_join_announced == FALSE)
    {
        server_msg__channel__send_join_message_to_all_clients(client_that_is_joining_channel, new_channel, NULL_POINTER);
    }

    // the client now sees the members of the channel it entered and may no longer see those of the channel it left
    channel__send_view_changes_to_client(client_that_is_joining_channel);

    // send the new maintainer
    if (is_maintainer_found == TRUE)
    {
        server_msg__channel__send_maintainer_id_to_clients_in_same_channel(old_channel, old_channel->maintainer_id);
    }

    // update the audio peer
    audio_channel__process_client_channel_join(client_that_is_joining_channel);

    // a stream running in the new channel: its streamer is asked whether the newcomer may watch
    video_channel__process_client_joined_channel(client_that_is_joining_channel);

    // tell the arriving client who maintains the channel's keys
    channel__welcome_client(client_that_is_joining_channel);

    // send active microphone usage
    server_msg__audio__send_active_microphone_usage_for_current_channel_to_single_client(client_that_is_joining_channel, client_that_is_joining_channel->channel_id);

client_msg__process_join_channel_request_end:
    // unlock the channels
    clib__unlock(&g_channels_global_rwlock_guard);

    // apply permission changes
    audio_channel__apply_permission_changes();
    video_channel__apply_permission_changes();
    channel__apply_permission_changes();

    // send the permission update
    if (ownership_changed == TRUE)
    {
        server_msg__administration__send_permission_update_to_single_client(client_that_is_joining_channel);
    }

    // unlock the clients
    clib__unlock(&g_clients_global_rwlock_guard);
}

/**
 * @brief removes a channel after checking the sender's permissions
 *
 * @param cJSON* json_root -> the parsed client request
 * @param uint64 sender_client_id -> id of the client that sent the request
 *
 * @return void
 */
void client_msg__channel__process_delete_request(cJSON *json_root, uint64 sender_client_id)
{
    boole is_authenticated = FALSE;
    boole is_existing = FALSE;
    cJSON *json_channel_id = NULL_POINTER;
    cJSON *json_message_object = NULL_POINTER;
    uint64 *channel_ids_to_delete = NULL_POINTER;
    uint64 channels_to_delete_count = 0;
    client_t *client_to_move_maybe = NULL_POINTER;
    uint64 channel_id_to_delete = 0;
    uint64 client_count_in_channel = 0;
    uint64 index_of_new_maintainer = 0;
    boole is_channel_delete_allowed = FALSE;
    uint64 marked_channel_index = 0;
    uint64 client_id = 0;
    uint64 *owners_to_update = NULL_POINTER;
    uint64 owner_index = 0;

    // check the spam protection
    if (base__is_request_allowed_based_on_spam_protection(sender_client_id) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "client_msg__channel__process_delete_request base__is_request_allowed_based_on_spam_protection == FALSE \n");
        return;
    }

    // check the delete request
    if (_client_msg_channel_internal__is_json_delete_request_format_valid(json_root, sender_client_id) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "client_msg__channel__process_delete_request _client_msg_channel_internal__is_json_delete_request_format_valid == FALSE \n");
        return;
    }

    // add admin rights check later
    clib__write_lock(&g_clients_global_rwlock_guard);
    if (base__is_current_client_request(sender_client_id) == FALSE)
    {
        clib__unlock(&g_clients_global_rwlock_guard);
        return;
    }

    // lock the channels
    clib__write_lock(&g_channels_global_rwlock_guard);

    // sender must be authenticated
    is_authenticated = g_clients_array[sender_client_id].is_authenticated;
    is_existing = g_clients_array[sender_client_id].is_existing;

    if (is_existing == FALSE || is_authenticated == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "client_msg__channel__process_delete_request is_existing == FALSE || is_authenticated == FALSE \n");
        goto label_client_msg__process_delete_channel_request_end;
    }

    // read the channel id
    DBG_CLIENT_MESSAGE log_info("%s", "client_msg__channel__process_delete_request got here \n");
    json_message_object = cJSON_GetObjectItemCaseSensitive(json_root, "message");
    json_channel_id = cJSON_GetObjectItemCaseSensitive(json_message_object, "channel_id");

    // check the channel id
    if (_client_msg_channel_internal__is_channel_id_valid(json_channel_id) == FALSE)
    {
        goto label_client_msg__process_delete_channel_request_end;
    }

    // channel must exist
    if (g_channel_array[json_channel_id->valueint].is_existing == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "client_msg__channel__process_delete_request channel does not exist \n");
        goto label_client_msg__process_delete_channel_request_end;
    }

    // check the delete permission
    is_channel_delete_allowed = channel_groups__is_allowed(&g_clients_array[sender_client_id], &g_channel_array[json_channel_id->valueint], PERMISSION_DELETE_CHANNEL);

    // delete channel and children
    if (is_channel_delete_allowed == TRUE)
    {
        // create the id list
        channel_ids_to_delete = (uint64 *)memorymanager__allocate(g_server_settings.max_channel_count * sizeof(uint64), MEMALLOC_MARKED_CHANNEL_INDICES);
        if (channel_ids_to_delete == NULL_POINTER)
        {
            goto label_client_msg__process_delete_channel_request_end;
        }
        channel_ids_to_delete[channels_to_delete_count] = json_channel_id->valueint;
        channels_to_delete_count += 1;

        // collect this channel and its descendants for deletion
        channel__mark_channels_for_deletion(json_channel_id->valueint, &channels_to_delete_count, channel_ids_to_delete);

        // check every marked channel
        for (marked_channel_index = 0; marked_channel_index < channels_to_delete_count; marked_channel_index++)
        {
            if (channel_groups__is_allowed(&g_clients_array[sender_client_id], &g_channel_array[channel_ids_to_delete[marked_channel_index]], PERMISSION_DELETE_CHANNEL) == FALSE)
            {
                server_msg__administration__send_permission_denied_to_single_client(&g_clients_array[sender_client_id], permissions__name(PERMISSION_DELETE_CHANNEL));
                goto label_client_msg__process_delete_channel_request_end;
            }
        }

        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client_msg__channel__process_delete_request channel ids to delete count ", channels_to_delete_count, "\n");

        // create the owner list
        owners_to_update = clib__vector_reserve(NULL, sizeof(*owners_to_update), g_server_settings.max_client_count);
        if (owners_to_update == NULL_POINTER)
        {
            goto label_client_msg__process_delete_channel_request_end;
        }

        // check marked channels for clients before deleting them
        for (marked_channel_index = 0; marked_channel_index < channels_to_delete_count; marked_channel_index++)
        {
            // count the channel clients
            channel_id_to_delete = channel_ids_to_delete[marked_channel_index];
            client_count_in_channel = channel__get_client_count_for_channel(channel_id_to_delete);

            DBG_CLIENT_MESSAGE log_info("%s %llu %s %llu %s", "client_msg__channel__process_delete_request client count in channel ", channel_id_to_delete, " is ", client_count_in_channel, "\n");

            // find the channel clients
            for (client_id = 0; client_id < g_server_settings.max_client_count; client_id++)
            {
                // skip unused slots
                client_to_move_maybe = &g_clients_array[client_id];

                if (client_to_move_maybe->is_existing == FALSE)
                {
                    continue;
                }

                // skip unauthenticated clients
                if (client_to_move_maybe->is_authenticated == FALSE)
                {
                    continue;
                }

                // clear the owner's role even when an administrator deletes their channel
                if (client_to_move_maybe->is_temp_admin_channel == TRUE && client_to_move_maybe->temp_channel_id == channel_id_to_delete)
                {
                    client_to_move_maybe->is_temp_admin_channel = FALSE;
                    client_to_move_maybe->temp_channel_id = 0;
                    cvector_push_back(owners_to_update, client_id);
                }

                // skip other channels
                if (client_to_move_maybe->channel_id != channel_id_to_delete)
                {
                    continue;
                }

                // client found
                DBG_CLIENT_MESSAGE log_info("%s %lld %s", "client_msg__channel__process_delete_request moving client ", client_to_move_maybe->client_id, "to root channel \n");

                // remove from video stream
                file_transfer__cancel_channel_upload(client_to_move_maybe);
                video_channel__process_client_leaving_channel(client_to_move_maybe, client_to_move_maybe->channel_id);

                // move client to root
                client_to_move_maybe->channel_id = ROOT_CHANNEL_ID;
                // discard votes tied to the previous channel
                client_to_move_maybe->has_pending_maintainer_reset_vote = FALSE;

                // update the audio peer after moving the client to the root channel
                audio_channel__process_client_channel_join(client_to_move_maybe);
                video_channel__process_client_joined_channel(client_to_move_maybe);

                // send the join message
                server_msg__channel__send_join_message_to_all_clients(client_to_move_maybe, &g_channel_array[ROOT_CHANNEL_ID], "move");

                // send the maintainer id
                channel__welcome_client(client_to_move_maybe);

                // send active microphone usage
                server_msg__audio__send_active_microphone_usage_for_current_channel_to_single_client(client_to_move_maybe, ROOT_CHANNEL_ID);
            }
        }

        // clients are moved, now delete channels
        for (marked_channel_index = 0; marked_channel_index < channels_to_delete_count; marked_channel_index++)
        {
            channel_id_to_delete = channel_ids_to_delete[marked_channel_index];

            channel_groups__clear(&g_channel_array[channel_id_to_delete]);
            clib__null_memory(&g_channel_array[channel_id_to_delete], sizeof(channel_t));
            server_msg__channel__send_delete_message_to_all_clients(channel_id_to_delete, sender_client_id);
        }

        // if there is no maintainer in root channel, find new maintainer now
        if (g_channel_array[ROOT_CHANNEL_ID].is_channel_maintainer_present == FALSE)
        {
            if (channel__find_new_maintainer_for_channel(&index_of_new_maintainer, ROOT_CHANNEL_ID, 0, FALSE) == TRUE)
            {
                channel__set_maintainer(&g_channel_array[ROOT_CHANNEL_ID], index_of_new_maintainer);
                server_msg__channel__send_maintainer_id_to_clients_in_same_channel(&g_channel_array[ROOT_CHANNEL_ID], g_channel_array[ROOT_CHANNEL_ID].maintainer_id);
            }
        }
    }
    else
    {
        // send access denied
        if (g_clients_array[sender_client_id].is_authenticated == TRUE && g_clients_array[sender_client_id].is_existing == TRUE)
        {
            server_msg__administration__send_access_denied_to_single_client(&g_clients_array[sender_client_id], NULL_POINTER);
        }
    }

label_client_msg__process_delete_channel_request_end:

    // free the id list
    memorymanager__free((nuint)channel_ids_to_delete);

    // unlock the channels
    clib__unlock(&g_channels_global_rwlock_guard);

    // apply permission changes
    audio_channel__apply_permission_changes();
    video_channel__apply_permission_changes();
    channel__apply_permission_changes();

    // send updates to owners
    for (owner_index = 0; owner_index < cvector_size(owners_to_update); owner_index++)
    {
        server_msg__administration__send_permission_update_to_single_client(&g_clients_array[owners_to_update[owner_index]]);
    }

    // free the owner list
    cvector_free(owners_to_update);

    // unlock the clients
    clib__unlock(&g_clients_global_rwlock_guard);
}

/**
 * @brief records a vote to replace the channel key maintainer when a majority of eligible members agree
 *
 * @param cJSON* json_root -> the parsed client request (unused beyond the already checked type)
 * @param uint64 sender_client_id -> id of the client that sent the request
 *
 * @return void
 */
void client_msg__channel__process_reset_maintainer_request(cJSON *json_root, uint64 sender_client_id)
{
    boole has_current_vote = FALSE;
    uint64 channel_id = 0;
    channel_t *channel = NULL_POINTER;
    client_t *sender = NULL_POINTER;
    client_t *client_in_loop = NULL_POINTER;
    uint64 channel_member_count = 0;
    uint64 vote_count = 0;
    uint64 deposed_maintainer_id = 0;
    uint64 new_maintainer_index = 0;
    boole is_maintainer_found = FALSE;
    uint64 i = 0;

    // limit repeated votes while a client waits for keys
    if (base__is_request_allowed_based_on_spam_protection(sender_client_id) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "client_msg__channel__process_reset_maintainer_request base__is_request_allowed_based_on_spam_protection == FALSE \n");
        return;
    }

    // lock the clients
    clib__write_lock(&g_clients_global_rwlock_guard);
    if (base__is_current_client_request(sender_client_id) == FALSE)
    {
        clib__unlock(&g_clients_global_rwlock_guard);
        return;
    }

    // lock the channels
    clib__write_lock(&g_channels_global_rwlock_guard);

    // find the sender
    sender = &g_clients_array[sender_client_id];

    // refuse unauthenticated or idle
    if (sender->is_existing == FALSE || sender->is_authenticated == FALSE || sender->is_idle == TRUE)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "client_msg__channel__process_reset_maintainer_request is_existing == FALSE || is_authenticated == FALSE || is_idle == TRUE \n");
        goto label_reset_channel_maintainer_end;
    }

    // use only the sender's current channel for voting
    channel_id = sender->channel_id;
    if (channel_id >= (uint64)g_server_settings.max_channel_count)
    {
        goto label_reset_channel_maintainer_end;
    }

    // find the channel
    channel = &g_channel_array[channel_id];

    // channel must exist
    if (channel->is_existing == FALSE)
    {
        goto label_reset_channel_maintainer_end;
    }

    // nobody to depose
    if (channel->is_channel_maintainer_present == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "client_msg__channel__process_reset_maintainer_request channel has no maintainer \n");
        goto label_reset_channel_maintainer_end;
    }

    // the maintainer cannot vote itself out
    if (channel->maintainer_id == sender_client_id)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "client_msg__channel__process_reset_maintainer_request sender is the maintainer \n");
        goto label_reset_channel_maintainer_end;
    }

    // replace any earlier vote and ignore votes for previous maintainer generations
    sender->has_pending_maintainer_reset_vote = TRUE;
    sender->maintainer_reset_vote_channel_id = channel_id;
    sender->maintainer_reset_vote_generation = channel->maintainer_generation;

    // count members and votes without music bots, which hold no channel keys
    for (i = 0; i < g_server_settings.max_client_count; i++)
    {
        // skip unused slots
        client_in_loop = &g_clients_array[i];

        if (client_in_loop->is_existing == FALSE)
        {
            continue;
        }

        // skip unauthenticated clients
        if (client_in_loop->is_authenticated == FALSE)
        {
            continue;
        }

        // skip music bots
        if (client_in_loop->is_music_bot == TRUE)
        {
            continue;
        }

        // skip other channels
        if (client_in_loop->channel_id != channel_id)
        {
            continue;
        }

        // count the member
        channel_member_count++;

        // count a valid vote
        has_current_vote = client_in_loop->has_pending_maintainer_reset_vote == TRUE && client_in_loop->maintainer_reset_vote_channel_id == channel_id && client_in_loop->maintainer_reset_vote_generation == channel->maintainer_generation;
        if (has_current_vote == TRUE)
        {
            vote_count++;
        }
    }

    // log the vote count
    DBG_CLIENT_MESSAGE log_info("%s %llu %s %llu %s", "client_msg__channel__process_reset_maintainer_request votes ", vote_count, " of ", channel_member_count, "\n");

    // quorum rule: MORE THAN HALF of all clients present in the channel
    if ((vote_count * 2) <= channel_member_count)
    {
        goto label_reset_channel_maintainer_end;
    }

    // store the old maintainer
    deposed_maintainer_id = channel->maintainer_id;

    // an admin can only be voted out when another admin can take over
    is_maintainer_found = channel__find_voted_maintainer_replacement(&new_maintainer_index, channel);
    if (is_maintainer_found == FALSE)
    {
        // keep the current maintainer and generation when no permitted replacement is present
        DBG_CLIENT_MESSAGE log_info("%s", "client_msg__channel__process_reset_maintainer_request no replacement maintainer found \n");
        goto label_reset_channel_maintainer_end;
    }

    // consume the votes that carried this reset so they cannot count a second time
    for (i = 0; i < g_server_settings.max_client_count; i++)
    {
        client_in_loop = &g_clients_array[i];

        if (client_in_loop->has_pending_maintainer_reset_vote == TRUE && client_in_loop->maintainer_reset_vote_channel_id == channel_id)
        {
            client_in_loop->has_pending_maintainer_reset_vote = FALSE;
        }
    }

    // set the new maintainer
    channel__set_maintainer(channel, new_maintainer_index);

    // report a majority vote to the operator
    log_info("%s %llu %s %llu %s %llu %s", "channel ", channel_id, ": maintainer reset by vote, deposed client ", deposed_maintainer_id, ", new maintainer client ", new_maintainer_index, "\n");

    // notify the new maintainer to distribute fresh channel keys
    server_msg__channel__send_maintainer_id_to_clients_in_same_channel(channel, channel->maintainer_id);

label_reset_channel_maintainer_end:
    // unlock channels and clients
    clib__unlock(&g_channels_global_rwlock_guard);
    clib__unlock(&g_clients_global_rwlock_guard);
}

/**
 * @brief moves the sender out of its channel and into idle mode
 *
 * @param cJSON* json_root -> the parsed client request
 * @param uint64 sender_client_id -> id of the client that sent the request
 *
 * @return void
 */
void client_msg__channel__process_go_to_idle_mode_request(cJSON *json_root, uint64 sender_client_id)
{
    channel_t *old_channel = NULL_POINTER;
    client_t *client = NULL_POINTER;
    boole is_maintainer_found = FALSE;
    boole is_authenticated = FALSE;
    boole is_existing = FALSE;
    boole is_idle = FALSE;

    // idle mode has no channel password or maintainer
    if (base__is_request_allowed_based_on_spam_protection(sender_client_id) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "client_msg__channel__process_go_to_idle_mode_request base__is_request_allowed_based_on_spam_protection == FALSE \n");
        return;
    }

    // check the idle request
    if (_client_msg_channel_internal__is_go_to_idle_mode_request_valid(json_root) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "client_msg__channel__process_go_to_idle_mode_request is not valid");
        return;
    }

    // lock the clients
    clib__write_lock(&g_clients_global_rwlock_guard);
    if (base__is_current_client_request(sender_client_id) == FALSE)
    {
        clib__unlock(&g_clients_global_rwlock_guard);
        return;
    }

    // lock the channels
    clib__write_lock(&g_channels_global_rwlock_guard);

    // read the client state
    client = &g_clients_array[sender_client_id];

    is_authenticated = client->is_authenticated;
    is_existing = client->is_existing;
    is_idle = client->is_idle;

    // refuse unauthenticated or idle
    if (is_existing == FALSE || is_authenticated == FALSE || is_idle == TRUE)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "client_msg__channel__process_go_to_idle_mode_request is_existing == FALSE || is_authenticated == FALSE || is_idle == TRUE \n");
        goto label_go_to_idle_mode_request_end;
    }

    // log the request
    DBG_CLIENT_MESSAGE log_info("%s", "client_msg__channel__process_go_to_idle_mode_request got here \n");

    // find the old channel
    old_channel = &g_channel_array[client->channel_id];

    // idle leaves the channel for video purposes: a streamer's stream ends, a viewer drops off
    file_transfer__cancel_channel_upload(client);
    video_channel__process_client_leaving_channel(client, client->channel_id);

    // change channel id and idle state at this
    client->idle_return_channel_id = client->channel_id;
    clib__copy_memory(old_channel->password, client->idle_return_channel_password, sizeof(client->idle_return_channel_password), sizeof(client->idle_return_channel_password));
    client->is_idle = TRUE;
    // mark the client as idle
    client->channel_id = -2;
    channel_groups__refresh(client);
    // discard votes tied to the previous channel
    client->has_pending_maintainer_reset_vote = FALSE;

    // replace the departed maintainer
    is_maintainer_found = channel__replace_departed_maintainer(old_channel, sender_client_id);

    // send the idle message
    server_msg__channel__send_client_going_to_idle_mode_info_to_all_clients(client);

    // an idle client is in no channel, so it may no longer see the members of the channel it left
    channel__send_view_changes_to_client(client);

    // send the new maintainer
    if (is_maintainer_found == TRUE)
    {
        server_msg__channel__send_maintainer_id_to_clients_in_same_channel(old_channel, old_channel->maintainer_id);
    }

    // close the server datachannel too so resuming can create a new audio connection
    audio_channel__process_client_disconnect(client);
    video_websocket__disconnect(client);

    // reset audio state until the new peer reports it
    client->audio_state = AUDIO_STATE__AUDIO_COMPLETELY_DISABLED;
    server_msg__audio__send_state_of_client_to_all_clients(client, AUDIO_STATE__AUDIO_COMPLETELY_DISABLED);

label_go_to_idle_mode_request_end:
    // unlock channels and clients
    clib__unlock(&g_channels_global_rwlock_guard);
    clib__unlock(&g_clients_global_rwlock_guard);
}

/**
 * @brief processes a client's request to come back from idle mode into a channel
 *
 * @param cJSON* json_root -> the parsed client request
 * @param uint64 sender_client_id -> id of the client that sent the request
 *
 * @return void
 */
void client_msg__channel__process_come_back_from_idle_mode_request(cJSON *json_root, uint64 sender_client_id)
{
    cJSON *json_message_object = NULL_POINTER;
    cJSON *json_channel_id = NULL_POINTER;
    cJSON *json_channel_password = NULL_POINTER;
    boole password_already_proven = FALSE;
    client_t *client = NULL_POINTER;
    channel_t *channel_to_join = NULL_POINTER;

    // check the return request
    if (_client_msg_channel_internal__is_process_come_back_from_idle_mode_request_valid(json_root) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "client_msg__channel__process_come_back_from_idle_mode_request is not valid");
        return;
    }

    // read the channel id
    json_message_object = cJSON_GetObjectItemCaseSensitive(json_root, "message");
    json_channel_id = cJSON_GetObjectItemCaseSensitive(json_message_object, "channel_id");

    // lock the clients
    clib__write_lock(&g_clients_global_rwlock_guard);
    if (base__is_current_client_request(sender_client_id) == FALSE)
    {
        clib__unlock(&g_clients_global_rwlock_guard);
        return;
    }

    // lock the channels
    clib__write_lock(&g_channels_global_rwlock_guard);

    // recheck the sender under the write lock
    client = &g_clients_array[sender_client_id];

    // sender must be idle
    if (client->is_authenticated == FALSE || client->is_existing == FALSE || client->is_idle == FALSE)
    {
        goto label_client_msg__process_come_back_from_idle_mode_request_end;
    }

    // resume in the lobby if the saved channel disappeared while waiting
    channel_to_join = _client_msg_channel_internal__is_channel_id_valid(json_channel_id) ? &g_channel_array[json_channel_id->valueint] : &g_channel_array[ROOT_CHANNEL_ID];

    // compare the stored password
    json_channel_password = cJSON_GetObjectItemCaseSensitive(json_message_object, "channel_password");
    password_already_proven = (boole)(client->idle_return_channel_id == channel_to_join->channel_id && clib__is_string_equal(client->idle_return_channel_password, channel_to_join->password));

    // use root when refused
    if (channel_to_join->is_existing == FALSE || channel__check_channel_access(client, channel_to_join, cJSON_IsString(json_channel_password) ? json_channel_password->valuestring : NULL_POINTER, password_already_proven) == FALSE)
    {
        // let older clients enter the password from the lobby after a refused resume
        channel_to_join = &g_channel_array[ROOT_CHANNEL_ID];
    }

    // leave idle, enter channel
    client->idle_return_channel_id = ROOT_CHANNEL_ID;
    clib__null_memory(client->idle_return_channel_password, sizeof(client->idle_return_channel_password));
    client->is_idle = FALSE;
    client->channel_id = channel_to_join->channel_id;
    // discard votes tied to the previous channel
    client->has_pending_maintainer_reset_vote = FALSE;

    // update the audio peer after resuming from idle
    audio_channel__process_client_channel_join(client);
    video_channel__process_client_joined_channel(client);

    // send the return message
    server_msg__channel__send_client_coming_back_from_idle_mode_info_to_all_clients(&g_clients_array[sender_client_id], channel_to_join->channel_id);

    // send view changes
    channel__send_view_changes_to_client(client);

    // send the maintainer id
    channel__welcome_client(client);

    // send active microphone usage
    server_msg__audio__send_active_microphone_usage_for_current_channel_to_single_client(client, client->channel_id);

label_client_msg__process_come_back_from_idle_mode_request_end:
    // unlock the channels
    clib__unlock(&g_channels_global_rwlock_guard);

    // apply permission changes
    audio_channel__apply_permission_changes();
    video_channel__apply_permission_changes();
    channel__apply_permission_changes();

    // unlock the clients
    clib__unlock(&g_clients_global_rwlock_guard);
}

/**
 * @brief checks that a channel identifier is a whole number within the channel limit
 *
 * @param cJSON* value -> channel identifier to check
 *
 * @return boole -> TRUE if the identifier is valid
 */
static boole _client_msg_channel_internal__is_channel_id_valid(cJSON *value)
{
    uint64 channel_id = 0;

    return (boole)(g_server_settings.max_channel_count > 0 && util__json_read_uint64(value, g_server_settings.max_channel_count - 1, &channel_id) == TRUE);
}

/**
 * @brief validates optional channel settings and preserves omitted capacity fields
 *
 * @param cJSON* message -> Channel settings from the request
 * @param channel_t* channel -> Receives the capacity settings, or NULL to validate only
 *
 * @return boole -> TRUE if every supplied option has a valid type and range
 */
static boole _client_msg_channel_internal__read_optional_options(cJSON *message, channel_t *channel)
{
    cJSON *limit = NULL_POINTER;
    cJSON *capacity = NULL_POINTER;
    cJSON *video = NULL_POINTER;
    cJSON *temporary = NULL_POINTER;
    uint64 maximum_clients = 0;

    limit = cJSON_GetObjectItemCaseSensitive(message, "is_client_limit_active");
    capacity = cJSON_GetObjectItemCaseSensitive(message, "max_client_count");
    video = cJSON_GetObjectItemCaseSensitive(message, "is_video_stream_enabled");
    temporary = cJSON_GetObjectItemCaseSensitive(message, "is_temp_channel");

    // check the option types
    if (limit != NULL_POINTER && cJSON_IsBool(limit) == FALSE || video != NULL_POINTER && cJSON_IsBool(video) == FALSE || temporary != NULL_POINTER && cJSON_IsBool(temporary) == FALSE || capacity != NULL_POINTER && util__json_read_uint64(capacity, g_server_settings.max_client_count, &maximum_clients) == FALSE)
    {
        return FALSE;
    }

    // store the client limit
    if (channel != NULL_POINTER)
    {
        if (channel->is_root_channel == TRUE)
        {
            channel->is_client_limit_active = FALSE;
            channel->max_client_count = 0;
        }
        else
        {
            if (limit != NULL_POINTER)
            {
                channel->is_client_limit_active = (boole)cJSON_IsTrue(limit);
            }
            if (capacity != NULL_POINTER)
            {
                channel->max_client_count = maximum_clients;
            }
        }
    }
    return TRUE;
}

/**
 * @brief checks every changed field before applying a channel edit
 *
 * @param client_t* sender -> authenticated sender
 * @param channel_t* channel -> existing channel
 * @param cJSON* message -> Validated edit request
 *
 * @attention the caller holds the clients lock
 *
 * @attention the caller holds the channels lock
 *
 * @return boole -> TRUE if the sender may change every supplied field
 */
static boole _client_msg_channel_internal__can_edit(client_t *sender, channel_t *channel, cJSON *message)
{
    boole changes_password = FALSE;
    boole changes_powers = FALSE;
    boole changes_options = FALSE;
    cJSON *value = NULL_POINTER;
    channel_t proposed = *channel;

    // check a name change
    value = cJSON_GetObjectItemCaseSensitive(message, "channel_name");
    if (clib__strcmp(value->valuestring, channel->name) != 0 && !channel_groups__is_allowed(sender, channel, PERMISSION_EDIT_CHANNEL_NAME))
    {
        return FALSE;
    }

    // check a description change
    value = cJSON_GetObjectItemCaseSensitive(message, "channel_description");
    if (clib__strcmp(value->valuestring, channel->description) != 0 && !channel_groups__is_allowed(sender, channel, PERMISSION_EDIT_CHANNEL_DESCRIPTION))
    {
        return FALSE;
    }

    // check a password change
    value = cJSON_GetObjectItemCaseSensitive(message, "channel_password");
    changes_password = value != NULL_POINTER && !channel->is_root_channel;
    if (changes_password && !channel_groups__is_allowed(sender, channel, PERMISSION_EDIT_CHANNEL_PASSWORD))
    {
        return FALSE;
    }

    // check required powers
    channel__read_required_powers(message, &proposed);
    changes_powers = !channel__has_same_required_powers(&proposed, channel);
    if (changes_powers && !channel_groups__is_allowed(sender, channel, PERMISSION_EDIT_CHANNEL_POWERS))
    {
        return FALSE;
    }

    // read the proposed options
    value = cJSON_GetObjectItemCaseSensitive(message, "is_audio_enabled");
    proposed.is_audio_enabled = (boole)cJSON_IsTrue(value);
    value = cJSON_GetObjectItemCaseSensitive(message, "is_video_stream_enabled");
    if (cJSON_IsBool(value))
    {
        proposed.is_video_stream_enabled = (boole)cJSON_IsTrue(value);
    }
    if (_client_msg_channel_internal__read_optional_options(message, &proposed) == FALSE)
    {
        return FALSE;
    }

    // check an options change
    changes_options = proposed.is_audio_enabled != channel->is_audio_enabled || proposed.is_video_stream_enabled != channel->is_video_stream_enabled || proposed.is_client_limit_active != channel->is_client_limit_active || proposed.max_client_count != channel->max_client_count;
    if (changes_options && !channel_groups__is_allowed(sender, channel, PERMISSION_EDIT_CHANNEL_OPTIONS))
    {
        return FALSE;
    }
    return TRUE;
}

/**
 * @brief checks the request fields and values
 *
 * @param cJSON* json_root -> the parsed client request
 * @param uint64 client_id -> id of the client
 *
 * @return boole -> TRUE when the request fields are valid, otherwise FALSE
 */
static boole _client_msg_channel_internal__is_json_create_channel_request_valid(cJSON *json_root, uint64 client_id)
{
    cJSON *json_parent_channel_id = NULL_POINTER;
    cJSON *json_channel_name = NULL_POINTER;
    cJSON *json_channel_description = NULL_POINTER;
    cJSON *json_channel_password = NULL_POINTER;
    cJSON *json_is_audio_enabled = NULL_POINTER;
    cJSON *json_message_object = NULL_POINTER;
    int64 status = 0;

    // existence of "message" already checked before
    json_message_object = cJSON_GetObjectItemCaseSensitive(json_root, "message");
    if (channel__read_required_powers(json_message_object, NULL_POINTER) == FALSE || _client_msg_channel_internal__read_optional_options(json_message_object, NULL_POINTER) == FALSE)
    {
        return FALSE;
    }

    // json_message_object exists, continue validating received json
    json_parent_channel_id = cJSON_GetObjectItemCaseSensitive(json_message_object, "parent_channel_id");
    if (_client_msg_channel_internal__is_channel_id_valid(json_parent_channel_id) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " cJSON_IsNumber(json_parent_channel_id) \n");
        return FALSE;
    }

    // check the name field
    json_channel_name = cJSON_GetObjectItemCaseSensitive(json_message_object, "channel_name");
    if (cJSON_IsString(json_channel_name) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " cJSON_IsString(channel_name) \n");
        return FALSE;
    }

    // refuse a null name
    if (json_channel_name->valuestring == NULL_POINTER)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " channel_name->valuestring == NULL \n");
        return FALSE;
    }

    // refuse an empty name
    if (clib__utf8_string_length(json_channel_name->valuestring) == 0)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " clib__utf8_string_length(channel_name->valuestring) \n");
        return FALSE;
    }

    // check the description field
    json_channel_description = cJSON_GetObjectItemCaseSensitive(json_message_object, "channel_description");
    if (cJSON_IsString(json_channel_description) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " cJSON_IsString(channel_description) \n");
        return FALSE;
    }

    // refuse a null description
    if (json_channel_description->valuestring == NULL_POINTER)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " channel_description->valuestring == NULL \n");
        return FALSE;
    }

    // check the password field
    json_channel_password = cJSON_GetObjectItemCaseSensitive(json_message_object, "channel_password");
    if (cJSON_IsString(json_channel_password) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " cJSON_IsString(json_channel_password) \n");
        return FALSE;
    }

    // refuse a null password
    if (json_channel_password->valuestring == NULL_POINTER)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " json_channel_password->valuestring == NULL \n");
        return FALSE;
    }

    // check the audio flag
    json_is_audio_enabled = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_audio_enabled");
    if (cJSON_IsBool(json_is_audio_enabled) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " cJSON_IsBool(json_is_audio_enabled) \n");
        return FALSE;
    }

    // check the name length
    status = clib__utf8_string_length_check_max_length(json_channel_name->valuestring, 50);

    if (status == -1)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "clib__utf8_string_length_check_max_length(json_channel_name->valuestring, 50); \n");
        return FALSE;
    }

    // check the description length
    status = clib__utf8_string_length_check_max_length(json_channel_description->valuestring, CHANNEL_DESCRIPTION_MAX_LENGTH - 1);

    if (status == -1)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "clib__utf8_string_length_check_max_length(json_channel_description->valuestring, CHANNEL_DESCRIPTION_MAX_LENGTH - 1); \n");
        return FALSE;
    }

    // check the password length
    status = clib__utf8_string_length_check_max_length(json_channel_password->valuestring, 30);

    if (status == -1)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "clib__utf8_string_length_check_max_length(json_channel_password->valuestring, 30); \n");
        return FALSE;
    }

    return TRUE;
}

/**
 * @brief checks the request fields and values
 *
 * @param cJSON* json_root -> the parsed client request
 * @param uint64 client_id -> id of the client
 *
 * @return boole -> TRUE when the request fields are valid, otherwise FALSE
 */
static boole _client_msg_channel_internal__is_json_edit_channel_request_valid(cJSON *json_root, uint64 client_id)
{
    cJSON *json_channel_id = NULL_POINTER;
    cJSON *json_channel_name = NULL_POINTER;
    cJSON *json_channel_description = NULL_POINTER;
    cJSON *json_channel_password = NULL_POINTER;
    cJSON *json_message_object = NULL_POINTER;
    cJSON *json_is_audio_enabled = NULL_POINTER;
    cJSON *json_type = NULL_POINTER;
    int64 status = 0;

    // existence of "message" already checked before
    json_message_object = cJSON_GetObjectItemCaseSensitive(json_root, "message");
    if (channel__read_required_powers(json_message_object, NULL_POINTER) == FALSE || _client_msg_channel_internal__read_optional_options(json_message_object, NULL_POINTER) == FALSE)
    {
        return FALSE;
    }

    // check the temporary flag
    json_type = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_temp_channel");
    if (json_type != NULL_POINTER && !cJSON_IsBool(json_type))
    {
        return FALSE;
    }

    // json_message_object exists, continue validating received json
    json_channel_id = cJSON_GetObjectItemCaseSensitive(json_message_object, "channel_id");
    if (_client_msg_channel_internal__is_channel_id_valid(json_channel_id) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " cJSON_IsNumber(channel_id) \n");
        return FALSE;
    }

    // allow edits to the root channel while keeping deletion disabled
    if (!(json_channel_id->valuedouble >= 0 && json_channel_id->valuedouble < g_server_settings.max_channel_count) || json_channel_id->valuedouble != json_channel_id->valueint)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " json_channel_id->valueint < 0 || (json_channel_id->valueint >= (g_server_settings.max_channel_count - 1)) \n");
        return FALSE;
    }

    // check the name field
    json_channel_name = cJSON_GetObjectItemCaseSensitive(json_message_object, "channel_name");
    if (cJSON_IsString(json_channel_name) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " cJSON_IsString(channel_name) \n");
        return FALSE;
    }

    // refuse a null name
    if (json_channel_name->valuestring == NULL_POINTER)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " channel_name->valuestring == NULL \n");
        return FALSE;
    }

    // refuse an empty name
    if (clib__utf8_string_length(json_channel_name->valuestring) == 0)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " clib__utf8_string_length(channel_name->valuestring) \n");
        return FALSE;
    }

    // check the description field
    json_channel_description = cJSON_GetObjectItemCaseSensitive(json_message_object, "channel_description");
    if (cJSON_IsString(json_channel_description) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " cJSON_IsString(channel_description) \n");
        return FALSE;
    }

    // refuse a null description
    if (json_channel_description->valuestring == NULL_POINTER)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " channel_description->valuestring == NULL \n");
        return FALSE;
    }

    // check the optional password
    json_channel_password = cJSON_GetObjectItemCaseSensitive(json_message_object, "channel_password");
    if (json_channel_password != NULL_POINTER && cJSON_IsString(json_channel_password) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " cJSON_IsString(json_channel_password) \n");
        return FALSE;
    }

    // refuse a null password
    if (json_channel_password != NULL_POINTER && json_channel_password->valuestring == NULL_POINTER)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " json_channel_password->valuestring == NULL \n");
        return FALSE;
    }

    // check the audio flag
    json_is_audio_enabled = cJSON_GetObjectItemCaseSensitive(json_message_object, "is_audio_enabled");
    if (cJSON_IsBool(json_is_audio_enabled) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " cJSON_IsBool(json_is_audio_enabled) \n");
        return FALSE;
    }

    // check the name length
    status = clib__utf8_string_length_check_max_length(json_channel_name->valuestring, 50);

    if (status == -1)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "clib__utf8_string_length_check_max_length(json_channel_name->valuestring, 50); \n");
        return FALSE;
    }

    // check the description length
    status = clib__utf8_string_length_check_max_length(json_channel_description->valuestring, CHANNEL_DESCRIPTION_MAX_LENGTH - 1);

    if (status == -1)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "clib__utf8_string_length_check_max_length(json_channel_description->valuestring, CHANNEL_DESCRIPTION_MAX_LENGTH - 1); \n");
        return FALSE;
    }

    // check the password length
    if (json_channel_password != NULL_POINTER)
    {
        status = clib__utf8_string_length_check_max_length(json_channel_password->valuestring, 30);
        if (status == -1)
        {
            return FALSE;
        }
    }

    return TRUE;
}

/**
 * @brief checks the request fields and values
 *
 * @param cJSON* json_root -> the parsed client request
 * @param uint64 client_id -> id of the client
 *
 * @return boole -> TRUE when the request fields are valid, otherwise FALSE
 */
static boole _client_msg_channel_internal__is_json_join_channel_request_format_valid(cJSON *json_root, uint64 client_id)
{
    cJSON *json_channel_id = NULL_POINTER;
    cJSON *json_channel_password = NULL_POINTER;
    cJSON *json_message_object = NULL_POINTER;

    // existence of "message" has already been checked at this point
    json_message_object = cJSON_GetObjectItemCaseSensitive(json_root, "message");

    // json_message_object exists, continue validating received json
    json_channel_password = cJSON_GetObjectItemCaseSensitive(json_message_object, "channel_password");
    if (cJSON_IsString(json_channel_password) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " cJSON_IsString(json_channel_password) \n");
        return FALSE;
    }

    // refuse a null password
    if (json_channel_password->valuestring == NULL_POINTER)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " json_channel_password->valuestring == NULL \n");
        return FALSE;
    }

    // check the channel id
    json_channel_id = cJSON_GetObjectItemCaseSensitive(json_message_object, "channel_id");
    if (_client_msg_channel_internal__is_channel_id_valid(json_channel_id) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " cJSON_IsNumber(json_channel_id) \n");
        return FALSE;
    }

    return TRUE;
}

/**
 * @brief checks the request fields and values
 *
 * @param cJSON* json_root -> the parsed client request
 * @param uint64 client_id -> id of the client
 *
 * @return boole -> TRUE when the request fields are valid, otherwise FALSE
 */
static boole _client_msg_channel_internal__is_json_delete_request_format_valid(cJSON *json_root, uint64 client_id)
{
    cJSON *json_channel_id = NULL_POINTER;
    cJSON *json_message_object = NULL_POINTER;

    // existence of "message" has already been checked at this point
    json_message_object = cJSON_GetObjectItemCaseSensitive(json_root, "message");

    // json_message_object exists, continue validating received json
    json_channel_id = cJSON_GetObjectItemCaseSensitive(json_message_object, "channel_id");
    if (_client_msg_channel_internal__is_channel_id_valid(json_channel_id) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " cJSON_IsNumber(json_channel_id) \n");
        return FALSE;
    }

    // refuse the root channel
    if (json_channel_id->valueint == 0)
    {
        DBG_CLIENT_MESSAGE log_info("%s %llu %s", "client : ", client_id, " root channel cannot be deleted \n");
        return FALSE;
    }

    return TRUE;
}

/**
 * @brief accepts an idle request without additional fields
 *
 * @param cJSON* json_root -> the parsed client request
 *
 * @return boole -> always TRUE
 */
static boole _client_msg_channel_internal__is_go_to_idle_mode_request_valid(cJSON *json_root)
{
    return TRUE;
}

/**
 * @brief checks the remembered channel ID before resolving missing destinations under the channel lock
 *
 * @param cJSON* json_root -> the parsed client request
 *
 * @return boole -> TRUE when the request is valid, FALSE otherwise
 */
static boole _client_msg_channel_internal__is_process_come_back_from_idle_mode_request_valid(cJSON *json_root)
{
    cJSON *json_message_object = NULL_POINTER;
    cJSON *json_channel_id = NULL_POINTER;
    uint64 channel_id = 0;

    // read the message field
    json_message_object = cJSON_GetObjectItemCaseSensitive(json_root, "message");

    // check the channel id
    json_channel_id = cJSON_GetObjectItemCaseSensitive(json_message_object, "channel_id");
    if (util__json_read_uint64(json_channel_id, MAX_CHANNEL_COUNT - 1, &channel_id) == FALSE)
    {
        DBG_CLIENT_MESSAGE log_info("%s", "_client_msg_channel_internal__is_process_come_back_from_idle_mode_request_valid cJSON_IsNumber(json_channel_id)");
        return FALSE;
    }

    return TRUE;
}
