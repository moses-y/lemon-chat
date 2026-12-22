// this file builds and queues encrypted protocol messages

#include "clib.h"
#include "session/session_internal.h"
#include "msg/client/client_msg.h"
#include "msg/server/server_msg.h"
#include "platform/system.h"
#include "mbedtls/platform_util.h"

/**
 * @brief attempts one bounded attachment write without waiting on a full socket queue
 *
 * @param desktop_session_t* session -> sole protocol sender
 * @param cJSON* message -> consumed inner message on every path
 *
 * @return boole -> TRUE when queued, otherwise FALSE to retry later
 */
boole client_msg__delivery__try_send(desktop_session_t *session, cJSON *message)
{
    cJSON *root = NULL_POINTER;
    char *json = NULL_POINTER;
    char *wire = NULL_POINTER;
    boole sent = FALSE;

    root = cJSON_CreateObject();

    // wrap, encrypt and send
    if (root && message && cJSON_AddItemToObject(root, "message", message))
    {
        json = cJSON_PrintUnformatted(root);
        wire = json ? crypto_session__encrypt(session->crypto, json) : NULL_POINTER;
        sent = wire && desktop_transport__send(session->transport, wire, clib__strlen(wire));
    }
    else
    {
        crypto_session__free_json(message);
    }

    // free the buffers
    crypto_session__free_json(root);
    crypto_session__free_text(json);
    crypto_session__free_text(wire);
    return sent;
}

/**
 * @brief creates the owned inner message object
 *
 * @param const char* type -> new control or protocol message type
 *
 * @return cJSON* -> owned inner message, or NULL_POINTER on allocation failure
 */
cJSON *client_msg__delivery__new_message(const char *type)
{
    cJSON *message = NULL_POINTER;

    message = cJSON_CreateObject();

    // add the message type
    if (message && !cJSON_AddStringToObject(message, "type", type))
    {
        DBG_DESKTOP_LOG("Message type allocation failed");

        crypto_session__free_json(message);
        message = NULL_POINTER;
    }
    return message;
}

/**
 * @brief consumes a complete message, encrypts it and sends it from the sole sending worker
 *
 * @param desktop_session_t* session -> session managed by the worker
 * @param cJSON* message -> outgoing message consumed even on failure
 * @param boole complete -> nonzero when all required outgoing fields were allocated
 *
 * @return boole -> TRUE when the transport accepted the message
 */
boole client_msg__delivery__send(desktop_session_t *session, cJSON *message, boole complete)
{
    cJSON *root = NULL_POINTER;
    char *json = NULL_POINTER;
    char *wire = NULL_POINTER;
    uint64 deadline = 0;
    boole sent = FALSE;

    // set the send deadline
    root = cJSON_CreateObject();
    deadline = desktop_system__milliseconds() + 2000;

    // wrap and encrypt message
    if (!complete || !root || !message || !cJSON_AddItemToObject(root, "message", message))
    {
        crypto_session__free_json(message);
    }
    else
    {
        json = cJSON_PrintUnformatted(root);
        wire = json ? crypto_session__encrypt(session->crypto, json) : NULL_POINTER;
    }

    // send until the deadline
    while (wire && !desktop_session__stopping(session) && desktop_system__milliseconds() < deadline)
    {
        sent = desktop_transport__send(session->transport, wire, clib__strlen(wire));
        if (sent)
        {
            break;
        }
        desktop_system__sleep(5);
    }

    // free the buffers
    crypto_session__free_text(wire);
    crypto_session__free_text(json);
    crypto_session__free_json(root);

    // report the failure
    if (!sent && !desktop_session__stopping(session))
    {
        DBG_DESKTOP_LOG("Protocol message delivery failed");

        desktop_session__detail(session, "Could not send a complete protocol message. Disconnected.", 1);
    }
    return sent;
}
