// this file encodes and decodes Base64 data

#include "../../main/clib/clib.h"
#include "../../main/memory_manager.h"
#include <stdint.h>
#include "base64.h"

/*
 * Base64 encoding/decoding (RFC1341)
 * Copyright (c) 2005-2011, Jouni Malinen <j@w1.fi>
 *
 * This software may be distributed under the terms of the BSD license.
 * See README for more details.
 */

// file globals
const uint8 g_ws_base64_table[65] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

// zero marks invalid input
const uint8 g_ws_base64_decode_table[256] = {
    ['A'] = 1, ['B'] = 2, ['C'] = 3, ['D'] = 4, ['E'] = 5, ['F'] = 6, ['G'] = 7, ['H'] = 8, ['I'] = 9, ['J'] = 10, ['K'] = 11, ['L'] = 12, ['M'] = 13, ['N'] = 14, ['O'] = 15, ['P'] = 16, ['Q'] = 17, ['R'] = 18, ['S'] = 19, ['T'] = 20, ['U'] = 21, ['V'] = 22, ['W'] = 23, ['X'] = 24, ['Y'] = 25, ['Z'] = 26, ['a'] = 27, ['b'] = 28, ['c'] = 29, ['d'] = 30, ['e'] = 31, ['f'] = 32, ['g'] = 33, ['h'] = 34, ['i'] = 35, ['j'] = 36, ['k'] = 37, ['l'] = 38, ['m'] = 39, ['n'] = 40, ['o'] = 41, ['p'] = 42, ['q'] = 43, ['r'] = 44, ['s'] = 45, ['t'] = 46, ['u'] = 47, ['v'] = 48, ['w'] = 49, ['x'] = 50, ['y'] = 51, ['z'] = 52, ['0'] = 53, ['1'] = 54, ['2'] = 55, ['3'] = 56, ['4'] = 57, ['5'] = 58, ['6'] = 59, ['7'] = 60, ['8'] = 61, ['9'] = 62, ['+'] = 63, ['/'] = 64, ['='] = 1,
};

/**
 * @brief encodes bytes as Base64 with a line break after every 72 characters
 *
 * @param const uint8* src -> input bytes
 * @param uint64 len -> number of input bytes
 * @param uint64* out_len -> receives the encoded length when supplied
 *
 * @return uint8* -> the allocated string, or NULL on failure
 *
 * @attention release the result with memorymanager__free
 */
uint8 *base64_encode(const uint8 *src, uint64 len, uint64 *out_len)
{
    uint8 *out = NULL_POINTER;
    uint8 *pos = NULL_POINTER;
    const uint8 *end = NULL_POINTER;
    const uint8 *in = NULL_POINTER;
    uint64 olen = 0;
    int64 line_len = 0;

    if (len > PTRDIFF_MAX || (src == NULL && len != 0))
    {
        return NULL;
    }
    olen = (len / 3 + (len % 3 != 0)) * 4;
    olen += olen / 72 + (olen % 72 != 0) + 1;
    if (olen > PTRDIFF_MAX)
    {
        return NULL;
    }
    out = (uint8 *)memorymanager__allocate(olen, MEMALLOC_TYPE_WEBSOCKET);
    if (out == NULL)
    {
        return NULL;
    }

    if (len == 0)
    {
        if (out_len != NULL)
        {
            *out_len = 0;
        }
        return out;
    }
    end = src + len;
    in = src;
    pos = out;
    line_len = 0;
    // encode three input bytes
    while (end - in >= 3)
    {
        *pos++ = g_ws_base64_table[in[0] >> 2];
        *pos++ = g_ws_base64_table[((in[0] & 0x03) << 4) | (in[1] >> 4)];
        *pos++ = g_ws_base64_table[((in[1] & 0x0f) << 2) | (in[2] >> 6)];
        *pos++ = g_ws_base64_table[in[2] & 0x3f];
        in += 3;
        line_len += 4;
        if (line_len >= 72)
        {
            *pos++ = '\n';
            line_len = 0;
        }
    }

    // pad the final group
    if (end - in)
    {
        *pos++ = g_ws_base64_table[in[0] >> 2];
        if (end - in == 1)
        {
            *pos++ = g_ws_base64_table[(in[0] & 0x03) << 4];
            *pos++ = '=';
        }
        else
        {
            *pos++ = g_ws_base64_table[((in[0] & 0x03) << 4) | (in[1] >> 4)];
            *pos++ = g_ws_base64_table[(in[1] & 0x0f) << 2];
        }
        *pos++ = '=';
        line_len += 4;
    }

    if (line_len)
    {
        *pos++ = '\n';
    }

    *pos = '\0';
    if (out_len)
    {
        *out_len = pos - out;
    }
    return out;
}

/**
 * @brief decodes a Base64 buffer and writes its decoded length
 *
 * @param const uint8* src -> input bytes
 * @param uint64 len -> number of input bytes
 * @param uint64* out_len -> receives the output length in bytes
 *
 * @return uint8* -> the allocated bytes, or NULL on failure
 *
 * @attention release the result with memorymanager__free
 */
uint8 *base64_decode(const uint8 *src, uint64 len, uint64 *out_len)
{
    uint8 *out = NULL_POINTER;
    uint8 *pos = NULL_POINTER;
    uint8 block[4] = { 0 };
    uint8 tmp = 0;
    uint64 i = 0;
    uint64 count = 0;
    uint64 olen = 0;
    int64 pad = 0;

    if (src == NULL || out_len == NULL || len > PTRDIFF_MAX)
    {
        return NULL;
    }
    count = 0;
    for (i = 0; i < len; i++)
    {
        if (g_ws_base64_decode_table[src[i]] != 0)
        {
            count++;
        }
    }

    if (count == 0 || count % 4)
    {
        return NULL;
    }

    olen = count / 4 * 3;
    pos = out = (uint8 *)memorymanager__allocate(olen, MEMALLOC_TYPE_WEBSOCKET);
    if (out == NULL)
    {
        return NULL;
    }

    count = 0;
    for (i = 0; i < len; i++)
    {
        tmp = g_ws_base64_decode_table[src[i]];
        if (tmp == 0)
        {
            continue;
        }

        if (src[i] == '=')
        {
            pad++;
        }
        block[count] = tmp - 1;
        count++;
        if (count == 4)
        {
            *pos++ = (block[0] << 2) | (block[1] >> 4);
            *pos++ = (block[1] << 4) | (block[2] >> 2);
            *pos++ = (block[2] << 6) | block[3];
            count = 0;
            if (pad)
            {
                if (pad == 1)
                {
                    pos--;
                }
                else if (pad == 2)
                {
                    pos -= 2;
                }
                else
                {
                    // reject invalid padding
                    memorymanager__free((nuint)out);
                    return NULL;
                }
                break;
            }
        }
    }

    *out_len = pos - out;
    return out;
}
