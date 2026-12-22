// this file checks text frame encoding across fragments

#include "utf8.h"

/**
 * Copyright (c) 2008-2009 Bjoern Hoehrmann <bjoern@hoehrmann.de>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

// decoder by Bjoern Hoehrmann. All rights belong to the original author
// http://bjoern.hoehrmann.de/utf-8/decoder/dfa/

// static function declarations
static inline uint32 _utf8_internal__advance(uint32 state, uint8 byte);

// file globals
const uint8 g_ws_utf8_table[] = {
    0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, // 00..1f
    0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, // 20..3f
    0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, // 40..5f
    0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, // 60..7f
    1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, // 80..9f
    7,   7,   7,   7,   7,   7,   7,   7,   7,   7,   7,   7,   7,   7,   7,   7,   7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, // a0..bf
    8,   8,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, // c0..df
    0xa, 0x3, 0x3, 0x3, 0x3, 0x3, 0x3, 0x3, 0x3, 0x3, 0x3, 0x3, 0x3, 0x4, 0x3, 0x3, // e0..ef
    0xb, 0x6, 0x6, 0x6, 0x5, 0x8, 0x8, 0x8, 0x8, 0x8, 0x8, 0x8, 0x8, 0x8, 0x8, 0x8, // f0..ff
    0x0, 0x1, 0x2, 0x3, 0x5, 0x8, 0x7, 0x1, 0x1, 0x1, 0x4, 0x6, 0x1, 0x1, 0x1, 0x1, // s0..s0
    1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1, 0, 1, 1, 1, 1, 1, 0, 1, 0, 1, 1, 1, 1, 1, 1, // s1..s2
    1,   2,   1,   1,   1,   1,   1,   2,   1,   2,   1,   1,   1,   1,   1,   1,   1, 1, 1, 1, 1, 1, 1, 2, 1, 1, 1, 1, 1, 1, 1, 1, // s3..s4
    1,   2,   1,   1,   1,   1,   1,   1,   1,   2,   1,   1,   1,   1,   1,   1,   1, 1, 1, 1, 1, 1, 1, 3, 1, 3, 1, 1, 1, 1, 1, 1, // s5..s6
    1,   3,   1,   1,   1,   1,   1,   3,   1,   3,   1,   1,   1,   1,   1,   1,   1, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, // s7..s8
};

/**
 * @brief checks a zero terminated string for valid UTF-8
 *
 * @param uint8* s -> input bytes to validate
 *
 * @return int64 -> one for a valid string, otherwise zero
 */
int64 is_utf8(uint8 *s)
{
    uint32 state = UTF8_ACCEPT;

    while (*s && state != UTF8_REJECT)
    {
        state = _utf8_internal__advance(state, *s++);
    }

    // require a complete sequence
    return state == UTF8_ACCEPT;
}

/**
 * @brief checks a complete byte range for valid UTF-8
 *
 * @param uint8* s -> input bytes to validate
 * @param uint64 len -> number of input bytes
 *
 * @return int64 -> one for a valid sequence, otherwise zero
 */
int64 is_utf8_len(uint8 *s, uint64 len)
{
    return is_utf8_len_state(s, len, UTF8_ACCEPT) == UTF8_ACCEPT;
}

/**
 * @brief continues UTF-8 validation across a frame boundary
 *
 * @param uint8* s -> input bytes to validate
 * @param uint64 len -> number of input bytes
 * @param uint32 state -> decoder state carried from the previous byte or fragment
 *
 * @return uint32 -> the decoder state to pass to the next fragment
 */
uint32 is_utf8_len_state(uint8 *s, uint64 len, uint32 state)
{
    uint64 i = 0;

    if (len > SIZE_MAX)
    {
        return UTF8_REJECT;
    }

    for (i = 0; i < len; i++)
    {
        state = _utf8_internal__advance(state, s[i]);
        if (state == UTF8_REJECT)
        {
            break;
        }
    }

    // retain the fragment state
    return state;
}

/**
 * @brief advances the decoder by one byte
 *
 * @param uint32 state -> current decoder state
 * @param uint8 byte -> next input byte
 *
 * @return uint32 -> decoder state after processing the byte
 */
static inline uint32 _utf8_internal__advance(uint32 state, uint8 byte)
{
    if (byte < 0x80)
    {
        return state == UTF8_ACCEPT ? UTF8_ACCEPT : UTF8_REJECT;
    }
    return g_ws_utf8_table[256 + state * 16 + g_ws_utf8_table[byte]];
}
