// this file declares Base64 encoding and decoding functions

/*
 * Base64 encoding/decoding (RFC1341)
 * Copyright (c) 2005, Jouni Malinen <j@w1.fi>
 *
 * This software may be distributed under the terms of the BSD license.
 * See README for more details.
 */

#ifndef BASE64_H
#define BASE64_H

#define LEMON_INTEGER_TYPES_ONLY
#include "../../main/definitions.h"
#undef LEMON_INTEGER_TYPES_ONLY

// digits start at one
extern const uint8 g_ws_base64_decode_table[256];

// release results with memorymanager__free
uint8 *base64_encode(const uint8 *src, uint64 len, uint64 *out_len);
uint8 *base64_decode(const uint8 *src, uint64 len, uint64 *out_len);

#endif /* BASE64_H */
