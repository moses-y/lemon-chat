// this file handles the HTTP upgrade to WebSocket

#include "ws_platform.h"
#include "base64.h"
#include "sha1.h"
#include "ws.h"
#include "../../main/clib/clib.h"
#include "../../main/memory_manager.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>

/*
 * Copyright (C) 2016-2024  Davidson Francis <davidsondfgl@gmail.com>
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

// handshake key
#define LOCAL_DEFINE__KEY_BYTES 24
#define LOCAL_DEFINE__HANDSHAKE_GUID "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"

// upgrade response
#define LOCAL_DEFINE__RESPONSE_BYTES 130
#define LOCAL_DEFINE__RESPONSE_PREFIX      \
    "HTTP/1.1 101 Switching Protocols\r\n" \
    "Upgrade: websocket\r\n"               \
    "Connection: Upgrade\r\n"              \
    "Sec-WebSocket-Accept: "

// static function declarations
static boole _handshake_internal__valid_websocket_key(const char *key, uint64 length);
static boole _handshake_internal__header_equals(const char *value, uint64 length, const char *expected);
static boole _handshake_internal__header_has_token(const char *value, uint64 length, const char *expected);
static boole _handshake_internal__header_name_byte(uint8 value);

/**
 * @brief computes the accept value for a WebSocket upgrade
 *
 * @param char* wsKey -> zero terminated client nonce
 * @param uint8** dest -> receives the allocated accept string
 *
 * @return int64 -> zero on success, or -1 on failure
 *
 * @attention release the returned string with memorymanager__free
 */
int64 get_handshake_accept(char *wsKey, uint8 **dest)
{
    uint8 hash[SHA1HashSize] = { 0 };
    SHA1Context ctx = { 0 };

    if (!dest)
    {
        return (-1);
    }

    *dest = NULL;
    if (wsKey == NULL || !_handshake_internal__valid_websocket_key(wsKey, clib__strlen(wsKey)))
    {
        return -1;
    }
    // hash key and GUID
    SHA1Reset(&ctx);
    SHA1Input(&ctx, (const uint8 *)wsKey, LOCAL_DEFINE__KEY_BYTES);
    SHA1Input(&ctx, (const uint8 *)LOCAL_DEFINE__HANDSHAKE_GUID, sizeof(LOCAL_DEFINE__HANDSHAKE_GUID) - 1);
    SHA1Result(&ctx, hash);

    *dest = base64_encode(hash, SHA1HashSize, NULL);
    if (*dest == NULL)
    {
        return -1;
    }
    (*dest)[strcspn((const char *)*dest, "\r\n")] = '\0';
    return (0);
}

/**
 * @brief validates an HTTP upgrade request and builds the WebSocket response
 *
 * @param char* hsrequest -> complete HTTP upgrade request
 * @param char** hsresponse -> receives the allocated response
 *
 * @return int64 -> zero on success, or -1 on failure
 *
 * @attention release the returned response with memorymanager__free
 */
int64 get_handshake_response(char *hsrequest, char **hsresponse)
{
    uint8 *accept = NULL_POINTER;
    char key[LOCAL_DEFINE__KEY_BYTES + 1] = { 0 };
    const char *line = NULL_POINTER;
    const char *target_end = NULL_POINTER;
    const char *position = NULL_POINTER;
    const char *end = NULL_POINTER;
    const char *colon = NULL_POINTER;
    const char *value = NULL_POINTER;
    const char *value_end = NULL_POINTER;
    uint64 name_length = 0;
    uint64 value_length = 0;
    boole have_key = FALSE;
    boole have_host = FALSE;
    boole have_version = FALSE;
    boole have_upgrade = FALSE;
    boole have_connection = FALSE;

    if (hsresponse == NULL)
    {
        return -1;
    }
    *hsresponse = NULL;
    if (hsrequest == NULL || strncmp(hsrequest, "GET ", 4) != 0)
    {
        return -1;
    }
    line = hsrequest + 4;
    // validate the request target
    target_end = strchr(line, ' ');
    if (target_end == NULL || target_end == line || strncmp(target_end, " HTTP/1.1\r\n", 11) != 0)
    {
        return -1;
    }
    for (position = line; position < target_end; position++)
    {
        if ((uint8)*position <= 32 || (uint8)*position >= 127 || *position == '#')
        {
            return -1;
        }
    }
    line = target_end + 11;
    // read upgrade headers
    while (strncmp(line, "\r\n", 2) != 0)
    {
        end = strstr(line, "\r\n");
        colon = end != NULL ? clib__memchr(line, ':', (int64)(end - line)) : NULL;
        if (colon == NULL || colon == line)
        {
            return -1;
        }
        for (position = line; position < colon; position++)
        {
            if (!_handshake_internal__header_name_byte((uint8)*position))
            {
                return -1;
            }
        }
        value = colon + 1;
        value_end = end;
        for (position = value; position < end; position++)
        {
            if (((uint8)*position < 32 && *position != '\t') || *position == 127)
            {
                return -1;
            }
        }
        // trim surrounding whitespace
        while (value < value_end && (*value == ' ' || *value == '\t'))
        {
            value++;
        }
        while (value_end > value && (value_end[-1] == ' ' || value_end[-1] == '\t'))
        {
            value_end--;
        }
        name_length = (uint64)(colon - line);
        value_length = (uint64)(value_end - value);
        if (_handshake_internal__header_equals(line, name_length, "Host"))
        {
            if (have_host || value_length == 0)
            {
                return -1;
            }
            for (position = value; position < value_end; position++)
            {
                if ((uint8)*position <= 32 || (uint8)*position >= 127 || strchr("/@,\\?#", *position) != NULL)
                {
                    return -1;
                }
            }
            have_host = TRUE;
        }
        // verify the handshake key
        else if (_handshake_internal__header_equals(line, name_length, "Sec-WebSocket-Key"))
        {
            if (have_key || value_length != LOCAL_DEFINE__KEY_BYTES)
            {
                return -1;
            }
            memcpy(key, value, LOCAL_DEFINE__KEY_BYTES);
            key[LOCAL_DEFINE__KEY_BYTES] = '\0';
            have_key = TRUE;
        }
        else if (_handshake_internal__header_equals(line, name_length, "Sec-WebSocket-Version"))
        {
            if (have_version || value_length != 2 || memcmp(value, "13", 2) != 0)
            {
                return -1;
            }
            have_version = TRUE;
        }
        else if (_handshake_internal__header_equals(line, name_length, "Upgrade"))
        {
            have_upgrade |= _handshake_internal__header_has_token(value, value_length, "websocket");
        }
        else if (_handshake_internal__header_equals(line, name_length, "Connection"))
        {
            have_connection |= _handshake_internal__header_has_token(value, value_length, "upgrade");
        }
        line = end + 2;
    }
    // require all upgrade fields
    if (line[2] != '\0' || !have_host || !have_key || !have_version || !have_upgrade || !have_connection || get_handshake_accept(key, &accept) < 0)
    {
        return -1;
    }

    *hsresponse = (char *)memorymanager__allocate(LOCAL_DEFINE__RESPONSE_BYTES, MEMALLOC_TYPE_WEBSOCKET);
    if (*hsresponse == NULL)
    {
        memorymanager__free((nuint)accept);
        return (-1);
    }

    strcpy(*hsresponse, LOCAL_DEFINE__RESPONSE_PREFIX);
    strcat(*hsresponse, (const char *)accept);
    strcat(*hsresponse, "\r\n\r\n");

    memorymanager__free((nuint)accept);
    return (0);
}

/**
 * @brief reads and normalizes the client address from the selected proxy header
 *
 * @param const char* request -> HTTP request bytes
 * @param uint64 request_length -> number of request bytes available
 * @param const char* header_name -> proxy header to inspect
 * @param char* address -> buffer that receives the normalized address
 * @param uint64 address_size -> capacity of the address buffer
 *
 * @return int64 -> one if found, zero if absent, or -1 for an invalid request
 */
int64 get_forwarded_ip_address(const char *request, uint64 request_length, const char *header_name, char *address, uint64 address_size)
{
    const char *position = NULL_POINTER;
    const char *end = NULL_POINTER;
    const char *line_end = NULL_POINTER;
    const char *colon = NULL_POINTER;
    const char *value_start = NULL_POINTER;
    const char *value_end = NULL_POINTER;
    uint64 name_length = 0;
    uint64 index = 0;
    uint64 value_length = 0;
    uint8 actual = 0;
    uint8 expected = 0;
    char value[INET6_ADDRSTRLEN] = { 0 };
    char normalized[INET6_ADDRSTRLEN] = { 0 };
    struct in6_addr binary_address = { 0 };
    int32 family = 0;
    boole is_found = FALSE;
    boole is_complete = FALSE;

    if (request == NULL || header_name == NULL || address == NULL || address_size == 0 || request_length > PTRDIFF_MAX)
    {
        return -1;
    }
    address[0] = '\0';
    name_length = clib__strlen(header_name);
    if (name_length == 0)
    {
        return -1;
    }
    end = request + request_length;
    line_end = clib__memchr(request, '\n', request_length);
    if (line_end == NULL || line_end == request || line_end[-1] != '\r' || clib__memchr(request, '\0', (int64)(line_end - request)) != NULL)
    {
        return -1;
    }
    position = line_end + 1;
    // scan forwarded address headers
    while (position < end)
    {
        line_end = clib__memchr(position, '\n', (int64)(end - position));
        if (line_end == NULL || line_end == position || line_end[-1] != '\r' || clib__memchr(position, '\0', (int64)(line_end - position)) != NULL)
        {
            return -1;
        }
        if (line_end == position + 1)
        {
            is_complete = TRUE;
            break;
        }
        if (*position == ' ' || *position == '\t')
        {
            return -1;
        }
        colon = clib__memchr(position, ':', (int64)(line_end - position));
        if (colon != NULL && (uint64)(colon - position) == name_length)
        {
            for (index = 0; index < name_length; index++)
            {
                actual = (uint8)position[index];
                expected = (uint8)header_name[index];
                if (actual >= 'A' && actual <= 'Z')
                {
                    actual += 'a' - 'A';
                }
                if (expected >= 'A' && expected <= 'Z')
                {
                    expected += 'a' - 'A';
                }
                if (actual != expected)
                {
                    break;
                }
            }
            if (index == name_length)
            {
                // reject duplicate address headers
                if (is_found)
                {
                    return -1;
                }
                value_start = colon + 1;
                value_end = line_end - 1;
                while (value_start < value_end && (*value_start == ' ' || *value_start == '\t'))
                {
                    value_start++;
                }
                while (value_end > value_start && (value_end[-1] == ' ' || value_end[-1] == '\t'))
                {
                    value_end--;
                }
                value_length = (uint64)(value_end - value_start);
                if (value_length == 0 || value_length >= sizeof(value))
                {
                    return -1;
                }
                memcpy(value, value_start, value_length);
                value[value_length] = '\0';
                is_found = TRUE;
            }
        }
        position = line_end + 1;
    }
    if (!is_complete)
    {
        return -1;
    }
    if (!is_found)
    {
        return 0;
    }
    family = AF_INET;
    // parse the address family
    if (inet_pton(family, value, &binary_address) != 1)
    {
        family = AF_INET6;
        if (inet_pton(family, value, &binary_address) != 1)
        {
            return -1;
        }
    }
    // normalize the address text
    if (inet_ntop(family, &binary_address, normalized, sizeof(normalized)) == NULL)
    {
        return -1;
    }
    value_length = clib__strlen(normalized);
    if (value_length >= address_size)
    {
        return -1;
    }
    memcpy(address, normalized, value_length + 1);
    return 1;
}

/**
 * @brief checks the encoding and padding of the 16 byte WebSocket nonce
 *
 * @param const char* key -> client nonce from the upgrade request
 * @param uint64 length -> number of input bytes
 *
 * @return boole -> TRUE when the key is valid
 */
static boole _handshake_internal__valid_websocket_key(const char *key, uint64 length)
{
    uint64 index = 0;
    uint8 digit = 0;

    if (length != LOCAL_DEFINE__KEY_BYTES || key[22] != '=' || key[23] != '=')
    {
        return FALSE;
    }

    // check the alphabet
    for (index = 0; index < 22; index++)
    {
        digit = g_ws_base64_decode_table[(uint8)key[index]];
        if (digit == 0 || key[index] == '=')
        {
            return FALSE;
        }
    }

    // check final padding bits
    return ((digit - 1) & 15) == 0;
}

/**
 * @brief compares a complete header field or token without regard to case
 *
 * @param const char* value -> header bytes to check
 * @param uint64 length -> number of input bytes
 * @param const char* expected -> header name or token to match
 *
 * @return boole -> TRUE when the lengths and characters match
 */
static boole _handshake_internal__header_equals(const char *value, uint64 length, const char *expected)
{
    return (uint64)clib__strlen(expected) == length && strncasecmp(value, expected, length) == 0;
}

/**
 * @brief looks for a complete token in a comma separated header value
 *
 * @param const char* value -> header bytes to check
 * @param uint64 length -> number of input bytes
 * @param const char* expected -> header name or token to match
 *
 * @return boole -> TRUE when the header contains the requested token
 */
static boole _handshake_internal__header_has_token(const char *value, uint64 length, const char *expected)
{
    const char *end = NULL_POINTER;
    const char *token_end = NULL_POINTER;
    const char *next = NULL_POINTER;

    end = value + length;
    while (value < end)
    {
        token_end = clib__memchr(value, ',', (int64)(end - value));
        next = token_end != NULL ? token_end + 1 : end;
        if (token_end == NULL)
        {
            token_end = end;
        }
        while (value < token_end && (*value == ' ' || *value == '\t'))
        {
            value++;
        }
        while (token_end > value && (token_end[-1] == ' ' || token_end[-1] == '\t'))
        {
            token_end--;
        }
        // match the complete token
        if (_handshake_internal__header_equals(value, (uint64)(token_end - value), expected))
        {
            return TRUE;
        }
        value = next;
    }
    return FALSE;
}

/**
 * @brief checks whether a byte is allowed in an HTTP field name
 *
 * @param uint8 value -> byte to check
 *
 * @return boole -> TRUE for a valid field name byte
 */
static boole _handshake_internal__header_name_byte(uint8 value)
{
    return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') || (value >= '0' && value <= '9') || (value != 0 && strchr("!#$%&'*+-.^_`|~", value) != NULL);
}
