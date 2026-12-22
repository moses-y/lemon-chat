// this file sends the server emoji names and requested images to connected clients

#include "../../util.h"
#include "server_msg.h"
#include "../../core/emojis.h"
#include "../../../third-party/rxi-log/log.h"

/**
 * @brief sends emoji names without loading their images into the client's chat
 *
 * @param client_t* receiver -> connected client receiving the list
 *
 * @attention the caller holds the clients lock
 *
 * @return void
 */
void server_msg__emojis__send_list(client_t *receiver)
{
    cJSON *message = NULL_POINTER;
    cJSON *root = NULL_POINTER;
    cJSON *emojis = NULL_POINTER;

    emojis = emojis__catalogue();

    // report the missing list
    if (emojis == NULL_POINTER)
    {
        server_msg__emojis__send_error(receiver, "load_server_emojis", "There is not enough memory to send the emoji list.", NULL_POINTER);
        return;
    }

    // build emoji list message
    root = server_msg__delivery__new_message("server_emoji_list", &message);
    if (root == NULL_POINTER || !util__json_add_owned_object(message, "emojis", emojis))
    {
        cJSON_Delete(emojis);
        cJSON_Delete(root);
        return;
    }

    // send to the receiver
    server_msg__delivery__send_json_to_client(receiver, root);
    cJSON_Delete(root);
}

/**
 * @brief sends one requested image or reports that it no longer exists
 *
 * @param client_t* receiver -> connected client receiving the image
 * @param cstring id -> stable emoji identifier
 *
 * @attention the caller holds the clients lock
 *
 * @return void
 */
void server_msg__emojis__send_image(client_t *receiver, cstring id)
{
    cJSON *image = NULL_POINTER;
    cJSON *root = NULL_POINTER;

    image = emojis__image(id);

    // report the missing emoji
    if (image == NULL_POINTER)
    {
        server_msg__emojis__send_error(receiver, "load_server_emoji", "This emoji is no longer available.", id);
        return;
    }

    // build emoji image message
    root = cJSON_CreateObject();
    if (root == NULL_POINTER || cJSON_AddStringToObject(image, "type", "server_emoji_image") == NULL_POINTER || !util__json_add_owned_object(root, "message", image))
    {
        cJSON_Delete(image);
        cJSON_Delete(root);
        return;
    }

    // send to the receiver
    server_msg__delivery__send_json_to_client(receiver, root);
    cJSON_Delete(root);
}

/**
 * @brief announces an added image by name so clients can request it when needed
 *
 * @param cstring id -> new stable identifier
 * @param cstring name -> emoji name
 *
 * @attention the caller holds the clients lock
 *
 * @return void
 */
void server_msg__emojis__send_added(cstring id, cstring name)
{
    cJSON *message = NULL_POINTER;
    cJSON *root = NULL_POINTER;

    root = server_msg__delivery__new_message("server_emoji_added", &message);

    // add id and name
    cJSON_AddStringToObject(message, "id", id);
    cJSON_AddStringToObject(message, "name", name);

    // send to all clients
    server_msg__delivery__send_json_to_all_clients(root, NULL_POINTER);
    cJSON_Delete(root);
}

/**
 * @brief removes a deleted emoji from connected clients' choices
 *
 * @param cstring id -> deleted identifier
 *
 * @attention the caller holds the clients lock
 *
 * @return void
 */
void server_msg__emojis__send_deleted(cstring id)
{
    cJSON *message = NULL_POINTER;
    cJSON *root = NULL_POINTER;

    root = server_msg__delivery__new_message("server_emoji_deleted", &message);

    // add the emoji id
    cJSON_AddStringToObject(message, "emoji_id", id);

    // send to all clients
    server_msg__delivery__send_json_to_all_clients(root, NULL_POINTER);
    cJSON_Delete(root);
}

/**
 * @brief reports an emoji request failure so the client can stop waiting
 *
 * @param client_t* receiver -> client that sent the request
 * @param cstring operation -> request message type
 * @param cstring reason -> explanation shown by the client
 * @param cstring id -> optional emoji identifier
 *
 * @attention the caller holds the clients lock
 *
 * @return void
 */
void server_msg__emojis__send_error(client_t *receiver, cstring operation, cstring reason, cstring id)
{
    cJSON *message = NULL_POINTER;
    cJSON *root = NULL_POINTER;

    DBG_SERVER_MESSAGE log_info("Reporting a failed emoji request");
    root = server_msg__delivery__new_message("server_emoji_error", &message);

    // add operation, reason, id
    cJSON_AddStringToObject(message, "operation", operation);
    cJSON_AddStringToObject(message, "reason", reason);
    if (emojis__is_id_valid(id) != FALSE)
    {
        cJSON_AddStringToObject(message, "emoji_id", id);
    }

    // send to the receiver
    server_msg__delivery__send_json_to_client(receiver, root);
    cJSON_Delete(root);
}
