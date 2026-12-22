// this file sends admin replies, client details, server logs, icons and groups

#include "../../core/permissions.h"
#include "../../core/channel_groups.h"
#include "server_msg.h"
#include "../../base.h"
#include "../../core/identity_store.h"
#include "../../util.h"
#include "../../clib/clib.h"
#include "../../../third-party/rxi-log/log.h"
#include "../../../third-party/zhicheng/base64.h"
#include "../../core/server_logs.h"
#include "../../memory_manager.h"

// local structs
typedef struct identity_list_entry_t
{
    char hash[MAX_PUBLIC_KEY_LENGTH];
    char username[USERNAME_MAX_LENGTH];
    uint16 groups[MAX_GROUPS_FOR_SINGLE_CLIENT];
    uint64 count;
    boole online;
} identity_list_entry_t;

// static function declarations
static char *_server_msg_administration_internal__format_identities(identity_list_entry_t *entries, uint64 count);

/**
 * @brief replies with the client details that the receiver has permission to view
 *
 * @param client_t* receiver -> client requesting the details
 * @param client_t* subject -> the client the info is about
 * @param cJSON* request -> request whose identifier is included in the reply
 *
 * @attention caller must hold at least the clients read lock
 *
 * @return void
 */
void server_msg__administration__send_client_info_to_single_client(client_t *receiver, client_t *subject, cJSON *request)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;
    cJSON *request_id = NULL_POINTER;
    uint64 now_ms = 0;
    uint64 connected_seconds = 0;
    uint64 last_action_seconds_ago = 0;

    request_id = cJSON_GetObjectItemCaseSensitive(request, "request_id");

    // count elapsed seconds
    now_ms = util__get_timestamp_ms();
    if (now_ms >= subject->timestamp_connected)
    {
        connected_seconds = (now_ms - subject->timestamp_connected) / 1000;
    }
    if (now_ms >= subject->timestamp_last_action)
    {
        last_action_seconds_ago = (now_ms - subject->timestamp_last_action) / 1000;
    }

    // create client info message
    root = server_msg__delivery__new_message("client_info", &message);

    // add the two ids
    cJSON_AddNumberToObject(message, "client_id", (double)subject->client_id);
    if (cJSON_IsNumber(request_id) && request_id->valuedouble >= 0 && request_id->valuedouble <= 2147483647.0)
    {
        cJSON_AddNumberToObject(message, "request_id", request_id->valuedouble);
    }

    // add allowed connection time
    if (permissions__is_allowed(receiver, PERMISSION_VIEW_CLIENT_CONNECTION_TIME) == TRUE)
    {
        cJSON_AddNumberToObject(message, "connected_seconds", (double)connected_seconds);
    }

    // add allowed client details
    if (permissions__is_allowed(receiver, PERMISSION_VIEW_CLIENT_DETAILS) == TRUE)
    {
        cJSON_AddNumberToObject(message, "last_action_seconds_ago", (double)last_action_seconds_ago);
        if (permissions__is_allowed(receiver, PERMISSION_VIEW_IP_ADDRESSES) == TRUE)
        {
            cJSON_AddStringToObject(message, "ip_address", &subject->ip_address[0]);
        }
        cJSON_AddStringToObject(message, "country_iso_code", server_msg__profile__country_code_to_send(subject));
        cJSON_AddStringToObject(message, "identity", &subject->public_key[0]);
    }

    // send to the receiver
    server_msg__delivery__send_json_to_client(receiver, root);
    cJSON_Delete(root);
}

/**
 * @brief sends the server icon list to one client
 *
 * @param client_t* receiver -> the client that receives it
 *
 * @attention the caller already holds the clients write lock
 *
 * @return void
 */
void server_msg__administration__send_icon_list_to_single_client(client_t *receiver)
{
    cJSON *single_client = NULL_POINTER;
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;
    cJSON *json_icons_array = NULL_POINTER;
    uint64 x = 0;

    // write the debug log
    DBG_SERVER_MESSAGE_HIGH_LVL_PERSPECTIVE log_info("%s", __func__);

    // permission system is off
    if (g_server_settings.is_permission_system_enabled == FALSE)
    {
        return;
    }

    // create icon list message
    root = server_msg__delivery__new_message("icon_list", &message);
    json_icons_array = cJSON_CreateArray();

    // create array of clients
    for (x = 0; x < MAX_ICONS; x++)
    {
        single_client = NULL_POINTER;

        // skip empty slots
        if (g_icons_array[x].is_existing == FALSE)
        {
            continue;
        }

        // add one icon
        single_client = cJSON_CreateObject();
        cJSON_AddNumberToObject(single_client, "icon_id", (double)g_icons_array[x].id);
        cJSON_AddStringToObject(single_client, "base64_icon", (g_icons_array[x].base64 != NULL_POINTER) ? g_icons_array[x].base64 : "");
        util__json_add_owned_array(json_icons_array, single_client);
    }

    // add the icon array
    util__json_add_owned_object(message, "icons", json_icons_array);

    // send to the receiver
    server_msg__delivery__send_json_to_client(receiver, root);
    cJSON_Delete(root);
}

/**
 * @brief sends the available groups to a client after login
 *
 * @param client_t* receiver -> the client that receives it
 *
 * @attention the caller holds the clients write lock
 *
 * @return void
 */
void server_msg__administration__send_group_list_to_single_client(client_t *receiver)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;
    cJSON *json_groups_array = NULL_POINTER;
    cJSON *single_group_id_object = NULL_POINTER;
    uint64 x = 0;

    // write the debug log
    DBG_SERVER_MESSAGE_HIGH_LVL_PERSPECTIVE log_info("%s", __func__);

    // permission system is off
    if (g_server_settings.is_permission_system_enabled == FALSE)
    {
        return;
    }

    // create group list message
    root = server_msg__delivery__new_message("group_list", &message);
    json_groups_array = cJSON_CreateArray();

    // create array of clients
    for (x = 0; x < MAX_GROUPS; x++)
    {
        // skip empty slots
        if (g_groups_array[x].is_existing == FALSE)
        {
            continue;
        }

        // add the group fields
        single_group_id_object = cJSON_CreateObject();
        cJSON_AddNumberToObject(single_group_id_object, "group_id", (double)g_groups_array[x].id);
        cJSON_AddStringToObject(single_group_id_object, "group_name", g_groups_array[x].name);
        cJSON_AddStringToObject(single_group_id_object, "group_type", permissions__group_type_name(g_groups_array[x].group_type));
        cJSON_AddBoolToObject(single_group_id_object, "is_default_guest", g_groups_array[x].is_default_guest == TRUE);
        cJSON_AddNumberToObject(single_group_id_object, "group_linked_icon_id", (double)g_groups_array[x].icon_id);
        util__json_add_owned_object(single_group_id_object, "has_icon", cJSON_CreateBool(g_groups_array[x].has_icon == TRUE));

        // add permissions if allowed
        if (permissions__is_allowed_in_groups(receiver, PERMISSION_VIEW_GROUP_PERMISSIONS) == TRUE)
        {
            util__json_add_owned_object(single_group_id_object, "permissions", permissions__write(&g_groups_array[x].permissions));
        }

        // add allowed group controls
        util__json_add_owned_object(single_group_id_object, "access", permissions__write_group_access(receiver, x));
        util__json_add_owned_array(json_groups_array, single_group_id_object);
    }

    // add groups and rights
    util__json_add_owned_object(message, "groups", json_groups_array);
    util__json_add_owned_object(message, "access", permissions__write_access(receiver));
    util__json_add_owned_object(message, "channel_groups", g_server_settings.is_permission_system_enabled ? channel_groups__write_catalog(permissions__is_allowed_in_groups(receiver, PERMISSION_VIEW_GROUP_PERMISSIONS)) : cJSON_CreateArray());

    // send to the receiver
    server_msg__delivery__send_json_to_client(receiver, root);
    cJSON_Delete(root);
}

/**
 * @brief copies group membership and formats the reply outside the locks
 *
 * @param uint64 receiver_id -> client requesting the list
 *
 * @attention call after releasing the clients lock
 *
 * @return void
 */
void server_msg__administration__send_identity_list_to_single_client(uint64 receiver_id)
{
    identity_list_entry_t *entries = NULL_POINTER;
    identity_list_entry_t *entry = NULL_POINTER;
    client_stored_data_t *stored = NULL_POINTER;
    client_t *receiver = NULL_POINTER;
    client_t *client = NULL_POINTER;
    char hash[BASE64_ENCODE_OUT_SIZE(32)] = { 0 };
    char *text = NULL_POINTER;
    uint64 count = 0;
    uint64 group = 0;
    uint64 i = 0;
    uint64 j = 0;

    // check the requesting session
    clib__read_lock(&g_clients_global_rwlock_guard);
    if (!base__is_current_client_request(receiver_id))
    {
        clib__unlock(&g_clients_global_rwlock_guard);
        return;
    }
    receiver = &g_clients_array[receiver_id];
    if (!permissions__is_allowed(receiver, PERMISSION_VIEW_GROUP_MEMBERS))
    {
        server_msg__administration__send_permission_denied_to_single_client(receiver, permissions__name(PERMISSION_VIEW_GROUP_MEMBERS));
        clib__unlock(&g_clients_global_rwlock_guard);
        return;
    }

    // copy visible memberships
    entries = (identity_list_entry_t *)memorymanager__allocate(MAX_CLIENT_STORED_DATA * sizeof(*entries), MEMALLOC_CLIENT_STORED_DATA_ARRAY);
    if (entries == NULL_POINTER)
    {
        clib__unlock(&g_clients_global_rwlock_guard);
        return;
    }
    clib__read_lock(&g_groups_global_rwlock_guard);
    pthread_mutex_lock(&g_client_stored_data_mutex);
    for (i = 0; i < MAX_CLIENT_STORED_DATA; i++)
    {
        stored = &g_client_stored_data[i];
        if (stored->public_key[0] == 0 || (stored->group_id_count == 0 && stored->raw_public_key[0] == 0 && stored->base64_avatar[0] == 0))
        {
            continue;
        }
        entry = &entries[count++];
        entry->count = 0;
        entry->online = FALSE;
        clib__string_copy(entry->hash, sizeof(entry->hash), stored->public_key);
        clib__string_copy(entry->username, sizeof(entry->username), stored->username);
        if (!g_server_settings.is_permission_system_enabled)
        {
            continue;
        }
        for (j = 0; j < stored->group_id_count && j < MAX_GROUPS_FOR_SINGLE_CLIENT; j++)
        {
            group = stored->group_ids[j];
            if (group < MAX_GROUPS && group != g_guest_group_id && g_groups_array[group].is_existing)
            {
                entry->groups[entry->count++] = (uint16)group;
            }
        }
        if (entry->count == 0 && g_guest_group_id < MAX_GROUPS)
        {
            entry->groups[entry->count++] = (uint16)g_guest_group_id;
        }
    }
    pthread_mutex_unlock(&g_client_stored_data_mutex);
    clib__unlock(&g_groups_global_rwlock_guard);

    // hash each client once
    for (i = 0; count != 0 && i < g_server_settings.max_client_count; i++)
    {
        client = &g_clients_array[i];
        if (!client->is_existing || !client->is_authenticated || client->is_music_bot || client->public_key[0] == 0)
        {
            continue;
        }
        util__hash_password_to_base64(client->public_key, hash, sizeof(hash));
        for (j = 0; j < count; j++)
        {
            if (!entries[j].online && clib__is_string_equal(hash, entries[j].hash))
            {
                entries[j].online = TRUE;
            }
        }
    }
    clib__unlock(&g_clients_global_rwlock_guard);

    // format without locks
    text = _server_msg_administration_internal__format_identities(entries, count);
    memorymanager__free((nuint)entries);
    if (text == NULL_POINTER)
    {
        return;
    }

    // recheck access before delivery
    clib__read_lock(&g_clients_global_rwlock_guard);
    if (base__is_current_client_request(receiver_id) && permissions__is_allowed(&g_clients_array[receiver_id], PERMISSION_VIEW_GROUP_MEMBERS))
    {
        server_msg__delivery__send_text_to_client(&g_clients_array[receiver_id], text);
    }
    clib__unlock(&g_clients_global_rwlock_guard);
    DBG_SERVER_MESSAGE log_info("Identity list processing completed");
    cJSON_free(text);
}

/**
 * @brief asks the administrator to change the initial password
 *
 * @param client_t* receiver -> the client to notify
 *
 * @return void
 */
void server_msg__administration__send_force_admin_password_change_to_single_client(client_t *receiver)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;

    // create password change message
    root = server_msg__delivery__new_message("force_admin_password_change", &message);

    // send to the receiver
    DBG_SERVER_MESSAGE log_info("Requesting a change of the setup password");
    server_msg__delivery__send_json_to_client(receiver, root);
    cJSON_Delete(root);
}

/**
 * @brief sends an access denied message to a single client
 *
 * @param client_t* receiver -> client whose request was refused
 * @param const char* reason -> explanation to display or NULL for insufficient permissions
 *
 * @attention the caller holds at least the clients read lock
 *
 * @return void
 */
void server_msg__administration__send_access_denied_to_single_client(client_t *receiver, const char *reason)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;

    // check the receiver
    if (receiver == NULL_POINTER || receiver->is_existing == FALSE || receiver->is_authenticated == FALSE)
    {
        return;
    }

    // create access denied message
    root = server_msg__delivery__new_message("access_denied", &message);

    // write the debug log
    DBG_SERVER_MESSAGE_HIGH_LVL_PERSPECTIVE log_info("%s", __func__);

    // add reason or default
    cJSON_AddStringToObject(message, "reason", reason != NULL_POINTER && reason[0] != 0 ? reason : "Insufficient permissions.");

    // send to the receiver
    server_msg__delivery__send_json_to_client(receiver, root);
    cJSON_Delete(root);
}

/**
 * @brief reports the permission or power that blocked a request
 *
 * @param client_t* receiver -> client whose request was refused
 * @param cstring permission -> wire name of the permission or power, such as "send_pokes" or "poke_power"
 *
 * @attention the caller holds the clients lock
 *
 * @return void
 */
void server_msg__administration__send_permission_denied_to_single_client(client_t *receiver, cstring permission)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;

    // check the receiver
    if (receiver == NULL_POINTER || receiver->is_existing == FALSE || receiver->is_authenticated == FALSE)
    {
        return;
    }

    // create the message
    root = server_msg__delivery__new_message("access_denied", &message);

    // debug log
    DBG_SERVER_MESSAGE_HIGH_LVL_PERSPECTIVE log_info("%s", __func__);

    // add the fields
    cJSON_AddStringToObject(message, "reason", "Insufficient permissions.");
    if (permission != NULL_POINTER && permission[0] != 0)
    {
        cJSON_AddStringToObject(message, "permission", permission);
    }

    // send and free
    server_msg__delivery__send_json_to_client(receiver, root);
    cJSON_Delete(root);
}

/**
 * @brief sends the complete log with the fields the reader may view
 *
 * @param client_t* receiver -> borrowed client requesting the server log
 *
 * @attention the caller holds the clients lock and checks log access
 *
 * @return void
 */
void server_msg__administration__send_admin_log_to_single_client(client_t *receiver)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;
    char *text = NULL_POINTER;
    boole show_addresses = FALSE;
    boole queued = FALSE;

    // check address visibility
    show_addresses = permissions__is_allowed(receiver, PERMISSION_VIEW_IP_ADDRESSES);
    root = server_msg__delivery__new_message("admin_log", &message);
    if (cJSON_IsString(cJSON_GetObjectItemCaseSensitive(message, "type")) && util__json_add_owned_object(message, "lines", server_logs__build_json_array(show_addresses)))
    {
        text = cJSON_PrintUnformatted(root);
    }
    util__json_delete_secure(root);

    // queue the complete log
    if (text != NULL_POINTER)
    {
        queued = server_msg__delivery__queue_text_to_client(receiver, text);
        clib__null_memory(text, clib__strlen(text));
        cJSON_free(text);
    }
    if (!queued)
    {
        DBG_SERVER_LOGS log_error("Unable to send the complete server log");
        server_msg__moderation__send_result(receiver, "Could not load the complete server log. Please retry.", FALSE);
    }
}

/**
 * @brief broadcasts a group added to client event to all clients
 *
 * @param client_t* subject -> the client that received the group
 * @param uint64 group_id -> id of the group added
 *
 * @return void
 */
void server_msg__administration__send_add_group_to_client_event_to_all_clients(client_t *subject, uint64 group_id)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;

    // write the debug log
    DBG_SERVER_MESSAGE_HIGH_LVL_PERSPECTIVE log_info("%s", __func__);

    // permission system is off
    if (g_server_settings.is_permission_system_enabled == FALSE)
    {
        return;
    }

    // create group added message
    root = server_msg__delivery__new_message("group_add_to_client", &message);

    // add group and client
    cJSON_AddNumberToObject(message, "group_id", group_id);
    cJSON_AddNumberToObject(message, "client_id", (double)subject->client_id);

    // send to all clients
    server_msg__delivery__send_json_to_all_clients(root, NULL_POINTER);

    // free the message
    cJSON_Delete(root);
}

/**
 * @brief broadcasts a group removed from client event to all clients
 *
 * @param client_t* subject -> the client that lost the group
 * @param uint64 group_id -> id of the group removed
 *
 * @return void
 */
void server_msg__administration__send_remove_group_from_client_event_to_all_clients(client_t *subject, uint64 group_id)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;

    // write the debug log
    DBG_SERVER_MESSAGE_HIGH_LVL_PERSPECTIVE log_info("%s", __func__);

    // permission system is off
    if (g_server_settings.is_permission_system_enabled == FALSE)
    {
        return;
    }

    // create group removed message
    root = server_msg__delivery__new_message("remove_group_from_client", &message);

    // add group and client
    cJSON_AddNumberToObject(message, "group_id", group_id);
    cJSON_AddNumberToObject(message, "client_id", (double)subject->client_id);

    // send to all clients
    server_msg__delivery__send_json_to_all_clients(root, NULL_POINTER);

    // free the message
    cJSON_Delete(root);
}

/**
 * @brief broadcasts a new icon added event to all clients
 *
 * @param uint64 new_icon_id -> id of the new icon
 * @param char* icon_base64_value -> base64 encoded icon image
 *
 * @return void
 */
void server_msg__administration__send_add_new_icon_event_to_all_clients(uint64 new_icon_id, char *icon_base64_value)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;

    // write the debug log
    DBG_SERVER_MESSAGE_HIGH_LVL_PERSPECTIVE log_info("%s", __func__);

    // create icon added message
    root = server_msg__delivery__new_message("icon_add", &message);

    // add id and image
    cJSON_AddNumberToObject(message, "icon_id", new_icon_id);
    cJSON_AddStringToObject(message, "base64_icon", icon_base64_value);

    // send to all clients
    server_msg__delivery__send_json_to_all_clients(root, NULL_POINTER);

    // free the message
    cJSON_Delete(root);
}

/**
 * @brief broadcasts a group deleted from pool event to all clients
 *
 * @param uint64 group_id -> id of the group that was deleted
 *
 * @return void
 */
void server_msg__administration__send_remove_group_event_to_all_clients(uint64 group_id)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;

    // write the debug log
    DBG_SERVER_MESSAGE_HIGH_LVL_PERSPECTIVE log_info("%s", __func__);

    // create group deleted message
    root = server_msg__delivery__new_message("group_delete", &message);

    // add the group id
    cJSON_AddNumberToObject(message, "group_id", group_id);

    // send to all clients
    server_msg__delivery__send_json_to_all_clients(root, NULL_POINTER);

    // free the message
    cJSON_Delete(root);
}

/**
 * @brief broadcasts an icon deleted from pool event to all clients
 *
 * @param uint64 icon_id -> id of the icon that was deleted
 *
 * @return void
 */
void server_msg__administration__send_remove_icon_event_to_all_clients(uint64 icon_id)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;

    // write the debug log
    DBG_SERVER_MESSAGE_HIGH_LVL_PERSPECTIVE log_info("%s", __func__);

    // create icon deleted message
    root = server_msg__delivery__new_message("icon_delete", &message);

    // add the icon id
    cJSON_AddNumberToObject(message, "icon_id", icon_id);

    // send to all clients
    server_msg__delivery__send_json_to_all_clients(root, NULL_POINTER);

    // free the message
    cJSON_Delete(root);
}

/**
 * @brief broadcasts a group icon changed event to all clients
 *
 * @param uint64 group_id -> id of the group whose icon changed
 * @param boole has_icon -> whether the group now has an icon
 * @param uint64 icon_id -> the group's icon id (meaningful only when has_icon is TRUE)
 *
 * @return void
 */
void server_msg__administration__send_group_icon_changed_event_to_all_clients(uint64 group_id, boole has_icon, uint64 icon_id)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;

    // write the debug log
    DBG_SERVER_MESSAGE_HIGH_LVL_PERSPECTIVE log_info("%s", __func__);

    // create icon changed message
    root = server_msg__delivery__new_message("group_icon_changed", &message);

    // add group and icon
    cJSON_AddNumberToObject(message, "group_id", group_id);
    util__json_add_owned_object(message, "has_icon", cJSON_CreateBool(has_icon == TRUE));
    cJSON_AddNumberToObject(message, "group_linked_icon_id", icon_id);

    // send to all clients
    server_msg__delivery__send_json_to_all_clients(root, NULL_POINTER);

    // free the message
    cJSON_Delete(root);
}

/**
 * @brief broadcasts a new group created event to all clients
 *
 * @param uint64 group_id -> id of the new group
 * @param char* group_name -> name of the new group
 * @param uint64 group_linked_icon_id -> id of the icon linked to the group
 * @param boole has_icon -> TRUE when the group really has an icon, sent as a bool so the client knows whether group_linked_icon_id is meaningful
 *
 * @return void
 */
void server_msg__administration__send_create_new_group_event_to_all_clients(uint64 group_id, char *group_name, uint64 group_linked_icon_id, boole has_icon)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;

    // write the debug log
    DBG_SERVER_MESSAGE_HIGH_LVL_PERSPECTIVE log_info("%s", __func__);

    // create new group message
    root = server_msg__delivery__new_message("group_add", &message);

    // add the group fields
    cJSON_AddNumberToObject(message, "group_id", group_id);
    cJSON_AddStringToObject(message, "group_name", group_name);
    cJSON_AddStringToObject(message, "group_type", permissions__group_type_name(g_groups_array[group_id].group_type));
    cJSON_AddBoolToObject(message, "is_default_guest", g_groups_array[group_id].is_default_guest == TRUE);
    cJSON_AddNumberToObject(message, "group_linked_icon_id", group_linked_icon_id);
    util__json_add_owned_object(message, "has_icon", cJSON_CreateBool(has_icon == TRUE));

    // send to all clients
    server_msg__delivery__send_json_to_all_clients(root, NULL_POINTER);

    // free the message
    cJSON_Delete(root);
}

/**
 * @brief tells the editor whether group changes were saved to disk
 *
 * @param client_t* receiver -> borrowed editor connection
 * @param uint64 request_id -> save ID supplied by the editor
 * @param boole saved -> TRUE when the settings file was replaced
 * @param boole sync_failed -> TRUE when the directory sync failed after replacement
 *
 * @attention the caller holds the clients lock
 *
 * @return void
 */
void server_msg__administration__send_groups_saved(client_t *receiver, uint64 request_id, boole saved, boole sync_failed)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;

    // include the request ID
    root = server_msg__delivery__new_message("groups_saved", &message);
    if (root != NULL_POINTER && cJSON_AddNumberToObject(message, "request_id", (double)request_id) && cJSON_AddBoolToObject(message, "saved", saved) && cJSON_AddBoolToObject(message, "sync_failed", sync_failed))
    {
        DBG_SERVER_MESSAGE_HIGH_LVL_PERSPECTIVE log_info("%s", __func__);
        server_msg__delivery__send_json_to_client(receiver, root);
    }
    cJSON_Delete(root);
}

/**
 * @brief tells connected clients that a group's permissions changed
 *
 * @param uint64 group_id -> changed group
 *
 * @attention the caller holds the clients and groups locks
 *
 * @return void
 */
void server_msg__administration__send_group_permissions_changed(uint64 group_id)
{
    cJSON *message = NULL_POINTER;
    cJSON *root = NULL_POINTER;
    server_msg_shared_text_t *shared = NULL_POINTER;
    uint64 i = 0;

    root = server_msg__delivery__new_message("group_permissions_changed", &message);

    // add id and permissions
    cJSON_AddNumberToObject(message, "group_id", (double)group_id);
    util__json_add_owned_object(message, "permissions", permissions__write(&g_groups_array[group_id].permissions));

    shared = server_msg__delivery__prepare_shared_text(root);
    if (shared == NULL_POINTER)
    {
        cJSON_Delete(root);
        return;
    }

    // send to allowed clients
    for (i = 0; i < (uint64)g_server_settings.max_client_count; i++)
    {
        if (permissions__is_allowed_in_groups(&g_clients_array[i], PERMISSION_VIEW_GROUP_PERMISSIONS) == TRUE)
        {
            server_msg__delivery__queue_shared_text(&g_clients_array[i], shared, FALSE);
        }
    }

    // free the message
    server_msg__delivery__release_shared_text(shared);
    cJSON_Delete(root);
}

/**
 * @brief tells a client whether it currently has admin access, even when groups are disabled
 *
 * @param client_t* receiver -> authenticated client receiving its own status
 *
 * @return void
 */
void server_msg__administration__send_admin_status_to_single_client(client_t *receiver)
{
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;

    // build admin status message
    root = server_msg__delivery__new_message("admin_status", &message);
    cJSON_AddBoolToObject(message, "is_admin", receiver->is_admin);

    // send to the receiver
    server_msg__delivery__send_json_to_client(receiver, root);
    cJSON_Delete(root);
}

/**
 * @brief refreshes group controls and current rights after a membership change
 *
 * @param client_t* receiver -> client being updated
 *
 * @attention the caller holds only the clients lock
 *
 * @return void
 */
void server_msg__administration__send_permission_update_to_single_client(client_t *receiver)
{
    // check the receiver
    if (receiver == NULL_POINTER || receiver->is_existing == FALSE || receiver->is_authenticated == FALSE || receiver->is_music_bot == TRUE)
    {
        return;
    }

    // update key, send groups
    clib__read_lock(&g_groups_global_rwlock_guard);
    identity_store__update_offline_public_key(receiver);
    server_msg__administration__send_group_list_to_single_client(receiver);
    clib__unlock(&g_groups_global_rwlock_guard);
}

/**
 * @brief refreshes connected clients after group permissions change
 *
 * @attention the caller must hold only the clients lock
 *
 * @return void
 */
void server_msg__administration__send_permission_updates_to_all_clients(void)
{
    uint64 i = 0;

    // update every client
    DBG_SERVER_MESSAGE log_info("Refreshing permissions for connected clients");
    for (i = 0; i < (uint64)g_server_settings.max_client_count; i++)
    {
        server_msg__administration__send_permission_update_to_single_client(&g_clients_array[i]);
    }
}

/**
 * @brief formats a private copy of the group membership list
 *
 * @param identity_list_entry_t* entries -> Visible members and their groups
 * @param uint64 count -> Number of members
 *
 * @return char* -> Owned JSON text or NULL_POINTER on failure
 */
static char *_server_msg_administration_internal__format_identities(identity_list_entry_t *entries, uint64 count)
{
    cJSON *message = NULL_POINTER;
    cJSON *root = NULL_POINTER;
    cJSON *rows = NULL_POINTER;
    cJSON *row = NULL_POINTER;
    cJSON *groups = NULL_POINTER;
    char *text = NULL_POINTER;
    uint64 i = 0;
    uint64 j = 0;

    // build the reply
    root = server_msg__delivery__new_message("identity_list", &message);
    if (root == NULL_POINTER || message == NULL_POINTER)
    {
        goto done;
    }
    rows = cJSON_AddArrayToObject(message, "identities");
    if (rows == NULL_POINTER)
    {
        goto done;
    }
    for (i = 0; i < count; i++)
    {
        row = cJSON_CreateObject();
        if (!util__json_add_owned_array(rows, row))
        {
            goto done;
        }
        if (!cJSON_AddStringToObject(row, "public_key_hash", entries[i].hash) || !cJSON_AddStringToObject(row, "username", entries[i].username) || !cJSON_AddBoolToObject(row, "is_online", entries[i].online))
        {
            goto done;
        }
        groups = cJSON_AddArrayToObject(row, "group_ids");
        if (groups == NULL_POINTER)
        {
            goto done;
        }
        for (j = 0; j < entries[i].count; j++)
        {
            if (!util__json_add_owned_array(groups, cJSON_CreateNumber(entries[i].groups[j])))
            {
                goto done;
            }
        }
    }
    text = cJSON_PrintUnformatted(root);
done:
    cJSON_Delete(root);
    return text;
}
