// this file handles requests to view, upload and delete server emojis

#include "../../clib/clib.h"
#include "client_msg.h"
#include "../server/server_msg.h"
#include "../../core/emojis.h"
#include "../../core/permissions.h"
#include "../../base.h"
#include "../../clib/clib_rwlock.h"
#include <string.h>
#include "../../../third-party/rxi-log/log.h"

// static function declarations
static void _client_msg_emojis_internal__process(cJSON *json_root, uint64 client_id, ws_cli_conn_t *socket, cstring operation);

/**
 * @brief handles a request for available server emoji names
 *
 * @param cJSON* json_root -> Parsed request
 * @param uint64 client_id -> Requesting client slot
 * @param ws_cli_conn_t* socket -> Connection that sent the request
 *
 * @return void
 */
void client_msg__emojis__process_list(cJSON *json_root, uint64 client_id, ws_cli_conn_t *socket)
{
    _client_msg_emojis_internal__process(json_root, client_id, socket, "load_server_emojis");
}

/**
 * @brief handles a request for one server emoji image
 *
 * @param cJSON* json_root -> Parsed request
 * @param uint64 client_id -> Requesting client slot
 * @param ws_cli_conn_t* socket -> Connection that sent the request
 *
 * @return void
 */
void client_msg__emojis__process_image(cJSON *json_root, uint64 client_id, ws_cli_conn_t *socket)
{
    _client_msg_emojis_internal__process(json_root, client_id, socket, "load_server_emoji");
}

/**
 * @brief handles an administrator's named image upload
 *
 * @param cJSON* json_root -> Parsed request
 * @param uint64 client_id -> Requesting client slot
 * @param ws_cli_conn_t* socket -> Connection that sent the request
 *
 * @return void
 */
void client_msg__emojis__process_upload(cJSON *json_root, uint64 client_id, ws_cli_conn_t *socket)
{
    _client_msg_emojis_internal__process(json_root, client_id, socket, "upload_server_emoji");
}

/**
 * @brief handles an administrator's request to delete an emoji
 *
 * @param cJSON* json_root -> Parsed request
 * @param uint64 client_id -> Requesting client slot
 * @param ws_cli_conn_t* socket -> Connection that sent the request
 *
 * @return void
 */
void client_msg__emojis__process_delete(cJSON *json_root, uint64 client_id, ws_cli_conn_t *socket)
{
    _client_msg_emojis_internal__process(json_root, client_id, socket, "delete_server_emoji");
}

/**
 * @brief checks the connection and permissions before handling an emoji request
 *
 * @param cJSON* json_root -> Parsed request
 * @param uint64 client_id -> client slot that received the request
 * @param ws_cli_conn_t* socket -> Connection that sent the request
 * @param cstring operation -> request message type
 *
 * @return void
 */
static void _client_msg_emojis_internal__process(cJSON *json_root, uint64 client_id, ws_cli_conn_t *socket, cstring operation)
{
    cJSON *message = NULL_POINTER;
    cJSON *id = NULL_POINTER;
    cJSON *name = NULL_POINTER;
    cJSON *base64 = NULL_POINTER;
    client_t *client = NULL_POINTER;
    cstring error = NULL_POINTER;
    cstring requested_id = NULL_POINTER;
    char new_id[33] = { 0 };
    boole editing = FALSE;

    message = cJSON_GetObjectItemCaseSensitive(json_root, "message");
    id = cJSON_GetObjectItemCaseSensitive(message, "emoji_id");
    name = cJSON_GetObjectItemCaseSensitive(message, "name");
    base64 = cJSON_GetObjectItemCaseSensitive(message, "base64");
    requested_id = cJSON_IsString(id) ? id->valuestring : NULL_POINTER;
    editing = (boole)(clib__strcmp(operation, "upload_server_emoji") == 0 || clib__strcmp(operation, "delete_server_emoji") == 0);

    // check the client id
    if (client_id >= g_server_settings.max_client_count)
    {
        return;
    }

    // lock the clients
    if (editing)
    {
        clib__write_lock(&g_clients_global_rwlock_guard);
    }
    else
    {
        clib__read_lock(&g_clients_global_rwlock_guard);
    }

    // check the sender state
    client = &g_clients_array[client_id];
    if (base__is_current_client_request(client_id) == FALSE || client->is_existing == FALSE || client->is_authenticated == FALSE || client->p_ws_connection != socket)
    {
        clib__unlock(&g_clients_global_rwlock_guard);
        return;
    }

    // check the edit permission
    if (editing && permissions__is_allowed(client, clib__strcmp(operation, "upload_server_emoji") == 0 ? PERMISSION_UPLOAD_EMOJIS : PERMISSION_DELETE_EMOJIS) == FALSE)
    {
        server_msg__administration__send_permission_denied_to_single_client(client, permissions__name(clib__strcmp(operation, "upload_server_emoji") == 0 ? PERMISSION_UPLOAD_EMOJIS : PERMISSION_DELETE_EMOJIS));
        server_msg__emojis__send_error(client, operation, "Insufficient permissions.", requested_id);
    }
    else if (editing && !emojis__is_restore_complete())
    {
        server_msg__emojis__send_error(client, operation, "Emoji edits are disabled because the saved list could not be fully restored.", requested_id);
    }
    else if (clib__strcmp(operation, "load_server_emojis") == 0)
    {
        server_msg__emojis__send_list(client);
    }
    else if (clib__strcmp(operation, "load_server_emoji") == 0)
    {
        server_msg__emojis__send_image(client, requested_id);
    }
    else if (clib__strcmp(operation, "delete_server_emoji") == 0)
    {
        // delete the emoji
        if (emojis__remove(requested_id) != FALSE)
        {
            DBG_CLIENT_MESSAGE log_info("Server emoji removed");
            server_msg__emojis__send_deleted(requested_id);
        }
        else
        {
            server_msg__emojis__send_error(client, operation, "This emoji is no longer available.", requested_id);
        }
    }
    else
    {
        // add the new emoji
        error = emojis__add(cJSON_IsString(name) ? name->valuestring : NULL_POINTER, cJSON_IsString(base64) ? base64->valuestring : NULL_POINTER, new_id);
        if (error != NULL_POINTER)
        {
            server_msg__emojis__send_error(client, operation, error, NULL_POINTER);
        }
        else
        {
            DBG_CLIENT_MESSAGE log_info("Server emoji added");
            server_msg__emojis__send_added(new_id, name->valuestring);
        }
    }

    // unlock the clients
    clib__unlock(&g_clients_global_rwlock_guard);
}
