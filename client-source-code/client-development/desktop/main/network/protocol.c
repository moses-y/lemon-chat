// this file checks received JSON envelopes and reads their message types

#include "network/protocol.h"
#include "clib.h"
#include "cJSON.h"

/**
 * @brief parses one bounded JSON value without accepting hidden string suffixes or trailing data
 *
 * @param const char* bytes -> exactly size readable bytes. No terminator is required
 * @param uint64 size -> JSON byte count, excluding any terminator
 * @param uint64 limit -> caller's existing message size limit
 * @param uint64 maximum_depth -> caller's existing nesting limit
 *
 * @return struct cJSON* -> owned tree, or NULL_POINTER for invalid or excessive input
 */
struct cJSON *desktop_protocol__parse_json(const char *bytes, uint64 size, uint64 limit, uint64 maximum_depth)
{
    cJSON *root = NULL_POINTER;
    const char *end = NULL_POINTER;
    uint64 index = 0;
    uint64 depth = 0;
    boole quoted = FALSE;
    boole escaped = FALSE;

    // check arguments
    if (!bytes || !size || size > limit || limit > 40ULL * 1024 * 1024 || !maximum_depth || maximum_depth > CJSON_NESTING_LIMIT)
    {
        return NULL_POINTER;
    }

    // check the JSON structure
    for (index = 0; index < size; index++)
    {
        // refuse control characters
        if (!bytes[index] || ((ubyte)bytes[index] < 32 && (quoted || (bytes[index] != ' ' && bytes[index] != '\t' && bytes[index] != '\r' && bytes[index] != '\n'))))
        {
            return NULL_POINTER;
        }

        // read one character
        if (quoted)
        {
            if (escaped)
            {
                // refuse escaped zero character
                if (size - index >= 5 && clib__strncmp(bytes + index, "u0000", 5) == 0)
                {
                    return NULL_POINTER;
                }
                escaped = FALSE;
            }
            else if (bytes[index] == '\\')
            {
                escaped = TRUE;
            }
            else if (bytes[index] == '"')
            {
                quoted = FALSE;
            }
        }
        else if (bytes[index] == '"')
        {
            // a string starts
            quoted = TRUE;
        }
        else if (bytes[index] == '{' || bytes[index] == '[')
        {
            // limit the depth
            if (++depth > maximum_depth)
            {
                return NULL_POINTER;
            }
        }
        else if (bytes[index] == '}' || bytes[index] == ']')
        {
            // refuse unmatched closing bracket
            if (!depth)
            {
                return NULL_POINTER;
            }
            depth--;
        }
    }

    // refuse unclosed structure
    if (quoted || depth)
    {
        return NULL_POINTER;
    }

    // read the JSON
    root = cJSON_ParseWithLengthOpts(bytes, size, &end, FALSE);
    if (!root)
    {
        return NULL_POINTER;
    }

    // refuse trailing data
    while (end < bytes + size && (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n'))
    {
        end++;
    }
    if (end != bytes + size)
    {
        cJSON_Delete(root);
        return NULL_POINTER;
    }
    return root;
}

/**
 * @brief reads the message type from a bounded JSON envelope
 *
 * @param const char* bytes -> complete JSON bytes
 * @param uint64 size -> JSON byte count
 * @param char* type -> destination for the message type
 * @param uint64 capacity -> destination byte capacity
 *
 * @return boole -> TRUE when a nonempty type fits in the output buffer
 */
boole desktop_protocol__message_type(const char *bytes, uint64 size, char *type, uint64 capacity)
{
    boole valid = FALSE;
    cJSON *root = NULL_POINTER;
    cJSON *message = NULL_POINTER;
    cJSON *field = NULL_POINTER;

    valid = FALSE;

    // clear the output
    if (type && capacity)
    {
        clib__null_memory(type, capacity);
    }

    // check arguments
    if (!bytes || !size || size > DESKTOP_MESSAGE_LIMIT || !type || !capacity || clib__memchr(bytes, 0, size))
    {
        return FALSE;
    }

    // read the message type
    root = desktop_protocol__parse_json(bytes, size, DESKTOP_MESSAGE_LIMIT, CJSON_NESTING_LIMIT);
    if (cJSON_IsObject(root))
    {
        message = cJSON_GetObjectItemCaseSensitive(root, "message");
        field = cJSON_GetObjectItemCaseSensitive(message, "type");
        if (cJSON_IsObject(message) && cJSON_IsString(field) && field->valuestring[0])
        {
            valid = clib__string_copy(type, capacity, field->valuestring);
        }
    }

    // free the JSON
    cJSON_Delete(root);
    return valid;
}
